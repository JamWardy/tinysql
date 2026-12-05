#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "storage/transaction.h"

// A replica this far behind is dropped, so a stalled one can't grow the
// primary's memory without bound, as Redis's client-output-buffer-limit does.
// It resyncs when it reconnects.
#define MAX_REPLICA_BACKLOG (64 * 1024 * 1024)

static int has_replicas(const Server *server) {
    for (size_t i = 0; i < MAX_CONNECTIONS; i++) {
        if (server->connections[i].state == CONNECTION_REPLICA) {
            return 1;
        }
    }
    return 0;
}

// Every replica is missing a change it can't now be sent.
static void drop_replicas(Server *server, const char *why) {
    for (size_t i = 0; i < MAX_CONNECTIONS; i++) {
        Connection *conn = &server->connections[i];

        if (conn->state == CONNECTION_REPLICA) {
            fprintf(stderr, "tinysql-server: dropped a replica: %s\n", why);
            close_connection(server, conn);
        }
    }
}

// Queue more once the socket has taken all but this much, so the next chunk
// is ready before it's needed.
#define SNAPSHOT_LOW_WATER (4 * SNAPSHOT_CHUNK)

void snapshot_free(Snapshot *snapshot) {
    if (!snapshot) {
        return;
    }
    if (snapshot->current) {
        fclose(snapshot->current);
    }
    dir_remove(snapshot->dir);
    free(snapshot->dir);
    file_names_free(&snapshot->files);
    buffer_free(&snapshot->held);
    free(snapshot);
}

// A copy of the database's files beside it, named "<dir>.snapshot.<n>".
static Snapshot *take_snapshot(Server *server, Error *error) {
    Snapshot *snapshot = calloc(1, sizeof(*snapshot));
    size_t size = strlen(server->path) + 32;

    if (!snapshot || !(snapshot->dir = malloc(size))) {
        free(snapshot);
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        return NULL;
    }
    snprintf(snapshot->dir, size, "%s.snapshot.%u", server->path,
             server->snapshots_taken++);
    buffer_init(&snapshot->held);

    // One left by a primary that stopped mid-way would make mkdir fail.
    dir_remove(snapshot->dir);
    if (!dir_copy(server->path, snapshot->dir, error)) {
        free(snapshot->dir);
        free(snapshot);
        return NULL;
    }
    if (!dir_list(snapshot->dir, &snapshot->files, error)) {
        dir_remove(snapshot->dir);
        free(snapshot->dir);
        free(snapshot);
        return NULL;
    }
    return snapshot;
}

// Queues the next chunk of the snapshot: a file's name as it starts, its
// bytes, and the end once every file is sent. Returns 0 when there's no more.
static int queue_chunk(Snapshot *snapshot, Buffer *out, Error *error) {
    unsigned char chunk[SNAPSHOT_CHUNK];

    if (!snapshot->current) {
        if (snapshot->next == snapshot->files.count) {
            return 0;
        }

        const char *name = snapshot->files.names[snapshot->next];
        char *path = path_join(snapshot->dir, name);

        snapshot->current = path ? fopen(path, "rb") : NULL;
        free(path);
        if (!snapshot->current) {
            return fail(error, ERROR_IO, "cannot read the snapshot's '%s'",
                        name);
        }
        return protocol_write_snapshot_file(out, name) ||
               fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }

    size_t count = fread(chunk, 1, sizeof(chunk), snapshot->current);
    if (count == 0) {
        int failed = ferror(snapshot->current);

        fclose(snapshot->current);
        snapshot->current = NULL;
        snapshot->next++;
        return failed ? fail(error, ERROR_IO, "cannot read the snapshot")
                      : 1;
    }
    return protocol_write_snapshot_data(out, chunk, count) ||
           fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
}

void snapshot_refill(Server *server, Connection *conn) {
    Snapshot *snapshot = conn->snapshot;
    Error error;

    if (!snapshot) {
        return;
    }

    while (conn->out.length < SNAPSHOT_LOW_WATER) {
        error.message[0] = '\0';
        if (queue_chunk(snapshot, &conn->out, &error)) {
            continue;
        }
        if (error.message[0] != '\0') {
            fprintf(stderr, "tinysql-server: dropped a replica: %s\n",
                    error.message);
            close_connection(server, conn);
            return;
        }

        // Every file is queued: then the end, and what's committed since.
        if (!protocol_write_snapshot_done(&conn->out) ||
            !buffer_append(&conn->out, snapshot->held.data,
                           snapshot->held.length)) {
            fprintf(stderr, "tinysql-server: dropped a replica: out of "
                            "memory\n");
            close_connection(server, conn);
            return;
        }
        fprintf(stderr, "tinysql-server: sent a replica %zu files\n",
                snapshot->files.count);
        snapshot_free(snapshot);
        conn->snapshot = NULL;
        return;
    }
}

void serve_replicate(Server *server, Connection *conn) {
    unsigned char type;
    size_t body_length;
    Error error;

    (void)protocol_next_frame(&conn->in, PROTOCOL_MAX_BODY, &type,
                              &body_length);
    buffer_consume(&conn->in, PROTOCOL_HEADER_SIZE + body_length);

    // No transaction is open, as 'R' waits like a query, so after saving any
    // change whose own save failed, the files hold exactly what's committed.
    if (!transaction_save_unsaved(server->db, &error) ||
        !(conn->snapshot = take_snapshot(server, &error))) {
        fprintf(stderr, "tinysql-server: cannot send a snapshot: %s\n",
                error.message);
        send_last_error(server, conn, &error);
        return;
    }

    conn->state = CONNECTION_REPLICA;
    snapshot_refill(server, conn);
}

void record_change(Server *server, const Query *query) {
    PendingUnit *unit = &server->as.unit;

    // A replica can't connect mid-transaction, so with none now, none can
    // need this unit.
    if (!has_replicas(server)) {
        return;
    }

    if (!protocol_append_statement(&unit->statements, query->sql,
                                   query->params, query->param_count)) {
        drop_replicas(server, "out of memory");
        discard_unit(server);
        return;
    }
    unit->count++;
}

void send_unit(Server *server) {
    PendingUnit *unit = &server->as.unit;

    if (unit->count == 0) {
        return;
    }

    for (size_t i = 0; i < MAX_CONNECTIONS; i++) {
        Connection *conn = &server->connections[i];

        if (conn->state != CONNECTION_REPLICA) {
            continue;
        }
        // One still getting its snapshot gets the unit after it.
        Buffer *out = conn->snapshot ? &conn->snapshot->held : &conn->out;

        if (!protocol_write_unit(out, &unit->statements, unit->count) ||
            out->length > MAX_REPLICA_BACKLOG) {
            fprintf(stderr, "tinysql-server: dropped a replica: too far "
                            "behind\n");
            close_connection(server, conn);
        }
    }
    discard_unit(server);
}

void discard_unit(Server *server) {
    buffer_free(&server->as.unit.statements);
    server->as.unit.count = 0;
}

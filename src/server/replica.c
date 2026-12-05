// The socket calls are POSIX, not C11, so glibc hides them under -std=c11
// unless asked.
#define _DEFAULT_SOURCE

#include "internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define RETRY_DELAY 1.0  // Seconds.

static int start_receiving(Server *server, Error *error);
static int stop_receiving_file(Upstream *upstream, Error *error);

void upstream_init(Upstream *upstream, int primary_port) {
    upstream->state = UPSTREAM_DISCONNECTED;
    upstream->primary_port = primary_port;
    upstream->retry_at = 0;  // Straight away.
    upstream->receiving = NULL;
    buffer_init(&upstream->in);
    buffer_init(&upstream->out);
}

void upstream_close(Upstream *upstream) {
    Error ignored;

    if (upstream->state != UPSTREAM_DISCONNECTED) {
        close(upstream->fd);
    }
    (void)stop_receiving_file(upstream, &ignored);
    buffer_free(&upstream->in);
    buffer_free(&upstream->out);
    upstream->state = UPSTREAM_DISCONNECTED;
}

// Keeps serving what it has, and tries again soon, as search would rather
// have old results than none.
static void disconnect(Server *server, const char *why) {
    Upstream *upstream = &server->as.upstream;

    // Failing to connect isn't news while the primary is down, so only
    // losing a connection that worked is reported.
    if (upstream->state == UPSTREAM_SYNCING ||
        upstream->state == UPSTREAM_STREAMING) {
        fprintf(stderr, "tinysql-server: lost the primary: %s\n", why);
    }
    upstream_close(upstream);
    upstream->retry_at = now_seconds() + RETRY_DELAY;
}

static void connected(Server *server) {
    Upstream *upstream = &server->as.upstream;

    Error error;

    upstream->state = UPSTREAM_SYNCING;
    if (!start_receiving(server, &error)) {
        disconnect(server, error.message);
    } else if (!protocol_write_replicate(&upstream->out)) {
        disconnect(server, "out of memory");
    }
}

void upstream_connect_if_due(Server *server) {
    Upstream *upstream = &server->as.upstream;
    struct sockaddr_in address;

    if (upstream->state != UPSTREAM_DISCONNECTED ||
        now_seconds() < upstream->retry_at) {
        return;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || fd >= FD_SETSIZE || !set_non_blocking(fd)) {
        if (fd >= 0) {
            close(fd);
        }
        upstream->retry_at = now_seconds() + RETRY_DELAY;
        return;
    }

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)upstream->primary_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    upstream->fd = fd;
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) {
        connected(server);
    } else if (errno == EINPROGRESS) {
        // A non-blocking connect finishes later; select says when.
        upstream->state = UPSTREAM_CONNECTING;
    } else {
        upstream->state = UPSTREAM_CONNECTING;  // So disconnect closes fd.
        disconnect(server, strerror(errno));
    }
}

void upstream_watch(const Upstream *upstream, fd_set *reads, fd_set *writes,
                    int *highest) {
    switch (upstream->state) {
        case UPSTREAM_DISCONNECTED:
            return;
        case UPSTREAM_CONNECTING:
            FD_SET(upstream->fd, writes);
            break;
        case UPSTREAM_SYNCING:
        case UPSTREAM_STREAMING:
            FD_SET(upstream->fd, reads);
            if (upstream->out.length > 0) {
                FD_SET(upstream->fd, writes);
            }
            break;
    }
    if (upstream->fd > *highest) {
        *highest = upstream->fd;
    }
}

// The connect finished; SO_ERROR says whether it worked.
static void finish_connect(Server *server) {
    int failure = 0;
    socklen_t size = sizeof(failure);

    if (getsockopt(server->as.upstream.fd, SOL_SOCKET, SO_ERROR, &failure,
                   &size) != 0 || failure != 0) {
        disconnect(server, strerror(failure));
        return;
    }
    connected(server);
}

static void send_request(Server *server) {
    Upstream *upstream = &server->as.upstream;
    ssize_t count = send(upstream->fd, upstream->out.data,
                         upstream->out.length, 0);

    if (count < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            disconnect(server, strerror(errno));
        }
        return;
    }
    buffer_consume(&upstream->out, (size_t)count);
}

static void receive_from_primary(Server *server) {
    Upstream *upstream = &server->as.upstream;
    unsigned char chunk[65536];
    ssize_t count = recv(upstream->fd, chunk, sizeof(chunk), 0);

    if (count == 0) {
        disconnect(server, "it closed the connection");
        return;
    }
    if (count < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            disconnect(server, strerror(errno));
        }
        return;
    }
    if (!buffer_append(&upstream->in, chunk, (size_t)count)) {
        disconnect(server, "out of memory");
    }
}

void upstream_handle_ready(Server *server, const fd_set *reads,
                           const fd_set *writes) {
    Upstream *upstream = &server->as.upstream;

    switch (upstream->state) {
        case UPSTREAM_DISCONNECTED:
            return;
        case UPSTREAM_CONNECTING:
            if (FD_ISSET(upstream->fd, writes)) {
                finish_connect(server);
            }
            return;
        case UPSTREAM_SYNCING:
        case UPSTREAM_STREAMING:
            break;
    }

    if (upstream->out.length > 0 && FD_ISSET(upstream->fd, writes)) {
        send_request(server);
    }
    if (upstream->state != UPSTREAM_DISCONNECTED &&
        FD_ISSET(upstream->fd, reads)) {
        receive_from_primary(server);
    }
}

int upstream_retry_at(const Upstream *upstream, double *at) {
    if (upstream->state != UPSTREAM_DISCONNECTED) {
        return 0;
    }
    *at = upstream->retry_at;
    return 1;
}

// ---- Applying ----

// path with suffix on the end, or NULL if memory ran out.
static char *with_suffix(const char *path, const char *suffix) {
    size_t length = strlen(path);
    size_t suffix_size = strlen(suffix) + 1;
    char *joined = malloc(length + suffix_size);

    if (joined) {
        memcpy(joined, path, length);
        memcpy(joined + length, suffix, suffix_size);
    }
    return joined;
}

// Where the snapshot's files go as they arrive: "<dir>.snapshot", emptied
// first.
static int start_receiving(Server *server, Error *error) {
    char *incoming = with_suffix(server->path, ".snapshot");

    if (!incoming) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    dir_remove(incoming);
    if (mkdir(incoming, 0755) != 0) {
        fail(error, ERROR_IO, "cannot make '%s': %s", incoming,
             strerror(errno));
        free(incoming);
        return 0;
    }
    free(incoming);
    return 1;
}

static int stop_receiving_file(Upstream *upstream, Error *error) {
    int failed = 0;

    if (upstream->receiving) {
        failed = ferror(upstream->receiving);
        failed |= fclose(upstream->receiving) != 0;
        upstream->receiving = NULL;
    }
    return !failed || fail(error, ERROR_IO, "cannot write the snapshot");
}

static int receive_file(Server *server, const unsigned char *body,
                        size_t length, Error *error) {
    Upstream *upstream = &server->as.upstream;
    char *incoming = with_suffix(server->path, ".snapshot");
    char *name;

    if (!incoming) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    if (!stop_receiving_file(upstream, error) ||
        !protocol_read_snapshot_file(body, length, &name, error)) {
        free(incoming);
        return 0;
    }

    char *path = path_join(incoming, name);
    upstream->receiving = path ? fopen(path, "wb") : NULL;
    if (!upstream->receiving) {
        fail(error, ERROR_IO, "cannot make the snapshot's '%s'", name);
    }
    free(path);
    free(name);
    free(incoming);
    return upstream->receiving != NULL;
}

static int receive_data(Upstream *upstream, const unsigned char *body,
                        size_t length, Error *error) {
    if (!upstream->receiving) {
        return fail(error, ERROR_PROTOCOL_VIOLATION,
                    "the primary sent data before a file");
    }
    return fwrite(body, 1, length, upstream->receiving) == length ||
           fail(error, ERROR_IO, "cannot write the snapshot");
}

// The database can't carry on without its files, so stopping is all that's
// left.
static void fail_swap(const char *why) {
    fprintf(stderr, "tinysql-server: cannot use the primary's snapshot, "
                    "stopping: %s\n", why);
    exit(1);
}

// The snapshot becomes this server's database. It's opened before it replaces
// the old, so a bad one leaves the old as it was.
static int finish_receiving(Server *server, Error *error) {
    char *incoming = with_suffix(server->path, ".snapshot");
    char *old = with_suffix(server->path, ".old");
    Database fresh;
    int ok = incoming && old;

    if (!ok) {
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    ok = ok && stop_receiving_file(&server->as.upstream, error) &&
         database_open(&fresh, incoming, MIN_POOL_PAGES, error);
    if (ok) {
        database_close(&fresh);
        database_close(server->db);

        dir_remove(old);
        if (rename(server->path, old) != 0 ||
            rename(incoming, server->path) != 0) {
            fail_swap(strerror(errno));
        }
        dir_remove(old);
        if (!database_open(server->db, server->path, server->pool_pages,
                           error)) {
            fail_swap(error->message);
        }
        fprintf(stderr, "tinysql-server: copied the primary's snapshot\n");
    }

    free(incoming);
    free(old);
    return ok;
}

// One commit on the primary, as one transaction here. Any failure means the
// two have drifted apart, so the caller resyncs.
static int apply_unit(Server *server, const unsigned char *body,
                      size_t length, Error *error) {
    Unit unit;

    if (!protocol_read_unit(body, length, &unit, error)) {
        return 0;
    }

    int ok = run_statement(server, "BEGIN;", NULL, 0, error);
    for (size_t i = 0; ok && i < unit.count; i++) {
        const Query *statement = &unit.statements[i];

        ok = run_statement(server, statement->sql, statement->params,
                           statement->param_count, error);
    }
    ok = ok && run_statement(server, "COMMIT;", NULL, 0, error);
    unit_free(&unit);

    if (!ok && server->db->transaction != TRANSACTION_NONE) {
        rollback_owner(server, "a change from the primary failed");
    }
    return ok;
}

// The primary answers 'R' with an error when it can't make a snapshot.
static int fail_from_primary(const unsigned char *body, size_t length,
                             Error *error) {
    const size_t message_start = 9;  // SQLSTATE, then the message's length.

    if (length < message_start) {
        return fail(error, ERROR_PROTOCOL_VIOLATION,
                    "the primary sent a bad error");
    }
    return fail(error, ERROR_IO, "the primary refused: %.*s",
                (int)(length - message_start), body + message_start);
}

static int apply_message(Server *server, unsigned char type,
                         const unsigned char *body, size_t length,
                         Error *error) {
    Upstream *upstream = &server->as.upstream;

    if (upstream->state == UPSTREAM_SYNCING) {
        switch (type) {
            case MESSAGE_SNAPSHOT_FILE:
                return receive_file(server, body, length, error);
            case MESSAGE_SNAPSHOT_DATA:
                return receive_data(upstream, body, length, error);
            case MESSAGE_SNAPSHOT_DONE:
                if (!finish_receiving(server, error)) {
                    return 0;
                }
                upstream->state = UPSTREAM_STREAMING;
                return 1;
            default:
                break;
        }
    }
    if (type == MESSAGE_UNIT && upstream->state == UPSTREAM_STREAMING) {
        return apply_unit(server, body, length, error);
    }
    if (type == MESSAGE_ERROR) {
        return fail_from_primary(body, length, error);
    }
    return fail(error, ERROR_PROTOCOL_VIOLATION,
                "unexpected message '%c' from the primary", type);
}

void upstream_apply(Server *server) {
    Upstream *upstream = &server->as.upstream;

    while (!server->owner &&
           (upstream->state == UPSTREAM_SYNCING ||
            upstream->state == UPSTREAM_STREAMING)) {
        unsigned char type;
        size_t length;
        Error error;

        switch (protocol_next_frame(&upstream->in, PROTOCOL_MAX_FROM_PRIMARY,
                                    &type, &length)) {
            case FRAME_INCOMPLETE:
                return;
            case FRAME_TOO_BIG:
                disconnect(server, "message is too big");
                return;
            case FRAME_READY:
                break;
        }

        if (!apply_message(server, type,
                           upstream->in.data + PROTOCOL_HEADER_SIZE, length,
                           &error)) {
            disconnect(server, error.message);
            return;
        }
        buffer_consume(&upstream->in, PROTOCOL_HEADER_SIZE + length);
    }
}

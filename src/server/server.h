#ifndef TINYSQL_SERVER_SERVER_H
#define TINYSQL_SERVER_SERVER_H

#include "tinysql.h"

typedef struct {
    int primary_port;
} ReplicaOptions;

typedef struct {
    int port;
    size_t pool_pages;  // The buffer pool's size, for a replica's new copy.
    // NULL on a primary. A replica copies its primary and is read-only.
    const ReplicaOptions *replica;
} ServerOptions;

// Serves db, opened from the directory path, on 127.0.0.1 until SIGINT or SIGTERM, one
// statement at a time from whichever connection is ready. Returns 0 after a
// clean stop, or 1 if the server couldn't start.
int server_run(Database *db, const char *path, const ServerOptions *options);

#endif

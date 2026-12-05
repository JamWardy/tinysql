#ifndef TINYSQL_STORAGE_RELFILE_H
#define TINYSQL_STORAGE_RELFILE_H

// A relation's files in the database's directory, read and written a page at a
// time, as Postgres's storage manager does. A relation's main fork is named by
// its oid, and its free space map by the oid and "_fsm". Each file holds at
// most SEGMENT_PAGES pages; the pages after go on in further files, with ".1",
// ".2" and so on after the name, as Postgres's segments do.

#include <stddef.h>
#include <stdint.h>

#include "error.h"
#include "storage/page.h"

// 1 GB. Building with -DSEGMENT_PAGES=4 makes new segments frequent, for
// trying them out.
#ifndef SEGMENT_PAGES
#define SEGMENT_PAGES 131072
#endif

typedef enum {
    FORK_MAIN,
    FORK_FSM
} Fork;

typedef struct {
    Oid oid;
    Fork fork;
} RelFork;

typedef struct {
    RelFork rel;
    uint32_t segment;
    int fd;
} OpenSegment;

// The files kept open, so each read or write needn't open one.
typedef struct {
    char *dir;
    OpenSegment *open;
    size_t count;
    size_t capacity;
} RelFiles;

// Copies dir.
int relfiles_init(RelFiles *files, const char *dir, Error *error);

// Closes every file.
void relfiles_free(RelFiles *files);

// Creates the main fork's first file, empty. Fails if it exists.
int relfile_create(RelFiles *files, Oid oid, Error *error);

int relfile_exists(const RelFiles *files, Oid oid);

// Pages in the fork's files; 0 if it has none.
int relfile_page_count(RelFiles *files, RelFork rel, uint32_t *count,
                       Error *error);

// page must be before the end. Bytes missing from a short final page read as 0.
int relfile_read(RelFiles *files, RelFork rel, uint32_t page,
                 unsigned char *out, Error *error);

// Writes past the end extend the fork, making its next file if needed. Pages
// must be written in order past the end, so each file fills before the next.
int relfile_write(RelFiles *files, RelFork rel, uint32_t page,
                  const unsigned char *in, Error *error);

// Every fork and segment. A file already gone is fine.
void relfile_unlink(RelFiles *files, Oid oid);

#endif

#ifndef TINYSQL_STORAGE_FSM_H
#define TINYSQL_STORAGE_FSM_H

// A table's free space map, its "_fsm" fork, as Postgres's: roughly how much
// room each of the table's pages has, so an INSERT finds one with enough
// without reading them all.
//
// Room is kept as a byte per page, in steps of PAGE_SIZE / 256 bytes. Each FSM
// page is a binary tree of such bytes, stored as an array, where each node
// holds the larger of its two children, so its root holds the most room
// anywhere under it. The leaves of the bottom pages are the table's pages, and
// each leaf of a page above is the root of a page below, three levels deep,
// which covers every page a table can have. The pages are stored depth-first:
// the root page first, then the first page below it, the first below that,
// and so on.
//
// It's a hint: a page may have more room than it says, never less, and a page
// it doesn't know says it has none.

#include <stddef.h>
#include <stdint.h>

#include "error.h"
#include "storage/bufpool.h"

// Records that the table's page has avail bytes free.
int fsm_record(BufferPool *pool, Oid table, uint32_t page, size_t avail,
               Error *error);

// Sets *found, and *page to a page said to have need bytes free.
int fsm_search(BufferPool *pool, Oid table, size_t need, int *found,
               uint32_t *page, Error *error);

#endif

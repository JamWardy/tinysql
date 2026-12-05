#ifndef TINYSQL_STORAGE_HEAP_H
#define TINYSQL_STORAGE_HEAP_H

// A table's rows in pages, as a Postgres heap page holds them:
//
//   header   u16 lower (where the slots end)  u16 upper (where the rows
//            start)  u32 unused
//   slots    from the start: per slot u16 offset  u16 length, offset 0 for
//            an unused one
//   rows     from the end, each a tuple (see tuple.h)
//
// with the free space between lower and upper. A page of zeros is new and
// empty. A row's address is its page and slot, which stay the same until it's
// deleted or moved by heap_update. Deleting closes the gap at once, as there's
// no MVCC to keep old versions for.

#include <stddef.h>

#include "error.h"
#include "storage/bufpool.h"
#include "storage/page.h"
#include "value.h"

// The largest row a page holds, with its slot.
size_t heap_max_row_size(void);

// Fails with Postgres's "row is too big" if the row can't fit in a page.
int heap_insert(BufferPool *pool, Oid table, const Value *values,
                size_t count, ItemPointer *out, Error *error);

// out is filled with values it owns, which the caller frees. A slot that holds
// no row is a corrupt address.
int heap_fetch(BufferPool *pool, Oid table, ItemPointer row,
               const DataType *types, size_t count, Value *out,
               Error *error);

int heap_delete(BufferPool *pool, Oid table, ItemPointer row, Error *error);

// In place if the new row fits on the row's page, or else on another, which
// moves the row: *out is its address now.
int heap_update(BufferPool *pool, Oid table, ItemPointer row,
                const Value *values, size_t count, ItemPointer *out,
                Error *error);

// Every row's address, page by page, slot by slot. Valid until the table
// changes.
typedef struct {
    BufferPool *pool;
    Oid table;
    uint32_t page;
    uint32_t page_count;
    uint16_t slot;
} HeapScan;

int heap_scan_begin(HeapScan *scan, BufferPool *pool, Oid table,
                    Error *error);

// Sets *found to 0 once past the last row.
int heap_scan_next(HeapScan *scan, int *found, ItemPointer *row,
                   Error *error);

#endif

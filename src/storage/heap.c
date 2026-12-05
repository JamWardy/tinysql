#include "heap.h"

#include <stdlib.h>
#include <string.h>

#include "storage/fsm.h"
#include "storage/tuple.h"

#define HEADER 8
#define SLOT_SIZE 4

// How many times an INSERT trusts the free space map before adding a page.
#define FSM_TRIES 3

static RelFork main_fork(Oid table) {
    return (RelFork){ table, FORK_MAIN };
}

size_t heap_max_row_size(void) {
    return PAGE_SIZE - HEADER - SLOT_SIZE;
}

// ---- One page ----

static uint16_t lower(const unsigned char *page) {
    return get_u16(page);
}

static uint16_t upper(const unsigned char *page) {
    return get_u16(page + 2);
}

static void init_if_new(unsigned char *page) {
    if (lower(page) == 0) {
        put_u16(page, HEADER);
        put_u16(page + 2, PAGE_SIZE);
    }
}

static int page_is_sane(const unsigned char *page) {
    return lower(page) == 0 ||
           (lower(page) >= HEADER && lower(page) <= upper(page) &&
            upper(page) <= PAGE_SIZE &&
            (lower(page) - HEADER) % SLOT_SIZE == 0);
}

static size_t slot_count(const unsigned char *page) {
    return lower(page) == 0 ? 0 : (size_t)(lower(page) - HEADER) / SLOT_SIZE;
}

static unsigned char *slot_at(unsigned char *page, size_t slot) {
    return page + HEADER + slot * SLOT_SIZE;
}

static size_t free_space(const unsigned char *page) {
    return lower(page) == 0 ? PAGE_SIZE - HEADER
                            : (size_t)(upper(page) - lower(page));
}

// What the free space map is told: the room for a row in a new slot.
static size_t room_for_row(const unsigned char *page) {
    size_t free = free_space(page);
    return free > SLOT_SIZE ? free - SLOT_SIZE : 0;
}

// The first unused slot, or slot_count if none.
static size_t free_slot(unsigned char *page) {
    size_t count = slot_count(page);

    for (size_t i = 0; i < count; i++) {
        if (get_u16(slot_at(page, i)) == 0) {
            return i;
        }
    }
    return count;
}

static int fits(unsigned char *page, size_t size) {
    size_t needed = size + (free_slot(page) == slot_count(page) ? SLOT_SIZE
                                                                 : 0);
    return free_space(page) >= needed;
}

// Puts the tuple in a free slot, which fits has made sure of.
static uint16_t place(unsigned char *page, const unsigned char *tuple,
                      size_t size) {
    init_if_new(page);

    size_t slot = free_slot(page);
    uint16_t offset = (uint16_t)(upper(page) - size);

    if (slot == slot_count(page)) {
        put_u16(page, (uint16_t)(lower(page) + SLOT_SIZE));
    }
    memcpy(page + offset, tuple, size);
    put_u16(page + 2, offset);
    put_u16(slot_at(page, slot), offset);
    put_u16(slot_at(page, slot) + 2, (uint16_t)size);
    return (uint16_t)slot;
}

// Takes the slot's row out, moving the rows before it up to close the gap, and
// drops unused slots from the end.
static void remove_row(unsigned char *page, size_t slot) {
    uint16_t offset = get_u16(slot_at(page, slot));
    uint16_t length = get_u16(slot_at(page, slot) + 2);
    uint16_t top = upper(page);

    memmove(page + top + length, page + top, (size_t)(offset - top));
    for (size_t i = 0; i < slot_count(page); i++) {
        uint16_t other = get_u16(slot_at(page, i));

        if (other != 0 && other < offset) {
            put_u16(slot_at(page, i), (uint16_t)(other + length));
        }
    }
    put_u16(page + 2, (uint16_t)(top + length));
    put_u16(slot_at(page, slot), 0);
    put_u16(slot_at(page, slot) + 2, 0);

    while (slot_count(page) > 0 &&
           get_u16(slot_at(page, slot_count(page) - 1)) == 0) {
        put_u16(page, (uint16_t)(lower(page) - SLOT_SIZE));
    }
}

// The slot's row, or 0 if the address holds none or the page is damaged.
static int row_bytes(unsigned char *page, uint16_t slot,
                     const unsigned char **bytes, size_t *size) {
    if (!page_is_sane(page) || slot >= slot_count(page)) {
        return 0;
    }

    uint16_t offset = get_u16(slot_at(page, slot));
    uint16_t length = get_u16(slot_at(page, slot) + 2);

    if (offset == 0 || offset < upper(page) ||
        (size_t)offset + length > PAGE_SIZE) {
        return 0;
    }
    *bytes = page + offset;
    *size = length;
    return 1;
}

static int bad_address(ItemPointer row, Error *error) {
    return fail(error, ERROR_DATA_CORRUPTED, "no row at (%lu,%u)",
                (unsigned long)row.page, (unsigned)row.slot);
}

// ---- Rows ----

// The tuple's bytes, which the caller frees.
static unsigned char *encode(const Value *values, size_t count, size_t *size,
                             Error *error) {
    *size = tuple_size(values, count);

    if (*size > heap_max_row_size()) {
        fail(error, ERROR_PROGRAM_LIMIT,
             "row is too big: size %zu, maximum size %zu", *size,
             heap_max_row_size());
        return NULL;
    }

    unsigned char *tuple = malloc(*size);
    if (!tuple) {
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        return NULL;
    }
    tuple_encode(values, count, tuple);
    return tuple;
}

// A pinned page with room for size bytes and a slot: one the free space map
// suggests, checked, or else a new one at the end.
static int find_room(BufferPool *pool, Oid table, size_t size, BufferId *out,
                     uint32_t *page_number, Error *error) {
    uint32_t pages;

    if (!pool_page_count(pool, main_fork(table), &pages, error)) {
        return 0;
    }

    for (int i = 0; i < FSM_TRIES; i++) {
        int found;
        uint32_t page;
        BufferId buffer;

        if (!fsm_search(pool, table, size, &found, &page, error)) {
            return 0;
        }
        if (!found) {
            break;
        }
        if (page < pages) {
            if (!pool_read(pool, main_fork(table), page, &buffer, error)) {
                return 0;
            }
            unsigned char *bytes = pool_page(pool, buffer);

            if (page_is_sane(bytes) && fits(bytes, size)) {
                *out = buffer;
                *page_number = page;
                return 1;
            }
            pool_release(pool, buffer);
            if (!fsm_record(pool, table, page,
                            page_is_sane(bytes) ? room_for_row(bytes) : 0,
                            error)) {
                return 0;
            }
        } else if (!fsm_record(pool, table, page, 0, error)) {
            return 0;  // A page that doesn't exist has no room.
        }
    }

    return pool_extend(pool, main_fork(table), out, page_number, error);
}

int heap_insert(BufferPool *pool, Oid table, const Value *values,
                size_t count, ItemPointer *out, Error *error) {
    size_t size;
    unsigned char *tuple = encode(values, count, &size, error);
    BufferId buffer;
    uint32_t page;

    if (!tuple) {
        return 0;
    }
    if (!find_room(pool, table, size, &buffer, &page, error)) {
        free(tuple);
        return 0;
    }

    unsigned char *bytes = pool_page(pool, buffer);

    out->page = page;
    out->slot = place(bytes, tuple, size);
    pool_mark_dirty(pool, buffer);
    free(tuple);

    size_t room = room_for_row(bytes);
    pool_release(pool, buffer);
    return fsm_record(pool, table, page, room, error);
}

int heap_fetch(BufferPool *pool, Oid table, ItemPointer row,
               const DataType *types, size_t count, Value *out,
               Error *error) {
    BufferId buffer;
    const unsigned char *bytes;
    size_t size;

    if (!pool_read(pool, main_fork(table), row.page, &buffer, error)) {
        return 0;
    }
    if (!row_bytes(pool_page(pool, buffer), row.slot, &bytes, &size)) {
        pool_release(pool, buffer);
        return bad_address(row, error);
    }

    int ok = tuple_decode(bytes, size, types, count, out, error);
    pool_release(pool, buffer);
    return ok;
}

int heap_delete(BufferPool *pool, Oid table, ItemPointer row, Error *error) {
    BufferId buffer;
    const unsigned char *bytes;
    size_t size;

    if (!pool_read(pool, main_fork(table), row.page, &buffer, error)) {
        return 0;
    }

    unsigned char *page = pool_page(pool, buffer);
    if (!row_bytes(page, row.slot, &bytes, &size)) {
        pool_release(pool, buffer);
        return bad_address(row, error);
    }

    remove_row(page, row.slot);
    pool_mark_dirty(pool, buffer);

    size_t room = room_for_row(page);
    pool_release(pool, buffer);
    return fsm_record(pool, table, row.page, room, error);
}

int heap_update(BufferPool *pool, Oid table, ItemPointer row,
                const Value *values, size_t count, ItemPointer *out,
                Error *error) {
    size_t size;
    unsigned char *tuple = encode(values, count, &size, error);
    BufferId buffer;
    const unsigned char *bytes;
    size_t old_size;

    if (!tuple) {
        return 0;
    }
    if (!pool_read(pool, main_fork(table), row.page, &buffer, error)) {
        free(tuple);
        return 0;
    }

    unsigned char *page = pool_page(pool, buffer);
    if (!row_bytes(page, row.slot, &bytes, &old_size)) {
        pool_release(pool, buffer);
        free(tuple);
        return bad_address(row, error);
    }

    // The slot stays, so only the row's own bytes need room.
    if (free_space(page) + old_size >= size) {
        remove_row(page, row.slot);
        // remove_row may have dropped the slot from the end; keep it.
        if (row.slot >= slot_count(page)) {
            put_u16(page, (uint16_t)(HEADER + (row.slot + 1) * SLOT_SIZE));
        }
        uint16_t offset = (uint16_t)(upper(page) - size);

        memcpy(page + offset, tuple, size);
        put_u16(page + 2, offset);
        put_u16(slot_at(page, row.slot), offset);
        put_u16(slot_at(page, row.slot) + 2, (uint16_t)size);
        pool_mark_dirty(pool, buffer);
        free(tuple);

        size_t room = room_for_row(page);
        pool_release(pool, buffer);
        *out = row;
        return fsm_record(pool, table, row.page, room, error);
    }

    pool_release(pool, buffer);
    free(tuple);
    return heap_insert(pool, table, values, count, out, error) &&
           heap_delete(pool, table, row, error);
}

// ---- Scanning ----

int heap_scan_begin(HeapScan *scan, BufferPool *pool, Oid table,
                    Error *error) {
    scan->pool = pool;
    scan->table = table;
    scan->page = 0;
    scan->slot = 0;
    return pool_page_count(pool, main_fork(table), &scan->page_count, error);
}

int heap_scan_next(HeapScan *scan, int *found, ItemPointer *row,
                   Error *error) {
    *found = 0;

    while (scan->page < scan->page_count) {
        BufferId buffer;

        if (!pool_read(scan->pool, main_fork(scan->table), scan->page,
                       &buffer, error)) {
            return 0;
        }

        unsigned char *page = pool_page(scan->pool, buffer);
        if (!page_is_sane(page)) {
            pool_release(scan->pool, buffer);
            return fail(error, ERROR_DATA_CORRUPTED,
                        "page %lu of relation %lu is damaged",
                        (unsigned long)scan->page,
                        (unsigned long)scan->table);
        }

        size_t count = slot_count(page);
        while (scan->slot < count &&
               get_u16(slot_at(page, scan->slot)) == 0) {
            scan->slot++;
        }
        pool_release(scan->pool, buffer);

        if (scan->slot < count) {
            row->page = scan->page;
            row->slot = scan->slot++;
            *found = 1;
            return 1;
        }
        scan->page++;
        scan->slot = 0;
    }
    return 1;
}

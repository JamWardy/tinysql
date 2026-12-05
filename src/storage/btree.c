#include "btree.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "storage/tuple.h"

// Page 0 is the meta page: u32 root page, u32 the root's level. Every other
// page is a node:
//
//   header   u16 level (0 for a leaf)  u16 lower  u16 upper  u16 unused
//            u32 prev  u32 next (leaves' neighbours, or NO_PAGE)
//   slots    from the start: per item u16 offset  u16 length, in key order
//   items    from the end
//
// A leaf's item is the row's address (u32 page, u16 slot) then the key, as a
// tuple. An inner page's is u32 child, then the address and key of the first
// entry the child may hold. Its first item's address and key are never read:
// that child holds everything before the second's.

#define META_PAGE 0
#define HEADER 16
#define SLOT_SIZE 4
#define ADDRESS_SIZE 6
#define CHILD_SIZE 4
#define NO_PAGE UINT32_MAX

// Deeper than any tree a file can hold: each level multiplies the entries by
// at least 3.
#define MAX_DEPTH 32

// Room for a page's items, the smallest a key can be, and one more.
#define MAX_ITEMS ((PAGE_SIZE - HEADER) / (SLOT_SIZE + ADDRESS_SIZE + 1) + 1)

static RelFork tree_fork(const BTree *tree) {
    return (RelFork){ tree->oid, FORK_MAIN };
}

size_t btree_max_key_size(void) {
    return (PAGE_SIZE - HEADER) / 3 - SLOT_SIZE - CHILD_SIZE - ADDRESS_SIZE;
}

// ---- A page's items ----

typedef struct {
    const unsigned char *bytes;
    size_t size;
} Item;

// A node's items, pointing into a copy of its page, so the page can be
// rewritten from them.
typedef struct {
    unsigned char copy[PAGE_SIZE];
    Item items[MAX_ITEMS];
    size_t count;
    uint16_t level;
    uint32_t prev;
    uint32_t next;
} PageItems;

// Large, and only ever one page is being changed at a time, so kept off the
// stack.
static PageItems scratch;

static int damaged(const BTree *tree, uint32_t page, Error *error) {
    return fail(error, ERROR_DATA_CORRUPTED, "page %lu of index '%s' is damaged",
                (unsigned long)page, tree->name);
}

static int load_items(const BTree *tree, const unsigned char *page,
                      uint32_t number, PageItems *out, Error *error) {
    uint16_t lower = get_u16(page + 2);

    memcpy(out->copy, page, PAGE_SIZE);
    out->level = get_u16(page);
    out->prev = get_u32(page + 8);
    out->next = get_u32(page + 12);

    if (lower < HEADER || lower > PAGE_SIZE ||
        (lower - HEADER) % SLOT_SIZE != 0) {
        return damaged(tree, number, error);
    }
    out->count = (size_t)(lower - HEADER) / SLOT_SIZE;
    if (out->count >= MAX_ITEMS) {
        return damaged(tree, number, error);
    }

    size_t least = out->level == 0 ? ADDRESS_SIZE : CHILD_SIZE + ADDRESS_SIZE;
    for (size_t i = 0; i < out->count; i++) {
        uint16_t offset = get_u16(out->copy + HEADER + i * SLOT_SIZE);
        uint16_t length = get_u16(out->copy + HEADER + i * SLOT_SIZE + 2);

        if (offset < lower || (size_t)offset + length > PAGE_SIZE ||
            length < least) {
            return damaged(tree, number, error);
        }
        out->items[i].bytes = out->copy + offset;
        out->items[i].size = length;
    }
    return 1;
}

static size_t items_size(const PageItems *list, size_t from, size_t to) {
    size_t size = 0;

    for (size_t i = from; i < to; i++) {
        size += list->items[i].size + SLOT_SIZE;
    }
    return size;
}

// Writes items from to to as the whole of page.
static void store_items(unsigned char *page, const PageItems *list,
                        size_t from, size_t to, uint16_t level, uint32_t prev,
                        uint32_t next) {
    size_t count = to - from;
    size_t upper = PAGE_SIZE;

    assert(HEADER + items_size(list, from, to) <= PAGE_SIZE);
    memset(page, 0, PAGE_SIZE);
    put_u16(page, level);
    put_u16(page + 2, (uint16_t)(HEADER + count * SLOT_SIZE));
    put_u32(page + 8, prev);
    put_u32(page + 12, next);

    for (size_t i = 0; i < count; i++) {
        const Item *item = &list->items[from + i];

        upper -= item->size;
        memcpy(page + upper, item->bytes, item->size);
        put_u16(page + HEADER + i * SLOT_SIZE, (uint16_t)upper);
        put_u16(page + HEADER + i * SLOT_SIZE + 2, (uint16_t)item->size);
    }
    put_u16(page + 4, (uint16_t)upper);
}

static void insert_item(PageItems *list, size_t at, const unsigned char *bytes,
                        size_t size) {
    memmove(&list->items[at + 1], &list->items[at],
            (list->count - at) * sizeof(Item));
    list->items[at].bytes = bytes;
    list->items[at].size = size;
    list->count++;
}

// ---- Comparing ----

// What a search is after: one entry, by key and address, or where a range
// starts, by the first prefix_width values of key.
typedef struct {
    const Value *key;
    size_t prefix_width;
    int inclusive;     // For a range.
    int is_entry;
    ItemPointer row;   // For an entry.
} Target;

// Compares an entry's stored key with probe's first width values, as
// value_compare would. A damaged key compares equal, which can misplace a
// search but never read past it.
static int compare_key(const BTree *tree, const unsigned char *tuple,
                       size_t size, const Value *probe, size_t width) {
    size_t bitmap = (tree->width + 7) / 8;
    size_t at = bitmap;

    if (size < bitmap) {
        return 0;
    }

    for (size_t i = 0; i < width; i++) {
        int null = (tuple[i / 8] & (1 << (i % 8))) != 0;
        int probe_null = probe[i].type == TYPE_NULL;

        if (null || probe_null) {
            if (null != probe_null) {
                return null - probe_null;
            }
            continue;
        }

        if (tree->types[i] == TYPE_INT) {
            if (size - at < 8) {
                return 0;
            }
            long long x = (long long)get_u64(tuple + at);
            long long y = probe[i].as.integer;

            at += 8;
            if (x != y) {
                return x < y ? -1 : 1;
            }
        } else {
            if (size - at < 4) {
                return 0;
            }
            size_t length = get_u32(tuple + at);
            size_t probe_length = strlen(probe[i].as.text);

            at += 4;
            if (size - at < length) {
                return 0;
            }

            // As strcmp: byte by byte, then the shorter first.
            size_t common = length < probe_length ? length : probe_length;
            int c = memcmp(tuple + at, probe[i].as.text, common);

            at += length;
            if (c != 0) {
                return c < 0 ? -1 : 1;
            }
            if (length != probe_length) {
                return length < probe_length ? -1 : 1;
            }
        }
    }
    return 0;
}

static ItemPointer read_address(const unsigned char *bytes) {
    return (ItemPointer){ get_u32(bytes), get_u16(bytes + 4) };
}

// Where an item's address and key start: after the child, in an inner page.
static size_t address_offset(uint16_t level) {
    return level == 0 ? 0 : CHILD_SIZE;
}

// Whether an item sorts before what's sought. An inner page's separators
// count as before when equal to an entry sought, as the entry is then under
// that separator's child.
static int item_before(const BTree *tree, const Item *item, uint16_t level,
                       const Target *target) {
    size_t start = address_offset(level);
    const unsigned char *key = item->bytes + start + ADDRESS_SIZE;
    size_t key_size = item->size - start - ADDRESS_SIZE;

    if (target->is_entry) {
        int c = compare_key(tree, key, key_size, target->key, tree->width);

        if (c == 0) {
            ItemPointer row = read_address(item->bytes + start);
            c = item_pointer_compare(&row, &target->row);
        }
        return level == 0 ? c < 0 : c <= 0;
    }

    int c = compare_key(tree, key, key_size, target->key,
                        target->prefix_width);
    return target->inclusive ? c < 0 : c <= 0;
}

// How many items from first on are before the target; they come first.
static size_t count_before(const BTree *tree, const PageItems *list,
                           size_t first, const Target *target) {
    size_t low = first;
    size_t high = list->count;

    while (low < high) {
        size_t middle = low + (high - low) / 2;

        if (item_before(tree, &list->items[middle], list->level, target)) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

// ---- Finding a leaf ----

typedef struct {
    uint32_t page[MAX_DEPTH];
    size_t child[MAX_DEPTH];  // Which item each inner page's search took.
    size_t depth;             // The leaf is page[depth - 1].
} Path;

static int read_root(const BTree *tree, uint32_t *root, Error *error) {
    BufferId buffer;

    if (!pool_read(tree->pool, tree_fork(tree), META_PAGE, &buffer, error)) {
        return 0;
    }
    *root = get_u32(pool_page(tree->pool, buffer));
    pool_release(tree->pool, buffer);
    return 1;
}

// Loads each page from the root down into scratch, leaving the leaf there.
static int find_leaf(const BTree *tree, const Target *target, Path *path,
                     Error *error) {
    uint32_t page;

    if (!read_root(tree, &page, error)) {
        return 0;
    }
    path->depth = 0;

    for (;;) {
        BufferId buffer;

        if (path->depth == MAX_DEPTH) {
            return damaged(tree, page, error);
        }
        if (!pool_read(tree->pool, tree_fork(tree), page, &buffer, error)) {
            return 0;
        }

        int ok = load_items(tree, pool_page(tree->pool, buffer), page,
                            &scratch, error);
        pool_release(tree->pool, buffer);
        if (!ok) {
            return 0;
        }

        path->page[path->depth] = page;
        if (scratch.level == 0) {
            path->depth++;
            return 1;
        }
        if (scratch.count == 0) {
            return damaged(tree, page, error);
        }

        // The first item has no key: its child takes what's before the
        // second's.
        size_t child = count_before(tree, &scratch, 1, target) - 1;

        path->child[path->depth++] = child;
        page = get_u32(scratch.items[child].bytes);
    }
}

// ---- Changing ----

static int rewrite(const BTree *tree, uint32_t page, const PageItems *list,
                   size_t from, size_t to, uint16_t level, uint32_t prev,
                   uint32_t next, Error *error) {
    BufferId buffer;

    if (!pool_read(tree->pool, tree_fork(tree), page, &buffer, error)) {
        return 0;
    }
    store_items(pool_page(tree->pool, buffer), list, from, to, level, prev,
                next);
    pool_mark_dirty(tree->pool, buffer);
    pool_release(tree->pool, buffer);
    return 1;
}

static int new_page(const BTree *tree, uint32_t *page, Error *error) {
    BufferId buffer;

    if (!pool_extend(tree->pool, tree_fork(tree), &buffer, page, error)) {
        return 0;
    }
    pool_release(tree->pool, buffer);
    return 1;
}

static int set_prev(const BTree *tree, uint32_t page, uint32_t prev,
                    Error *error) {
    BufferId buffer;

    if (!pool_read(tree->pool, tree_fork(tree), page, &buffer, error)) {
        return 0;
    }
    put_u32(pool_page(tree->pool, buffer) + 8, prev);
    pool_mark_dirty(tree->pool, buffer);
    pool_release(tree->pool, buffer);
    return 1;
}

static int write_meta(const BTree *tree, uint32_t root, uint16_t level,
                      Error *error) {
    BufferId buffer;

    if (!pool_read(tree->pool, tree_fork(tree), META_PAGE, &buffer, error)) {
        return 0;
    }
    put_u32(pool_page(tree->pool, buffer), root);
    put_u32(pool_page(tree->pool, buffer) + 4, level);
    pool_mark_dirty(tree->pool, buffer);
    pool_release(tree->pool, buffer);
    return 1;
}

int btree_create(const BTree *tree, Error *error) {
    uint32_t meta;
    uint32_t root;

    scratch.count = 0;
    return new_page(tree, &meta, error) && new_page(tree, &root, error) &&
           rewrite(tree, root, &scratch, 0, 0, 0, NO_PAGE, NO_PAGE, error) &&
           write_meta(tree, root, 0, error);
}

// Where to split items so each side holds about half the bytes, with at least
// one item each.
static size_t split_point(const PageItems *list) {
    size_t total = items_size(list, 0, list->count);
    size_t left = 0;
    size_t at = 0;

    while (at < list->count - 1 &&
           left + list->items[at].size + SLOT_SIZE <= total / 2) {
        left += list->items[at].size + SLOT_SIZE;
        at++;
    }
    return at == 0 ? 1 : at;
}

// Splits the page at path's depth, holding scratch's items, into it and a new
// page to its right. Fills separator with the inner item that routes to the
// new page.
static int split(const BTree *tree, const Path *path, size_t depth,
                 unsigned char *separator, size_t *separator_size,
                 uint32_t *right_page, Error *error) {
    uint32_t page = path->page[depth];
    size_t at = split_point(&scratch);
    uint16_t level = scratch.level;
    uint32_t right;

    if (!new_page(tree, &right, error)) {
        return 0;
    }

    // The separator is the right page's first entry, with the right page as
    // its child.
    const Item *first = &scratch.items[at];
    size_t start = address_offset(level);

    put_u32(separator, right);
    memcpy(separator + CHILD_SIZE, first->bytes + start, first->size - start);
    *separator_size = CHILD_SIZE + first->size - start;
    *right_page = right;

    if (level == 0) {
        uint32_t next = scratch.next;

        if (!rewrite(tree, page, &scratch, 0, at, 0, scratch.prev, right,
                     error) ||
            !rewrite(tree, right, &scratch, at, scratch.count, 0, page, next,
                     error)) {
            return 0;
        }
        return next == NO_PAGE || set_prev(tree, next, right, error);
    }

    // The right page keeps the separator's item as its first, whose key is
    // then never read.
    return rewrite(tree, page, &scratch, 0, at, level, NO_PAGE, NO_PAGE,
                   error) &&
           rewrite(tree, right, &scratch, at, scratch.count, level, NO_PAGE,
                   NO_PAGE, error);
}

int btree_insert(const BTree *tree, const Value *key, ItemPointer row,
                 Error *error) {
    size_t key_size = tuple_size(key, tree->width);

    if (key_size > btree_max_key_size()) {
        return fail(error, ERROR_PROGRAM_LIMIT,
                    "index row size %zu exceeds maximum %zu for index '%s'",
                    key_size, btree_max_key_size(), tree->name);
    }

    Target target = { key, 0, 0, 1, row };
    Path path;

    if (!find_leaf(tree, &target, &path, error)) {
        return 0;
    }

    // The item going in at each level: the entry at the leaf, then each
    // split's separator.
    unsigned char item[PAGE_SIZE];
    size_t item_size = ADDRESS_SIZE + key_size;
    size_t at = count_before(tree, &scratch, 0, &target);

    put_u32(item, row.page);
    put_u16(item + 4, row.slot);
    tuple_encode(key, tree->width, item + ADDRESS_SIZE);

    for (size_t depth = path.depth; depth-- > 0;) {
        uint32_t page = path.page[depth];
        BufferId buffer;

        if (depth + 1 < path.depth) {
            if (!pool_read(tree->pool, tree_fork(tree), page, &buffer,
                           error)) {
                return 0;
            }
            int ok = load_items(tree, pool_page(tree->pool, buffer), page,
                                &scratch, error);
            pool_release(tree->pool, buffer);
            if (!ok) {
                return 0;
            }
            at = path.child[depth] + 1;
        }

        insert_item(&scratch, at, item, item_size);
        if (HEADER + items_size(&scratch, 0, scratch.count) <= PAGE_SIZE) {
            return rewrite(tree, page, &scratch, 0, scratch.count,
                           scratch.level, scratch.prev, scratch.next, error);
        }

        // item is in scratch, which split rewrites from, so the separator
        // goes elsewhere first.
        unsigned char separator[PAGE_SIZE];
        size_t separator_size;
        uint32_t right;
        uint16_t level = scratch.level;

        if (!split(tree, &path, depth, separator, &separator_size, &right,
                   error)) {
            return 0;
        }
        memcpy(item, separator, separator_size);
        item_size = separator_size;

        if (depth == 0) {
            // The root split: a new root above the two halves.
            unsigned char left_item[CHILD_SIZE + ADDRESS_SIZE] = { 0 };
            uint32_t root;

            put_u32(left_item, page);
            scratch.count = 0;
            insert_item(&scratch, 0, left_item, sizeof(left_item));
            insert_item(&scratch, 1, item, item_size);
            scratch.level = (uint16_t)(level + 1);

            return new_page(tree, &root, error) &&
                   rewrite(tree, root, &scratch, 0, 2, scratch.level, NO_PAGE,
                           NO_PAGE, error) &&
                   write_meta(tree, root, scratch.level, error);
        }
    }
    return 1;
}

int btree_remove(const BTree *tree, const Value *key, ItemPointer row,
                 Error *error) {
    Target target = { key, 0, 0, 1, row };
    Path path;

    if (!find_leaf(tree, &target, &path, error)) {
        return 0;
    }

    size_t at = count_before(tree, &scratch, 0, &target);
    uint32_t page = path.page[path.depth - 1];

    if (at == scratch.count ||
        read_address(scratch.items[at].bytes).page != row.page ||
        read_address(scratch.items[at].bytes).slot != row.slot) {
        return fail(error, ERROR_DATA_CORRUPTED,
                    "index '%s' is missing an entry for (%lu,%u)", tree->name,
                    (unsigned long)row.page, (unsigned)row.slot);
    }

    memmove(&scratch.items[at], &scratch.items[at + 1],
            (scratch.count - at - 1) * sizeof(Item));
    scratch.count--;
    return rewrite(tree, page, &scratch, 0, scratch.count, 0, scratch.prev,
                   scratch.next, error);
}

// ---- Cursors ----

// Reads the leaf's entry at the cursor's slot into it.
static int load_entry(BTreeCursor *cursor, Error *error) {
    const BTree *tree = cursor->tree;
    const Item *item = &scratch.items[cursor->slot];

    cursor->row = read_address(item->bytes);
    if (!tuple_decode(item->bytes + ADDRESS_SIZE, item->size - ADDRESS_SIZE,
                      tree->types, tree->width, cursor->key, error)) {
        cursor->valid = 0;
        return 0;
    }
    cursor->valid = 1;
    return 1;
}

static int load_leaf(BTreeCursor *cursor, uint32_t page, Error *error) {
    BufferId buffer;

    if (!pool_read(cursor->tree->pool, tree_fork(cursor->tree), page,
                   &buffer, error)) {
        return 0;
    }

    int ok = load_items(cursor->tree, pool_page(cursor->tree->pool, buffer),
                        page, &scratch, error);
    pool_release(cursor->tree->pool, buffer);
    if (ok && scratch.level != 0) {
        return damaged(cursor->tree, page, error);
    }
    return ok;
}

static void drop_entry(BTreeCursor *cursor) {
    if (cursor->valid) {
        values_free(cursor->key, cursor->tree->width);
    }
    cursor->valid = 0;
}

// Settles on the leaf in scratch at slot, or the first entry after it in the
// leaves to the right, skipping empty ones.
static int settle_forwards(BTreeCursor *cursor, uint32_t page, size_t slot,
                           Error *error) {
    while (slot >= scratch.count) {
        if (scratch.next == NO_PAGE) {
            cursor->valid = 0;
            return 1;
        }
        page = scratch.next;
        slot = 0;
        if (!load_leaf(cursor, page, error)) {
            return 0;
        }
    }
    cursor->page = page;
    cursor->slot = slot;
    return load_entry(cursor, error);
}

// As settle_forwards, but at the entry before slot, going left. Before 0 is
// the previous leaf's last.
static int settle_backwards(BTreeCursor *cursor, uint32_t page, size_t slot,
                            Error *error) {
    while (slot == 0) {
        if (scratch.prev == NO_PAGE) {
            cursor->valid = 0;
            return 1;
        }
        page = scratch.prev;
        if (!load_leaf(cursor, page, error)) {
            return 0;
        }
        slot = scratch.count;
    }
    cursor->page = page;
    cursor->slot = slot - 1;
    return load_entry(cursor, error);
}

static int seek(const BTree *tree, const Value *probe, size_t prefix_width,
                int inclusive, int backwards, BTreeCursor *cursor,
                Error *error) {
    Target target = { probe, prefix_width, inclusive, 0, { 0, 0 } };
    Path path;

    assert(prefix_width <= tree->width);
    cursor->tree = tree;
    cursor->valid = 0;

    if (!find_leaf(tree, &target, &path, error)) {
        return 0;
    }

    uint32_t page = path.page[path.depth - 1];
    size_t at = count_before(tree, &scratch, 0, &target);

    return backwards ? settle_backwards(cursor, page, at, error)
                     : settle_forwards(cursor, page, at, error);
}

int btree_seek_first(const BTree *tree, const Value *probe,
                     size_t prefix_width, int inclusive, BTreeCursor *cursor,
                     Error *error) {
    return seek(tree, probe, prefix_width, inclusive, 0, cursor, error);
}

int btree_seek_last(const BTree *tree, const Value *probe,
                    size_t prefix_width, int inclusive, BTreeCursor *cursor,
                    Error *error) {
    // The last entry wanted is the one before the first that isn't.
    return seek(tree, probe, prefix_width, !inclusive, 1, cursor, error);
}

int btree_cursor_valid(const BTreeCursor *cursor) {
    return cursor->valid;
}

const Value *btree_cursor_key(const BTreeCursor *cursor) {
    assert(cursor->valid);
    return cursor->key;
}

ItemPointer btree_cursor_row(const BTreeCursor *cursor) {
    assert(cursor->valid);
    return cursor->row;
}

int btree_cursor_next(BTreeCursor *cursor, Error *error) {
    assert(cursor->valid);
    drop_entry(cursor);
    return load_leaf(cursor, cursor->page, error) &&
           settle_forwards(cursor, cursor->page, cursor->slot + 1, error);
}

int btree_cursor_prev(BTreeCursor *cursor, Error *error) {
    assert(cursor->valid);
    drop_entry(cursor);
    return load_leaf(cursor, cursor->page, error) &&
           settle_backwards(cursor, cursor->page, cursor->slot, error);
}

void btree_cursor_close(BTreeCursor *cursor) {
    drop_entry(cursor);
}

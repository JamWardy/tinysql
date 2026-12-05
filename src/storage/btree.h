#ifndef TINYSQL_BTREE_H
#define TINYSQL_BTREE_H

// A B+ tree of pages, in an index's own file. Entries, each a key of one or
// more Values and a row's address, live only in the leaves, which are linked
// both ways. Inner pages hold separators that route a search to the right
// child. Entries sort by key as ORDER BY does (NULLs last), then by address,
// so each is unique even when keys repeat, as in Postgres.
//
// Pages split when full but never merge, and a leaf can be left empty.

#include <stddef.h>

#include "error.h"
#include "parser.h"  // For MAX_COLUMNS and DataType.
#include "storage/bufpool.h"
#include "storage/page.h"
#include "value.h"

typedef struct {
    BufferPool *pool;
    Oid oid;
    const char *name;  // For messages; borrowed.
    size_t width;      // Values per key.
    DataType types[MAX_COLUMNS];
} BTree;

// Valid only until the tree next changes. Close it when done.
typedef struct {
    const BTree *tree;
    int valid;          // 0 once past either end.
    uint32_t page;
    size_t slot;
    Value key[MAX_COLUMNS];  // The entry's, owned.
    ItemPointer row;
} BTreeCursor;

// The largest key an entry may have, in bytes as tuple.h stores it: a third of
// a page, less what each entry needs, so a page always takes three.
size_t btree_max_key_size(void);

// Writes the first pages of an empty index's file.
int btree_create(const BTree *tree, Error *error);

// The tree mustn't already hold the same key and row.
int btree_insert(const BTree *tree, const Value *key, ItemPointer row,
                 Error *error);

// The entry must be in the tree.
int btree_remove(const BTree *tree, const Value *key, ItemPointer row,
                 Error *error);

// The first entry whose first prefix_width values sort after probe's, or with
// them if inclusive; past the end if none. With prefix_width 0, every entry
// qualifies.
int btree_seek_first(const BTree *tree, const Value *probe,
                     size_t prefix_width, int inclusive, BTreeCursor *cursor,
                     Error *error);

// The last entry whose first prefix_width values sort before probe's, or with
// them if inclusive; past the start if none.
int btree_seek_last(const BTree *tree, const Value *probe,
                    size_t prefix_width, int inclusive, BTreeCursor *cursor,
                    Error *error);

int btree_cursor_valid(const BTreeCursor *cursor);

// Owned by the cursor, until it moves.
const Value *btree_cursor_key(const BTreeCursor *cursor);
ItemPointer btree_cursor_row(const BTreeCursor *cursor);

int btree_cursor_next(BTreeCursor *cursor, Error *error);
int btree_cursor_prev(BTreeCursor *cursor, Error *error);

void btree_cursor_close(BTreeCursor *cursor);

#endif

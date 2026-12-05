#ifndef TINYSQL_TABLE_H
#define TINYSQL_TABLE_H

// The database: its pages (bufpool.h), and the schema read from its catalogue
// tables, as Postgres's relcache holds it. The catalogue is what's true; a
// Database's Tables are only a copy, read again whenever the catalogue changes
// or a transaction ends without saving.
//
// A Table * and anything in it is valid only until the next statement that
// creates or drops a table or index, or ANALYZE, COMMIT or ROLLBACK.

#include <stddef.h>
#include <stdint.h>

#include "btree.h"
#include "error.h"
#include "parser.h"  // For DataType, ColumnDef and ConstraintKind.
#include "storage/bufpool.h"
#include "storage/heap.h"
#include "storage/page.h"
#include "value.h"

typedef struct {
    char *name;
    DataType type;
    int not_null;  // 1 for NOT NULL; the executor keeps NULLs out.
} Column;

// A row read from a table, which owns its values' text.
typedef struct {
    Value *values;
    size_t count;  // Always the table's column_count.
} Row;

// Columns by their position in a row.
typedef struct {
    size_t positions[MAX_COLUMNS];
    size_t count;
} ColumnList;

// Per table, from CREATE INDEX, not counting keys' own.
#define MAX_INDEXES 16

// A B-tree index: a key's own, or one from CREATE INDEX. Each entry holds a
// row's values in columns, and its address.
typedef struct {
    char *name;
    Oid oid;
    ColumnList columns;
    BTree tree;  // tree.name is name.
    int unique;  // A key's.
} TreeIndex;

// A PRIMARY KEY or UNIQUE key. A key with a NULL in any column isn't checked,
// as in standard SQL.
typedef struct {
    ConstraintKind kind;
    ColumnList columns;  // In key order.
    size_t index;        // Its B-tree, in the table's indexes.
} Constraint;

#define MAX_COMMON_VALUES 10
#define HISTOGRAM_BUCKETS 20

// What ANALYZE found about one column's values, as fractions of the rows,
// so they still apply as the table grows. The Values are copies it owns.
typedef struct {
    double null_fraction;
    double distinct;  // Distinct values, NULL aside.

    // The most common values, most common first, and the fraction of rows
    // holding each.
    Value common[MAX_COMMON_VALUES];
    double common_fraction[MAX_COMMON_VALUES];
    size_t common_count;

    // The other values, sorted and split into buckets of equal counts: bucket
    // i holds those from histogram[i] to histogram[i + 1]. 0 bounds when every
    // value is a common one.
    Value histogram[HISTOGRAM_BUCKETS + 1];
    size_t histogram_count;
} ColumnStats;

typedef struct {
    char *name;
    Oid oid;
    BufferPool *pool;  // The database's.
    int catalogue;     // 1 for a pg_ table, which only TinySQL changes.

    Column *columns;
    size_t column_count;

    Constraint constraints[MAX_KEYS];
    size_t constraint_count;

    // Keys' indexes and CREATE INDEX's, each kind in the order made.
    TreeIndex indexes[MAX_KEYS + MAX_INDEXES];
    size_t index_count;

    // 1 if INSERT chooses IDs for the PRIMARY KEY, which is then one INT
    // column.
    int autoincrement;
    Oid sequence;         // Its sequence, with autoincrement.
    char *sequence_name;  // The sequence's, or NULL.

    // The highest ID the key has had, given or chosen, so a deleted row's ID is
    // never chosen again. 0 without autoincrement.
    long long last_id;

    size_t row_count;        // pg_class's reltuples.
    ItemPointer class_row;   // Its row in pg_class.

    ColumnStats *stats;  // One per column from ANALYZE, or NULL before it.
} Table;

typedef enum {
    TRANSACTION_NONE,
    TRANSACTION_OPEN,    // Between BEGIN and COMMIT or ROLLBACK.
    TRANSACTION_FAILED   // A statement in it failed; only its end is allowed.
} TransactionState;

typedef struct {
    Oid *oids;
    size_t count;
    size_t capacity;
} OidList;

typedef struct {
    char *dir;  // NULL for a database held only in memory.
    BufferPool pool;

    Table *tables;  // The catalogue tables, then the rest, by oid.
    size_t count;
    size_t capacity;

    TransactionState transaction;
    int unsaved;               // A change failed to save, so is only in pool.
    int commit_partly_written; // A failed COMMIT wrote some pages.
    OidList created;           // Files deleted if the transaction rolls back.
    OidList dropped;           // Files deleted when it commits.
} Database;

// ---- Opening ----

// Opens the database in dir, making the directory and its catalogue if it's
// missing or empty, or one held only in memory if dir is NULL. pool_pages is
// the buffer pool's size. A file from TinySQL's older single-file format fails,
// saying to convert it. On failure db needs no database_close.
int database_open(Database *db, const char *dir, size_t pool_pages,
                  Error *error);

void database_close(Database *db);

// ---- The schema ----

Table *database_lookup_table(const Database *db, const char *name);

// Sets *table and *index to the positions of the index's table in db and of the
// index in its table.
int database_find_index(const Database *db, const char *name,
                        size_t *table, size_t *index);

int table_lookup_column(const Table *table, const char *name, size_t *index);

// The PRIMARY KEY's one column, if the table chooses IDs.
int table_autoincrement_column(const Table *table, size_t *column);

// A new table, with an index for each key and a sequence if autoincrement.
// The executor has checked the names are free and the keys valid.
typedef struct {
    ConstraintKind kind;
    ColumnList columns;
} KeySpec;

int database_create_table(Database *db, const char *name,
                          const ColumnDef *columns, size_t column_count,
                          const KeySpec *keys, size_t key_count,
                          int autoincrement, Error *error);

// With its indexes, sequence and statistics. Its files go at COMMIT.
int database_drop_table(Database *db, Table *table, Error *error);

// Builds it from every row. The executor checks the name is free and the table
// has room.
int database_create_index(Database *db, Table *table, const char *name,
                          const ColumnList *columns, Error *error);

// Not a key's; the executor refuses those.
int database_drop_index(Database *db, Table *table, size_t index,
                        Error *error);

// Replaces the statistics of the tables in pg_statistic with stats, one array
// per table, each one per column, which this takes over.
int database_set_stats(Database *db, Table *const *tables,
                       ColumnStats **stats, size_t count, Error *error);

// Frees the copies the column_count stats hold, and the array.
void stats_free(ColumnStats *stats, size_t column_count);

int column_list_has(const ColumnList *list, size_t column);

int key_has_null(const ColumnList *key, const Value *values);

// ---- Rows ----

void row_free(Row *row);

int table_fetch_row(const Table *table, ItemPointer address, Row *out,
                    Error *error);

// values are laid out like a row and checked by the caller: each NULL or of its
// column's type, with no key already in the table. Updates every index,
// reltuples and last_id.
int table_insert_row(Table *table, const Value *values, ItemPointer *out,
                     Error *error);

// Replaces the row with values, which the caller has checked as for an
// insert, but whose keys may clash with rows still to be updated. The row may
// move: *out is its address now.
int table_update_row(Table *table, ItemPointer address, const Value *values,
                     ItemPointer *out, Error *error);

int table_delete_row(Table *table, ItemPointer address, Error *error);

// Through the key's index. A key with a NULL is never found.
int table_find_key(const Table *table, const Constraint *constraint,
                   const Value *values, int *found, ItemPointer *row,
                   Error *error);

// Every row's address, in the table's order.
typedef HeapScan TableScan;

int table_scan_begin(const Table *table, TableScan *scan, Error *error);
int table_scan_next(TableScan *scan, int *found, ItemPointer *row,
                    Error *error);

// ---- Transactions ----

// Writes every changed page, then deletes the files of what was dropped.
// Fails, with the transaction left open, if a write fails.
int database_commit(Database *db, Error *error);

// Throws away every change since the last commit, and the files made since,
// then reads the schema again. Without a directory, changes can't be thrown
// away, so stay.
int database_rollback(Database *db, Error *error);

// Reads the schema again from the catalogue tables.
int database_reload(Database *db, Error *error);

#endif

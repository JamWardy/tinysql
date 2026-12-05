#include "convert.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "error.h"
#include "storage/catalog.h"
#include "tokeniser.h"  // For MAX_TOKEN_LENGTH.

// TinySQL's older single-file format, which is only read, to convert.
//
// File layout. Integers are unsigned and little-endian, written a byte at a
// time so the file is the same on every machine.
//
//   "TSQL"  u32 version  u32 table_count
//   per table:   string name  u32 column_count
//                per column: u8 type  u8 flags  string name
//                u8 constraint_count
//                per constraint: u8 kind  u8 column_count
//                                per column: u8 position
//                u8 autoincrement  u64 last_id
//                u8 index_count
//                per index:  string name  u8 column_count
//                            per column: u8 position
//                u8 has_stats
//                if 1, per column: double null_fraction  double distinct
//                                  u8 common_count
//                                  per common value: value  double fraction
//                                  u8 histogram_count
//                                  per bound: value
//                u64 row_count
//                per row:    null bitmap
//                            per non-null value: INT as u64, TEXT as string
//
// A string is a u32 byte count, then the bytes, with no '\0'. Negative INTs are
// stored as their two's complement. A double is the 8 bytes of its IEEE 754
// form, as a u64, so it reloads exactly. A value in the statistics is its
// column's type, never NULL.
//
// The null bitmap has a bit per column, rounded up to whole bytes: bit i
// (bitmap[i / 8] & (1 << (i % 8))) set means column i is NULL, and a NULL has
// no bytes of its own. Bits past the last column are 0, as is a NOT NULL
// column's.
//
// A column's flags byte has bit 0 set for NOT NULL; its other bits are 0.
//
// A constraint's kind is 1 for PRIMARY KEY or 2 for UNIQUE. Its columns, and an
// index's, are positions in the table, in key order. A table has at most one
// PRIMARY KEY, and no two rows with the same key, leaving out UNIQUE keys with
// a NULL.
//
// autoincrement is 1 if INSERT chooses IDs for the PRIMARY KEY, which must then
// be one INT column. last_id is at least every ID in the rows, and 0 without
// autoincrement.
//
// Index names are unique, and no table has one. Indexes, hash and B-tree,
// aren't stored: they're rebuilt as the rows are read.
//
// Older versions are read too:
//   version 7 has no statistics.
//   version 6 also has no indexes.
//   version 5 also has no AUTOINCREMENT, and no last_id.
//   version 4 also has no UNIQUE.
//   version 3 has no constraints.
//   version 2 also has no flags byte: no column is NOT NULL.
//   version 1 also has no bitmap: nothing is NULL.

#define MAGIC "TSQL"
#define MAGIC_LENGTH 4
#define FORMAT_VERSION 8

// Type codes in the file. Fixed here rather than taken from DataType,
// so reordering that enum can't change the meaning of existing files.
#define FILE_TYPE_INT  1
#define FILE_TYPE_TEXT 2

// Bits in a column's flags byte.
#define FILE_FLAG_NOT_NULL 1

// Constraint kinds in the file, fixed like the type codes.
#define FILE_CONSTRAINT_PRIMARY_KEY 1
#define FILE_CONSTRAINT_UNIQUE      2

#define BITMAP_SIZE(column_count) (((column_count) + 7) / 8)

// Room for the most columns a table can have; only the first
// BITMAP_SIZE(column_count) bytes go in the file.
typedef struct {
    unsigned char bytes[BITMAP_SIZE(MAX_COLUMNS)];
} NullBitmap;

// How many rows go into the buffer pool before they're written out, so a
// file bigger than the pool still converts.
#define ROWS_PER_COMMIT 1000

static int null_bit_is_set(const NullBitmap *bitmap, size_t i) {
    return (bitmap->bytes[i / 8] >> (i % 8)) & 1;
}

// A table as the file describes it, before it's made in the new database.
typedef struct {
    char name[MAX_TOKEN_LENGTH];
    ColumnDef columns[MAX_COLUMNS];
    size_t column_count;
    KeySpec keys[MAX_KEYS];
    size_t key_count;
    int autoincrement;
    long long last_id;
    char index_names[MAX_INDEXES][MAX_TOKEN_LENGTH];
    ColumnList index_columns[MAX_INDEXES];
    size_t index_count;
    ColumnStats *stats;  // NULL without.
} OldTable;

// The file is untrusted: anything in it may be wrong, so every count,
// length and type is checked before it's used.
typedef struct {
    FILE *file;
    uint64_t remaining;  // Bytes left in the file; no length can exceed it.
    uint64_t version;    // The file's FORMAT_VERSION, once it's read.
    Error *error;
} Reader;

// Anything wrong in the file. Running out of memory isn't the file's fault,
// so that's read_out_of_memory.
static int read_fail(Reader *r, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static int read_fail(Reader *r, const char *format, ...) {
    va_list args;

    r->error->code = ERROR_DATA_CORRUPTED;
    va_start(args, format);
    vsnprintf(r->error->message, sizeof(r->error->message), format, args);
    va_end(args);
    return 0;
}

static int read_out_of_memory(Reader *r) {
    return fail(r->error, ERROR_OUT_OF_MEMORY, "out of memory");
}

static int read_bytes(Reader *r, void *out, size_t count) {
    if (count > r->remaining ||
        fread(out, 1, count, r->file) != count) {
        return read_fail(r, "file is truncated or unreadable");
    }

    r->remaining -= count;
    return 1;
}

static int read_uint(Reader *r, int bytes, uint64_t *out) {
    unsigned char buffer[8];

    if (!read_bytes(r, buffer, (size_t)bytes)) {
        return 0;
    }

    uint64_t n = 0;
    for (int i = bytes - 1; i >= 0; i--) {
        n = (n << 8) | buffer[i];
    }

    *out = n;
    return 1;
}

// Converts back from two's complement without the implementation-defined
// cast of a too-large unsigned value to a signed type.
static long long to_signed(uint64_t n) {
    if (n <= (uint64_t)LLONG_MAX) {
        return (long long)n;
    }
    return -(long long)(UINT64_MAX - n) - 1;
}

// At most max.
static int read_length(Reader *r, uint64_t max, size_t *out) {
    uint64_t length;

    if (!read_uint(r, 4, &length)) {
        return 0;
    }
    if (length > r->remaining) {
        return read_fail(r, "file is truncated or unreadable");
    }
    if (length > max) {
        return read_fail(r, "name too long (max %llu characters)",
                         (unsigned long long)max);
    }

    *out = (size_t)length;
    return 1;
}

// Adds the '\0'. A '\0' inside the data would silently cut the string short, so
// it's rejected.
static int read_chars(Reader *r, char *out, size_t length) {
    if (!read_bytes(r, out, length)) {
        return 0;
    }
    if (memchr(out, '\0', length)) {
        return read_fail(r, "string contains a NUL byte");
    }

    out[length] = '\0';
    return 1;
}

// Callers pass MAX_TOKEN_LENGTH arrays, the tokeniser's limit on names typed in
// SQL.
static int read_name(Reader *r, char *out, size_t size) {
    size_t length;

    if (!read_length(r, size - 1, &length)) {
        return 0;
    }
    if (length == 0) {
        return read_fail(r, "empty name");
    }

    return read_chars(r, out, length);
}

// Into a new heap string, which the caller frees.
static int read_text(Reader *r, char **out) {
    size_t length;

    if (!read_length(r, r->remaining, &length)) {
        return 0;
    }

    char *text = malloc(length + 1);
    if (!text) {
        return read_out_of_memory(r);
    }

    if (!read_chars(r, text, length)) {
        free(text);
        return 0;
    }

    *out = text;
    return 1;
}

// Files before version 3 have no flags byte: no column is NOT NULL.
static int read_column(Reader *r, const char *table_name, ColumnDef *out) {
    uint64_t type;
    uint64_t flags = 0;

    if (!read_uint(r, 1, &type)) {
        return 0;
    }

    if (type == FILE_TYPE_INT) {
        out->type = TYPE_INT;
    } else if (type == FILE_TYPE_TEXT) {
        out->type = TYPE_TEXT;
    } else {
        return read_fail(r, "table '%s' has an unknown column type %llu",
                         table_name, (unsigned long long)type);
    }

    if (r->version >= 3 && !read_uint(r, 1, &flags)) {
        return 0;
    }
    if (flags & ~(uint64_t)FILE_FLAG_NOT_NULL) {
        return read_fail(r, "table '%s' has unknown column flags %llu",
                         table_name, (unsigned long long)flags);
    }
    out->not_null = (flags & FILE_FLAG_NOT_NULL) != 0;

    return read_name(r, out->name, sizeof(out->name));
}

// Checks each is one of table's columns, named once. what is "key" or "index",
// for messages.
static int read_key_columns(Reader *r, const OldTable *table, const char *what,
                            ColumnList *out) {
    uint64_t count;

    if (!read_uint(r, 1, &count)) {
        return 0;
    }
    if (count == 0 || count > table->column_count) {
        return read_fail(r, "table '%s' has a %s with %llu columns",
                         table->name, what, (unsigned long long)count);
    }

    out->count = (size_t)count;
    for (size_t i = 0; i < out->count; i++) {
        uint64_t position;

        if (!read_uint(r, 1, &position)) {
            return 0;
        }
        if (position >= table->column_count) {
            return read_fail(r, "table '%s' has a %s with no column %llu",
                             table->name, what,
                             (unsigned long long)position);
        }
        out->positions[i] = (size_t)position;

        for (size_t j = 0; j < i; j++) {
            if (out->positions[j] == out->positions[i]) {
                return read_fail(r, "table '%s' has a %s with column '%s' "
                                 "twice", table->name, what,
                                 table->columns[position].name);
            }
        }
    }

    return 1;
}

static int read_double(Reader *r, double *out) {
    uint64_t bits;

    if (!read_uint(r, 8, &bits)) {
        return 0;
    }
    memcpy(out, &bits, sizeof(*out));
    return 1;
}

// A fraction of the rows, from 0 to 1. NaN fails the check too.
static int read_fraction(Reader *r, const OldTable *table, double *out) {
    if (!read_double(r, out)) {
        return 0;
    }
    if (!(*out >= 0.0 && *out <= 1.0)) {
        return read_fail(r, "table '%s' has bad statistics", table->name);
    }
    return 1;
}

static int read_value(Reader *r, DataType type, Value *out) {
    out->type = type;
    if (type == TYPE_INT) {
        uint64_t n;

        if (!read_uint(r, 8, &n)) {
            return 0;
        }
        out->as.integer = to_signed(n);
        return 1;
    }
    return read_text(r, &out->as.text);
}

// Fills stats for column from the file. On failure, stats holds only what it
// can free.
static int read_column_stats(Reader *r, const OldTable *table,
                             const ColumnDef *column, ColumnStats *stats) {
    uint64_t count;

    if (!read_fraction(r, table, &stats->null_fraction) ||
        !read_double(r, &stats->distinct) || !read_uint(r, 1, &count)) {
        return 0;
    }
    if (!(stats->distinct >= 0.0 && stats->distinct < 1e19) ||
        count > MAX_COMMON_VALUES) {
        return read_fail(r, "table '%s' has bad statistics", table->name);
    }

    for (uint64_t i = 0; i < count; i++) {
        if (!read_value(r, column->type, &stats->common[i])) {
            return 0;
        }
        stats->common_count++;
        if (!read_fraction(r, table, &stats->common_fraction[i])) {
            return 0;
        }
    }

    if (!read_uint(r, 1, &count)) {
        return 0;
    }
    if (count == 1 || count > HISTOGRAM_BUCKETS + 1) {
        return read_fail(r, "table '%s' has bad statistics", table->name);
    }
    for (uint64_t i = 0; i < count; i++) {
        if (!read_value(r, column->type, &stats->histogram[i])) {
            return 0;
        }
        stats->histogram_count++;
        if (i > 0 && value_compare(&stats->histogram[i - 1],
                                   &stats->histogram[i]) > 0) {
            return read_fail(r, "table '%s' has a histogram out of order",
                             table->name);
        }
    }
    return 1;
}

// Version 1 rows have none: nothing is NULL.
static int read_bitmap(Reader *r, const OldTable *table, NullBitmap *out) {
    size_t size = BITMAP_SIZE(table->column_count);

    memset(out, 0, sizeof(*out));
    if (r->version == 1) {
        return 1;
    }

    if (!read_bytes(r, out->bytes, size)) {
        return 0;
    }

    for (size_t i = table->column_count; i < size * 8; i++) {
        if (null_bit_is_set(out, i)) {
            return read_fail(r, "table '%s' has a row with a bad null bitmap",
                             table->name);
        }
    }

    for (size_t i = 0; i < table->column_count; i++) {
        if (null_bit_is_set(out, i) && table->columns[i].not_null) {
            return read_fail(r, "table '%s' has a NULL in NOT NULL column '%s'",
                             table->name, table->columns[i].name);
        }
    }
    return 1;
}

// They come before the rows. Files before version 4 have none.
static int read_constraints(Reader *r, OldTable *table) {
    uint64_t count;

    if (r->version < 4) {
        return 1;
    }
    if (!read_uint(r, 1, &count)) {
        return 0;
    }
    if (count > MAX_KEYS) {
        return read_fail(r, "table '%s' has %llu keys (max %d)", table->name,
                         (unsigned long long)count, MAX_KEYS);
    }

    for (uint64_t i = 0; i < count; i++) {
        uint64_t code;
        KeySpec *key = &table->keys[table->key_count];

        if (!read_uint(r, 1, &code)) {
            return 0;
        }
        if (code == FILE_CONSTRAINT_PRIMARY_KEY) {
            key->kind = CONSTRAINT_PRIMARY_KEY;
        } else if (code == FILE_CONSTRAINT_UNIQUE && r->version >= 5) {
            key->kind = CONSTRAINT_UNIQUE;
        } else {
            return read_fail(r, "table '%s' has an unknown constraint kind "
                             "%llu", table->name, (unsigned long long)code);
        }

        for (size_t k = 0; k < table->key_count; k++) {
            if (key->kind == CONSTRAINT_PRIMARY_KEY &&
                table->keys[k].kind == CONSTRAINT_PRIMARY_KEY) {
                return read_fail(r, "table '%s' has more than one "
                                 "primary key", table->name);
            }
        }

        if (!read_key_columns(r, table, "key", &key->columns)) {
            return 0;
        }

        // A primary key's columns are NOT NULL, for the rows' checks.
        for (size_t c = 0; key->kind == CONSTRAINT_PRIMARY_KEY &&
                           c < key->columns.count; c++) {
            table->columns[key->columns.positions[c]].not_null = 1;
        }
        table->key_count++;
    }

    return 1;
}

// Files before version 6 have neither. A table that chooses IDs must have a
// PRIMARY KEY of one INT column.
static int read_autoincrement(Reader *r, OldTable *table) {
    uint64_t autoincrement = 0;
    uint64_t last_id = 0;

    if (r->version >= 6 &&
        (!read_uint(r, 1, &autoincrement) || !read_uint(r, 8, &last_id))) {
        return 0;
    }
    if (autoincrement > 1 || last_id > LLONG_MAX ||
        (!autoincrement && last_id != 0)) {
        return read_fail(r, "table '%s' has a bad AUTOINCREMENT or last ID",
                         table->name);
    }

    table->autoincrement = (int)autoincrement;
    table->last_id = (long long)last_id;

    if (!table->autoincrement) {
        return 1;
    }

    for (size_t k = 0; k < table->key_count; k++) {
        const KeySpec *key = &table->keys[k];

        if (key->kind == CONSTRAINT_PRIMARY_KEY && key->columns.count == 1 &&
            table->columns[key->columns.positions[0]].type == TYPE_INT) {
            return 1;
        }
    }
    return read_fail(r, "table '%s' has AUTOINCREMENT, but its "
                     "PRIMARY KEY isn't one INT column", table->name);
}

// Files before version 7 have none.
static int read_indexes(Reader *r, OldTable *table) {
    uint64_t count;

    if (r->version < 7) {
        return 1;
    }
    if (!read_uint(r, 1, &count)) {
        return 0;
    }
    if (count > MAX_INDEXES) {
        return read_fail(r, "table '%s' has %llu indexes (max %d)",
                         table->name, (unsigned long long)count, MAX_INDEXES);
    }

    for (uint64_t i = 0; i < count; i++) {
        if (!read_name(r, table->index_names[i], MAX_TOKEN_LENGTH) ||
            !read_key_columns(r, table, "index", &table->index_columns[i])) {
            return 0;
        }
        table->index_count++;
    }
    return 1;
}

// Files before version 8 have no statistics.
static int read_stats(Reader *r, OldTable *table) {
    uint64_t has_stats = 0;

    if (r->version >= 8 && !read_uint(r, 1, &has_stats)) {
        return 0;
    }
    if (has_stats > 1) {
        return read_fail(r, "table '%s' has bad statistics", table->name);
    }
    if (!has_stats) {
        return 1;
    }

    table->stats = calloc(table->column_count, sizeof(ColumnStats));
    if (!table->stats) {
        return read_out_of_memory(r);
    }
    for (size_t c = 0; c < table->column_count; c++) {
        if (!read_column_stats(r, table, &table->columns[c],
                               &table->stats[c])) {
            return 0;
        }
    }
    return 1;
}

static int read_definition(Reader *r, OldTable *table) {
    uint64_t column_count;

    if (!read_name(r, table->name, sizeof(table->name)) ||
        !read_uint(r, 4, &column_count)) {
        return 0;
    }

    // The executor sizes its arrays by MAX_COLUMNS, so more would overflow.
    if (column_count == 0 || column_count > MAX_COLUMNS) {
        return read_fail(r, "table '%s' has %llu columns (must be 1 to %d)",
                         table->name, (unsigned long long)column_count,
                         MAX_COLUMNS);
    }
    table->column_count = (size_t)column_count;

    for (size_t i = 0; i < table->column_count; i++) {
        if (!read_column(r, table->name, &table->columns[i])) {
            return 0;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(table->columns[i].name, table->columns[j].name) == 0) {
                return read_fail(r, "table '%s' has duplicate column '%s'",
                                 table->name, table->columns[i].name);
            }
        }
    }

    return read_constraints(r, table) && read_autoincrement(r, table) &&
           read_indexes(r, table) && read_stats(r, table);
}

// ---- Making it in the new database ----

// Whether any relation in db has the name.
static int name_in_use(const Database *db, const char *name) {
    size_t t;
    size_t i;

    if (database_lookup_table(db, name) ||
        database_find_index(db, name, &t, &i)) {
        return 1;
    }
    for (t = 0; t < db->count; t++) {
        if (db->tables[t].sequence_name &&
            strcmp(db->tables[t].sequence_name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

// The table, with its keys, indexes and statistics, and no rows yet.
static int make_table(Reader *r, Database *db, OldTable *old) {
    if (name_in_use(db, old->name)) {
        return read_fail(r, "the name '%s' is used twice", old->name);
    }
    if (!database_create_table(db, old->name, old->columns, old->column_count,
                               old->keys, old->key_count, old->autoincrement,
                               r->error)) {
        return 0;
    }

    for (size_t i = 0; i < old->index_count; i++) {
        if (name_in_use(db, old->index_names[i])) {
            return read_fail(r, "the name '%s' is used twice",
                             old->index_names[i]);
        }
        if (!database_create_index(db, database_lookup_table(db, old->name),
                                   old->index_names[i],
                                   &old->index_columns[i], r->error)) {
            return 0;
        }
    }

    if (old->stats) {
        Table *table = database_lookup_table(db, old->name);
        ColumnStats *stats = old->stats;

        old->stats = NULL;  // database_set_stats takes them over.
        if (!database_set_stats(db, &table, &stats, 1, r->error)) {
            return 0;
        }
    }
    return database_commit(db, r->error);
}

static int read_row(Reader *r, const OldTable *old, Table *table) {
    NullBitmap bitmap;
    Value values[MAX_COLUMNS];

    if (!read_bitmap(r, old, &bitmap)) {
        return 0;
    }

    for (size_t i = 0; i < old->column_count; i++) {
        if (null_bit_is_set(&bitmap, i)) {
            values[i].type = TYPE_NULL;
            continue;
        }

        values[i].type = old->columns[i].type;

        int ok;
        if (values[i].type == TYPE_INT) {
            uint64_t n;
            ok = read_uint(r, 8, &n);
            values[i].as.integer = to_signed(n);
        } else {
            ok = read_text(r, &values[i].as.text);
        }

        if (!ok) {
            values_free(values, i);
            return 0;
        }
    }

    size_t id_column;
    int ok = 1;

    if (table_autoincrement_column(table, &id_column) &&
        values[id_column].as.integer > old->last_id) {
        ok = read_fail(r, "table '%s' has an ID above its last ID",
                       old->name);
    }

    for (size_t i = 0; i < table->constraint_count && ok; i++) {
        ItemPointer other;
        int found;

        ok = table_find_key(table, &table->constraints[i], values, &found,
                            &other, r->error);
        if (ok && found) {
            ok = read_fail(r, "table '%s' has two rows with the same key",
                           old->name);
        }
    }

    ItemPointer address;
    ok = ok && table_insert_row(table, values, &address, r->error);
    values_free(values, old->column_count);
    return ok;
}

static int read_rows(Reader *r, Database *db, const OldTable *old) {
    uint64_t row_count;

    if (!read_uint(r, 8, &row_count)) {
        return 0;
    }

    // Only commits change the schema, which this doesn't, so table stays
    // valid.
    Table *table = database_lookup_table(db, old->name);

    for (uint64_t i = 0; i < row_count; i++) {
        if (!read_row(r, old, table)) {
            return 0;
        }
        if ((i + 1) % ROWS_PER_COMMIT == 0 && !database_commit(db, r->error)) {
            return 0;
        }
    }

    // A deleted row's ID is never chosen again, so the highest ID it had
    // carries over, not only the highest of the rows left.
    if (table->autoincrement && old->last_id > table->last_id) {
        table->last_id = old->last_id;
        if (!sequence_write(&db->pool, table->sequence, table->last_id,
                            r->error)) {
            return 0;
        }
    }
    return database_commit(db, r->error);
}

static int convert_table(Reader *r, Database *db) {
    OldTable *old = calloc(1, sizeof(*old));
    int ok;

    if (!old) {
        return read_out_of_memory(r);
    }
    ok = read_definition(r, old) && make_table(r, db, old) &&
         read_rows(r, db, old);

    stats_free(old->stats, old->column_count);
    free(old);
    return ok;
}

static int convert_file(Reader *r, Database *db) {
    char magic[MAGIC_LENGTH];
    uint64_t version;
    uint64_t table_count;

    if (!read_bytes(r, magic, MAGIC_LENGTH) ||
        memcmp(magic, MAGIC, MAGIC_LENGTH) != 0) {
        return read_fail(r, "not a TinySQL database file");
    }

    if (!read_uint(r, 4, &version)) {
        return 0;
    }
    if (version < 1 || version > FORMAT_VERSION) {
        return read_fail(r,
                         "unsupported file version %llu (expected 1 to %d)",
                         (unsigned long long)version, FORMAT_VERSION);
    }
    r->version = version;

    if (!read_uint(r, 4, &table_count)) {
        return 0;
    }

    for (uint64_t i = 0; i < table_count; i++) {
        if (!convert_table(r, db)) {
            return 0;
        }
    }

    if (r->remaining != 0) {
        return read_fail(r, "unexpected data at end of file");
    }
    return 1;
}

int database_convert(const char *path, const char *dir, size_t pool_pages,
                     Error *error) {
    FILE *file = fopen(path, "rb");
    Database db;

    if (!file) {
        return fail(error, ERROR_IO, "cannot open '%s': %s", path,
                    strerror(errno));
    }
    if (!database_open(&db, dir, pool_pages, error)) {
        fclose(file);
        return 0;
    }

    Reader r = { file, 0, 0, error };
    int ok = 1;

    if (db.count > CATALOGUE_COUNT) {
        ok = fail(error, ERROR_DUPLICATE_TABLE,
                  "'%s' already holds a database", dir);
    }

    // The file's size bounds every length in it, so a corrupt length
    // can't make us allocate more than the file could hold.
    long size = -1;
    if (ok && fseek(file, 0, SEEK_END) == 0) {
        size = ftell(file);
    }
    if (ok && (size < 0 || fseek(file, 0, SEEK_SET) != 0)) {
        ok = fail(error, ERROR_IO, "cannot read the size of '%s'", path);
    }
    if (ok) {
        r.remaining = (uint64_t)size;
        ok = convert_file(&r, &db);
    }

    fclose(file);
    database_close(&db);
    return ok;
}

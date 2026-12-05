// mkdir and stat are POSIX, not C11, so glibc hides them under -std=c11 unless
// asked.
#define _DEFAULT_SOURCE

#include "table.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "storage/catalog.h"
#include "text.h"

// ---- Opening ----

// Whether path is a file in TinySQL's older format, which starts "TSQL".
static int is_old_file(const char *path) {
    FILE *file = fopen(path, "rb");
    char magic[4];
    int old;

    if (!file) {
        return 0;
    }
    old = fread(magic, 1, 4, file) == 4 && memcmp(magic, "TSQL", 4) == 0;
    fclose(file);
    return old;
}

static int is_empty_dir(const char *path) {
    DIR *dir = opendir(path);
    struct dirent *entry;
    int empty = 1;

    if (!dir) {
        return 0;
    }
    while (empty && (entry = readdir(dir)) != NULL) {
        empty = strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0;
    }
    closedir(dir);
    return empty;
}

// Makes the directory if it's missing. Sets *fresh if it has no database yet.
static int prepare_dir(const char *dir, int *fresh, Error *error) {
    struct stat info;

    *fresh = 0;
    if (stat(dir, &info) != 0) {
        if (errno != ENOENT) {
            return fail(error, ERROR_IO, "cannot open '%s': %s", dir,
                        strerror(errno));
        }
        if (mkdir(dir, 0755) != 0) {
            return fail(error, ERROR_IO, "cannot make '%s': %s", dir,
                        strerror(errno));
        }
        *fresh = 1;
        return 1;
    }

    if (!S_ISDIR(info.st_mode)) {
        if (is_old_file(dir)) {
            return fail(error, ERROR_FEATURE_NOT_SUPPORTED,
                        "'%s' is a database in TinySQL's older single-file "
                        "format; convert it with: tinysql --convert %s "
                        "<new directory>", dir, dir);
        }
        return fail(error, ERROR_IO, "'%s' isn't a directory", dir);
    }

    char *catalogue = malloc(strlen(dir) + 16);
    if (!catalogue) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    snprintf(catalogue, strlen(dir) + 16, "%s/%d", dir, PG_CLASS);
    int has_catalogue = stat(catalogue, &info) == 0;
    free(catalogue);

    if (has_catalogue) {
        return 1;
    }
    if (!is_empty_dir(dir)) {
        return fail(error, ERROR_DATA_CORRUPTED,
                    "'%s' isn't a TinySQL database: it has no catalogue", dir);
    }
    *fresh = 1;
    return 1;
}

int database_open(Database *db, const char *dir, size_t pool_pages,
                  Error *error) {
    int fresh = 1;

    memset(db, 0, sizeof(*db));
    if (dir) {
        db->dir = copy_string(dir);
        if (!db->dir) {
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        if (!prepare_dir(dir, &fresh, error)) {
            free(db->dir);
            return 0;
        }
    }

    if (!pool_init(&db->pool, dir, pool_pages, error)) {
        free(db->dir);
        return 0;
    }
    if ((dir && fresh && !catalog_create_files(db, error)) ||
        !database_reload(db, error)) {
        pool_free(&db->pool);
        free(db->dir);
        return 0;
    }
    return 1;
}

void database_close(Database *db) {
    catalog_free_tables(db);
    free(db->created.oids);
    free(db->dropped.oids);
    pool_free(&db->pool);
    free(db->dir);
    memset(db, 0, sizeof(*db));
}

// ---- The schema ----

Table *database_lookup_table(const Database *db, const char *name) {
    for (size_t i = 0; i < db->count; i++) {
        if (strcmp(db->tables[i].name, name) == 0) {
            return &db->tables[i];
        }
    }
    return NULL;
}

int database_find_index(const Database *db, const char *name,
                        size_t *table, size_t *index) {
    for (size_t t = 0; t < db->count; t++) {
        for (size_t i = 0; i < db->tables[t].index_count; i++) {
            if (strcmp(db->tables[t].indexes[i].name, name) == 0) {
                *table = t;
                *index = i;
                return 1;
            }
        }
    }
    return 0;
}

int table_lookup_column(const Table *table, const char *name, size_t *index) {
    for (size_t i = 0; i < table->column_count; i++) {
        if (strcmp(table->columns[i].name, name) == 0) {
            *index = i;
            return 1;
        }
    }
    return 0;
}

int table_autoincrement_column(const Table *table, size_t *column) {
    if (!table->autoincrement) {
        return 0;
    }
    for (size_t i = 0; i < table->constraint_count; i++) {
        const Constraint *constraint = &table->constraints[i];

        if (constraint->kind == CONSTRAINT_PRIMARY_KEY &&
            constraint->columns.count == 1) {
            *column = constraint->columns.positions[0];
            return 1;
        }
    }
    return 0;
}

int column_list_has(const ColumnList *list, size_t column) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->positions[i] == column) {
            return 1;
        }
    }
    return 0;
}

int key_has_null(const ColumnList *key, const Value *values) {
    for (size_t i = 0; i < key->count; i++) {
        if (values[key->positions[i]].type == TYPE_NULL) {
            return 1;
        }
    }
    return 0;
}

// ---- Rows ----

static void column_types(const Table *table, DataType *types) {
    for (size_t c = 0; c < table->column_count; c++) {
        types[c] = table->columns[c].type;
    }
}

void row_free(Row *row) {
    values_free(row->values, row->count);
    free(row->values);
    row->values = NULL;
    row->count = 0;
}

int table_fetch_row(const Table *table, ItemPointer address, Row *out,
                    Error *error) {
    DataType types[MAX_COLUMNS];

    out->count = 0;
    out->values = malloc(table->column_count * sizeof(Value));
    if (!out->values) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    column_types(table, types);
    if (!heap_fetch(table->pool, table->oid, address, types,
                    table->column_count, out->values, error)) {
        free(out->values);
        out->values = NULL;
        return 0;
    }
    out->count = table->column_count;
    return 1;
}

// The index's key from values laid out like a row; it borrows their text.
static void index_key(const TreeIndex *index, const Value *values,
                      Value *key) {
    for (size_t i = 0; i < index->columns.count; i++) {
        key[i] = values[index->columns.positions[i]];
    }
}

// Raises last_id, and the sequence, to the row's ID if it's higher, so a later
// INSERT never chooses it.
static int note_id(Table *table, const Value *values, Error *error) {
    size_t column;

    if (!table_autoincrement_column(table, &column) ||
        values[column].type != TYPE_INT ||
        values[column].as.integer <= table->last_id) {
        return 1;
    }
    table->last_id = values[column].as.integer;
    return sequence_write(table->pool, table->sequence, table->last_id, error);
}

static int set_row_count(Table *table, size_t count, Error *error) {
    table->row_count = count;
    return catalog_write_reltuples(table, error);
}

int table_insert_row(Table *table, const Value *values, ItemPointer *out,
                     Error *error) {
    for (size_t c = 0; c < table->column_count; c++) {
        // A mismatch means the executor skipped validation.
        assert(values[c].type == table->columns[c].type ||
               values[c].type == TYPE_NULL);
    }

    if (!heap_insert(table->pool, table->oid, values, table->column_count,
                     out, error)) {
        return 0;
    }
    for (size_t i = 0; i < table->index_count; i++) {
        Value key[MAX_COLUMNS];

        index_key(&table->indexes[i], values, key);
        if (!btree_insert(&table->indexes[i].tree, key, *out, error)) {
            return 0;
        }
    }
    return set_row_count(table, table->row_count + 1, error) &&
           note_id(table, values, error);
}

static int same_key(const TreeIndex *index, const Value *a, const Value *b) {
    for (size_t i = 0; i < index->columns.count; i++) {
        size_t c = index->columns.positions[i];

        if (a[c].type != b[c].type || value_compare(&a[c], &b[c]) != 0) {
            return 0;
        }
    }
    return 1;
}

int table_update_row(Table *table, ItemPointer address, const Value *values,
                     ItemPointer *out, Error *error) {
    Row old;

    if (!table_fetch_row(table, address, &old, error)) {
        return 0;
    }
    if (!heap_update(table->pool, table->oid, address, values,
                     table->column_count, out, error)) {
        row_free(&old);
        return 0;
    }

    int moved = item_pointer_compare(&address, out) != 0;
    int ok = 1;

    // An entry whose key and address are the same stays.
    for (size_t i = 0; i < table->index_count && ok; i++) {
        const TreeIndex *index = &table->indexes[i];
        Value key[MAX_COLUMNS];

        if (!moved && same_key(index, old.values, values)) {
            continue;
        }
        index_key(index, old.values, key);
        ok = btree_remove(&index->tree, key, address, error);
        if (ok) {
            index_key(index, values, key);
            ok = btree_insert(&index->tree, key, *out, error);
        }
    }
    row_free(&old);
    return ok && note_id(table, values, error);
}

int table_delete_row(Table *table, ItemPointer address, Error *error) {
    Row old;

    if (!table_fetch_row(table, address, &old, error)) {
        return 0;
    }

    int ok = 1;
    for (size_t i = 0; i < table->index_count && ok; i++) {
        Value key[MAX_COLUMNS];

        index_key(&table->indexes[i], old.values, key);
        ok = btree_remove(&table->indexes[i].tree, key, address, error);
    }
    row_free(&old);

    return ok && heap_delete(table->pool, table->oid, address, error) &&
           set_row_count(table, table->row_count - 1, error);
}

int table_find_key(const Table *table, const Constraint *constraint,
                   const Value *values, int *found, ItemPointer *row,
                   Error *error) {
    const TreeIndex *index = &table->indexes[constraint->index];
    Value key[MAX_COLUMNS];
    BTreeCursor cursor;

    *found = 0;
    if (key_has_null(&constraint->columns, values)) {
        return 1;
    }

    index_key(index, values, key);
    if (!btree_seek_first(&index->tree, key, index->columns.count, 1, &cursor,
                          error)) {
        return 0;
    }
    if (btree_cursor_valid(&cursor)) {
        const Value *entry = btree_cursor_key(&cursor);

        *found = 1;
        for (size_t i = 0; i < index->columns.count && *found; i++) {
            *found = value_compare(&entry[i], &key[i]) == 0;
        }
        *row = btree_cursor_row(&cursor);
    }
    btree_cursor_close(&cursor);
    return 1;
}

int table_scan_begin(const Table *table, TableScan *scan, Error *error) {
    return heap_scan_begin(scan, table->pool, table->oid, error);
}

int table_scan_next(TableScan *scan, int *found, ItemPointer *row,
                    Error *error) {
    return heap_scan_next(scan, found, row, error);
}

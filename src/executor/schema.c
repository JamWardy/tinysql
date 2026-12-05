#include "internal.h"

#include <stdio.h>
#include <string.h>

#include "error.h"

// Checks each is one of the new table's columns, named once.
static int resolve_key(const CreateStatement *create, const KeyDef *key,
                       ColumnList *out, Error *error) {
    const char *kind = constraint_kind_name(key->kind);

    out->count = (size_t)key->column_count;

    for (size_t i = 0; i < out->count; i++) {
        const char *name = key->columns[i];
        int found = 0;

        for (int c = 0; c < create->column_count && !found; c++) {
            if (strcmp(create->columns[c].name, name) == 0) {
                out->positions[i] = (size_t)c;
                found = 1;
            }
        }
        if (!found) {
            return fail(error, ERROR_UNDEFINED_COLUMN,
                        "no such column '%s' in %s", name, kind);
        }

        for (size_t j = 0; j < i; j++) {
            if (out->positions[j] == out->positions[i]) {
                return fail(error, ERROR_DUPLICATE_COLUMN,
                            "column '%s' is in the %s twice", name, kind);
            }
        }
    }

    return 1;
}

// keys are create's keys, resolved.
static int check_autoincrement(const CreateStatement *create,
                               const ColumnList *keys, Error *error) {
    if (!create->has_autoincrement) {
        return 1;
    }

    size_t c = (size_t)create->autoincrement_column;
    const ColumnDef *column = &create->columns[c];

    if (column->type != TYPE_INT) {
        return fail(error, ERROR_INVALID_TABLE_DEFINITION,
                    "AUTOINCREMENT column '%s' must be INT", column->name);
    }

    for (int k = 0; k < create->key_count; k++) {
        if (create->keys[k].kind == CONSTRAINT_PRIMARY_KEY &&
            keys[k].count == 1 && keys[k].positions[0] == c) {
            return 1;
        }
    }
    return fail(error, ERROR_INVALID_TABLE_DEFINITION,
                "AUTOINCREMENT column '%s' must be the whole PRIMARY KEY",
                column->name);
}

static int same_columns(const ColumnList *a, const ColumnList *b) {
    if (a->count != b->count) {
        return 0;
    }
    for (size_t i = 0; i < a->count; i++) {
        if (!column_list_has(b, a->positions[i])) {
            return 0;
        }
    }
    return 1;
}

// e.g. "key (user_id, idempotency_key) is declared twice".
static int fail_same_key(const CreateStatement *create, const ColumnList *key,
                         Error *error) {
    char text[256];  // Cut short if it's long; it's only for the message.
    size_t length = 0;

    text[0] = '\0';
    for (size_t i = 0; i < key->count && length < sizeof(text); i++) {
        int written = snprintf(text + length, sizeof(text) - length, "%s%s",
                               i > 0 ? ", " : "",
                               create->columns[key->positions[i]].name);
        // snprintf returns the length it wanted, which may not have fit;
        // then length passes the end and the loop stops.
        length += written > 0 ? (size_t)written : 0;
    }

    return fail(error, ERROR_INVALID_TABLE_DEFINITION,
                "key (%s) is declared twice", text);
}

// Tables, indexes and sequences share one set of names, as in Postgres.
static int check_name_free(const Database *db, const char *name, Error *error) {
    size_t table;
    size_t index;

    if (database_lookup_table(db, name)) {
        return fail(error, ERROR_DUPLICATE_TABLE,
                    "table '%s' already exists", name);
    }
    if (database_find_index(db, name, &table, &index)) {
        return fail(error, ERROR_DUPLICATE_TABLE,
                    "index '%s' already exists", name);
    }
    for (table = 0; table < db->count; table++) {
        const char *sequence = db->tables[table].sequence_name;

        if (sequence && strcmp(sequence, name) == 0) {
            return fail(error, ERROR_DUPLICATE_TABLE,
                        "sequence '%s' already exists", name);
        }
    }
    return 1;
}

int execute_create(Database *db, const Statement *stmt, Error *error) {
    const CreateStatement *create = &stmt->as.create;

    if (!check_name_free(db, stmt->table_name, error)) {
        return 0;
    }

    for (int i = 0; i < create->column_count; i++) {
        for (int j = 0; j < i; j++) {
            if (strcmp(create->columns[i].name,
                       create->columns[j].name) == 0) {
                return fail(error, ERROR_DUPLICATE_COLUMN,
                            "duplicate column '%s'",
                            create->columns[i].name);
            }
        }
    }

    ColumnList keys[MAX_KEYS];

    for (int i = 0; i < create->key_count; i++) {
        if (!resolve_key(create, &create->keys[i], &keys[i], error)) {
            return 0;
        }
        for (int j = 0; j < i; j++) {
            if (same_columns(&keys[i], &keys[j])) {
                return fail_same_key(create, &keys[i], error);
            }
        }
    }

    if (!check_autoincrement(create, keys, error)) {
        return 0;
    }

    KeySpec specs[MAX_KEYS];

    for (int i = 0; i < create->key_count; i++) {
        specs[i].kind = create->keys[i].kind;
        specs[i].columns = keys[i];
    }
    return database_create_table(db, stmt->table_name, create->columns,
                                 (size_t)create->column_count, specs,
                                 (size_t)create->key_count,
                                 create->has_autoincrement, error);
}

// CREATE INDEX's, not counting keys' own.
static size_t plain_index_count(const Table *table) {
    size_t count = 0;

    for (size_t i = 0; i < table->index_count; i++) {
        count += !table->indexes[i].unique;
    }
    return count;
}

int execute_create_index(Database *db, const Statement *stmt, Error *error) {
    const CreateIndexStatement *create = &stmt->as.create_index;
    Table *table = resolve_table_to_change(db, stmt->table_name, error);
    ColumnList columns;

    if (!table || !check_name_free(db, create->name, error)) {
        return 0;
    }
    if (plain_index_count(table) == MAX_INDEXES) {
        return fail(error, ERROR_PROGRAM_LIMIT,
                    "too many indexes on table '%s' "
                    "(max %d)", table->name, MAX_INDEXES);
    }

    columns.count = (size_t)create->column_count;
    for (size_t i = 0; i < columns.count; i++) {
        const char *name = create->columns[i];

        if (!resolve_column(table, name, &columns.positions[i], error)) {
            return 0;
        }
        for (size_t j = 0; j < i; j++) {
            if (columns.positions[j] == columns.positions[i]) {
                return fail(error, ERROR_DUPLICATE_COLUMN,
                            "column '%s' is in the index twice", name);
            }
        }
    }

    return database_create_index(db, table, create->name, &columns, error);
}

int execute_drop_index(Database *db, const Statement *stmt, Error *error) {
    size_t table;
    size_t index;

    if (!database_find_index(db, stmt->index_name, &table, &index)) {
        return fail(error, ERROR_UNDEFINED_OBJECT, "no such index '%s'",
                    stmt->index_name);
    }

    Table *owner = &db->tables[table];

    // A key's index goes with its key, as in Postgres, where its constraint
    // has the same name.
    if (owner->indexes[index].unique) {
        return fail(error, ERROR_DEPENDENT_OBJECTS_STILL_EXIST,
                    "cannot drop index %s because constraint %s on table %s "
                    "requires it", stmt->index_name, stmt->index_name,
                    owner->name);
    }
    return database_drop_index(db, owner, index, error);
}

int execute_drop(Database *db, const Statement *stmt, Error *error) {
    Table *table = resolve_table_to_change(db, stmt->table_name, error);

    if (!table) {
        return 0;
    }
    return database_drop_table(db, table, error);
}

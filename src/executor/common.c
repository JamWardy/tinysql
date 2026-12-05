#include "internal.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "error.h"

Table *resolve_table(const Database *db, const char *name, Error *error) {
    Table *table = database_lookup_table(db, name);

    if (!table) {
        fail(error, ERROR_UNDEFINED_TABLE, "no such table '%s'", name);
    }
    return table;
}

Table *resolve_table_to_change(const Database *db, const char *name,
                               Error *error) {
    Table *table = resolve_table(db, name, error);

    if (table && table->catalogue) {
        fail(error, ERROR_INSUFFICIENT_PRIVILEGE,
             "permission denied for table %s", name);
        return NULL;
    }
    return table;
}

int check_type(const Column *column, DataType given, const char *what,
               Error *error) {
    if (given != TYPE_NULL && given != column->type) {
        return fail(error, ERROR_DATATYPE_MISMATCH,
                    "column '%s' is %s but the %s is %s",
             column->name, data_type_name(column->type), what,
             data_type_name(given));
    }
    return 1;
}

int check_value(const Column *column, DataType given, Error *error) {
    if (given == TYPE_NULL && column->not_null) {
        return fail(error, ERROR_NOT_NULL_VIOLATION,
                    "column '%s' can't be NULL",
             column->name);
    }
    return check_type(column, given, "value", error);
}

int resolve_column(const Table *table, const char *name, size_t *index,
                   Error *error) {
    if (!table_lookup_column(table, name, index)) {
        return fail(error, ERROR_UNDEFINED_COLUMN, "no such column '%s'", name);
    }
    return 1;
}

DataType literal_type(const Literal *lit, const ParamList *params) {
    return literal_to_value(lit, params).type;
}

Value literal_to_value(const Literal *lit, const ParamList *params) {
    Value value;

    switch (lit->kind) {
        case LITERAL_INT:
            value.type = TYPE_INT;
            value.as.integer = literal_as_int(lit);
            break;
        case LITERAL_TEXT:
            // Value.as.text isn't const because the table frees its own
            // copies; the table functions only read this one and copy it.
            value.type = TYPE_TEXT;
            value.as.text = (char *)literal_as_text(lit);
            break;
        case LITERAL_BOOL:
            value.type = TYPE_BOOL;
            value.as.boolean = lit->as.boolean;
            break;
        case LITERAL_NULL:
            value.type = TYPE_NULL;
            break;
        case LITERAL_PARAM:
            // execute has checked there's a value for every `?`.
            assert((size_t)lit->as.param < params->count);
            value = params->values[lit->as.param];
            break;
    }
    return value;
}

static const char *constraint_name(ConstraintKind kind) {
    switch (kind) {
        case CONSTRAINT_PRIMARY_KEY: return "primary key";
        case CONSTRAINT_UNIQUE:      return "unique key";
    }
    return "key";
}

int fail_duplicate(const Table *table, const Constraint *constraint,
                   const Value *values, Error *error) {
    const ColumnList *key = &constraint->columns;
    char text[256];  // Cut short if it's long; it's only for the message.
    size_t length = 0;

    text[0] = '\0';
    for (size_t i = 0; i < key->count && length < sizeof(text); i++) {
        const Column *column = &table->columns[key->positions[i]];
        const Value *value = &values[key->positions[i]];
        const char *separator = i > 0 ? ", " : "";
        int written;

        if (value->type == TYPE_INT) {
            written = snprintf(text + length, sizeof(text) - length,
                               "%s%s = %lld", separator, column->name,
                               value->as.integer);
        } else {
            written = snprintf(text + length, sizeof(text) - length,
                               "%s%s = '%s'", separator, column->name,
                               value->as.text);
        }
        // snprintf returns the length it wanted, which may not have fit;
        // then length passes the end and the loop stops.
        length += written > 0 ? (size_t)written : 0;
    }

    return fail(error, ERROR_UNIQUE_VIOLATION, "duplicate %s in table '%s': %s",
                constraint_name(constraint->kind), table->name, text);
}

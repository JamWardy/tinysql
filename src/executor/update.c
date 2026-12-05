#include "internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "error.h"

// What UPDATE sets: each column in columns gets the value of the expression
// with the same index in exprs. rows holds every updated row as it will be,
// worked out before any row changes: the i-th is rows[i * column_count], and
// owns its text.
typedef struct {
    ColumnList columns;
    int exprs[MAX_COLUMNS];  // Root nodes.
    Value *rows;
    size_t row_count;
    size_t column_count;
} Changes;

static void free_changes(Changes *changes) {
    if (changes->rows) {
        values_free(changes->rows, changes->row_count * changes->column_count);
    }
    free(changes->rows);
    changes->rows = NULL;
}

static const Value *new_row(const Changes *changes, size_t i) {
    return &changes->rows[i * changes->column_count];
}

// For sorting updated rows by a key's new values.
typedef struct {
    const Changes *changes;
    const ColumnList *key;
} KeySort;

// qsort passes its comparison function only the two elements.
static KeySort key_sort;

static int compare_new_keys(const void *a, const void *b) {
    const Value *x = new_row(key_sort.changes, *(const size_t *)a);
    const Value *y = new_row(key_sort.changes, *(const size_t *)b);

    for (size_t i = 0; i < key_sort.key->count; i++) {
        size_t c = key_sort.key->positions[i];
        int order = value_compare(&x[c], &y[c]);

        if (order != 0) {
            return order;
        }
    }
    return 0;
}

static int compare_addresses(const void *a, const void *b) {
    return item_pointer_compare(a, b);
}

// Whether the key's new values clash: between two updated rows, found by
// sorting them, or with a row the UPDATE leaves alone, found through the key's
// index. A row the index finds that's being updated is leaving its key, so it
// can't clash. A key with a NULL can't clash with anything.
static int check_key_after_update(const Table *table,
                                  const Constraint *constraint,
                                  const RowList *matched,
                                  const Changes *changes, Error *error) {
    size_t *order = malloc(matched->count * sizeof(*order));
    size_t count = 0;
    int ok = 1;

    if (!order) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    for (size_t i = 0; i < matched->count; i++) {
        if (!key_has_null(&constraint->columns, new_row(changes, i))) {
            order[count++] = i;
        }
    }

    key_sort = (KeySort){ changes, &constraint->columns };
    if (count > 1) {
        qsort(order, count, sizeof(*order), compare_new_keys);
    }
    for (size_t i = 1; i < count && ok; i++) {
        if (compare_new_keys(&order[i - 1], &order[i]) == 0) {
            ok = fail_duplicate(table, constraint, new_row(changes, order[i]),
                                error);
        }
    }

    for (size_t i = 0; i < count && ok; i++) {
        ItemPointer other;
        int found;

        ok = table_find_key(table, constraint, new_row(changes, order[i]),
                            &found, &other, error);
        if (ok && found &&
            !bsearch(&other, matched->addresses, matched->count,
                     sizeof(ItemPointer), compare_addresses)) {
            ok = fail_duplicate(table, constraint, new_row(changes, order[i]),
                                error);
        }
    }

    free(order);
    return ok;
}

// matched is in the table's order, which is the addresses' order.
static int check_keys_after_update(const Table *table, const RowList *matched,
                                   const Changes *changes, Error *error) {
    for (size_t c = 0; c < table->constraint_count; c++) {
        const Constraint *constraint = &table->constraints[c];
        int sets_key = 0;

        for (size_t i = 0; i < changes->columns.count; i++) {
            if (column_list_has(&constraint->columns,
                                changes->columns.positions[i])) {
                sets_key = 1;
            }
        }

        // A key the UPDATE doesn't set stays unique.
        if (sets_key &&
            !check_key_after_update(table, constraint, matched, changes,
                                    error)) {
            return 0;
        }
    }
    return 1;
}

// Checks each column exists, is set at most once, and gets an expression of its
// type.
static int resolve_changes(ExprContext *ctx, const UpdateStatement *update,
                           Changes *out, Error *error) {
    const Table *table = ctx->table;

    out->columns.count = (size_t)update->assignment_count;
    out->rows = NULL;
    out->row_count = 0;
    out->column_count = table->column_count;

    for (size_t i = 0; i < out->columns.count; i++) {
        const Assignment *assign = &update->assignments[i];
        size_t index;

        if (!resolve_column(table, assign->column, &index, error) ||
            !expr_resolve(ctx, assign->value, EXPR_COLUMNS, "SET", error) ||
            !check_type(&table->columns[index],
                        ctx->types[assign->value], "value", error)) {
            return 0;
        }

        for (size_t j = 0; j < i; j++) {
            if (out->columns.positions[j] == index) {
                return fail(error, ERROR_DUPLICATE_COLUMN,
                            "column '%s' is set twice",
                            assign->column);
            }
        }

        out->columns.positions[i] = index;
        out->exprs[i] = assign->value;
    }

    return 1;
}

// Fills out with row as it will be: each new value worked out from the row as
// it is, so SET a = b, b = a swaps them. Fails on overflow, division by zero
// or a NULL for a NOT NULL column.
static int compute_row(const ExprContext *ctx, const Changes *changes,
                       const Row *row, Value *out, Error *error) {
    const Table *table = ctx->table;
    Value values[MAX_COLUMNS];  // Borrowing text from row or the statement.

    memcpy(values, row->values, row->count * sizeof(Value));
    for (size_t c = 0; c < changes->columns.count; c++) {
        size_t column = changes->columns.positions[c];
        Value *value = &values[column];

        if (!expr_evaluate(ctx, changes->exprs[c], row, value, error) ||
            !check_value(&table->columns[column], value->type, error)) {
            return 0;
        }
    }

    for (size_t c = 0; c < row->count; c++) {
        if (!value_copy(&out[c], &values[c])) {
            values_free(out, c);
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
    }
    return 1;
}

// Fills changes->rows with the rows in matched as they will be, with nothing
// changed yet.
static int compute_changes(const ExprContext *ctx, const RowList *matched,
                           Changes *changes, Error *error) {
    size_t width = changes->column_count;

    changes->rows = malloc((matched->count > 0 ? matched->count : 1) * width *
                           sizeof(Value));
    if (!changes->rows) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }

    for (size_t i = 0; i < matched->count; i++) {
        Row row;
        int ok = row_list_fetch(matched, i, &row, error) &&
                 compute_row(ctx, changes, &row,
                             &changes->rows[i * width], error);

        if (row.values) {
            row_free(&row);
        }
        if (!ok) {
            return 0;
        }
        changes->row_count++;
    }
    return 1;
}

int execute_update(Database *db, const Statement *stmt,
                   const ParamList *params, Result *result, Error *error) {
    const UpdateStatement *update = &stmt->as.update;
    Table *table = resolve_table_to_change(db, stmt->table_name, error);

    if (!table) {
        return 0;
    }

    // Check every assignment, the WHERE and the keys, and work out every
    // new row, before changing any.
    ExprContext ctx;
    Changes changes;
    Filter filter;
    const Filter *where;

    expr_init(&ctx, stmt, table, params);

    if (!resolve_changes(&ctx, update, &changes, error) ||
        !where_resolve(&ctx, update->has_where, update->where,
                       &filter, &where, error)) {
        return 0;
    }

    // Every row is tested before any changes, so a change to one row
    // can't affect the test on another.
    RowList matched;
    int in_order;

    if (!where_collect_rows(table, where, NULL, &matched, &in_order, error)) {
        return 0;
    }

    int ok = compute_changes(&ctx, &matched, &changes, error) &&
             check_keys_after_update(table, &matched, &changes, error);

    for (size_t i = 0; i < matched.count && ok; i++) {
        ItemPointer moved;

        ok = table_update_row(table, matched.addresses[i],
                              new_row(&changes, i), &moved, error);
    }

    if (ok) {
        result->changed = matched.count;
    }
    free_changes(&changes);
    free(matched.addresses);
    return ok;
}

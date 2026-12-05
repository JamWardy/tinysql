#include "internal.h"

#include <stdlib.h>

int execute_delete(Database *db, const Statement *stmt,
                   const ParamList *params, Result *result, Error *error) {
    const DeleteStatement *delete = &stmt->as.delete;
    Table *table = resolve_table_to_change(db, stmt->table_name, error);

    if (!table) {
        return 0;
    }

    // As in SELECT, check the whole WHERE before touching any row, so a
    // bad column can't leave a delete half done.
    ExprContext ctx;
    Filter filter;
    const Filter *where;

    expr_init(&ctx, stmt, table, params);

    if (!where_resolve(&ctx, delete->has_where, delete->where,
                       &filter, &where, error)) {
        return 0;
    }

    // Every row is found before any goes. Deleting one moves no other.
    RowList matched;
    int in_order;
    int ok;

    if (!where_collect_rows(table, where, NULL, &matched, &in_order, error)) {
        return 0;
    }

    ok = 1;
    for (size_t i = 0; i < matched.count && ok; i++) {
        ok = table_delete_row(table, matched.addresses[i], error);
    }

    result->changed = matched.count;
    free(matched.addresses);
    return ok;
}

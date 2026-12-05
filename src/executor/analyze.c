#include "internal.h"

#include <stdlib.h>

#include "error.h"

// A run of equal values in a sorted column.
typedef struct {
    size_t start;
    size_t length;
    int common;
} Run;

static int compare_values(const void *a, const void *b) {
    return value_compare(*(const Value *const *)a, *(const Value *const *)b);
}

// Picks the common values: the most frequent runs, as Postgres picks them,
// that occur more than once and more often than average. With few enough
// distinct values, every one is common and nothing is left for a histogram.
static void pick_common(Run *runs, size_t run_count, size_t values) {
    double average = run_count > 0 ? (double)values / (double)run_count : 0;
    int every = run_count <= MAX_COMMON_VALUES;

    for (size_t picked = 0; picked < MAX_COMMON_VALUES; picked++) {
        Run *best = NULL;

        for (size_t i = 0; i < run_count; i++) {
            if (!runs[i].common && (!best || runs[i].length > best->length)) {
                best = &runs[i];
            }
        }
        if (!best || (!every && (best->length < 2 ||
                                 (double)best->length <= average))) {
            return;
        }
        best->common = 1;
    }
}

// Copies the common values and spaces the histogram's bounds evenly through
// the rest. sorted holds the column's non-NULL values in order.
static int fill_stats(ColumnStats *stats, const Value **sorted,
                      const Run *runs, size_t run_count, size_t rows) {
    size_t rest = 0;

    for (size_t i = 0; i < run_count; i++) {
        const Run *run = &runs[i];

        if (!run->common) {
            rest += run->length;
            continue;
        }
        if (!value_copy(&stats->common[stats->common_count],
                        sorted[run->start])) {
            return 0;
        }
        stats->common_fraction[stats->common_count++] =
            (double)run->length / (double)rows;
    }

    // Common values come out in sorted order; most common first is easier
    // to read. An insertion sort, as there are at most ten.
    for (size_t i = 1; i < stats->common_count; i++) {
        for (size_t j = i; j > 0 && stats->common_fraction[j] >
                                    stats->common_fraction[j - 1]; j--) {
            Value value = stats->common[j];
            double fraction = stats->common_fraction[j];

            stats->common[j] = stats->common[j - 1];
            stats->common_fraction[j] = stats->common_fraction[j - 1];
            stats->common[j - 1] = value;
            stats->common_fraction[j - 1] = fraction;
        }
    }

    if (rest < 2) {
        return 1;
    }

    const Value **others = malloc(rest * sizeof(*others));
    size_t count = 0;

    if (!others) {
        return 0;
    }
    for (size_t i = 0; i < run_count; i++) {
        for (size_t j = 0; j < runs[i].length && !runs[i].common; j++) {
            others[count++] = sorted[runs[i].start + j];
        }
    }

    size_t bounds = rest < HISTOGRAM_BUCKETS + 1 ? rest : HISTOGRAM_BUCKETS + 1;
    int ok = 1;

    for (size_t b = 0; b < bounds && ok; b++) {
        size_t at = b * (rest - 1) / (bounds - 1);

        ok = value_copy(&stats->histogram[b], others[at]);
        stats->histogram_count += ok;
    }

    free(others);
    return ok;
}

// Copies of every row's value in column, the NULLs as well. The caller frees
// them with values_free, then the array.
static int read_column(const Table *table, size_t column, Value **out,
                       size_t *count, Error *error) {
    TableScan scan;
    size_t capacity = 0;
    int found = 1;

    *out = NULL;
    *count = 0;
    if (!table_scan_begin(table, &scan, error)) {
        return 0;
    }

    while (found) {
        ItemPointer address;
        Row row;

        if (!table_scan_next(&scan, &found, &address, error)) {
            break;
        }
        if (!found) {
            return 1;
        }
        if (*count == capacity) {
            capacity = capacity == 0 ? 64 : capacity * 2;
            Value *grown = realloc(*out, capacity * sizeof(*grown));

            if (!grown) {
                fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
                break;
            }
            *out = grown;
        }
        if (!table_fetch_row(table, address, &row, error)) {
            break;
        }

        // The row's value is taken over, so the row frees the rest.
        (*out)[(*count)++] = row.values[column];
        row.values[column].type = TYPE_NULL;
        row_free(&row);
    }

    values_free(*out, *count);
    free(*out);
    *out = NULL;
    return 0;
}

// Fills stats for column of table from every row. On failure, stats holds
// only what it can free.
static int analyze_column(const Table *table, size_t column,
                          ColumnStats *stats, Error *error) {
    Value *values;
    size_t rows;

    if (!read_column(table, column, &values, &rows, error)) {
        return 0;
    }

    const Value **sorted = malloc((rows > 0 ? rows : 1) * sizeof(*sorted));
    Run *runs = malloc((rows > 0 ? rows : 1) * sizeof(*runs));
    size_t count = 0;
    size_t run_count = 0;
    int ok = sorted && runs;

    for (size_t r = 0; r < rows && ok; r++) {
        if (values[r].type != TYPE_NULL) {
            sorted[count++] = &values[r];
        }
    }

    if (ok) {
        if (count > 1) {
            qsort(sorted, count, sizeof(*sorted), compare_values);
        }
        for (size_t i = 0; i < count; i++) {
            if (i == 0 || value_compare(sorted[i], sorted[i - 1]) != 0) {
                runs[run_count++] = (Run){ i, 0, 0 };
            }
            runs[run_count - 1].length++;
        }

        stats->null_fraction = rows > 0 ? (double)(rows - count) / rows : 0;
        stats->distinct = (double)run_count;
        pick_common(runs, run_count, count);
        ok = fill_stats(stats, sorted, runs, run_count, rows);
    }
    if (!ok) {
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }

    free(sorted);
    free(runs);
    values_free(values, rows);
    free(values);
    return ok;
}

// Statistics for every column of table, in a new array, or NULL on failure.
static ColumnStats *analyze_table(const Table *table, Error *error) {
    ColumnStats *stats = calloc(table->column_count, sizeof(*stats));

    if (!stats) {
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        return NULL;
    }
    for (size_t c = 0; c < table->column_count; c++) {
        if (!analyze_column(table, c, &stats[c], error)) {
            stats_free(stats, table->column_count);
            return NULL;
        }
    }
    return stats;
}

// One table, or every table but the catalogue's, as ANALYZE alone has no
// permission to change pg_statistic's own.
int execute_analyze(Database *db, const Statement *stmt, Error *error) {
    Table **tables = malloc((db->count > 0 ? db->count : 1) * sizeof(*tables));
    ColumnStats **built = malloc((db->count > 0 ? db->count : 1) *
                                 sizeof(*built));
    size_t count = 0;
    int ok = tables && built;

    if (!ok) {
        free(tables);
        free(built);
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }

    if (stmt->table_name[0] != '\0') {
        tables[0] = resolve_table_to_change(db, stmt->table_name, error);
        ok = tables[0] != NULL;
        count = ok;
    } else {
        for (size_t t = 0; t < db->count; t++) {
            if (!db->tables[t].catalogue) {
                tables[count++] = &db->tables[t];
            }
        }
    }

    // Every table's statistics are built before any replace the old.
    size_t done = 0;
    while (ok && done < count) {
        built[done] = analyze_table(tables[done], error);
        ok = built[done] != NULL;
        done += ok;
    }

    if (ok) {
        ok = database_set_stats(db, tables, built, count, error);
    } else {
        for (size_t t = 0; t < done; t++) {
            stats_free(built[t], tables[t]->column_count);
        }
    }
    free(tables);
    free(built);
    return ok;
}

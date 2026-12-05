#include "catalog.h"

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "text.h"
#include "tokeniser.h"  // For MAX_TOKEN_LENGTH.

// ---- The catalogue tables' layouts ----

typedef struct {
    const char *name;
    DataType type;
} CatalogColumn;

typedef struct {
    Oid oid;
    const char *name;
    const CatalogColumn *columns;
    size_t count;
} CatalogDef;

enum { CLASS_OID, CLASS_RELNAME, CLASS_RELKIND, CLASS_RELTUPLES,
       CLASS_COLUMNS };
static const CatalogColumn class_columns[] = {
    { "oid", TYPE_INT }, { "relname", TYPE_TEXT }, { "relkind", TYPE_TEXT },
    { "reltuples", TYPE_INT },
};

enum { ATT_RELID, ATT_NUM, ATT_NAME, ATT_TYPE, ATT_NOTNULL, ATT_IDENTITY,
       ATT_COLUMNS };
static const CatalogColumn attribute_columns[] = {
    { "attrelid", TYPE_INT }, { "attnum", TYPE_INT },
    { "attname", TYPE_TEXT }, { "atttype", TYPE_TEXT },
    { "attnotnull", TYPE_INT }, { "attidentity", TYPE_TEXT },
};

enum { IND_INDEXRELID, IND_INDRELID, IND_UNIQUE, IND_PRIMARY, IND_KEY,
       IND_COLUMNS };
static const CatalogColumn index_columns[] = {
    { "indexrelid", TYPE_INT }, { "indrelid", TYPE_INT },
    { "indisunique", TYPE_INT }, { "indisprimary", TYPE_INT },
    { "indkey", TYPE_TEXT },
};

enum { CON_NAME, CON_TYPE, CON_RELID, CON_INDID, CON_KEY, CON_COLUMNS };
static const CatalogColumn constraint_columns[] = {
    { "conname", TYPE_TEXT }, { "contype", TYPE_TEXT },
    { "conrelid", TYPE_INT }, { "conindid", TYPE_INT },
    { "conkey", TYPE_TEXT },
};

enum { DEP_OBJID, DEP_REFOBJID, DEP_REFOBJSUBID, DEP_TYPE, DEP_COLUMNS };
static const CatalogColumn depend_columns[] = {
    { "objid", TYPE_INT }, { "refobjid", TYPE_INT },
    { "refobjsubid", TYPE_INT }, { "deptype", TYPE_TEXT },
};

enum { STA_RELID, STA_ATTNUM, STA_NULLFRAC, STA_DISTINCT, STA_MCV,
       STA_MCVFREQS, STA_HISTOGRAM, STA_COLUMNS };
static const CatalogColumn statistic_columns[] = {
    { "starelid", TYPE_INT }, { "staattnum", TYPE_INT },
    { "stanullfrac", TYPE_TEXT }, { "stadistinct", TYPE_TEXT },
    { "stamcv", TYPE_TEXT }, { "stamcvfreqs", TYPE_TEXT },
    { "stahistogram", TYPE_TEXT },
};

#define LAYOUT(columns) columns, sizeof(columns) / sizeof(columns[0])

// By oid, the order they're listed in.
static const CatalogDef catalogues[CATALOGUE_COUNT] = {
    { PG_ATTRIBUTE, "pg_attribute", LAYOUT(attribute_columns) },
    { PG_CLASS, "pg_class", LAYOUT(class_columns) },
    { PG_CONSTRAINT, "pg_constraint", LAYOUT(constraint_columns) },
    { PG_DEPEND, "pg_depend", LAYOUT(depend_columns) },
    { PG_INDEX, "pg_index", LAYOUT(index_columns) },
    { PG_STATISTIC, "pg_statistic", LAYOUT(statistic_columns) },
};

// A sequence's one column.
static const DataType sequence_types[] = { TYPE_INT };

static const CatalogDef *find_def(Oid oid) {
    for (size_t i = 0; i < CATALOGUE_COUNT; i++) {
        if (catalogues[i].oid == oid) {
            return &catalogues[i];
        }
    }
    return NULL;
}

static void def_types(const CatalogDef *def, DataType *types) {
    for (size_t i = 0; i < def->count; i++) {
        types[i] = def->columns[i].type;
    }
}

static Value int_value(long long n) {
    Value value = { .type = TYPE_INT };
    value.as.integer = n;
    return value;
}

// Borrows text, which is only read.
static Value text_value(const char *text) {
    Value value = { .type = TYPE_TEXT };
    value.as.text = (char *)text;
    return value;
}

static Value null_value(void) {
    Value value = { .type = TYPE_NULL };
    return value;
}

static int corrupt(Error *error, const char *what) {
    return fail(error, ERROR_DATA_CORRUPTED, "the catalogue is damaged: %s",
                what);
}

// ---- Growing text ----

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} TextBuilder;

static void text_add(TextBuilder *text, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static void text_add(TextBuilder *text, const char *format, ...) {
    va_list args;

    if (text->failed) {
        return;
    }
    for (;;) {
        size_t room = text->capacity - text->length;
        int written;

        va_start(args, format);
        written = vsnprintf(text->data ? text->data + text->length : NULL,
                            room, format, args);
        va_end(args);

        if (written < 0) {
            text->failed = 1;
            return;
        }
        if ((size_t)written < room) {
            text->length += (size_t)written;
            return;
        }

        size_t capacity = text->capacity * 2 + (size_t)written + 16;
        char *data = realloc(text->data, capacity);
        if (!data) {
            text->failed = 1;
            return;
        }
        text->data = data;
        text->capacity = capacity;
    }
}

// ---- Lists, as Postgres prints arrays ----

// A text element needs quotes if it's empty, could be read as NULL, or has a
// character the list's syntax uses, or white space.
static int needs_quotes(const char *text) {
    if (text[0] == '\0') {
        return 1;
    }
    if ((text[0] == 'N' || text[0] == 'n') && strlen(text) == 4 &&
        (text[1] == 'U' || text[1] == 'u') &&
        (text[2] == 'L' || text[2] == 'l') &&
        (text[3] == 'L' || text[3] == 'l')) {
        return 1;
    }
    for (const char *c = text; *c != '\0'; c++) {
        if (strchr("{},\"\\ \t\n\r\v\f", *c)) {
            return 1;
        }
    }
    return 0;
}

static void add_element(TextBuilder *text, const Value *value) {
    if (value->type == TYPE_INT) {
        text_add(text, "%lld", value->as.integer);
        return;
    }
    if (!needs_quotes(value->as.text)) {
        text_add(text, "%s", value->as.text);
        return;
    }
    text_add(text, "\"");
    for (const char *c = value->as.text; *c != '\0'; c++) {
        text_add(text, *c == '"' || *c == '\\' ? "\\%c" : "%c", *c);
    }
    text_add(text, "\"");
}

static void add_value_list(TextBuilder *text, const Value *values,
                           size_t count) {
    text_add(text, "{");
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            text_add(text, ",");
        }
        add_element(text, &values[i]);
    }
    text_add(text, "}");
}

static void add_double_list(TextBuilder *text, const double *values,
                            size_t count) {
    text_add(text, "{");
    for (size_t i = 0; i < count; i++) {
        text_add(text, "%s%.17g", i > 0 ? "," : "", values[i]);
    }
    text_add(text, "}");
}

// The elements of a list, each a new string, which free_elements frees. Fails
// on bad syntax or more than max.
typedef struct {
    char *items[MAX_COLUMNS > HISTOGRAM_BUCKETS + 1 ? MAX_COLUMNS
                                                    : HISTOGRAM_BUCKETS + 1];
    size_t count;
} Elements;

static void free_elements(Elements *elements) {
    for (size_t i = 0; i < elements->count; i++) {
        free(elements->items[i]);
    }
    elements->count = 0;
}

static int parse_list(const char *text, size_t max, Elements *out,
                      Error *error) {
    const char *c = text;
    size_t length = strlen(text);
    char *buffer = malloc(length + 1);

    out->count = 0;
    if (!buffer) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    if (*c++ != '{') {
        free(buffer);
        return corrupt(error, "a list doesn't start with '{'");
    }

    while (*c != '}') {
        size_t used = 0;

        if (out->count == max || out->count == sizeof(out->items) /
                                                 sizeof(out->items[0])) {
            break;
        }
        if (*c == '"') {
            for (c++; *c != '"' && *c != '\0'; c++) {
                if (*c == '\\' && c[1] != '\0') {
                    c++;
                }
                buffer[used++] = *c;
            }
            if (*c++ != '"') {
                break;
            }
        } else {
            while (*c != ',' && *c != '}' && *c != '\0') {
                buffer[used++] = *c++;
            }
        }
        buffer[used] = '\0';

        out->items[out->count] = copy_string(buffer);
        if (!out->items[out->count]) {
            free(buffer);
            free_elements(out);
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        out->count++;

        if (*c == ',') {
            c++;
        } else if (*c != '}') {
            break;
        }
    }

    free(buffer);
    if (*c != '}' || c[1] != '\0') {
        free_elements(out);
        return corrupt(error, "a list is malformed");
    }
    return 1;
}

static int parse_int(const char *text, long long *out) {
    char *end;

    errno = 0;
    *out = strtoll(text, &end, 10);
    return errno == 0 && end != text && *end == '\0';
}

static int parse_double(const char *text, double *out) {
    char *end;

    errno = 0;
    *out = strtod(text, &end);
    return errno == 0 && end != text && *end == '\0';
}

// An element as a value of type, which out owns.
static int parse_element(const char *text, DataType type, Value *out,
                         Error *error) {
    if (type == TYPE_INT) {
        out->type = TYPE_INT;
        return parse_int(text, &out->as.integer) ||
               corrupt(error, "a number in a list is malformed");
    }
    out->type = TYPE_TEXT;
    out->as.text = copy_string(text);
    return out->as.text != NULL ||
           fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
}

// ---- Reading a catalogue table ----

typedef struct {
    HeapScan heap;
    const CatalogDef *def;
    DataType types[STA_COLUMNS];
    Value values[STA_COLUMNS];
    ItemPointer row;
    int holding;  // values are filled.
} CatalogScan;

static int catalog_scan_begin(Database *db, Oid oid, CatalogScan *scan,
                              Error *error) {
    scan->def = find_def(oid);
    scan->holding = 0;
    def_types(scan->def, scan->types);
    return heap_scan_begin(&scan->heap, &db->pool, oid, error);
}

static void catalog_scan_end(CatalogScan *scan) {
    if (scan->holding) {
        values_free(scan->values, scan->def->count);
        scan->holding = 0;
    }
}

// Fills scan->values with the next row's.
static int catalog_scan_next(CatalogScan *scan, int *found, Error *error) {
    catalog_scan_end(scan);
    if (!heap_scan_next(&scan->heap, found, &scan->row, error)) {
        return 0;
    }
    if (!*found) {
        return 1;
    }
    if (!heap_fetch(scan->heap.pool, scan->heap.table, scan->row,
                    scan->types, scan->def->count, scan->values, error)) {
        return 0;
    }
    scan->holding = 1;
    return 1;
}

// Whether the row's value in column is the INT n; NULL isn't.
static int has_int(const CatalogScan *scan, size_t column, long long n) {
    return scan->values[column].type == TYPE_INT &&
           scan->values[column].as.integer == n;
}

static long long int_at(const CatalogScan *scan, size_t column) {
    return scan->values[column].type == TYPE_INT
               ? scan->values[column].as.integer
               : -1;
}

static const char *text_at(const CatalogScan *scan, size_t column) {
    return scan->values[column].type == TYPE_TEXT
               ? scan->values[column].as.text
               : NULL;
}

// ---- Loading the schema ----

static void free_columns(Column *columns, size_t count) {
    for (size_t i = 0; columns && i < count; i++) {
        free(columns[i].name);
    }
    free(columns);
}

void stats_free(ColumnStats *stats, size_t column_count) {
    if (!stats) {
        return;
    }
    for (size_t c = 0; c < column_count; c++) {
        values_free(stats[c].common, stats[c].common_count);
        values_free(stats[c].histogram, stats[c].histogram_count);
    }
    free(stats);
}

static void table_free(Table *table) {
    for (size_t i = 0; i < table->index_count; i++) {
        free(table->indexes[i].name);
    }
    stats_free(table->stats, table->column_count);
    free_columns(table->columns, table->column_count);
    free(table->sequence_name);
    free(table->name);
    memset(table, 0, sizeof(*table));
}

void catalog_free_tables(Database *db) {
    for (size_t i = 0; i < db->count; i++) {
        table_free(&db->tables[i]);
    }
    free(db->tables);
    db->tables = NULL;
    db->count = 0;
    db->capacity = 0;
}

static Table *add_table(Database *db, Oid oid, const char *name,
                        Error *error) {
    if (db->count == db->capacity) {
        size_t capacity = db->capacity == 0 ? 16 : db->capacity * 2;
        Table *tables = realloc(db->tables, capacity * sizeof(*tables));

        if (!tables) {
            fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            return NULL;
        }
        db->tables = tables;
        db->capacity = capacity;
    }

    Table *table = &db->tables[db->count];
    memset(table, 0, sizeof(*table));
    table->name = copy_string(name);
    if (!table->name) {
        fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        return NULL;
    }
    table->oid = oid;
    table->pool = &db->pool;
    db->count++;
    return table;
}

static Table *table_by_oid(Database *db, long long oid) {
    for (size_t i = 0; i < db->count; i++) {
        if ((long long)db->tables[i].oid == oid) {
            return &db->tables[i];
        }
    }
    return NULL;
}

// Counts rows, for a catalogue table's row_count.
static int count_rows(Database *db, Oid oid, size_t *count, Error *error) {
    HeapScan scan;
    ItemPointer row;
    int found = 1;

    *count = 0;
    if (!heap_scan_begin(&scan, &db->pool, oid, error)) {
        return 0;
    }
    while (found) {
        if (!heap_scan_next(&scan, &found, &row, error)) {
            return 0;
        }
        *count += found;
    }
    return 1;
}

static int load_catalogues(Database *db, Error *error) {
    for (size_t i = 0; i < CATALOGUE_COUNT; i++) {
        const CatalogDef *def = &catalogues[i];
        Table *table = add_table(db, def->oid, def->name, error);

        if (!table) {
            return 0;
        }
        table->catalogue = 1;
        table->columns = calloc(def->count, sizeof(*table->columns));
        if (!table->columns) {
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        table->column_count = def->count;
        for (size_t c = 0; c < def->count; c++) {
            table->columns[c].type = def->columns[c].type;
            table->columns[c].name = copy_string(def->columns[c].name);
            if (!table->columns[c].name) {
                return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            }
        }
        if (!count_rows(db, def->oid, &table->row_count, error)) {
            return 0;
        }
    }
    return 1;
}

// A table per pg_class row of kind 'r', in oid order, which is the order the
// rows were made in only if none was reused, so they're sorted after.
static int load_tables(Database *db, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_CLASS, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found) {
            break;
        }

        const char *name = text_at(&scan, CLASS_RELNAME);
        const char *kind = text_at(&scan, CLASS_RELKIND);
        long long oid = int_at(&scan, CLASS_OID);
        long long tuples = int_at(&scan, CLASS_RELTUPLES);

        if (!name || !kind || oid < FIRST_USER_OID || oid > UINT32_MAX ||
            tuples < 0) {
            ok = corrupt(error, "a pg_class row is malformed");
            break;
        }
        if (strcmp(kind, "r") == 0) {
            Table *table = add_table(db, (Oid)oid, name, error);

            ok = table != NULL;
            if (ok) {
                table->row_count = (size_t)tuples;
                table->class_row = scan.row;
            }
        } else if (strcmp(kind, "i") != 0 && strcmp(kind, "S") != 0) {
            ok = corrupt(error, "a pg_class row has an unknown relkind");
        }
    }
    catalog_scan_end(&scan);
    return ok;
}

static int compare_tables(const void *a, const void *b) {
    const Table *x = a;
    const Table *y = b;

    return (x->oid > y->oid) - (x->oid < y->oid);
}

static int load_columns(Database *db, Error *error) {
    CatalogScan scan;
    int found;
    int ok = 1;

    // First how many columns each table has, then their details.
    for (int pass = 0; pass < 2 && ok; pass++) {
        found = 1;
        ok = catalog_scan_begin(db, PG_ATTRIBUTE, &scan, error);

        while (ok && found) {
            ok = catalog_scan_next(&scan, &found, error);
            if (!ok || !found) {
                break;
            }

            Table *table = table_by_oid(db, int_at(&scan, ATT_RELID));
            long long number = int_at(&scan, ATT_NUM);
            const char *name = text_at(&scan, ATT_NAME);
            const char *type = text_at(&scan, ATT_TYPE);
            const char *identity = text_at(&scan, ATT_IDENTITY);

            if (!table || table->catalogue || number < 1 ||
                number > MAX_COLUMNS || !name || !type ||
                (strcmp(type, "INT") != 0 && strcmp(type, "TEXT") != 0)) {
                ok = corrupt(error, "a pg_attribute row is malformed");
                break;
            }
            if (pass == 0) {
                if ((size_t)number > table->column_count) {
                    table->column_count = (size_t)number;
                }
                continue;
            }

            Column *column = &table->columns[number - 1];
            if (column->name) {
                ok = corrupt(error, "a column is listed twice");
                break;
            }
            column->name = copy_string(name);
            column->type = strcmp(type, "INT") == 0 ? TYPE_INT : TYPE_TEXT;
            column->not_null = int_at(&scan, ATT_NOTNULL) == 1;
            if (identity && strcmp(identity, "d") == 0) {
                table->autoincrement = 1;
            }
            if (!column->name) {
                ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            }
        }
        catalog_scan_end(&scan);

        // calloc'd, so a column never listed has no name.
        for (size_t t = 0; pass == 0 && ok && t < db->count; t++) {
            Table *table = &db->tables[t];

            if (!table->catalogue) {
                if (table->column_count == 0) {
                    ok = corrupt(error, "a table has no columns");
                    break;
                }
                table->columns = calloc(table->column_count,
                                        sizeof(*table->columns));
                if (!table->columns) {
                    ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
                }
            }
        }
    }

    for (size_t t = 0; ok && t < db->count; t++) {
        for (size_t c = 0; c < db->tables[t].column_count; c++) {
            if (!db->tables[t].columns[c].name) {
                return corrupt(error, "a table is missing a column");
            }
        }
    }
    return ok;
}

// "1 3" or "{1,3}", as positions in a row of column_count columns.
static int parse_columns(const char *text, size_t column_count,
                         ColumnList *out, Error *error) {
    Elements elements;
    char *list = NULL;

    // indkey separates with spaces and has no braces; make it a list.
    if (text[0] != '{') {
        size_t length = strlen(text);

        list = malloc(length + 3);
        if (!list) {
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        list[0] = '{';
        for (size_t i = 0; i < length; i++) {
            list[i + 1] = text[i] == ' ' ? ',' : text[i];
        }
        list[length + 1] = '}';
        list[length + 2] = '\0';
        text = list;
    }

    int ok = parse_list(text, MAX_COLUMNS, &elements, error);
    free(list);
    if (!ok) {
        return 0;
    }

    out->count = elements.count;
    for (size_t i = 0; i < elements.count && ok; i++) {
        long long number;

        ok = parse_int(elements.items[i], &number) && number >= 1 &&
             (size_t)number <= column_count;
        if (ok) {
            out->positions[i] = (size_t)(number - 1);
        }
    }
    free_elements(&elements);
    if (!ok || out->count == 0) {
        return corrupt(error, "an index's column list is malformed");
    }
    return 1;
}

// The name pg_class gives oid, or NULL.
static int find_class_name(Database *db, long long oid, char **name,
                           const char *kind, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_CLASS, &scan, error);

    *name = NULL;
    while (ok && found && !*name) {
        ok = catalog_scan_next(&scan, &found, error);
        if (ok && found && has_int(&scan, CLASS_OID, oid)) {
            const char *relkind = text_at(&scan, CLASS_RELKIND);

            if (!relkind || strcmp(relkind, kind) != 0) {
                ok = corrupt(error, "an oid has the wrong relkind");
                break;
            }
            *name = copy_string(text_at(&scan, CLASS_RELNAME));
            if (!*name) {
                ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            }
        }
    }
    catalog_scan_end(&scan);
    if (ok && !*name) {
        return corrupt(error, "an index or sequence isn't in pg_class");
    }
    return ok;
}

static void init_tree(const Table *table, TreeIndex *index) {
    index->tree.pool = table->pool;
    index->tree.oid = index->oid;
    index->tree.name = index->name;
    index->tree.width = index->columns.count;
    for (size_t c = 0; c < index->columns.count; c++) {
        index->tree.types[c] = table->columns[index->columns.positions[c]].type;
    }
}

static int compare_indexes(const void *a, const void *b) {
    const TreeIndex *x = a;
    const TreeIndex *y = b;

    if (x->unique != y->unique) {
        return y->unique - x->unique;  // Keys' first.
    }
    return (x->oid > y->oid) - (x->oid < y->oid);
}

static int load_indexes(Database *db, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_INDEX, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found) {
            break;
        }

        Table *table = table_by_oid(db, int_at(&scan, IND_INDRELID));
        long long oid = int_at(&scan, IND_INDEXRELID);
        const char *key = text_at(&scan, IND_KEY);

        if (!table || table->catalogue || !key || oid < FIRST_USER_OID ||
            oid > UINT32_MAX ||
            table->index_count == MAX_KEYS + MAX_INDEXES) {
            ok = corrupt(error, "a pg_index row is malformed");
            break;
        }

        TreeIndex *index = &table->indexes[table->index_count];
        memset(index, 0, sizeof(*index));
        index->oid = (Oid)oid;
        index->unique = int_at(&scan, IND_UNIQUE) == 1;

        // find_class_name scans pg_class, so this scan's row is copied first.
        char *key_text = copy_string(key);
        if (!key_text) {
            ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            break;
        }
        ok = parse_columns(key_text, table->column_count, &index->columns,
                           error) &&
             find_class_name(db, oid, &index->name, "i", error);
        free(key_text);
        if (ok) {
            table->index_count++;
        }
    }
    catalog_scan_end(&scan);

    for (size_t t = 0; ok && t < db->count; t++) {
        Table *table = &db->tables[t];

        qsort(table->indexes, table->index_count, sizeof(TreeIndex),
              compare_indexes);
        for (size_t i = 0; i < table->index_count; i++) {
            init_tree(table, &table->indexes[i]);
        }
    }
    return ok;
}

static int load_constraints(Database *db, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_CONSTRAINT, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found) {
            break;
        }

        Table *table = table_by_oid(db, int_at(&scan, CON_RELID));
        const char *type = text_at(&scan, CON_TYPE);
        const char *key = text_at(&scan, CON_KEY);
        long long index_oid = int_at(&scan, CON_INDID);
        size_t index = 0;

        if (!table || !type || !key ||
            (strcmp(type, "p") != 0 && strcmp(type, "u") != 0) ||
            table->constraint_count == MAX_KEYS) {
            ok = corrupt(error, "a pg_constraint row is malformed");
            break;
        }
        while (index < table->index_count &&
               (long long)table->indexes[index].oid != index_oid) {
            index++;
        }
        if (index == table->index_count) {
            ok = corrupt(error, "a key has no index");
            break;
        }

        Constraint *constraint = &table->constraints[table->constraint_count];
        constraint->kind = strcmp(type, "p") == 0 ? CONSTRAINT_PRIMARY_KEY
                                                  : CONSTRAINT_UNIQUE;
        constraint->index = index;
        ok = parse_columns(key, table->column_count, &constraint->columns,
                           error);
        table->constraint_count += ok;
    }
    catalog_scan_end(&scan);
    return ok;
}

static int compare_constraints(const void *a, const void *b) {
    const Constraint *x = a;
    const Constraint *y = b;

    return (x->index > y->index) - (x->index < y->index);
}

static int read_sequence(BufferPool *pool, Oid sequence, long long *value,
                         Error *error) {
    Value values[1];
    ItemPointer row = { 0, 0 };

    if (!heap_fetch(pool, sequence, row, sequence_types, 1, values, error)) {
        return 0;
    }
    if (values[0].type != TYPE_INT || values[0].as.integer < 0) {
        return corrupt(error, "a sequence's value is malformed");
    }
    *value = values[0].as.integer;
    return 1;
}

static int load_sequences(Database *db, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_DEPEND, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found) {
            break;
        }

        Table *table = table_by_oid(db, int_at(&scan, DEP_REFOBJID));
        long long oid = int_at(&scan, DEP_OBJID);
        size_t column;

        if (!table || !table_autoincrement_column(table, &column) ||
            !has_int(&scan, DEP_REFOBJSUBID, (long long)column + 1) ||
            oid < FIRST_USER_OID || oid > UINT32_MAX || table->sequence) {
            ok = corrupt(error, "a pg_depend row is malformed");
            break;
        }
        table->sequence = (Oid)oid;
    }
    catalog_scan_end(&scan);

    for (size_t t = 0; ok && t < db->count; t++) {
        Table *table = &db->tables[t];

        if (table->autoincrement && !table->sequence) {
            return corrupt(error, "an AUTOINCREMENT table has no sequence");
        }
        if (table->sequence) {
            ok = find_class_name(db, table->sequence, &table->sequence_name,
                                 "S", error) &&
                 read_sequence(&db->pool, table->sequence, &table->last_id,
                               error);
        }
    }
    return ok;
}

// A list of values of the column's type into out, at most max.
static int parse_values(const char *text, DataType type, size_t max,
                        Value *out, size_t *count, Error *error) {
    Elements elements;

    *count = 0;
    if (!text || !parse_list(text, max, &elements, error)) {
        return text ? 0 : corrupt(error, "a statistic is missing");
    }
    for (size_t i = 0; i < elements.count; i++) {
        if (!parse_element(elements.items[i], type, &out[i], error)) {
            values_free(out, i);
            free_elements(&elements);
            return 0;
        }
    }
    *count = elements.count;
    free_elements(&elements);
    return 1;
}

static int parse_doubles(const char *text, size_t max, double *out,
                         size_t *count, Error *error) {
    Elements elements;
    int ok = 1;

    if (!text || !parse_list(text, max, &elements, error)) {
        return text ? 0 : corrupt(error, "a statistic is missing");
    }
    for (size_t i = 0; i < elements.count && ok; i++) {
        ok = parse_double(elements.items[i], &out[i]);
    }
    *count = elements.count;
    free_elements(&elements);
    return ok || corrupt(error, "a fraction is malformed");
}

static int load_column_stats(const CatalogScan *scan, DataType type,
                             ColumnStats *stats, Error *error) {
    const char *null_fraction = text_at(scan, STA_NULLFRAC);
    const char *distinct = text_at(scan, STA_DISTINCT);
    size_t fractions;

    if (!null_fraction || !distinct ||
        !parse_double(null_fraction, &stats->null_fraction) ||
        !parse_double(distinct, &stats->distinct)) {
        return corrupt(error, "a statistic is malformed");
    }
    if (!parse_values(text_at(scan, STA_MCV), type, MAX_COMMON_VALUES,
                      stats->common, &stats->common_count, error)) {
        return 0;
    }
    int ok = parse_doubles(text_at(scan, STA_MCVFREQS), MAX_COMMON_VALUES,
                           stats->common_fraction, &fractions, error);

    if (ok && fractions != stats->common_count) {
        ok = corrupt(error, "common values and fractions differ");
    }
    if (!ok) {
        values_free(stats->common, stats->common_count);
        stats->common_count = 0;
        return 0;
    }
    if (!parse_values(text_at(scan, STA_HISTOGRAM), type,
                      HISTOGRAM_BUCKETS + 1, stats->histogram,
                      &stats->histogram_count, error)) {
        values_free(stats->common, stats->common_count);
        stats->common_count = 0;
        return 0;
    }
    return 1;
}

// A table has statistics for every column or none.
static int load_stats(Database *db, Error *error) {
    CatalogScan scan;
    int found = 1;
    int ok = catalog_scan_begin(db, PG_STATISTIC, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found) {
            break;
        }

        Table *table = table_by_oid(db, int_at(&scan, STA_RELID));
        long long number = int_at(&scan, STA_ATTNUM);

        if (!table || table->catalogue || number < 1 ||
            (size_t)number > table->column_count) {
            ok = corrupt(error, "a pg_statistic row is malformed");
            break;
        }
        if (!table->stats) {
            table->stats = calloc(table->column_count, sizeof(ColumnStats));
            if (!table->stats) {
                ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
                break;
            }
            // distinct is never below 0, so -1 marks a column not yet read.
            for (size_t c = 0; c < table->column_count; c++) {
                table->stats[c].distinct = -1;
            }
        }

        ColumnStats *stats = &table->stats[number - 1];
        if (stats->distinct != -1) {
            ok = corrupt(error, "a column's statistics are listed twice");
            break;
        }
        ok = load_column_stats(&scan, table->columns[number - 1].type, stats,
                               error);
    }
    catalog_scan_end(&scan);

    for (size_t t = 0; ok && t < db->count; t++) {
        for (size_t c = 0; db->tables[t].stats &&
                           c < db->tables[t].column_count; c++) {
            if (db->tables[t].stats[c].distinct == -1) {
                return corrupt(error, "a column is missing its statistics");
            }
        }
    }
    return ok;
}

// The keys' columns match their indexes', each autoincrement table's
// identity column is its whole primary key, and names are unique.
static int check_schema(Database *db, Error *error) {
    for (size_t t = 0; t < db->count; t++) {
        Table *table = &db->tables[t];
        size_t keys = 0;
        size_t column;

        for (size_t i = 0; i < table->index_count; i++) {
            keys += table->indexes[i].unique;
        }
        if (keys != table->constraint_count ||
            table->index_count - keys > MAX_INDEXES) {
            return corrupt(error, "a table's keys don't match its indexes");
        }
        for (size_t c = 0; c < table->constraint_count; c++) {
            const Constraint *constraint = &table->constraints[c];
            const TreeIndex *index = &table->indexes[constraint->index];

            if (!index->unique ||
                index->columns.count != constraint->columns.count ||
                memcmp(index->columns.positions,
                       constraint->columns.positions,
                       constraint->columns.count * sizeof(size_t)) != 0) {
                return corrupt(error, "a key doesn't match its index");
            }
        }
        if (table->autoincrement &&
            (!table_autoincrement_column(table, &column) ||
             table->columns[column].type != TYPE_INT)) {
            return corrupt(error, "an AUTOINCREMENT column isn't its key");
        }
    }
    return 1;
}

int database_reload(Database *db, Error *error) {
    catalog_free_tables(db);

    int ok = load_catalogues(db, error) && load_tables(db, error);

    if (ok) {
        qsort(db->tables, db->count, sizeof(Table), compare_tables);
    }
    ok = ok && load_columns(db, error) && load_indexes(db, error) &&
         load_constraints(db, error);

    for (size_t t = 0; ok && t < db->count; t++) {
        qsort(db->tables[t].constraints, db->tables[t].constraint_count,
              sizeof(Constraint), compare_constraints);
    }
    ok = ok && load_sequences(db, error) && load_stats(db, error) &&
         check_schema(db, error);

    if (!ok) {
        catalog_free_tables(db);
    }
    return ok;
}

// ---- Writing ----

int catalog_create_files(Database *db, Error *error) {
    for (size_t i = 0; i < CATALOGUE_COUNT; i++) {
        if (!relfile_create(&db->pool.files, catalogues[i].oid, error)) {
            return 0;
        }
    }
    return 1;
}

static int catalog_insert(Database *db, Oid catalogue, const Value *values,
                          Error *error) {
    ItemPointer row;

    return heap_insert(&db->pool, catalogue, values, find_def(catalogue)->count,
                       &row, error);
}

// Deletes every row whose column holds the INT n.
static int catalog_delete(Database *db, Oid catalogue, size_t column,
                          long long n, Error *error) {
    CatalogScan scan;
    ItemPointer *rows = NULL;
    size_t count = 0;
    size_t capacity = 0;
    int found = 1;
    int ok = catalog_scan_begin(db, catalogue, &scan, error);

    while (ok && found) {
        ok = catalog_scan_next(&scan, &found, error);
        if (!ok || !found || !has_int(&scan, column, n)) {
            continue;
        }
        if (count == capacity) {
            capacity = capacity == 0 ? 16 : capacity * 2;
            ItemPointer *grown = realloc(rows, capacity * sizeof(*rows));

            if (!grown) {
                ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
                break;
            }
            rows = grown;
        }
        rows[count++] = scan.row;
    }
    catalog_scan_end(&scan);

    for (size_t i = 0; ok && i < count; i++) {
        ok = heap_delete(&db->pool, catalogue, rows[i], error);
    }
    free(rows);
    return ok;
}

int catalog_write_reltuples(const Table *table, Error *error) {
    const CatalogDef *def = find_def(PG_CLASS);
    DataType types[CLASS_COLUMNS];
    Value values[CLASS_COLUMNS];
    ItemPointer moved;

    if (table->catalogue) {
        return 1;  // Counted when loaded instead.
    }
    def_types(def, types);
    if (!heap_fetch(table->pool, PG_CLASS, table->class_row, types,
                    def->count, values, error)) {
        return 0;
    }

    values[CLASS_RELTUPLES] = int_value((long long)table->row_count);

    // An INT's size never changes, so the row stays where it is.
    int ok = heap_update(table->pool, PG_CLASS, table->class_row, values,
                         def->count, &moved, error);
    values_free(values, def->count);
    assert(!ok || item_pointer_compare(&moved, &table->class_row) == 0);
    return ok;
}

int sequence_write(BufferPool *pool, Oid sequence, long long value,
                   Error *error) {
    Value values[1] = { int_value(value) };
    ItemPointer row = { 0, 0 };
    ItemPointer moved;

    return heap_update(pool, sequence, row, values, 1, &moved, error);
}

static int list_add(OidList *list, Oid oid, Error *error) {
    if (list->count == list->capacity) {
        size_t capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        Oid *oids = realloc(list->oids, capacity * sizeof(*oids));

        if (!oids) {
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        list->oids = oids;
        list->capacity = capacity;
    }
    list->oids[list->count++] = oid;
    return 1;
}

static Oid highest_oid(const Database *db) {
    Oid highest = FIRST_USER_OID - 1;
    const OidList *lists[] = { &db->created, &db->dropped };

    for (size_t t = 0; t < db->count; t++) {
        const Table *table = &db->tables[t];

        if (table->oid > highest) {
            highest = table->oid;
        }
        if (table->sequence > highest) {
            highest = table->sequence;
        }
        for (size_t i = 0; i < table->index_count; i++) {
            if (table->indexes[i].oid > highest) {
                highest = table->indexes[i].oid;
            }
        }
    }
    for (size_t l = 0; l < 2; l++) {
        for (size_t i = 0; i < lists[l]->count; i++) {
            if (lists[l]->oids[i] > highest) {
                highest = lists[l]->oids[i];
            }
        }
    }
    return highest;
}

// The highest oid in use plus one, past any file left behind, then its file,
// empty, to be deleted if the transaction rolls back. Files dropped or made in
// this transaction count as in use, so one isn't reused before COMMIT deletes
// it.
static int new_relation(Database *db, Oid *out, Error *error) {
    Oid oid = highest_oid(db) + 1;

    if (db->dir) {
        while (relfile_exists(&db->pool.files, oid)) {
            oid++;
        }
        if (!relfile_create(&db->pool.files, oid, error)) {
            return 0;
        }
    }
    if (!list_add(&db->created, oid, error)) {
        if (db->dir) {
            relfile_unlink(&db->pool.files, oid);
        }
        return 0;
    }
    *out = oid;
    return 1;
}

// Names given to relations in the statement so far, which pg_class won't
// list in the cache until it's read again.
typedef struct {
    char names[MAX_KEYS + 2][MAX_TOKEN_LENGTH];
    size_t count;
} NewNames;

static int name_taken(const Database *db, const NewNames *made,
                      const char *name) {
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
    for (i = 0; i < made->count; i++) {
        if (strcmp(made->names[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

// As Postgres's ChooseRelationName: first_second_label, with the longer of
// first and second cut short to fit, and a number after label if it's taken,
// counting from 1. second may be empty.
static void choose_name(const Database *db, NewNames *made, const char *first,
                        const char *second, const char *label) {
    char *out = made->names[made->count];
    size_t limit = MAX_TOKEN_LENGTH - 1;

    for (unsigned pass = 0;; pass++) {
        char suffix[32];
        size_t first_length = strlen(first);
        size_t second_length = strlen(second);

        if (pass == 0) {
            snprintf(suffix, sizeof(suffix), "%s", label);
        } else {
            snprintf(suffix, sizeof(suffix), "%s%u", label, pass);
        }

        size_t overhead = strlen(suffix) + 1 + (second_length > 0 ? 1 : 0);
        while (first_length + second_length + overhead > limit) {
            if (first_length > second_length) {
                first_length--;
            } else {
                second_length--;
            }
        }

        if (second_length > 0) {
            snprintf(out, MAX_TOKEN_LENGTH, "%.*s_%.*s_%s", (int)first_length,
                     first, (int)second_length, second, suffix);
        } else {
            snprintf(out, MAX_TOKEN_LENGTH, "%.*s_%s", (int)first_length,
                     first, suffix);
        }
        if (!name_taken(db, made, out)) {
            made->count++;
            return;
        }
    }
}

// A key's columns joined with '_', as Postgres's ChooseIndexNameAddition.
static void key_columns_name(const ColumnDef *columns, const ColumnList *key,
                             char *out, size_t size) {
    size_t length = 0;

    out[0] = '\0';
    for (size_t i = 0; i < key->count && length < size; i++) {
        int written = snprintf(out + length, size - length, "%s%s",
                               i > 0 ? "_" : "",
                               columns[key->positions[i]].name);
        length += written > 0 ? (size_t)written : 0;
    }
}

// "1 3" for indkey, or "{1,3}" for conkey.
static int columns_text(const ColumnList *columns, int braces, char *out,
                        size_t size) {
    TextBuilder text = { 0 };

    text_add(&text, "%s", braces ? "{" : "");
    for (size_t i = 0; i < columns->count; i++) {
        text_add(&text, "%s%zu", i > 0 ? (braces ? "," : " ") : "",
                 columns->positions[i] + 1);
    }
    text_add(&text, "%s", braces ? "}" : "");
    if (text.failed || text.length >= size) {
        free(text.data);
        return 0;
    }
    memcpy(out, text.data, text.length + 1);
    free(text.data);
    return 1;
}

static int add_class_row(Database *db, Oid oid, const char *name,
                         const char *kind, Error *error) {
    Value values[CLASS_COLUMNS] = {
        int_value(oid), text_value(name), text_value(kind), int_value(0),
    };
    return catalog_insert(db, PG_CLASS, values, error);
}

// Makes an index's file, tree and catalogue rows, and fills it from table's
// rows if there's a table yet.
static int make_index(Database *db, const Table *table, Oid table_oid,
                      const ColumnDef *columns, const char *name,
                      const ColumnList *key, int unique, int primary,
                      Oid *out, Error *error) {
    char indkey[MAX_COLUMNS * 4];
    TreeIndex index;
    Oid oid;

    if (!new_relation(db, &oid, error)) {
        return 0;
    }

    memset(&index, 0, sizeof(index));
    index.oid = oid;
    index.columns = *key;
    index.tree.pool = &db->pool;
    index.tree.oid = oid;
    index.tree.name = name;
    index.tree.width = key->count;
    for (size_t c = 0; c < key->count; c++) {
        index.tree.types[c] = columns[key->positions[c]].type;
    }

    Value values[IND_COLUMNS] = {
        int_value(oid), int_value(table_oid), int_value(unique),
        int_value(primary), text_value(indkey),
    };

    if (!columns_text(key, 0, indkey, sizeof(indkey)) ||
        !btree_create(&index.tree, error) ||
        !add_class_row(db, oid, name, "i", error) ||
        !catalog_insert(db, PG_INDEX, values, error)) {
        return 0;
    }

    if (table) {
        TableScan scan;
        int found = 1;

        if (!table_scan_begin(table, &scan, error)) {
            return 0;
        }
        while (found) {
            ItemPointer address;
            Row row;
            Value entry[MAX_COLUMNS];

            if (!table_scan_next(&scan, &found, &address, error)) {
                return 0;
            }
            if (!found) {
                break;
            }
            if (!table_fetch_row(table, address, &row, error)) {
                return 0;
            }
            for (size_t c = 0; c < key->count; c++) {
                entry[c] = row.values[key->positions[c]];
            }

            int ok = btree_insert(&index.tree, entry, address, error);
            row_free(&row);
            if (!ok) {
                return 0;
            }
        }
    }

    *out = oid;
    return 1;
}

static int make_sequence(Database *db, Oid table, const char *name,
                         size_t column, Error *error) {
    Value initial[1] = { int_value(0) };
    ItemPointer row;
    Oid oid;

    if (!new_relation(db, &oid, error)) {
        return 0;
    }

    Value depend[DEP_COLUMNS] = {
        int_value(oid), int_value(table), int_value((long long)column + 1),
        text_value("i"),
    };

    return heap_insert(&db->pool, oid, initial, 1, &row, error) &&
           add_class_row(db, oid, name, "S", error) &&
           catalog_insert(db, PG_DEPEND, depend, error);
}

int database_create_table(Database *db, const char *name,
                          const ColumnDef *columns, size_t column_count,
                          const KeySpec *keys, size_t key_count,
                          int autoincrement, Error *error) {
    NewNames made = { .count = 0 };
    Oid oid;

    if (!new_relation(db, &oid, error) ||
        !add_class_row(db, oid, name, "r", error)) {
        return 0;
    }

    // A PRIMARY KEY's columns are NOT NULL, as NULL can't pick out a row.
    int not_null[MAX_COLUMNS];
    for (size_t c = 0; c < column_count; c++) {
        not_null[c] = columns[c].not_null;
    }
    for (size_t k = 0; k < key_count; k++) {
        for (size_t i = 0; keys[k].kind == CONSTRAINT_PRIMARY_KEY &&
                           i < keys[k].columns.count; i++) {
            not_null[keys[k].columns.positions[i]] = 1;
        }
    }

    size_t id_column = 0;
    for (size_t k = 0; autoincrement && k < key_count; k++) {
        if (keys[k].kind == CONSTRAINT_PRIMARY_KEY) {
            id_column = keys[k].columns.positions[0];
        }
    }

    for (size_t c = 0; c < column_count; c++) {
        int identity = autoincrement && c == id_column;
        Value values[ATT_COLUMNS] = {
            int_value(oid), int_value((long long)c + 1),
            text_value(columns[c].name),
            text_value(data_type_name(columns[c].type)),
            int_value(not_null[c]),
            identity ? text_value("d") : null_value(),
        };

        if (!catalog_insert(db, PG_ATTRIBUTE, values, error)) {
            return 0;
        }
    }

    for (size_t k = 0; k < key_count; k++) {
        const KeySpec *key = &keys[k];
        int primary = key->kind == CONSTRAINT_PRIMARY_KEY;
        char joined[MAX_TOKEN_LENGTH * 2];
        char conkey[MAX_COLUMNS * 4];
        Oid index;

        key_columns_name(columns, &key->columns, joined, sizeof(joined));
        choose_name(db, &made, name, primary ? "" : joined,
                    primary ? "pkey" : "key");

        const char *index_name = made.names[made.count - 1];
        Value values[CON_COLUMNS] = {
            text_value(index_name), text_value(primary ? "p" : "u"),
            int_value(oid), int_value(0), text_value(conkey),
        };

        if (!columns_text(&key->columns, 1, conkey, sizeof(conkey)) ||
            !make_index(db, NULL, oid, columns, index_name, &key->columns, 1,
                        primary, &index, error)) {
            return 0;
        }
        values[CON_INDID] = int_value(index);
        if (!catalog_insert(db, PG_CONSTRAINT, values, error)) {
            return 0;
        }
    }

    if (autoincrement) {
        choose_name(db, &made, name, columns[id_column].name, "seq");
        if (!make_sequence(db, oid, made.names[made.count - 1], id_column,
                           error)) {
            return 0;
        }
    }

    return database_reload(db, error);
}

// Its files go at COMMIT; until then they're listed as dropped.
static int drop_relation(Database *db, Oid oid, Error *error) {
    return catalog_delete(db, PG_CLASS, CLASS_OID, oid, error) &&
           list_add(&db->dropped, oid, error);
}

int database_drop_table(Database *db, Table *table, Error *error) {
    Oid oid = table->oid;

    for (size_t i = 0; i < table->index_count; i++) {
        if (!drop_relation(db, table->indexes[i].oid, error)) {
            return 0;
        }
    }
    if (table->sequence && !drop_relation(db, table->sequence, error)) {
        return 0;
    }

    return drop_relation(db, oid, error) &&
           catalog_delete(db, PG_ATTRIBUTE, ATT_RELID, oid, error) &&
           catalog_delete(db, PG_INDEX, IND_INDRELID, oid, error) &&
           catalog_delete(db, PG_CONSTRAINT, CON_RELID, oid, error) &&
           catalog_delete(db, PG_DEPEND, DEP_REFOBJID, oid, error) &&
           catalog_delete(db, PG_STATISTIC, STA_RELID, oid, error) &&
           database_reload(db, error);
}

int database_create_index(Database *db, Table *table, const char *name,
                          const ColumnList *columns, Error *error) {
    ColumnDef defs[MAX_COLUMNS];
    Oid index;

    // make_index wants the columns as CREATE TABLE gives them.
    for (size_t c = 0; c < table->column_count; c++) {
        copy_text(defs[c].name, sizeof(defs[c].name), table->columns[c].name);
        defs[c].type = table->columns[c].type;
        defs[c].not_null = table->columns[c].not_null;
    }

    return make_index(db, table, table->oid, defs, name, columns, 0, 0,
                      &index, error) &&
           database_reload(db, error);
}

int database_drop_index(Database *db, Table *table, size_t index,
                        Error *error) {
    Oid oid = table->indexes[index].oid;

    assert(!table->indexes[index].unique);
    return drop_relation(db, oid, error) &&
           catalog_delete(db, PG_INDEX, IND_INDEXRELID, oid, error) &&
           database_reload(db, error);
}

static int add_stats_row(Database *db, Oid table, size_t column,
                         const ColumnStats *stats, Error *error) {
    TextBuilder text[5] = { { 0 } };
    int ok = 1;

    text_add(&text[0], "%.17g", stats->null_fraction);
    text_add(&text[1], "%.17g", stats->distinct);
    add_value_list(&text[2], stats->common, stats->common_count);
    add_double_list(&text[3], stats->common_fraction, stats->common_count);
    add_value_list(&text[4], stats->histogram, stats->histogram_count);

    for (size_t i = 0; i < 5; i++) {
        ok = ok && !text[i].failed;
    }
    if (!ok) {
        ok = fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    } else {
        Value values[STA_COLUMNS] = {
            int_value(table), int_value((long long)column + 1),
            text_value(text[0].data), text_value(text[1].data),
            text_value(text[2].data), text_value(text[3].data),
            text_value(text[4].data),
        };
        ok = catalog_insert(db, PG_STATISTIC, values, error);
    }

    for (size_t i = 0; i < 5; i++) {
        free(text[i].data);
    }
    return ok;
}

int database_set_stats(Database *db, Table *const *tables,
                       ColumnStats **stats, size_t count, Error *error) {
    int ok = 1;

    for (size_t t = 0; t < count && ok; t++) {
        ok = catalog_delete(db, PG_STATISTIC, STA_RELID, tables[t]->oid,
                            error);
        for (size_t c = 0; c < tables[t]->column_count && ok; c++) {
            ok = add_stats_row(db, tables[t]->oid, c, &stats[t][c], error);
        }
    }

    // What's in pg_statistic now is read back, so these copies go.
    for (size_t t = 0; t < count; t++) {
        stats_free(stats[t], tables[t]->column_count);
    }
    return ok && database_reload(db, error);
}

// ---- Transactions ----

// Without a directory the pages are all there is, so they stay.
static void unlink_listed(Database *db, OidList *list) {
    for (size_t i = 0; db->dir && i < list->count; i++) {
        pool_forget(&db->pool, list->oids[i]);
        relfile_unlink(&db->pool.files, list->oids[i]);
    }
    list->count = 0;
}

int database_commit(Database *db, Error *error) {
    int wrote_any;

    // A dropped relation's pages aren't written, as its files are going.
    for (size_t i = 0; i < db->dropped.count; i++) {
        pool_forget(&db->pool, db->dropped.oids[i]);
    }
    if (!pool_flush(&db->pool, &wrote_any, error)) {
        db->commit_partly_written |= wrote_any;
        return 0;
    }

    unlink_listed(db, &db->dropped);
    db->created.count = 0;
    db->commit_partly_written = 0;
    db->unsaved = 0;
    return 1;
}

int database_rollback(Database *db, Error *error) {
    pool_discard_changes(&db->pool);
    unlink_listed(db, &db->created);
    db->dropped.count = 0;
    return database_reload(db, error);
}

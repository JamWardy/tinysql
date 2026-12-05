#ifndef TINYSQL_STORAGE_CATALOG_H
#define TINYSQL_STORAGE_CATALOG_H

// The catalogue tables, shared by storage's files and included nowhere else.
// Each has Postgres's name and number, which also names its file.

#include "error.h"
#include "storage/table.h"

#define PG_ATTRIBUTE 1249
#define PG_CLASS 1259
#define PG_CONSTRAINT 2606
#define PG_DEPEND 2608
#define PG_INDEX 2610
#define PG_STATISTIC 2619

#define CATALOGUE_COUNT 6

// Postgres's FirstNormalObjectId: the first oid of anything not built in.
#define FIRST_USER_OID 16384

// Makes each catalogue table's file, empty, in a new database's directory.
int catalog_create_files(Database *db, Error *error);

// Frees the schema read from the catalogue.
void catalog_free_tables(Database *db);

// Writes table's row_count to its row in pg_class.
int catalog_write_reltuples(const Table *table, Error *error);

// Writes a sequence's one value.
int sequence_write(BufferPool *pool, Oid sequence, long long value,
                   Error *error);

#endif

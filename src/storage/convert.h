#ifndef TINYSQL_STORAGE_CONVERT_H
#define TINYSQL_STORAGE_CONVERT_H

#include <stddef.h>

#include "error.h"

// Copies the database in path, a file in TinySQL's older single-file format,
// file format versions 1 to 8, into a new database in dir, which must be
// missing or empty. The old file is only read. pool_pages is the buffer pool's
// size; rows are written out as they go, so the file may be bigger.
int database_convert(const char *path, const char *dir, size_t pool_pages,
                     Error *error);

#endif

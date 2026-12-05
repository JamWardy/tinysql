#ifndef TINYSQL_STORAGE_TUPLE_H
#define TINYSQL_STORAGE_TUPLE_H

// Values as bytes, for a row in a table's page or a key in an index's:
//
//   null bitmap   a bit per value, rounded up to whole bytes; bit i
//                 (bitmap[i / 8] & (1 << (i % 8))) set means value i is NULL,
//                 which then has no bytes of its own
//   per value     INT as u64 (two's complement), TEXT as u32 byte count then
//                 the bytes, with no '\0'
//
// The types come from the table's or index's columns, not the bytes.

#include <stddef.h>

#include "error.h"
#include "value.h"

size_t tuple_size(const Value *values, size_t count);

// out has room for tuple_size bytes.
void tuple_encode(const Value *values, size_t count, unsigned char *out);

// Checks the bytes, as pages are untrusted. Fills out with values it owns: free
// them with values_free.
int tuple_decode(const unsigned char *in, size_t length, const DataType *types,
                 size_t count, Value *out, Error *error);

#endif

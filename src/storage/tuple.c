#include "tuple.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "storage/page.h"

int item_pointer_compare(const ItemPointer *a, const ItemPointer *b) {
    if (a->page != b->page) {
        return a->page < b->page ? -1 : 1;
    }
    return (a->slot > b->slot) - (a->slot < b->slot);
}

static size_t bitmap_size(size_t count) {
    return (count + 7) / 8;
}

size_t tuple_size(const Value *values, size_t count) {
    size_t size = bitmap_size(count);

    for (size_t i = 0; i < count; i++) {
        switch (values[i].type) {
            case TYPE_INT:
                size += 8;
                break;
            case TYPE_TEXT:
                size += 4 + strlen(values[i].as.text);
                break;
            case TYPE_NULL:
                break;
            case TYPE_BOOL:
                assert(0 && "no column is BOOL");
                break;
        }
    }
    return size;
}

void tuple_encode(const Value *values, size_t count, unsigned char *out) {
    unsigned char *p = out + bitmap_size(count);

    memset(out, 0, bitmap_size(count));
    for (size_t i = 0; i < count; i++) {
        switch (values[i].type) {
            case TYPE_NULL:
                out[i / 8] |= (unsigned char)(1 << (i % 8));
                break;
            case TYPE_INT:
                put_u64(p, (uint64_t)values[i].as.integer);
                p += 8;
                break;
            case TYPE_TEXT: {
                size_t length = strlen(values[i].as.text);

                put_u32(p, (uint32_t)length);
                memcpy(p + 4, values[i].as.text, length);
                p += 4 + length;
                break;
            }
            case TYPE_BOOL:
                assert(0 && "no column is BOOL");
                break;
        }
    }
}

static int corrupt(Value *out, size_t decoded, Error *error) {
    values_free(out, decoded);
    return fail(error, ERROR_DATA_CORRUPTED, "a stored row is damaged");
}

int tuple_decode(const unsigned char *in, size_t length, const DataType *types,
                 size_t count, Value *out, Error *error) {
    size_t at = bitmap_size(count);

    if (length < at) {
        return corrupt(out, 0, error);
    }

    for (size_t i = 0; i < count; i++) {
        if (in[i / 8] & (1 << (i % 8))) {
            out[i].type = TYPE_NULL;
            continue;
        }

        switch (types[i]) {
            case TYPE_INT:
                if (length - at < 8) {
                    return corrupt(out, i, error);
                }
                out[i].type = TYPE_INT;
                out[i].as.integer = (long long)get_u64(in + at);
                at += 8;
                break;
            case TYPE_TEXT: {
                if (length - at < 4) {
                    return corrupt(out, i, error);
                }
                size_t size = get_u32(in + at);
                at += 4;
                if (length - at < size) {
                    return corrupt(out, i, error);
                }

                char *text = malloc(size + 1);
                if (!text) {
                    values_free(out, i);
                    return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
                }
                memcpy(text, in + at, size);
                text[size] = '\0';
                if (strlen(text) != size) {
                    free(text);
                    return corrupt(out, i, error);  // A '\0' inside.
                }
                out[i].type = TYPE_TEXT;
                out[i].as.text = text;
                at += size;
                break;
            }
            case TYPE_NULL:
            case TYPE_BOOL:
                return corrupt(out, i, error);
        }
    }
    return 1;
}

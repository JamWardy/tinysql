#ifndef TINYSQL_STORAGE_PAGE_H
#define TINYSQL_STORAGE_PAGE_H

// What every file of pages shares: the page size, how relations are named, and
// reading and writing integers in a page. Integers are little-endian, written a
// byte at a time, so the files are the same on every machine.

#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 8192

// Names a table, index or sequence, and its files. Postgres's oid.
typedef uint32_t Oid;

// Where a row is: Postgres's ctid. Slots count from 0.
typedef struct {
    uint32_t page;
    uint16_t slot;
} ItemPointer;

int item_pointer_compare(const ItemPointer *a, const ItemPointer *b);

static inline uint16_t get_u16(const unsigned char *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t get_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t get_u64(const unsigned char *p) {
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static inline void put_u16(unsigned char *p, uint16_t n) {
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}

static inline void put_u32(unsigned char *p, uint32_t n) {
    for (int i = 0; i < 4; i++) {
        p[i] = (unsigned char)(n >> (8 * i));
    }
}

static inline void put_u64(unsigned char *p, uint64_t n) {
    put_u32(p, (uint32_t)n);
    put_u32(p + 4, (uint32_t)(n >> 32));
}

#endif

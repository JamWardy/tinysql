#ifndef TINYSQL_STORAGE_BUFPOOL_H
#define TINYSQL_STORAGE_BUFPOOL_H

// The buffer pool: a fixed number of pages held in memory, as Postgres's shared
// buffers are. A page is read into a free buffer, or else into one evicted by
// clock sweep. A changed page is never evicted: it stays until pool_flush
// writes it, or pool_discard_changes throws it away, which is what COMMIT and
// ROLLBACK need. Without a directory there are no files, so no page is ever
// evicted, and the pool holds the whole database.

#include <stddef.h>
#include <stdint.h>

#include "error.h"
#include "storage/page.h"
#include "storage/relfile.h"

// Postgres's BM_MAX_USAGE_COUNT.
#define MAX_USAGE_COUNT 5

// 128 MB of 8 KB pages, Postgres's default shared_buffers.
#define DEFAULT_POOL_PAGES 16384

typedef size_t BufferId;

#define NO_BUFFER SIZE_MAX

typedef struct {
    RelFork rel;
    uint32_t page;
} PageTag;

typedef struct {
    PageTag tag;
    int valid;       // 0 for a free buffer.
    unsigned pins;   // Users now; a pinned page can't be evicted.
    unsigned usage;  // Recent uses, up to MAX_USAGE_COUNT.
    int dirty;
    size_t next;     // The next buffer in its hash chain, or NO_BUFFER.
} BufferDesc;

// How many pages a fork has, counting new pages only in the pool.
typedef struct {
    RelFork rel;
    uint32_t pages;
} ForkSize;

typedef struct {
    RelFiles files;
    int has_files;  // 0 without a directory.

    size_t count;
    BufferDesc *descs;
    unsigned char *pages;  // count pages, one per buffer.
    size_t hand;           // Where the clock sweep goes on from.

    size_t *chains;        // A hash chain's first buffer, or NO_BUFFER.
    size_t chain_count;    // A power of two.

    ForkSize *sizes;
    size_t size_count;
    size_t size_capacity;
} BufferPool;

// The fewest pages a pool may have: 128 kB, Postgres's least shared_buffers.
#define MIN_POOL_PAGES 16

// Reads a --shared-buffers setting as Postgres reads shared_buffers: a bare
// number is pages, or one with B, kB, MB, GB or TB after it is bytes, rounded
// down to whole pages. Fails below MIN_POOL_PAGES.
int pool_parse_size(const char *text, size_t *pages, Error *error);

// dir is NULL for a database held only in memory. count is at least
// MIN_POOL_PAGES.
int pool_init(BufferPool *pool, const char *dir, size_t count, Error *error);

void pool_free(BufferPool *pool);

// Pins the page, reading it in if it isn't held. It must be before the end.
int pool_read(BufferPool *pool, RelFork rel, uint32_t page, BufferId *out,
              Error *error);

// Adds a page of zeros at the end of the fork, pinned and changed, and sets
// *page to its number.
int pool_extend(BufferPool *pool, RelFork rel, BufferId *out, uint32_t *page,
                Error *error);

// Valid while the buffer is pinned.
unsigned char *pool_page(const BufferPool *pool, BufferId buffer);

void pool_mark_dirty(BufferPool *pool, BufferId buffer);

// Unpins it.
void pool_release(BufferPool *pool, BufferId buffer);

int pool_page_count(BufferPool *pool, RelFork rel, uint32_t *count,
                    Error *error);

int pool_has_changes(const BufferPool *pool);

// Writes every changed page, each fork's in order, and sets *wrote_any if it
// wrote any before failing. Without files it only forgets they changed.
int pool_flush(BufferPool *pool, int *wrote_any, Error *error);

// Throws away every changed page, so the files' pages are read again. Without
// files there's nothing to go back to, so it does nothing.
void pool_discard_changes(BufferPool *pool);

// Throws away every page of the relation, changed or not, for when its files
// are deleted. None may be pinned.
void pool_forget(BufferPool *pool, Oid oid);

#endif

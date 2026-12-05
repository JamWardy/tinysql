#include "bufpool.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

int pool_parse_size(const char *text, size_t *pages, Error *error) {
    static const struct {
        const char *name;
        unsigned long long bytes;
    } units[] = {
        { "B", 1ULL }, { "kB", 1ULL << 10 }, { "MB", 1ULL << 20 },
        { "GB", 1ULL << 30 }, { "TB", 1ULL << 40 },
    };
    char *end;
    unsigned long long n;

    errno = 0;
    n = strtoull(text, &end, 10);
    if (errno != 0 || end == text || text[0] == '-') {
        return fail(error, ERROR_SYNTAX, "invalid --shared-buffers '%s'",
                    text);
    }
    while (*end == ' ') {
        end++;
    }

    unsigned long long count = n;
    if (*end != '\0') {
        size_t u = 0;

        while (u < sizeof(units) / sizeof(units[0]) &&
               strcmp(end, units[u].name) != 0) {
            u++;
        }
        if (u == sizeof(units) / sizeof(units[0])) {
            return fail(error, ERROR_SYNTAX,
                        "invalid unit in --shared-buffers '%s': use B, kB, "
                        "MB, GB or TB", text);
        }
        if (n > ULLONG_MAX / units[u].bytes) {
            return fail(error, ERROR_PROGRAM_LIMIT,
                        "--shared-buffers '%s' is too big", text);
        }
        count = n * units[u].bytes / PAGE_SIZE;
    }

    if (count < MIN_POOL_PAGES) {
        return fail(error, ERROR_PROGRAM_LIMIT,
                    "--shared-buffers '%s' is under 128kB", text);
    }
    if (count > SIZE_MAX / PAGE_SIZE) {
        return fail(error, ERROR_PROGRAM_LIMIT,
                    "--shared-buffers '%s' is too big", text);
    }
    *pages = (size_t)count;
    return 1;
}

int pool_init(BufferPool *pool, const char *dir, size_t count, Error *error) {
    assert(count >= MIN_POOL_PAGES);
    memset(pool, 0, sizeof(*pool));

    pool->chain_count = 1;
    while (pool->chain_count < count) {
        pool->chain_count *= 2;
    }

    pool->count = count;
    pool->descs = calloc(count, sizeof(*pool->descs));
    pool->pages = malloc(count * PAGE_SIZE);
    pool->chains = malloc(pool->chain_count * sizeof(*pool->chains));
    if (!pool->descs || !pool->pages || !pool->chains) {
        free(pool->descs);
        free(pool->pages);
        free(pool->chains);
        return fail(error, ERROR_OUT_OF_MEMORY,
                    "out of memory for a buffer pool of %zu pages", count);
    }
    for (size_t i = 0; i < pool->chain_count; i++) {
        pool->chains[i] = NO_BUFFER;
    }

    if (dir) {
        if (!relfiles_init(&pool->files, dir, error)) {
            free(pool->descs);
            free(pool->pages);
            free(pool->chains);
            return 0;
        }
        pool->has_files = 1;
    }
    return 1;
}

void pool_free(BufferPool *pool) {
    if (pool->has_files) {
        relfiles_free(&pool->files);
    }
    free(pool->descs);
    free(pool->pages);
    free(pool->chains);
    free(pool->sizes);
    memset(pool, 0, sizeof(*pool));
}

static int same_tag(PageTag a, PageTag b) {
    return a.rel.oid == b.rel.oid && a.rel.fork == b.rel.fork &&
           a.page == b.page;
}

static size_t chain_of(const BufferPool *pool, PageTag tag) {
    uint64_t h = ((uint64_t)tag.rel.oid * 2 + tag.rel.fork) *
                     0x9E3779B97F4A7C15ULL +
                 tag.page * 0xC2B2AE3D27D4EB4FULL;

    return (size_t)(h ^ (h >> 29)) & (pool->chain_count - 1);
}

static size_t find_buffer(const BufferPool *pool, PageTag tag) {
    size_t b = pool->chains[chain_of(pool, tag)];

    while (b != NO_BUFFER && !same_tag(pool->descs[b].tag, tag)) {
        b = pool->descs[b].next;
    }
    return b;
}

static void unchain(BufferPool *pool, size_t b) {
    size_t *link = &pool->chains[chain_of(pool, pool->descs[b].tag)];

    while (*link != b) {
        link = &pool->descs[*link].next;
    }
    *link = pool->descs[b].next;
}

static void invalidate(BufferPool *pool, size_t b) {
    unchain(pool, b);
    pool->descs[b].valid = 0;
    pool->descs[b].dirty = 0;
    pool->descs[b].usage = 0;
}

// A free buffer, or else one evicted by clock sweep: each pass over a buffer
// lowers its usage, and the first found at 0, unpinned and unchanged goes.
// After MAX_USAGE_COUNT + 1 whole turns every such buffer is at 0, so none
// is left if the loop ends.
static int find_victim(BufferPool *pool, size_t *out, Error *error) {
    size_t tries = (MAX_USAGE_COUNT + 1) * pool->count + 1;

    for (size_t i = 0; i < tries; i++) {
        size_t b = pool->hand;
        BufferDesc *desc = &pool->descs[b];

        pool->hand = (pool->hand + 1) % pool->count;

        if (!desc->valid) {
            *out = b;
            return 1;
        }
        if (desc->pins > 0 || desc->dirty || !pool->has_files) {
            continue;
        }
        if (desc->usage > 0) {
            desc->usage--;
            continue;
        }
        invalidate(pool, b);
        *out = b;
        return 1;
    }

    return fail(error, ERROR_PROGRAM_LIMIT,
                "the buffer pool's %zu pages are all in use or changed "
                "by this transaction", pool->count);
}

// Takes b, which find_victim gave, for tag.
static void claim(BufferPool *pool, size_t b, PageTag tag) {
    BufferDesc *desc = &pool->descs[b];
    size_t chain = chain_of(pool, tag);

    desc->tag = tag;
    desc->valid = 1;
    desc->pins = 1;
    desc->usage = 1;
    desc->dirty = 0;
    desc->next = pool->chains[chain];
    pool->chains[chain] = b;
}

static ForkSize *find_size(BufferPool *pool, RelFork rel) {
    for (size_t i = 0; i < pool->size_count; i++) {
        if (pool->sizes[i].rel.oid == rel.oid &&
            pool->sizes[i].rel.fork == rel.fork) {
            return &pool->sizes[i];
        }
    }
    return NULL;
}

// The fork's size, read from its files the first time.
static ForkSize *load_size(BufferPool *pool, RelFork rel, Error *error) {
    ForkSize *size = find_size(pool, rel);
    uint32_t pages = 0;

    if (size) {
        return size;
    }
    if (pool->has_files &&
        !relfile_page_count(&pool->files, rel, &pages, error)) {
        return NULL;
    }

    if (pool->size_count == pool->size_capacity) {
        size_t capacity = pool->size_capacity == 0 ? 16
                                                   : pool->size_capacity * 2;
        ForkSize *sizes = realloc(pool->sizes, capacity * sizeof(*sizes));

        if (!sizes) {
            fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
            return NULL;
        }
        pool->sizes = sizes;
        pool->size_capacity = capacity;
    }

    size = &pool->sizes[pool->size_count++];
    size->rel = rel;
    size->pages = pages;
    return size;
}

int pool_page_count(BufferPool *pool, RelFork rel, uint32_t *count,
                    Error *error) {
    ForkSize *size = load_size(pool, rel, error);

    if (!size) {
        return 0;
    }
    *count = size->pages;
    return 1;
}

int pool_read(BufferPool *pool, RelFork rel, uint32_t page, BufferId *out,
              Error *error) {
    PageTag tag = { rel, page };
    size_t b = find_buffer(pool, tag);
    uint32_t pages;

    if (b != NO_BUFFER) {
        BufferDesc *desc = &pool->descs[b];

        desc->pins++;
        if (desc->usage < MAX_USAGE_COUNT) {
            desc->usage++;
        }
        *out = b;
        return 1;
    }

    if (!pool_page_count(pool, rel, &pages, error)) {
        return 0;
    }
    if (page >= pages || !pool->has_files) {
        return fail(error, ERROR_DATA_CORRUPTED,
                    "page %lu of relation %lu is past its end",
                    (unsigned long)page, (unsigned long)rel.oid);
    }
    if (!find_victim(pool, &b, error)) {
        return 0;
    }
    if (!relfile_read(&pool->files, rel, page, pool->pages + b * PAGE_SIZE,
                      error)) {
        return 0;  // b stays free.
    }

    claim(pool, b, tag);
    *out = b;
    return 1;
}

int pool_extend(BufferPool *pool, RelFork rel, BufferId *out, uint32_t *page,
                Error *error) {
    ForkSize *size = load_size(pool, rel, error);
    size_t b;

    if (!size || !find_victim(pool, &b, error)) {
        return 0;
    }
    memset(pool->pages + b * PAGE_SIZE, 0, PAGE_SIZE);
    claim(pool, b, (PageTag){ rel, size->pages });
    pool->descs[b].dirty = 1;

    *page = size->pages++;
    *out = b;
    return 1;
}

unsigned char *pool_page(const BufferPool *pool, BufferId buffer) {
    assert(buffer < pool->count && pool->descs[buffer].pins > 0);
    return pool->pages + buffer * PAGE_SIZE;
}

void pool_mark_dirty(BufferPool *pool, BufferId buffer) {
    assert(pool->descs[buffer].pins > 0);
    pool->descs[buffer].dirty = 1;
}

void pool_release(BufferPool *pool, BufferId buffer) {
    assert(pool->descs[buffer].pins > 0);
    pool->descs[buffer].pins--;
}

int pool_has_changes(const BufferPool *pool) {
    for (size_t b = 0; b < pool->count; b++) {
        if (pool->descs[b].valid && pool->descs[b].dirty) {
            return 1;
        }
    }
    return 0;
}

static int compare_tags(const PageTag *a, const PageTag *b) {
    if (a->rel.oid != b->rel.oid) {
        return a->rel.oid < b->rel.oid ? -1 : 1;
    }
    if (a->rel.fork != b->rel.fork) {
        return a->rel.fork < b->rel.fork ? -1 : 1;
    }
    return (a->page > b->page) - (a->page < b->page);
}

// For qsort, which passes no context: the pool being flushed.
static const BufferPool *sorting_pool;

static int compare_buffers(const void *a, const void *b) {
    const BufferDesc *x = &sorting_pool->descs[*(const size_t *)a];
    const BufferDesc *y = &sorting_pool->descs[*(const size_t *)b];

    return compare_tags(&x->tag, &y->tag);
}

int pool_flush(BufferPool *pool, int *wrote_any, Error *error) {
    size_t *dirty = malloc(pool->count * sizeof(*dirty));
    size_t count = 0;

    *wrote_any = 0;
    if (!dirty) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    for (size_t b = 0; b < pool->count; b++) {
        if (pool->descs[b].valid && pool->descs[b].dirty) {
            dirty[count++] = b;
        }
    }

    // In order, so a fork's new pages extend its files one after another.
    sorting_pool = pool;
    qsort(dirty, count, sizeof(*dirty), compare_buffers);

    for (size_t i = 0; i < count; i++) {
        BufferDesc *desc = &pool->descs[dirty[i]];

        if (pool->has_files) {
            if (!relfile_write(&pool->files, desc->tag.rel, desc->tag.page,
                               pool->pages + dirty[i] * PAGE_SIZE, error)) {
                free(dirty);
                return 0;
            }
            *wrote_any = 1;
        }
        desc->dirty = 0;
    }

    free(dirty);
    return 1;
}

void pool_discard_changes(BufferPool *pool) {
    if (!pool->has_files) {
        return;
    }
    for (size_t b = 0; b < pool->count; b++) {
        if (pool->descs[b].valid && pool->descs[b].dirty) {
            assert(pool->descs[b].pins == 0);
            invalidate(pool, b);
        }
    }
    // New pages are gone, so each fork's size is read again.
    pool->size_count = 0;
}

void pool_forget(BufferPool *pool, Oid oid) {
    size_t kept = 0;

    for (size_t b = 0; b < pool->count; b++) {
        if (pool->descs[b].valid && pool->descs[b].tag.rel.oid == oid) {
            assert(pool->descs[b].pins == 0);
            invalidate(pool, b);
        }
    }
    for (size_t i = 0; i < pool->size_count; i++) {
        if (pool->sizes[i].rel.oid != oid) {
            pool->sizes[kept++] = pool->sizes[i];
        }
    }
    pool->size_count = kept;
}

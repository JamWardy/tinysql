// open, pread, pwrite and stat are POSIX, not C11, so glibc hides them under
// -std=c11 unless asked.
#define _DEFAULT_SOURCE

#include "relfile.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "text.h"

#define SEGMENT_BYTES ((off_t)SEGMENT_PAGES * PAGE_SIZE)

int relfiles_init(RelFiles *files, const char *dir, Error *error) {
    files->dir = copy_string(dir);
    files->open = NULL;
    files->count = 0;
    files->capacity = 0;
    if (!files->dir) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    return 1;
}

void relfiles_free(RelFiles *files) {
    for (size_t i = 0; i < files->count; i++) {
        close(files->open[i].fd);
    }
    free(files->open);
    free(files->dir);
    files->open = NULL;
    files->dir = NULL;
    files->count = 0;
    files->capacity = 0;
}

// Such as "dir/16384_fsm.2". Postgres leaves ".0" off the first segment.
static void segment_path(const RelFiles *files, RelFork rel, uint32_t segment,
                         char *out, size_t size) {
    const char *suffix = rel.fork == FORK_FSM ? "_fsm" : "";

    if (segment == 0) {
        snprintf(out, size, "%s/%lu%s", files->dir, (unsigned long)rel.oid,
                 suffix);
    } else {
        snprintf(out, size, "%s/%lu%s.%lu", files->dir,
                 (unsigned long)rel.oid, suffix, (unsigned long)segment);
    }
}

// Big enough for the directory plus any file name in it.
static size_t path_size(const RelFiles *files) {
    return strlen(files->dir) + 48;
}

static int same_rel(RelFork a, RelFork b) {
    return a.oid == b.oid && a.fork == b.fork;
}

// The segment's file, opened if it isn't already. With create, a missing file
// is made; without, *fd is -1 for one that doesn't exist.
static int open_segment(RelFiles *files, RelFork rel, uint32_t segment,
                        int create, int *fd, Error *error) {
    for (size_t i = 0; i < files->count; i++) {
        if (same_rel(files->open[i].rel, rel) &&
            files->open[i].segment == segment) {
            *fd = files->open[i].fd;
            return 1;
        }
    }

    if (files->count == files->capacity) {
        size_t capacity = files->capacity == 0 ? 16 : files->capacity * 2;
        OpenSegment *open = realloc(files->open, capacity * sizeof(*open));

        if (!open) {
            return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
        }
        files->open = open;
        files->capacity = capacity;
    }

    char *path = malloc(path_size(files));
    if (!path) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    segment_path(files, rel, segment, path, path_size(files));

    int opened = open(path, O_RDWR | (create ? O_CREAT : 0), 0644);
    if (opened < 0) {
        if (!create && errno == ENOENT) {
            free(path);
            *fd = -1;
            return 1;
        }
        fail(error, ERROR_IO, "cannot open '%s': %s", path, strerror(errno));
        free(path);
        return 0;
    }
    free(path);

    files->open[files->count++] = (OpenSegment){ rel, segment, opened };
    *fd = opened;
    return 1;
}

int relfile_create(RelFiles *files, Oid oid, Error *error) {
    char *path = malloc(path_size(files));

    if (!path) {
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    segment_path(files, (RelFork){ oid, FORK_MAIN }, 0, path,
                 path_size(files));

    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        fail(error, ERROR_IO, "cannot create '%s': %s", path,
             strerror(errno));
        free(path);
        return 0;
    }
    close(fd);
    free(path);
    return 1;
}

int relfile_exists(const RelFiles *files, Oid oid) {
    char *path = malloc(path_size(files));
    struct stat info;

    if (!path) {
        return 1;  // The caller then picks another oid, which is safe.
    }
    segment_path(files, (RelFork){ oid, FORK_MAIN }, 0, path,
                 path_size(files));

    int exists = stat(path, &info) == 0;
    free(path);
    return exists;
}

int relfile_page_count(RelFiles *files, RelFork rel, uint32_t *count,
                       Error *error) {
    *count = 0;

    // Every segment but the last is full.
    for (uint32_t segment = 0;; segment++) {
        struct stat info;
        int fd;

        if (!open_segment(files, rel, segment, 0, &fd, error)) {
            return 0;
        }
        if (fd < 0) {
            return 1;
        }
        if (fstat(fd, &info) != 0) {
            return fail(error, ERROR_IO, "cannot read the size of %lu: %s",
                        (unsigned long)rel.oid, strerror(errno));
        }

        // A partly written last page counts, so writing it again fixes it.
        *count += (uint32_t)((info.st_size + PAGE_SIZE - 1) / PAGE_SIZE);
        if (info.st_size < SEGMENT_BYTES) {
            return 1;
        }
    }
}

int relfile_read(RelFiles *files, RelFork rel, uint32_t page,
                 unsigned char *out, Error *error) {
    uint32_t segment = page / SEGMENT_PAGES;
    off_t offset = (off_t)(page % SEGMENT_PAGES) * PAGE_SIZE;
    size_t done = 0;
    int fd;

    if (!open_segment(files, rel, segment, 0, &fd, error)) {
        return 0;
    }
    if (fd < 0) {
        return fail(error, ERROR_DATA_CORRUPTED,
                    "page %lu of %lu is past its end", (unsigned long)page,
                    (unsigned long)rel.oid);
    }

    while (done < PAGE_SIZE) {
        ssize_t n = pread(fd, out + done, PAGE_SIZE - done,
                          offset + (off_t)done);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail(error, ERROR_IO, "cannot read page %lu of %lu: %s",
                        (unsigned long)page, (unsigned long)rel.oid,
                        strerror(errno));
        }
        if (n == 0) {
            memset(out + done, 0, PAGE_SIZE - done);
            break;
        }
        done += (size_t)n;
    }
    return 1;
}

int relfile_write(RelFiles *files, RelFork rel, uint32_t page,
                  const unsigned char *in, Error *error) {
    uint32_t segment = page / SEGMENT_PAGES;
    off_t offset = (off_t)(page % SEGMENT_PAGES) * PAGE_SIZE;
    size_t done = 0;
    int fd;

    if (!open_segment(files, rel, segment, 1, &fd, error)) {
        return 0;
    }

    while (done < PAGE_SIZE) {
        ssize_t n = pwrite(fd, in + done, PAGE_SIZE - done,
                           offset + (off_t)done);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return fail(error, ERROR_IO, "cannot write page %lu of %lu: %s",
                        (unsigned long)page, (unsigned long)rel.oid,
                        strerror(errno));
        }
        done += (size_t)n;
    }
    return 1;
}

void relfile_unlink(RelFiles *files, Oid oid) {
    char *path = malloc(path_size(files));
    size_t kept = 0;

    // Close its files first.
    for (size_t i = 0; i < files->count; i++) {
        if (files->open[i].rel.oid == oid) {
            close(files->open[i].fd);
        } else {
            files->open[kept++] = files->open[i];
        }
    }
    files->count = kept;

    if (!path) {
        return;  // The files stay, unused, which is harmless.
    }

    Fork forks[] = { FORK_MAIN, FORK_FSM };
    for (size_t f = 0; f < 2; f++) {
        for (uint32_t segment = 0;; segment++) {
            segment_path(files, (RelFork){ oid, forks[f] }, segment, path,
                         path_size(files));
            if (unlink(path) != 0) {
                break;
            }
        }
    }
    free(path);
}

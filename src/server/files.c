// opendir, mkdir and rmdir are POSIX, not C11, so glibc hides them under
// -std=c11 unless asked.
#define _DEFAULT_SOURCE

#include "files.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "text.h"

char *path_join(const char *dir, const char *name) {
    size_t size = strlen(dir) + strlen(name) + 2;
    char *path = malloc(size);

    if (path) {
        snprintf(path, size, "%s/%s", dir, name);
    }
    return path;
}

void file_names_free(FileNames *names) {
    for (size_t i = 0; i < names->count; i++) {
        free(names->names[i]);
    }
    free(names->names);
    names->names = NULL;
    names->count = 0;
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int dir_list(const char *dir, FileNames *out, Error *error) {
    DIR *opened = opendir(dir);
    struct dirent *entry;
    size_t capacity = 0;

    out->names = NULL;
    out->count = 0;
    if (!opened) {
        return fail(error, ERROR_IO, "cannot open '%s': %s", dir,
                    strerror(errno));
    }

    while ((entry = readdir(opened)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;  // ".", "..", and nothing TinySQL makes.
        }
        if (out->count == capacity) {
            capacity = capacity == 0 ? 32 : capacity * 2;
            char **names = realloc(out->names, capacity * sizeof(*names));

            if (!names) {
                break;
            }
            out->names = names;
        }
        out->names[out->count] = copy_string(entry->d_name);
        if (!out->names[out->count]) {
            break;
        }
        out->count++;
    }
    closedir(opened);

    if (entry != NULL) {
        file_names_free(out);
        return fail(error, ERROR_OUT_OF_MEMORY, "out of memory");
    }
    qsort(out->names, out->count, sizeof(char *), compare_names);
    return 1;
}

static int copy_file(const char *from, const char *to, Error *error) {
    FILE *in = fopen(from, "rb");
    FILE *out = in ? fopen(to, "wb") : NULL;
    unsigned char chunk[65536];
    size_t count;
    int failed = 0;

    if (!in || !out) {
        if (in) {
            fclose(in);
        }
        return fail(error, ERROR_IO, "cannot copy '%s': %s", from,
                    strerror(errno));
    }
    while (!failed && (count = fread(chunk, 1, sizeof(chunk), in)) > 0) {
        failed = fwrite(chunk, 1, count, out) != count;
    }
    failed |= ferror(in);
    fclose(in);
    failed |= fclose(out) != 0;

    if (failed) {
        return fail(error, ERROR_IO, "cannot copy '%s' to '%s'", from, to);
    }
    return 1;
}

int dir_copy(const char *from, const char *to, Error *error) {
    FileNames names;
    int ok;

    if (mkdir(to, 0755) != 0) {
        return fail(error, ERROR_IO, "cannot make '%s': %s", to,
                    strerror(errno));
    }
    if (!dir_list(from, &names, error)) {
        dir_remove(to);
        return 0;
    }

    ok = 1;
    for (size_t i = 0; i < names.count && ok; i++) {
        char *source = path_join(from, names.names[i]);
        char *target = path_join(to, names.names[i]);

        ok = source && target ? copy_file(source, target, error)
                              : fail(error, ERROR_OUT_OF_MEMORY,
                                     "out of memory");
        free(source);
        free(target);
    }
    file_names_free(&names);

    if (!ok) {
        dir_remove(to);
    }
    return ok;
}

void dir_remove(const char *dir) {
    FileNames names;
    Error ignored;

    if (dir_list(dir, &names, &ignored)) {
        for (size_t i = 0; i < names.count; i++) {
            char *path = path_join(dir, names.names[i]);

            if (path) {
                unlink(path);
            }
            free(path);
        }
        file_names_free(&names);
    }
    rmdir(dir);
}

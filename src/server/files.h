#ifndef TINYSQL_SERVER_FILES_H
#define TINYSQL_SERVER_FILES_H

// Whole directories of files, for sending a database to a replica. A database
// directory holds only files, so none of these goes into folders.

#include <stddef.h>

#include "error.h"

typedef struct {
    char **names;
    size_t count;
} FileNames;

// The names of the files in dir, sorted. Free them with file_names_free.
int dir_list(const char *dir, FileNames *out, Error *error);

void file_names_free(FileNames *names);

// Copies every file in from into to, which is made and must not exist.
int dir_copy(const char *from, const char *to, Error *error);

// Deletes dir and the files in it. A directory already gone is fine.
void dir_remove(const char *dir);

// dir + "/" + name, or NULL if memory ran out. The caller frees it.
char *path_join(const char *dir, const char *name);

#endif

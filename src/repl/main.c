#include <stdio.h>
#include <string.h>

#include "commands.h"
#include "input.h"
#include "print.h"
#include "storage/convert.h"
#include "tinysql.h"

static void run_statement(Database *db, const char *sql) {
    Error error;
    Result result;

    result_init(&result);

    // The REPL has no way to give values, so a `?` is an error here.
    if (!tinysql_run(db, sql, NULL, 0, &result, &error)) {
        printf("Error: %s\n", error.message);
        return;
    }

    print_result(&result);
    result_free(&result);
}

static int usage(const char *program) {
    fprintf(stderr,
            "Usage: %s [--shared-buffers SIZE] [database-directory]\n"
            "       %s [--shared-buffers SIZE] --convert old-file "
            "new-directory\n", program, program);
    return 1;
}

static int convert(const char *path, const char *dir, size_t pool_pages) {
    Error error;
    DatabaseLock lock;

    if (!database_lock(dir, &lock, &error)) {
        fprintf(stderr, "Error: %s\n", error.message);
        return 1;
    }

    int ok = database_convert(path, dir, pool_pages, &error);
    database_unlock(&lock);

    if (!ok) {
        fprintf(stderr, "Error: cannot convert '%s': %s\n", path,
                error.message);
        return 1;
    }
    printf("Converted '%s' into '%s'.\n", path, dir);
    return 0;
}

int main(int argc, char **argv) {
    char statement[MAX_STATEMENT];
    Error error;
    Database db;
    const char *dir = NULL;  // NULL: keep the database in memory only.
    size_t pool_pages = DEFAULT_POOL_PAGES;
    DatabaseLock lock;
    int arg = 1;

    if (arg + 1 < argc && strcmp(argv[arg], "--shared-buffers") == 0) {
        if (!pool_parse_size(argv[arg + 1], &pool_pages, &error)) {
            fprintf(stderr, "Error: %s\n", error.message);
            return 1;
        }
        arg += 2;
    }
    if (arg < argc && strcmp(argv[arg], "--convert") == 0) {
        return argc - arg == 3 ? convert(argv[arg + 1], argv[arg + 2],
                                         pool_pages)
                               : usage(argv[0]);
    }
    if (argc - arg > 1 || (arg < argc && argv[arg][0] == '-')) {
        return usage(argv[0]);
    }

    // Stop if the database can't be opened; carrying on with an empty one
    // would lose track of what's there.
    if (arg < argc) {
        dir = argv[arg];
        if (!database_lock(dir, &lock, &error)) {
            fprintf(stderr, "Error: %s\n", error.message);
            return 1;
        }
    }
    if (!database_open(&db, dir, pool_pages, &error)) {
        fprintf(stderr, "Error: cannot open '%s': %s\n",
                dir ? dir : "the database", error.message);
        return 1;
    }

    puts("TinySQL — experimental database");
    if (dir) {
        printf("Database: %s\n", dir);
    } else {
        puts("In-memory database; pass a directory to keep your data.");
    }
    puts("End each statement with ';'. Type .tables or .schema to see "
         "what's here, .exit to quit.");

    while (1) {
        ReadResult result = read_statement(statement, sizeof(statement));

        if (result == READ_END) {
            break;
        }
        if (result == READ_COMMAND && !run_command(&db, statement)) {
            break;  // .exit
        }
        if (result == READ_STATEMENT) {
            run_statement(&db, statement);
        }
    }

    database_close(&db);
    if (dir) {
        database_unlock(&lock);
    }
    return 0;
}

#ifndef TINYSQL_TINYSQL_H
#define TINYSQL_TINYSQL_H

// The one header a program using TinySQL as a library includes. A
// session looks like this:
//
//   Database db;
//   Result result;
//   Error error;
//
//   DatabaseLock lock;
//   if (!database_lock("shop.db", &lock, &error)) { ... }
//
//   if (!database_open(&db, "shop.db", DEFAULT_POOL_PAGES, &error)) { ... }
//
//   Value params[1] = { { .type = TYPE_INT, .as.integer = 5 } };
//
//   result_init(&result);
//   if (tinysql_run(&db, "SELECT * FROM users WHERE id = ?;", params, 1,
//                   &result, &error)) {
//       ... read result.names, result_value(&result, row, column) ...
//   }
//   result_free(&result);
//
//   database_close(&db);
//   database_unlock(&lock);
//
// TinySQL isn't safe to use from several threads at once: statements
// are parsed into one shared buffer.

#include <stddef.h>

#include "error.h"
#include "storage/bufpool.h"      // For DEFAULT_POOL_PAGES.
#include "storage/lock.h"         // For database_lock.
#include "result.h"
#include "storage/table.h"        // For Database and database_open.
#include "storage/transaction.h"  // For transaction_status.

// Runs one statement. result must be empty, as result_init leaves it, and the
// caller frees it with result_free. After a change, db's changed pages are
// written to its files, unless a transaction is open.
//
// params holds one value per `?`, in order: INT, TEXT ('\0'-terminated), BOOL
// or NULL. It's only read during the call.
//
// On failure result is left empty, and the statement changed nothing; in a
// transaction, the transaction has failed, as in Postgres. But if only saving
// failed, the error is ERROR_CHANGE_NOT_SAVED: the change stays in memory, and
// the next save that works saves it too.
int tinysql_run(Database *db, const char *sql, const Value *params,
                size_t param_count, Result *result, Error *error);

// As tinysql_run, but a statement that would change the database fails with
// ERROR_READ_ONLY before it runs, as on a replica. Transactions are allowed.
int tinysql_run_read_only(Database *db, const char *sql, const Value *params,
                          size_t param_count, Result *result, Error *error);

// Whether a statement of this type may change the database. A Result's type
// says what ran, with EXPLAIN as STMT_SELECT.
int tinysql_changes_database(StatementType type);

#endif

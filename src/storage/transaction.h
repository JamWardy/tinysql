#ifndef TINYSQL_TRANSACTION_H
#define TINYSQL_TRANSACTION_H

// When changes reach the files. Every statement runs in a transaction: one
// opened by BEGIN, or else its own, which commits as soon as the statement
// succeeds (autocommit). Changed pages wait in the buffer pool until COMMIT
// writes them, or ROLLBACK throws them away.

#include "error.h"
#include "storage/table.h"

// Saves a change made outside BEGIN. If saving fails, the change stays in the
// buffer pool and db is marked unsaved, for the next change or BEGIN to save.
int transaction_autocommit(Database *db, Error *error);

// Before a statement that changes something, or BEGIN: saves an earlier change
// that failed to save, failing if it still can't.
int transaction_save_unsaved(Database *db, Error *error);

// Fails without a directory, as ROLLBACK needs the files. Does nothing if a
// transaction is already open.
int transaction_begin(Database *db, Error *error);

// Sets *rolled_back if the transaction had failed, so COMMIT rolled it back
// instead, as in Postgres. If saving fails, the transaction stays open. Does
// nothing if none is.
int transaction_commit(Database *db, int *rolled_back, Error *error);

// Fails once a failed COMMIT has written some pages, as they can't be put
// back. Does nothing if no transaction is open.
int transaction_rollback(Database *db, Error *error);

// After a statement fails: in a transaction, it's failed, as in Postgres; else
// the statement's changes, if it made any, are thrown away.
void transaction_statement_failed(Database *db, int changed);

// The status a server's ready message gives, as Postgres's: 'I' idle, 'T' in
// a transaction, 'E' in one that failed.
char transaction_status(const Database *db);

#endif

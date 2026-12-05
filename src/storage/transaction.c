#include "transaction.h"

#include "error.h"

int transaction_autocommit(Database *db, Error *error) {
    Error reason;

    if (db->transaction != TRANSACTION_NONE) {
        return 1;
    }
    if (!database_commit(db, &reason)) {
        db->unsaved = 1;
        return fail(error, ERROR_CHANGE_NOT_SAVED,
                    "change kept in memory but not saved: %s",
                    reason.message);
    }
    return 1;
}

int transaction_save_unsaved(Database *db, Error *error) {
    Error reason;

    if (!db->unsaved || db->transaction != TRANSACTION_NONE) {
        return 1;
    }
    if (!database_commit(db, &reason)) {
        return fail(error, reason.code, "earlier changes aren't saved: %s",
                    reason.message);
    }
    return 1;
}

int transaction_begin(Database *db, Error *error) {
    if (db->transaction != TRANSACTION_NONE) {
        return 1;
    }
    // ROLLBACK goes back to the files' pages, so there must be files.
    if (!db->dir) {
        return fail(error, ERROR_INVALID_TRANSACTION_STATE,
                    "transactions need a database directory");
    }
    if (!transaction_save_unsaved(db, error)) {
        return 0;
    }
    db->transaction = TRANSACTION_OPEN;
    return 1;
}

static int roll_back(Database *db, Error *error) {
    Error reason;

    if (!database_rollback(db, &reason)) {
        return fail(error, reason.code, "cannot ROLLBACK: %s",
                    reason.message);
    }
    db->transaction = TRANSACTION_NONE;
    return 1;
}

int transaction_commit(Database *db, int *rolled_back, Error *error) {
    Error reason;

    *rolled_back = 0;
    switch (db->transaction) {
        case TRANSACTION_NONE:
            return 1;
        case TRANSACTION_FAILED:
            *rolled_back = 1;
            return roll_back(db, error);
        case TRANSACTION_OPEN:
            break;
    }

    if (!database_commit(db, &reason)) {
        return fail(error, reason.code, "cannot COMMIT: %s", reason.message);
    }
    db->transaction = TRANSACTION_NONE;
    return 1;
}

int transaction_rollback(Database *db, Error *error) {
    if (db->transaction == TRANSACTION_NONE) {
        return 1;
    }
    if (db->commit_partly_written) {
        return fail(error, ERROR_INVALID_TRANSACTION_STATE,
                    "cannot ROLLBACK: a failed COMMIT already wrote some "
                    "pages, so only COMMIT can be tried again");
    }
    return roll_back(db, error);
}

void transaction_statement_failed(Database *db, int changed) {
    Error ignored;

    switch (db->transaction) {
        case TRANSACTION_OPEN:
            db->transaction = TRANSACTION_FAILED;
            break;
        case TRANSACTION_FAILED:
            break;
        case TRANSACTION_NONE:
            // Earlier changes were saved before it ran, so only its own go.
            // If reading the schema again fails, the next statement will too.
            if (changed) {
                (void)database_rollback(db, &ignored);
            }
            break;
    }
}

char transaction_status(const Database *db) {
    switch (db->transaction) {
        case TRANSACTION_NONE:
            return 'I';
        case TRANSACTION_OPEN:
            return 'T';
        case TRANSACTION_FAILED:
            return 'E';
    }
    return 'I';
}

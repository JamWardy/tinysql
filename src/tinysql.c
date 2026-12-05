#include "tinysql.h"

#include "error.h"
#include "executor.h"
#include "parser.h"
#include "tokeniser.h"
#include "storage/transaction.h"

// Does what a statement needs from the files once it has run: BEGIN, COMMIT and
// ROLLBACK do their work here, as the executor never sees the files, and any
// other change is autocommitted.
static int finish(Database *db, StatementType type, Result *result,
                  Error *error) {
    int rolled_back;

    switch (type) {
        case STMT_BEGIN:
            return transaction_begin(db, error);
        case STMT_COMMIT:
            if (!transaction_commit(db, &rolled_back, error)) {
                return 0;
            }
            // A failed transaction's COMMIT rolls back, and says so, as
            // Postgres's does.
            if (rolled_back) {
                result->type = STMT_ROLLBACK;
            }
            return 1;
        case STMT_ROLLBACK:
            return transaction_rollback(db, error);
        case STMT_SELECT:
            return 1;
        case STMT_CREATE:
        case STMT_INSERT:
        case STMT_DELETE:
        case STMT_UPDATE:
        case STMT_DROP:
        case STMT_CREATE_INDEX:
        case STMT_DROP_INDEX:
        case STMT_ANALYZE:
            return transaction_autocommit(db, error);
    }

    return fail(error, ERROR_INTERNAL, "unknown statement type");
}

int tinysql_changes_database(StatementType type) {
    switch (type) {
        case STMT_SELECT:
        case STMT_BEGIN:
        case STMT_COMMIT:
        case STMT_ROLLBACK:
            return 0;
        case STMT_CREATE:
        case STMT_INSERT:
        case STMT_DELETE:
        case STMT_UPDATE:
        case STMT_DROP:
        case STMT_CREATE_INDEX:
        case STMT_DROP_INDEX:
        case STMT_ANALYZE:
            return 1;
    }
    return 1;
}

static int ends_transaction(StatementType type) {
    return type == STMT_COMMIT || type == STMT_ROLLBACK;
}

// Whether the statement may run in the transaction's state. As in Postgres,
// it's parsed first, so a syntax error is reported as one.
static int check_state(const Database *db, const Statement *stmt,
                       Error *error) {
    if (db->commit_partly_written && stmt->type != STMT_COMMIT) {
        return fail(error, ERROR_INVALID_TRANSACTION_STATE,
                    "a failed COMMIT already wrote some pages, so only "
                    "COMMIT can be tried again");
    }
    if (db->transaction == TRANSACTION_FAILED &&
        !ends_transaction(stmt->type)) {
        return fail(error, ERROR_IN_FAILED_TRANSACTION,
                    "current transaction is aborted, commands ignored until "
                    "end of transaction block");
    }
    return 1;
}

static int run(Database *db, const char *sql, const Value *params,
               size_t param_count, int read_only, Result *result,
               Error *error) {
    static TokenList tokens;  // Large, so keep these off the stack.
    static Statement stmt;
    ParamList param_list = { params, param_count };

    if (!tokenise(sql, &tokens, error) || !parse(&tokens, &stmt, error)) {
        // A transaction a failed COMMIT partly wrote can only be committed.
        if (!db->commit_partly_written) {
            transaction_statement_failed(db, 0);
        }
        return 0;
    }
    if (!check_state(db, &stmt, error)) {
        return 0;
    }

    int changes = !stmt.explain && tinysql_changes_database(stmt.type);

    if (read_only && changes) {
        transaction_statement_failed(db, 0);
        return fail(error, ERROR_READ_ONLY,
                    "cannot change a read-only database");
    }
    if ((changes || stmt.type == STMT_BEGIN) &&
        !transaction_save_unsaved(db, error)) {
        return 0;
    }

    if (!execute(db, &stmt, &param_list, result, error)) {
        transaction_statement_failed(db, changes);
        return 0;
    }

    // EXPLAIN changes nothing, so there's nothing to save.
    if (!stmt.explain && !finish(db, stmt.type, result, error)) {
        result_free(result);
        if (!ends_transaction(stmt.type) && stmt.type != STMT_BEGIN &&
            error->code != ERROR_CHANGE_NOT_SAVED) {
            transaction_statement_failed(db, changes);
        }
        return 0;
    }

    return 1;
}

int tinysql_run(Database *db, const char *sql, const Value *params,
                size_t param_count, Result *result, Error *error) {
    return run(db, sql, params, param_count, 0, result, error);
}

int tinysql_run_read_only(Database *db, const char *sql, const Value *params,
                          size_t param_count, Result *result, Error *error) {
    return run(db, sql, params, param_count, 1, result, error);
}

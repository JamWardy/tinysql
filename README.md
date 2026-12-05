# TinySQL

A small SQL database written in C, built to store tinyAmazon's shop
data. It keeps a database in a directory of 8 KB pages, as Postgres does,
holding only the pages in use in memory.
You can use it three ways:

| Program | What it is |
|---|---|
| `libtinysql.a` | The library: link it in and call `tinysql_run` (see `src/tinysql.h`) |
| `tinysql` | A REPL for typing SQL at a prompt |
| `tinysql-server` | A server that runs statements clients send over a socket, with optional replication |

The shop's schema and seed data live in `../shop/db/`, not here.

## Quick start

```sh
make                                  # builds all three
./tinysql shop.db                     # REPL on a database directory
./tinysql-server shop.db --port N     # server; add --replica-of PORT for a replica
./tinysql --convert old.db shop.db    # copy an older single-file database
```

Both programs take `--shared-buffers SIZE` (such as `256MB`) for the
buffer pool; it's 128 MB by default.

In the REPL, `.tables`, `.schema [table]` and `.exit` are commands, not
SQL. Statements end with `;`.

## What SQL it supports

| Area | Supported |
|---|---|
| Tables | `CREATE TABLE`, `DROP TABLE`; column types `INT` (64-bit) and `TEXT` |
| Rows | `INSERT` (with or without column names, `RETURNING`), `UPDATE`, `DELETE`, `SELECT` |
| Queries | `WHERE`, `ORDER BY`, `LIMIT`, expressions, `LIKE` and `ILIKE` |
| Aggregates | `COUNT`, `SUM`, `MIN`, `MAX` (no `GROUP BY`) |
| Constraints | `NOT NULL`, `PRIMARY KEY`, `UNIQUE`, `AUTOINCREMENT` IDs |
| Indexes | `CREATE INDEX`, `DROP INDEX` (B-trees) |
| Planning | `EXPLAIN`, `ANALYZE` |
| Transactions | `BEGIN`, `COMMIT`, `ROLLBACK`, `SELECT ... FOR UPDATE` |
| Parameters | `?` placeholders, with values passed separately from the SQL |

`NULL` follows standard SQL three-valued logic, except that writing
`x = NULL` is an error that points you to `IS NULL`.

## How it works

- **Statements** pass through a tokeniser, a parser and an executor.
- **Storage:** a file per table and index, of 8 KB pages, read through a
  buffer pool. The schema lives in Postgres-style catalogue tables
  (`pg_class`, `pg_attribute`, …), which `SELECT` can read.
- **Saving:** changed pages wait in the buffer pool until the statement,
  or `COMMIT`, writes them. `ROLLBACK` throws them away. There's no
  write-ahead log yet, so a crash mid-`COMMIT` can corrupt the database.
- **Transactions:** one runs at a time, so `FOR UPDATE` is accepted but
  doesn't lock anything yet. A failed statement aborts the transaction,
  as in Postgres.
- **Indexes** are B-trees, each `PRIMARY KEY` and `UNIQUE` key's included. They serve `=` on leading
  columns, a range on the next, a `LIKE` pattern's fixed start, and
  `ORDER BY ... LIMIT` without a sort.
- **Planner:** before reading rows, TinySQL costs each way of finding
  them (every row, or an index) and picks the cheapest, as Postgres
  does. Estimates use statistics from `ANALYZE`, or Postgres's default
  guesses without them. A bad estimate makes a query slow, never wrong.

## End to end

A statement arrives in one of three ways: typed at the `tinysql` REPL, passed to `tinysql_run` by a program linked with the library, or sent to `tinysql-server` as a `'Q'` message (see `src/server/protocol.h`). The server waits on every client socket with `select()`. Once a whole message is in, it decodes the SQL and its `?` values. If another client has a transaction open, the statement waits its turn. Every route ends in `tinysql_run`, in `src/tinysql.c`.

The tokeniser splits the SQL into tokens, and the parser turns them into a `Statement`, a tree saying what to do. The executor plans first. It costs reading every row against each index the `WHERE` can use, and picks the cheapest.

The executor reads rows through the storage code, which asks the buffer pool for 8 KB pages. A page that isn't in memory is read from its table's file on disk. If the pool is full, a page that isn't in use is evicted to make room. Each row is decoded from its slot on the page and checked against the whole `WHERE`. A `SELECT` adds the row to the result. An `UPDATE` or `DELETE` changes the page in memory, marks it dirty, and updates every index's B-tree to match.

When the statement ends outside a transaction, the dirty pages are written to their files at once. Inside one, they wait for `COMMIT` to write them, or `ROLLBACK` to throw them away.

The result goes back to the caller. The server sends it as `'T'` with the columns, a `'D'` per row and `'C'`, or as `'E'` for an error, and then `'Z'`. A primary also sends each committed transaction's statements to its replicas, which run them too.

## Further reading

| File | Covers |
|---|---|
| [DESIGN.md](DESIGN.md) | What each statement does, in detail |
| [GRAMMAR.md](GRAMMAR.md) | The SQL the parser accepts |
| [INDEXES.md](INDEXES.md) | How the B-tree indexes work |
| [CONVENTIONS.md](CONVENTIONS.md) | How the code is written |
| [TODO.md](TODO.md) | What's done and what's next |

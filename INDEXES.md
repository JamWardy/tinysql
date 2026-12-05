# Indexes: hash indexes and B-trees

Every TinySQL index is a B+ tree (`src/storage/btree.c`), the kind SQLite,
PostgreSQL and MySQL use by default: each `PRIMARY KEY` and `UNIQUE` key's,
and each from `CREATE INDEX`. This note says how hash indexes and B-trees
differ, why TinySQL uses B-trees, and how its B+ tree works.

## Hash index

Each key is turned into a number, its hash, and the hash picks a slot in
an array. Finding a key means checking that slot, and perhaps the next
few if it's taken (see `index.h`).

- **Good at exact matches.** `WHERE id = 5` takes about one step, with
  10 rows or 10 million.
- **No use for order.** Hashing scatters keys on purpose, so 5, 6 and 7
  land in unrelated slots. `WHERE price < 2000`, `ORDER BY price`,
  `LIKE 'Lap%'` and "the 20 cheapest" all still read every row.

## B-tree

A B-tree keeps keys sorted, in a tree of nodes. Each node holds many
keys, often hundreds, with a child node for each gap between them. A
search starts at the root and picks the right child at each level.

- **Exact matches take about log(n) steps.** That's a little slower than
  a hash, but the tree is shallow because each node holds so many keys:
  a million rows is about 3 levels.
- **Ranges and order are fast.** Find where a range starts, then read on
  in order. `BETWEEN`, `<`, `ORDER BY ... LIMIT` and `LIKE 'abc%'` (the
  names starting "abc" sit together) all use it.
- **Built for disks.** One node fills one disk page, so each level costs
  one read. That's why databases that keep data on disk use them;
  SQLite stores whole tables as B-trees, not only indexes.

## Side by side

| | Hash index | B-tree |
|---|---|---|
| `WHERE id = 5` | About 1 step | About log(n) steps |
| `WHERE price < 2000` | Reads every row | Fast |
| `ORDER BY` and `LIMIT` | Must sort | Already in order |
| `LIKE 'abc%'` | Reads every row | Fast |

## Why TinySQL uses B-trees

- **`CREATE INDEX` makes a B+ tree,** as the shop's availability check,
  `item_id = ? AND expires_at > ?`, needs a range. A hash finds only
  equal values.
- **Keys' indexes are B+ trees** too: one kind of index on pages is
  less to build than two, and a key's index then
  serves ranges and `ORDER BY` too. A key is still checked on every
  `INSERT` and `UPDATE`, at log(n) steps rather than about 1. Postgres
  does the same: a `PRIMARY KEY` or `UNIQUE` constraint makes a unique
  B-tree index.

Postgres has hash indexes too, with `USING hash`, for an index that only
ever answers `=`.

## B-tree or B+ tree

Both are wide, sorted, balanced trees. They differ in where the entries,
each a key and its row, live:

- **A B-tree** keeps entries in every node, inner ones included, each
  key once. Reading a range in order means walking up and down the tree.
- **A B+ tree** keeps entries only in the leaves, which are linked to
  their neighbours. Inner nodes hold separators, copies of keys that
  only route a search. Reading a range means going down once, to where
  it starts, then along the leaves.

Indexes are almost all B+ trees, as their main jobs are ranges and
reading in order, and inner nodes holding only keys fit more of them, so
the tree is shallower. TinySQL's is one.

```
                  [ 40 | 80 ]                  separators
                 /     |     \
[10→r4 20→r9] ⇄ [40→r7 50→r1 60→r5] ⇄ [80→r2 90→r3]   entries, linked
```

## How TinySQL's B+ tree works

- **Pages.** Each node is an 8 KB page in the index's own file, read
  through the buffer pool. Page 0 says which page is the root. A node's
  items are packed in from the end of the page, with a slot for each at
  the start, as a table's rows are (`heap.h`); the layout is at the top
  of `btree.c`.
- **Entries.** Each holds its key's values and its row's address (page
  and slot), ordered by key as `ORDER BY` sorts (`NULL`s last), then by
  address, so each entry is unique even when keys repeat, as Postgres's
  are. The key is a copy, as reading the row for every comparison would
  cost a page read each time.
- **Separators.** An inner page's item is a child page and the first
  entry that child may hold, key and address both. Its first item's
  entry is never read: that child holds everything before the second's.
- **Inserting.** A full page splits in two by bytes, as keys vary in
  size, and the right half's first entry goes up to the parent as a
  separator. A full parent splits too, and so on to the root, which
  splits into a new root. That's the only way the tree grows taller, so
  every leaf stays at the same depth. A key may take at most a third of
  a page, so a page always takes three entries and a split always has
  room.
- **Removing** takes the entry out of its leaf and nothing more. Pages
  never merge, and a leaf can be left empty; searches and walks skip
  empty leaves. Postgres doesn't merge either, and frees empty pages
  only in `VACUUM`.
- **Changes wait in the buffer pool** until `COMMIT`, like any page, so
  a failed statement's changes to an index go with the rest.

## Using an index

A `WHERE` uses an index on `(a, b, c)` when it pins `a` with `=`, or `a`
and `b`, and so on, perhaps with a range on the next column. The tree
finds where those rows start, then reads along the leaves until they
end. Each row found is still checked against the whole `WHERE`, so the
index only decides how many rows are read, never which ones match.

Reading along the leaves gives the rows in key order, which is what an
`ORDER BY` on the next column wants: walked forwards for `ASC`, or
backwards along the leaves' back links for `DESC`, with no sort, and
stopping at a `LIMIT`. The leaves are linked both ways for this.
`DESIGN.md` says which index a statement picks, and when.

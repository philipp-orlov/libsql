# libsql

**A new SQL database engine that speaks the dialects of more than one vendor. It is faster than
SQLite, has no write-ahead log, and puts a checksum on every page.**

libsql is not a fork of SQLite. It is a new database engine, written from the start in C++17: its
parser, planner, executor and storage are its own, and it contains no SQLite code. One engine reads
more than one SQL dialect. You select the dialect when you build it:

| Dialect | What you get |
|---|---|
| SQLite (default) | The SQL language of SQLite 3.45, with the same results to the value, and SQLite's C interface. Programs written for SQLite move over without a change. |
| Transact-SQL (`-DSQL_DIALECT=mssql`) | Stored procedures, functions, triggers, cursors, `MERGE`, `TRY ... CATCH`, and a server that is compatible with SQL Server clients: .NET, ODBC, sqlcmd and python-tds connect to it as they connect to SQL Server. |
| PostgreSQL (`-DSQL_DIALECT=postgresql`) | The SQL of PostgreSQL 16 and PL/pgSQL: `::` casts, `SERIAL`, `ILIKE`, arrays, intervals, `ON CONFLICT`, `RETURNING`, `DO` blocks, functions and procedures with `EXCEPTION` blocks, cursors and dynamic SQL. |

The storage, the planner and the C++ interface are the same for each dialect, so every dialect gets
the speed and the safety below. libsql keeps a database in one file. It is a library that you link
into your program, and the `sql` tool also serves a database to other programs over the network.

- **Faster than SQLite on every workload of the comparison.** Point reads take about half the
  time, grouped scans and sorts less than half, a statement run once a third. See the table below.
- **No WAL, no journal, no recovery.** A commit writes new pages and then switches one meta page.
  After a crash or a power cut the file opens at once on the last complete commit.
- **Every page carries an XXH3-64 checksum.** A damaged page is an error, never a wrong row.
- **Readers never wait.** A read is a lock-free snapshot. The writer does not block readers, and
  readers do not block the writer.
- **SQLite's language and SQLite's answers.** All 5.9 million records of the sqllogictest corpus
  pass against SQLite 3.45.1, and a differential fuzzer compares the two engines.
- **In place of SQLite.** A program written for SQLite's C interface compiles with libsql's
  `sqlite3.h` and links with libsql's `libsqlite3`: `sqlite3_open`, `sqlite3_prepare_v2`,
  `sqlite3_step` and 169 more functions, with SQLite's result codes and messages. Your own SQL
  functions, aggregates, window functions and collations work, in C and in C++.
- **Transact-SQL in one file.** A `mssql` build runs batches, stored procedures and functions of
  Transact-SQL in your program. `sql app.sqldb --tds 1433` serves the same file to SQL Server
  clients, with TLS, logins, prepared statements and transactions. Your program needs no database server.
- **PostgreSQL in one file.** A `postgresql` build runs PostgreSQL's SQL, `DO` blocks, PL/pgSQL functions and
  procedures in your program, with PostgreSQL's names, messages and SQLSTATE codes.
- **SQLite files in and out.** `sql app.db --import old.sqlite` loads an SQLite 3 database file, and
  `--export` writes one that SQLite opens. The tool reads and writes the file format itself.
- **The same memory after a month as after a minute.** At a fixed data size, live bytes, live heap
  blocks, the allocator's footprint and the file do not grow: zero, measured over 480,000 statements.
- **A database manager in the browser, built in.** `sql catalog.db --listen 8080` serves it from
  one executable: structure, a data grid with edit, SQL editor, pragmas, and reports.
- **One file.** No `-wal`, `-shm` or `-journal` files beside it. Copy the file and you have the database.
- **More than SQLite's SQL:** a `FOR JSON` clause, a `DATETIME` storage class, a C interface, a C#
  binding and an experimental Python binding.

## Faster than SQLite

Both engines run the same statements on the same 200,000-row table with two indexes, each in its
fastest honest setup: libsql with `durable(false)`; SQLite 3.45.1 in WAL mode with
`synchronous=OFF`, a 256 MiB page cache and a 1 GiB memory map. One pinned Cortex-X925 core,
GCC 13.3, plain Release, 2026-12-05 (`benchmarks/bench_vs_sqlite`):

| workload | libsql | SQLite | libsql / SQLite |
|---|---:|---:|---:|
| `SELECT ... WHERE id = ?`, prepared, own transaction | 568 ns | 997 ns | **0.57x** |
| the same inside one read transaction | 306 ns | 388 ns | **0.79x** |
| the same, prepared and run once each | 514 ns | 1,925 ns | **0.27x** |
| `SELECT id FROM item WHERE name = ?` (index) | 724 ns | 985 ns | **0.73x** |
| index equality returning ~200 rows | 21.8 µs | 36.6 µs | **0.59x** |
| rowid range of 100 rows | 4.00 µs | 4.42 µs | **0.91x** |
| `count(*)` of ~200 rows through an index | 626 ns | 3,982 ns | **0.16x** |
| full scan with a predicate, per row | 17.4 ns | 23.0 ns | **0.76x** |
| `GROUP BY` over a full scan, per row | 90 ns | 184 ns | **0.49x** |
| full sort of 200,000 rows, per row | 169 ns | 382 ns | **0.44x** |
| join through an index | 153 µs | 156 µs | **0.98x** |
| join with `GROUP BY` over 1,000 items | 540 µs | 617 µs | **0.87x** |
| `INSERT`, 2 indexes, prepared, batches of 1,000 | 1,652 ns | 2,911 ns | **0.57x** |
| the same, one transaction per row | 4,464 ns | 7,374 ns | **0.61x** |
| `UPDATE ... WHERE id = ?`, batches of 1,000 | 1,267 ns | 2,882 ns | **0.44x** |
| the same, one transaction each | 2,637 ns | 4,611 ns | **0.57x** |
| `DELETE` + re-`INSERT` by key, batches of 1,000 | 6,867 ns | 15,437 ns | **0.44x** |
| `prepare` and discard a `SELECT` | 47 ns | 1,021 ns | **0.05x** |
| a trivial statement run once | 466 ns | 1,482 ns | **0.31x** |

libsql is ahead on all 24 workloads that the two engines run on the same database. The smallest
lead is the join through an index, at 0.98x. [Performance](#performance) has every row, the
figures from an x86-64 host, and the commands to run the comparison yourself.

libsql does this while it verifies page checksums, which a default SQLite build does not have.

## No WAL, and the data stays safe

SQLite gets its speed from a write-ahead log: a second file that it must checkpoint, and must
replay after a crash. libsql has no log. The store under it, [libnosql](deps/libnosql), is a
copy-on-write B+tree:

1. A commit writes its changed pages to free space. It never overwrites a page that the last
   commit uses.
2. It flushes those pages to the device.
3. It writes one meta page that names the new tree. That write is the commit.

This gives these properties:

- **A commit is all or nothing.** Until the meta page is written, the file holds the old database,
  complete. After it, the new one. There is no state between the two.
- **A crash needs no repair.** There is no log to replay and no recovery pass. To open the file is
  to read the newest valid meta page. The file keeps two meta pages, each with its own checksum,
  so a torn write of one leaves the other.
- **Durable by default.** `durable(true)`, the default, flushes every commit before it returns.
  `durable(false)` trades the newest commits for speed, and the file still opens on a complete
  commit after a power cut.
- **Damage is found, not returned.** Each page has an XXH3-64 checksum that is checked when the
  page is read, and again before the writer copies a page forward, so damage never gets a new
  checksum. A bad page raises an error.
- **No file is misread.** A file of another format or version is refused.
- **Nothing to maintain.** No checkpoints, no log that grows under a long reader, no side files to
  keep together with the database in a backup.

libnosql tests these properties with simulated power cuts, injected I/O faults and corrupted
files (its `power`, `fault`, `corrupt` and `torture` tests).

The checksum policy is yours to set. By default a page that this process checked or wrote is
trusted for one minute before the next check; `cacheReadChecksums(false)` checks every page on
every read. See [The store underneath](#the-store-underneath).

## In place of SQLite

libsql has the C interface of SQLite. An existing program keeps its source: it includes libsql's
`sqlite3.h` and links libsql's `libsqlite3`.

1. Build the library: `cmake -S . -B build -DSQL_BUILD_SQLITE3_API=ON && cmake --build build`.
2. Compile the program with `-I compat/sqlite3`, or with the installed `include/libsql-sqlite3`.
3. Link it with `build/sqlite3/libsqlite3.so`, or with the installed `lib/libsql-sqlite3/libsqlite3.so`.

```c
#include <sqlite3.h>

sqlite3* db;
sqlite3_stmt* stmt;
sqlite3_open("app.db", &db);
sqlite3_exec(db, "PRAGMA journal_mode = WAL; CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v)", 0, 0, 0);
sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO kv VALUES (?, ?)", -1, &stmt, 0);
sqlite3_bind_text(stmt, 1, "answer", -1, SQLITE_STATIC);
sqlite3_bind_int(stmt, 2, 42);
if (sqlite3_step(stmt) != SQLITE_DONE)
    fprintf(stderr, "%s\n", sqlite3_errmsg(db));
sqlite3_finalize(stmt);
sqlite3_close(db);
```

The library has 172 functions of SQLite:

| | |
|---|---|
| connections | `sqlite3_open`, `open_v2` (flags, `file:` names with `mode=`, `:memory:`), `close`, `close_v2`, `exec`, `get_table`, `busy_timeout`, `interrupt`, `get_autocommit`, `changes`, `total_changes`, `last_insert_rowid`, `db_filename`, `db_readonly`, `next_stmt` |
| statements | `prepare`, `prepare_v2`, `prepare_v3` (with the tail of a text of many statements), `step`, `reset`, `finalize`, `clear_bindings`, `sql`, `db_handle`, `stmt_readonly`, `stmt_busy` |
| parameters | `bind_null`, `int`, `int64`, `double`, `text`, `text64`, `blob`, `blob64`, `zeroblob`, `value`; `bind_parameter_count`, `index`, `name`. `SQLITE_STATIC` text and blobs are not copied |
| rows | `column_count`, `data_count`, `column_name`, `decltype`, `type`, `int`, `int64`, `double`, `text`, `blob`, `bytes`, `value`, with SQLite's conversions between the classes; `sqlite3_value_*`, `value_dup`, `value_free` |
| errors | `errcode`, `extended_errcode`, `errmsg`, `errstr`, `extended_result_codes`; SQLite's primary codes, and its extended codes for constraints |
| functions of your own | `create_function`, `create_function_v2`, `create_function16`, `create_window_function`: scalar, aggregate and window functions, any argument count, `SQLITE_DETERMINISTIC`, destructors; `user_data`, `context_db_handle`, `aggregate_context`; `result_null`, `int`, `int64`, `double`, `text`, `text64`, `text16`, `blob`, `blob64`, `zeroblob`, `value`, `error`, `error_code`, `error_nomem`, `error_toobig`; `value_numeric_type`. A function named `regexp` gives the `REGEXP` operator |
| collations of your own | `create_collation`, `create_collation_v2`, `create_collation16`, for UTF-8 and UTF-16 comparisons |
| hooks and tracing | `update_hook`, `commit_hook`, `rollback_hook`, `busy_handler`, `trace_v2` (statement, profile, row, close), `trace`, `profile`, `expanded_sql` |
| UTF-16 | `open16`, `prepare16`, `prepare16_v2`, `prepare16_v3`, `complete16`, `errmsg16`, `bind_text16`, `column_text16`, `column_bytes16`, `column_name16`, `column_decltype16`, `value_text16`, `value_text16le`, `value_text16be`, `value_bytes16` |
| blob I/O | `blob_open`, `blob_reopen`, `blob_read`, `blob_write`, `blob_bytes`, `blob_close` |
| backup | `backup_init`, `backup_step`, `backup_finish`, `backup_remaining`, `backup_pagecount` |
| the rest | `malloc`, `realloc`, `free`, `mprintf`, `vmprintf`, `snprintf` (with `%q`, `%Q`, `%w`, `%z`), `complete`, `libversion`, `threadsafe`, `config`, `db_config`, `limit`, `table_column_metadata`, `txn_state`, `stricmp`, `strnicmp`, `randomness`, `sleep`, and `wal_checkpoint`, which has nothing to do |

A connection can be used from many threads, one call at a time; each has its own lock.

`tests/sqlite3_api/test_sqlite3_api.c` is one C program of 484 checks. The build compiles it two
times: against this library, and against SQLite 3.45.1 itself. Both runs must pass, so each check
is behavior that the two share: results, conversions, error codes and error messages.

Know these differences before you change a program over:

- **The file is libsql's.** An SQLite database file is refused with `SQLITE_NOTADB`, not misread.
  The `sql` tool reads and writes SQLite's file format itself: `sql new.db --import old.sqlite` moves
  a database in, and `sql new.db --export copy.sqlite` writes one that SQLite opens. See
  [The `sql` tool](#the-sql-tool).
- **A statement runs whole at its first `sqlite3_step`.** Its rows wait in memory for the steps
  that follow. A statement that returns millions of rows needs memory for them; `LIMIT` it, or use
  `Statement::each` of the C++ interface, which streams.
- **`sqlite3_column_decltype` answers after the first step**, not before it.
- **`sqlite3_busy_timeout(db, 0)` waits** for the writer; SQLite fails at once. Readers never wait.
- **A collation of your own orders comparisons, not stored keys.** `COLLATE mine` works in `ORDER BY`,
  `GROUP BY`, `DISTINCT`, joins, comparisons and column definitions. A `PRIMARY KEY`, a `UNIQUE`
  constraint or an index that would use it is refused at `CREATE`: stored keys must mean the same in
  every process. Give such an index `COLLATE BINARY`. A collation belongs to the process, not to one
  connection: the last registration of a name serves all connections.
- **A function belongs to its connection**, as in SQLite. Text reaches it as UTF-8;
  `sqlite3_get_auxdata` always returns NULL, which SQLite permits.
- **`sqlite3_blob_*` works on a copy.** The handle holds the whole value. A write stores the whole
  value again in one statement.
- **`sqlite3_backup_step` copies everything at the first call,** in one transaction, and returns
  `SQLITE_DONE`. Only `main` can be copied. What the destination held is dropped.
- **The busy handler is asked outside transactions only.** Inside `BEGIN` a writer that lost its
  place gets `SQLITE_BUSY` at once, because a new try cannot succeed.
- **`sqlite3_trace_v2` reports the statements you run,** not the statements inside triggers. The
  profile time is the time of the first step, where the statement runs.
- **`sqlite3_limit` keeps the numbers and does not enforce them.** libsql's own limits apply.
- **Two connections to one file in one process share one store.** The second `sqlite3_open` of a
  file becomes a handle on the first.
- **Not there:** virtual tables and `sqlite3_load_extension`, the authorizer and the progress
  handler, `sqlite3_serialize`, the session and snapshot interfaces, pointer values and subtypes
  for functions, `sqlite3_collation_needed`, and the status counters. A program that calls one of
  them does not compile or link. It never fails at run time for this reason.
- The language differences are under [Where it differs from SQLite](#where-it-differs-from-sqlite).
- [docs/libsql-vs-sqlite.md](docs/libsql-vs-sqlite.md) has every difference and every missing part, with
  the reason and the place to start.

## The same memory after a month

A database stays up for months, so libsql treats "does not grow" as a correctness property and
tests it. `tests/test_soak.cpp` counts every live byte and block, reads the allocator's own
footprint, and watches the file. At a fixed data size all four stay where they were:

| workload, measured phase | growth of live bytes, live blocks, allocator footprint and file |
|---|---|
| 480,000 one-off statements, parsed and planned each time | 0 |
| 480,000 runs of prepared statements | 0 |
| 160,000 statements prepared and discarded | 0 |
| 400,000 random inserts, updates and deletes in 20,000 transactions | 0 |
| 8,000 rewrites of a 512 KiB blob | 0 |
| 4,000 cycles of `CREATE TABLE`, load, `DROP TABLE` | 0 |

How it gets there:

- **No churn in the hot path.** A prepared statement that runs again reuses its plan, its
  parameter cells and its scratch memory. A warm run through `Statement::each` or
  `Statement::execInto` allocates nothing.
- **No fragmentation.** A statement's parse tree lives in a few arena blocks that are freed
  together. Page buffers do not come from the heap: the store carves them from 1 MiB slabs that it
  maps from the system. The test measures the allocator's footprint apart from live bytes, so a
  heap that grew around the same data would fail.
- **Bounded leftovers.** Scratch memory that one unusual query made large goes back after the
  run. `ORDER BY` beyond its memory limit goes to a temporary file. `statementMemoryLimit` stops a
  statement before the process runs out.
- **A file that reuses its pages.** Freed pages go to the next commits. There is no log to grow
  behind a slow reader and no checkpoint to fall behind.

[Long runs](#long-runs) has the full account, and [Memory](#memory) the profiles for small devices.

## A database manager in the browser

The `sql` tool is one executable with a web front end inside it:

```
sql catalog.db --listen 8080
```

Open `http://127.0.0.1:8080/`. The page works like DB Browser for SQLite:

- **Database Structure:** tables, indexes, views and triggers. Create, change and delete them;
  each dialog shows its SQL before it runs. Export a script that rebuilds the database.
- **Browse Data:** a grid over a table or view. Sort, filter, group and page; edit cells, add and
  delete rows; commit or revert the changes; export CSV.
- **Execute SQL:** editor tabs with colors and completion of keywords, tables and columns.
- **Edit Pragmas:** the settings of the file, of the connection and of the store.
- **Reports and Report Designer:** grouped tables, charts, cross-tabs and sub-reports, with PDF,
  Excel, Word and CSV export.

It needs no installation, no web server and no other library. It listens on `127.0.0.1` unless
`--host` says otherwise, and `--tls-cert` and `--tls-key` serve it over https. See
[tools/sql/README.md](tools/sql/README.md).

## A first program
```cpp
#include "sql/sql.hpp"

sql::Database db("catalog.db");

db.exec("CREATE TABLE author (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE)");
db.exec("CREATE TABLE book ("
        "  id INTEGER PRIMARY KEY,"
        "  author_id INTEGER NOT NULL REFERENCES author(id),"
        "  title TEXT NOT NULL,"
        "  price REAL DEFAULT 0.0,"
        "  released DATETIME,"
        "  cover BLOB) STRICT");
db.exec("CREATE INDEX book_by_author ON book (author_id)");

db.exec("INSERT INTO author (name) VALUES ('Le Guin')");
db.exec("INSERT INTO book (author_id, title, price, released) VALUES (:a, :t, :p, :r)",
        sql::NamedParams{{"a", sql::Value(1)}, {"t", sql::Value("The Dispossessed")},
                         {"p", sql::Value(12.50)}, {"r", sql::Value("1974-05-01")}});

for (const sql::Row& r : db.exec(
         "SELECT a.name, b.title FROM book b"
         " JOIN author a ON b.author_id = a.id"
         " WHERE b.price < 20 ORDER BY b.released")) {
    std::printf("%s -- %s\n", r["a.name"].toText().c_str(), r["b.title"].toText().c_str());
}
```

## What it does

**The language**

Every statement in SQLite's language reference except `CREATE VIRTUAL TABLE`:

| | |
| --- | --- |
| `CREATE TABLE` | column and table constraints (`PRIMARY KEY [ASC\|DESC] [AUTOINCREMENT]`, `NOT NULL`, `UNIQUE`, `CHECK`, `DEFAULT` expressions, `COLLATE`, `GENERATED ALWAYS AS (...) VIRTUAL\|STORED`, `REFERENCES ... ON DELETE/UPDATE ...`), `ON CONFLICT` clauses, `STRICT`, `WITHOUT ROWID`, `CREATE TABLE ... AS SELECT`, `TEMP` |
| `ALTER TABLE` | `RENAME TO`, `RENAME COLUMN`, `ADD COLUMN`, `DROP COLUMN`, rewriting the views, triggers and indexes that name what changed |
| `CREATE [UNIQUE] INDEX` | on expressions, `COLLATE`/`ASC`/`DESC` per part, partial (`WHERE`) |
| `CREATE VIEW`, `CREATE TRIGGER` | `BEFORE`/`AFTER`/`INSTEAD OF`, `FOR EACH ROW`, `WHEN`, `UPDATE OF`, `RAISE(...)`, recursive triggers off by default |
| `INSERT` / `REPLACE` | `OR ABORT\|FAIL\|IGNORE\|REPLACE\|ROLLBACK`, `DEFAULT VALUES`, `INSERT ... SELECT`, upsert (`ON CONFLICT ... DO UPDATE\|NOTHING`), `RETURNING` |
| `UPDATE` / `DELETE` | `UPDATE ... FROM`, row-value assignments, `ORDER BY ... LIMIT`, `RETURNING` |
| `SELECT` | `WITH [RECURSIVE]`, `DISTINCT`, every join (`LEFT`, `RIGHT`, `FULL`, `CROSS`, `NATURAL`, `USING`), sub-queries anywhere, `UNION [ALL]`/`INTERSECT`/`EXCEPT`, `VALUES`, window functions with named windows, frames and `FILTER`, `NULLS FIRST/LAST`, table-valued `json_each`/`json_tree`/`pragma_*` |
| transactions | `BEGIN [DEFERRED\|IMMEDIATE\|EXCLUSIVE]`, `COMMIT`/`END`, `ROLLBACK`, `SAVEPOINT`, `RELEASE`, `ROLLBACK TO` |
| the rest | `PRAGMA` (the ones meaningful for a libnosql store), `ATTACH`/`DETACH` (files and `:memory:`), `VACUUM [INTO]`, `ANALYZE` (fills `sqlite_stat1`), `REINDEX`, `EXPLAIN [QUERY PLAN]` |

Expressions are SQLite's: operators including `->`/`->>`, `IS [NOT] DISTINCT
FROM`, `GLOB`, `LIKE ... ESCAPE`, `CAST`, `CASE`, `COLLATE`, `EXISTS`, scalar
and `IN` sub-queries, row values, and the parameter spellings `?`, `?NNN`,
`:name`, `@name` and `$name`. The built-in functions are those of a default
SQLite build: the core scalars, `printf`/`format`, the date and time
functions, the math functions, the aggregates (with `ORDER BY` inside them),
the window functions and the JSON functions. `SELECT name FROM
pragma_function_list` lists them. The schema is visible in `sqlite_schema`
(alias `sqlite_master`), `sqlite_temp_schema` and `sqlite_sequence`.

Results match SQLite's to the value: the same type rules, the same text for
reals (`%!.15g`), the same result column names, the same error messages where
an application might match on them. The engine is checked against SQLite
3.45.1 by the whole sqllogictest corpus (5.9 million records, all passing)
and by a differential fuzzer; see [tests/conformance/](tests/conformance/).

**JSON results**

A `SELECT` may end with `FOR JSON`, spelled as T-SQL spells it. The result is
one row of one `TEXT` column, named `json`, holding the whole document.

```sql
SELECT ... FOR JSON {AUTO | PATH}
                    [, ROOT[('name')]]
                    [, INCLUDE_NULL_VALUES]
                    [, WITHOUT_ARRAY_WRAPPER]
```

`AUTO` takes its shape from the `FROM` clause as written: the first table is
the object, and each joined table is nested one level further in under its
alias, with consecutive rows that agree on the enclosing columns collapsed into
a single element. Order the query the way you want the document nested --
`AUTO` groups rows as they arrive, so `ORDER BY` the outer key first.

```sql
SELECT c.name, l.item, l.qty
  FROM customer c INNER JOIN line l ON l.customer_id = c.id
 ORDER BY c.id, l.id
   FOR JSON AUTO;
-- [{"name":"Ada","l":[{"item":"anvil","qty":2},{"item":"rope","qty":5}]},
--  {"name":"Bo", "l":[{"item":"kite","qty":1}]}]
```

`PATH` takes its shape from the column aliases instead: a dot is a level, every
row is one object, and nothing is collapsed.

```sql
SELECT l.id, c.name AS "customer.name", l.item AS "line.item"
  FROM customer c INNER JOIN line l ON l.customer_id = c.id
   FOR JSON PATH;
-- [{"id":1,"customer":{"name":"Ada"},"line":{"item":"anvil"}}, ...]
```

A NULL column is left out, and a nested object with nothing left in it goes
with it, unless `INCLUDE_NULL_VALUES` says otherwise. `ROOT` wraps the array in
a one-property object, defaulting to the name `root`. `WITHOUT_ARRAY_WRAPPER`
drops the enclosing brackets, and cannot be combined with `ROOT`. An empty
result renders as `[]` rather than as no rows at all.

`FOR JSON` works wherever a `SELECT` does: in a sub-query, a view, a CTE. A
nested `FOR JSON` result -- and any value a JSON function produced -- is
embedded as JSON rather than quoted as a string, so
`SELECT c.name, (SELECT item FROM line l WHERE l.customer_id = c.id FOR JSON PATH) AS lines FROM customer c FOR JSON PATH`
builds a nested document in one statement.

Integers and reals go out as JSON numbers, shortest round-trip; `DATETIME`
becomes ISO-8601 in UTC (`"2024-03-01T09:00:00Z"`, with `.ffffff` when the
fraction is nonzero); `BLOB` becomes base64; `TEXT` is escaped and is expected
to be UTF-8 -- bind anything else as a blob. `FOR` is recognized as the clause
only after a complete `SELECT`, so it stays usable as a column name.

The same renderer is available to C++ over any `Result`, through
[include/sql/json.hpp](include/sql/json.hpp):

```cpp
sql::Result rows = db.exec("SELECT id, name FROM customer");
std::string doc = sql::toJson(rows, sql::JsonOptions().mode(sql::JsonMode::Path).root("customers"));
```

For anything in a loop, use a `sql::JsonWriter` instead and keep it: it holds on
to its buffer and to the plan it derived from the column names, and it measures
the document before writing it, so the buffer grows at most once and a warmed-up
writer allocates nothing per query. `appendTo` does the same onto a buffer you
own -- a response body, say -- and `write(result, paths)` renders a query under
different property paths without rewriting it.
[examples/json.cpp](examples/json.cpp) runs through all of it.

**Binary results**

`sql::BufsWriter` ([include/sql/bufs.hpp](include/sql/bufs.hpp), built with
`SQL_WITH_BUFS`, on by default, needs libbufs) runs plain SQL
and returns a binary, column-oriented [libbufs](deps/libbufs) message ready to
put on the wire. There is no SQL extension: the format is chosen by the API you
call.

```cpp
sql::BufsWriter writer;   // keep one per thread and reuse it
auto bytes = writer.exec(db, "SELECT id, name, price FROM orders WHERE price < ?", {sql::Value(20.0)});
send(bytes.data(), bytes.size());
```

Rows go straight into per-column staging (no `Result`), and each column is
narrowed when the batch is complete: integers become a base plus a 1-, 2- or
4-byte delta, reals become `float32` when that is lossless, datetimes count in
days or seconds when they have no fraction, repeated text becomes dictionary
codes. Each column is one contiguous array, so a client can wrap the bytes it
received without parsing them. A warmed-up writer allocates nothing.
`BufsOptions` sets rows per message (`batchRows`), a row cap (`maxRows`,
`countAllRows`), a BLOB prefix, and turns the dictionary and narrowing off;
`onBatch` hands each message over as it is built. The schema is
[include/sql/wire/resultset.bufs](include/sql/wire/resultset.bufs).
`sql::wire::ResultView` ([include/sql/wire/result_view.hpp](include/sql/wire/result_view.hpp))
reads a result back column by column or as `sql::Value`s. See
[examples/bufs.cpp](examples/bufs.cpp).

**Remote databases**

A `sql::Database` can live in another process. `sql::remote::SqlSocket` serves one -- over a WebSocket route of the
application's own `http::Server`, beside its pages and other routes, and/or over a Unix socket to programs on the
same machine -- and `Database::connect` returns a database that behaves like a local one: `exec`, `prepare`, `begin`,
`Statement`, `Transaction`, `ResultConsumer` and `BufsWriter` all work unchanged, the way the client libraries of DB2
or SQL Server do. Rows travel as the binary batches above. The transport is [librpc](deps/librpc): the service is
written once as signatures in [include/sql/wire/remote.bufs](include/sql/wire/remote.bufs) and librpc's compiler
turns it into the C++ server and client stubs and the TypeScript client the web front end uses. Needs
`SQL_WITH_REMOTE` (on by default, with libhttp, libbufs and librpc).

```cpp
// The server: next to the application's own routes.
http::Server server(config);
server.onGet("/", servePage);
sql::remote::SqlSocket sql(db, sql::remote::SqlSocketOptions()
    .authorize([](const sql::remote::Handshake& h) -> sql::remote::SqlSocketOptions::AuthorizeResult {
        return h.header("Authorization") == "Bearer " + secret ? sql::remote::Principal{"admin"} : 401;
    })
    .requireAuth());
sql.attach(server, "/api/v1/ws/sql");
sql.listenLocal("/run/app/db.sock");         // also for processes on this machine (works without an http::Server)
server.run(stop);
sql.shutdown(std::chrono::seconds(5));

// A client, anywhere:
sql::Database db = sql::Database::connect("ws://host:8080/api/v1/ws/sql",
                                          sql::RemoteOptions().authorization("Bearer " + secret));
// ... or on the same machine, through shared memory:
sql::Database local = sql::Database::connect("unix:///run/app/db.sock");
auto rows = db.exec("SELECT id, name FROM customer WHERE region = ?", {sql::Value("north")});
```

Each session has its own handle on the store (`Database::openHandle`, or `openReader` for a read-only one), so its
transactions and prepared statements are its own and writers take turns on the writer slot; `Isolation::Shared` runs
every session on one serial handle instead, as the `sql` tool does. A session's calls run one at a time, in order. A
result streams in batches under a flow-control window -- the client acknowledges what it has read -- so neither side
holds more than a window of rows whatever the result size; a client that stops reading is cut off after
`stallTimeout`. Cancelling a call (`interrupt()` from another thread, a request timeout, the connection dropping)
interrupts the running statement. A warm session answers a prepared query without a heap allocation on the client and
with a handful per thousand on the server, and memory stays flat over long runs (both are tested). Over a local socket
a prepared point query takes about 40 us against 70 us over a loopback WebSocket (a 2-core VM; `benchmarks/bench_remote`):
a statement streams its rows, so it runs on a worker thread, and the hand-off to that thread is most of what is left --
librpc's own calls, which can run on the connection's reader thread, take about 1 us, and large results stream at several
GB/s (its `bench/` measures both). The rings are sized by `SqlSocketOptions::maxMessage`, so a smaller maximum means a
smaller footprint per connection.
Calls on the client run on the caller's thread; a connection the server closed while idle is replaced on the next
call (unless a transaction was open), and `env()` and `Transaction::txn()` are the only members that throw
`Unsupported`. Without an `authorize` or `authenticate` hook the route serves the database to anyone who can reach it
(a local socket admits its owner only, and the hook sees the peer's pid/uid/gid in the `Handshake`).

**Types**

Ordinary tables use SQLite's flexible typing: a column's declared type gives it
an affinity (`INTEGER`, `REAL`, `NUMERIC`, `TEXT` or `BLOB`, by SQLite's
substring rules), values are converted toward it when that loses nothing, and
any value can be stored in any column. `STRICT` tables check types instead,
over `INT`, `INTEGER`, `REAL`, `TEXT`, `BLOB` and `ANY`, raising
`ConstraintViolation` ("cannot store TEXT value in INTEGER column t.c") on a
value that does not convert losslessly.

libsql adds a sixth storage class, `DATETIME` (microseconds since the Unix
epoch, UTC; `typeof` says `'datetime'`; it sorts between numbers and text). A
`STRICT` table may declare a `DATETIME` column: text written to it is parsed as
a date, and text compared with it is read as one, so
`WHERE released > '2024-01-01'` compares two datetimes. Bound
`sql::Datetime` values keep the class in any column. In a flexible table
`DATETIME` is just a type name with `NUMERIC` affinity, as in SQLite. The date
and time functions accept the class as a time value. Datetime text is
`YYYY-MM-DD`, `YYYY-MM-DD HH:MM[:SS[.ffffff]]`, with `T` allowed for the
separator and a trailing `Z` accepted.

Blob literals are `x'00ff'`; binary is usually better bound as a parameter,
which [examples/blobs.cpp](examples/blobs.cpp) works through end to end.

**Keys and indexes**

A table without a declared key, or with an `INTEGER PRIMARY KEY`, is stored by
its rowid, and a new row gets one past the largest rowid in use (or, with
`AUTOINCREMENT`, one past the largest ever used). A table with any other
`PRIMARY KEY` -- one column or several -- is stored clustered under that key,
so the key is also the table's order and its first index; it still has a
hidden rowid, which is never reused. `WITHOUT ROWID` tables have no rowid at
all. Primary key columns are always `NOT NULL`.

```sql
CREATE TABLE price (
  sku    TEXT,
  region TEXT,
  cents  INTEGER NOT NULL,
  PRIMARY KEY (sku, region),
  UNIQUE (region, cents)
);
```

A leading run of key columns pinned by equality (here `sku`, or `sku` and
`region`) plus a range on the next one is answered from a window over the rows
themselves. `UNIQUE` constraints become indexes named
`sqlite_autoindex_<table>_<n>`, as in SQLite.

The planner looks at the conjuncts constraining each table and picks the
narrowest of a rowid or key lookup, an index lookup (equality on a leading run
of index columns, `IN` lists, plus a range on the column after them) and a full
scan. Inner joins are reordered so the most selective access runs outermost
(`CROSS JOIN` pins the order, as in SQLite); each inner table is planned with
the outer tables' columns already bound, so `ON a.id = b.a_id` becomes a lookup
rather than a second scan, and an inner table that does not depend on the outer
ones is read once and cached. Whatever the plan, every predicate is re-checked
against the row, so a plan is only ever allowed to be too wide, never too
narrow. `EXPLAIN QUERY PLAN` shows the choice.

## Transactions

`Database::exec` runs every `;`-separated statement in its argument inside one
transaction: committed on return, rolled back if anything throws. A batch that
contains transaction control (`BEGIN`, `COMMIT`, `SAVEPOINT`, ...) follows
SQLite's autocommit model instead, and a transaction opened by `BEGIN` stays
open across `exec` calls until `COMMIT` or `ROLLBACK`; `inTransaction()` says
whether one is. A failing statement undoes only its own changes, the way
SQLite's statement journal does, and `ON CONFLICT ROLLBACK`/`RAISE(ROLLBACK)`
end the whole transaction.

For a transaction driven from C++, use `Database::begin`, which returns a
`Transaction` that rolls back if it is destroyed without a `commit`, and inside
which `SAVEPOINT`/`RELEASE`/`ROLLBACK TO` work. `begin` takes the writer slot
and so waits until any other write transaction finishes -- indefinitely by
default, or for at most `PRAGMA busy_timeout` milliseconds (also settable as
`Database::configure().busyTimeout(...)`), after which it fails with `Busy`
("database is locked"). For multi-statement
reads use `Database::beginRead`, which takes a snapshot instead: it neither
blocks nor is blocked, and it rejects any statement that would write.

`changes()`, `totalChanges()` and `lastInsertRowid()` report what SQLite's
functions of the same names report; `interrupt()` stops running statements
from another thread.

## Prepared statements

`Database::prepare` parses once so that running costs no parsing, which is worth
it for anything in a loop. Parameters are bound 1-based as in SQLite, or by
name -- with its prefix (`":id"`) or without (`"id"`) -- and ones never bound
are NULL.

```cpp
sql::Statement insert = db.prepare("INSERT INTO book (title, price) VALUES (:title, ?)");
sql::Transaction t = db.begin();
for (const Book& b : books)
    insert.bind("title", sql::Value(b.title)).bind(2, sql::Value(b.price)).exec(t);
t.commit();
```

`exec()` runs in a transaction of its own; `exec(txn)` runs in one you control.
Both take an optional `Params` or `NamedParams` to bind and run in a single
call. Values in braces, `insert.exec(t, {sql::Value(id), sql::Value::blobRef(p, n)})`,
are bound in place: each is copied into the statement's own parameter cell,
which keeps its buffer, so no vector is built and a warm call allocates
nothing. A `Value::textRef` or `Value::blobRef` stays a reference, as it does
through `bind`, so its bytes must outlive the run. `parameterIndex`,
`parameterName` and `columnNames` describe the statement; `sql::complete(text)`
tells a prompt whether a statement is finished.

A prepared statement also keeps its plan -- the columns it bound, the access
path it chose for each table, the layout and names of its result -- and reuses
it for as long as the schema it was planned against is the one the transaction
sees. Any DDL makes the next run plan again, so a prepared statement keeps
working after the schema changes and picks up an index created after it was
prepared. A statement belongs to the database it came from and holds it open.
It is move-only and not safe to run from two threads at once.

Results own their values, so a `Result` outlives the transaction that produced
it. For large results, `each` hands the rows to a callback as they are
produced instead, with nothing collected:

```cpp
sql::Statement scan = db.prepare("SELECT id, name FROM book WHERE price < ?");
scan.bind(1, sql::Value(20.0)).each([&](const sql::RowView& r) {
    index.add(r[0].integer(), r["name"].text());  // valid only during the call
    return true;                                  // false stops the statement
});
```

The callback sees the rows without a copy: `text()` is a `std::string_view` and
`blob()` a `sql::BlobView`, and in a row from `each` they may point straight
into the database pages. Copy the `Value` (or call `r.row()`) to keep one. A
lambda is called where it is, through a `sql::RowVisitor`, never copied into a
`std::function`, whatever it captures; a `RowCallback` (`std::function`) is
still accepted.

To keep rows after the transaction without paying for a fresh `Result` each
time, run into one you keep:

```cpp
sql::Result rows;
sql::Transaction t = db.beginRead();
vectorsOf.bind(1, sql::Value(id)).execInto(t, rows);  // returns rows
```

`execInto(txn, out)` refills the rows `out` holds from its last run of the same
statement in place, each cell keeping its buffer, so a warm run allocates
nothing. `out` keeps the rows of its largest run until it is destroyed; running
another statement into it starts it afresh.

An `ORDER BY` that the access path already delivers costs no sort: one table
read through its primary key, its rowid or an index, ordered by the key parts
after the ones `WHERE` pins with `=`, ascending and `BINARY` (an index's
entries continue with the row key). The rows then stream to `each` with their
cells still borrowed. All-descending terms that reach the end of the primary
key (or the rowid) walk the window backward instead, so `ORDER BY slot DESC
LIMIT 1` reads one row. `EXPLAIN QUERY PLAN` shows `USE TEMP B-TREE FOR ORDER
BY` only when a sort remains. A lone `min(c)` or `max(c)` of the part after the
pinned ones, with every `WHERE` term enforced by that window, is one seek
instead of a scan: `SELECT max(slot) FROM embedding WHERE record_id = ?` reads
one row however many samples the record has.

`ORDER BY` without `LIMIT` over more rows than fit in the sort memory
(`Database::configure().sortMemoryLimit(bytes)`, 64 MiB by default) writes
sorted runs to a temporary file and merges them; with `LIMIT` it only ever
holds the rows that can still make the cut. `PRAGMA temp_store = MEMORY` keeps
every sort in memory.

### Streaming a result to your own writer

`db.exec(text, params, consumer)` (also on `Transaction` and `Statement`) runs
like `exec`, with the same transactions and errors, but hands the rows of the
last statement to a `sql::ResultConsumer` instead of building a `Result`:
`begin(shape)` with column names, `alias.column` names and declared types (not
called when the statement returns no columns), `row(RowView)` per row (return
false to stop; copy what you keep, the cells may borrow from the file), then
`end(changes, lastInsertId)`. A warm call with a consumer that allocates
nothing allocates nothing per row.

## Your own functions, collations and hooks

A program adds SQL functions to a database handle, and collations to the process.

```cpp
// A scalar function. Throw sql::Error to fail the statement.
db.createFunction("slug", 1, [](const sql::Value* const* args, int, sql::Value& result) {
    std::string s = args[0]->toText();
    for (char& c : s)
        c = std::isalnum(static_cast<unsigned char>(c)) ? char(std::tolower(c)) : '-';
    result = sql::Value(s);
}, {/*deterministic*/ true});
db.exec("CREATE INDEX posts_slug ON posts(slug(title))");  // a deterministic function can be indexed

// An aggregate: one object for each group. With {.., /*window*/ true} it also runs with OVER.
struct Product : sql::Aggregate {
    std::int64_t p = 1;
    void step(const sql::Value* const* args, int) override { p *= args[0]->integer(); }
    void result(sql::Value& out) override { out = sql::Value(p); }
};
db.createAggregate("product", 1, [] { return std::make_unique<Product>(); });

// A collation: any total order of two texts.
sql::Database::createCollation("bylength", [](std::string_view a, std::string_view b) {
    return a.size() != b.size() ? (a.size() < b.size() ? -1 : 1) : a.compare(b);
});
db.exec("SELECT name FROM people ORDER BY name COLLATE bylength");

// Hooks.
db.setUpdateHook([](sql::RowChange change, std::string_view schema, std::string_view table, std::int64_t rowid) {});
db.setCommitHook([] { return true; });  // false turns the commit into a rollback
db.setRollbackHook([] {});
```

The rules:

- **Functions belong to the handle.** A handle from `openReader()` or `openHandle()` has its own.
  A function replaces a built-in or an earlier function with the same name and argument count; -1
  takes any count. Statements prepared before see the change at their next run.
  `removeFunction` takes one away. A function named `regexp` with two arguments gives the
  `REGEXP` operator; `match` gives `MATCH`.
- **Only a deterministic function** may appear in an index, a `CHECK` constraint or a generated
  column. Register it before the first statement that touches such a table.
- **Collations belong to the process.** `COLLATE name` works in comparisons, `ORDER BY`,
  `GROUP BY`, `DISTINCT`, joins, `min`/`max` and column definitions. It cannot order a
  `PRIMARY KEY`, a `UNIQUE` constraint or an index: the `CREATE` statement fails. Stored keys are
  bytes that every process must read the same way, and a collation is a function of one process.
- **A database opens before its collations exist.** A column declared `COLLATE name` gives
  "no such collation sequence" when a statement compares it and `name` is not registered.
- **A collation remembers the distinct texts it compared** for grouping and sorting, until it is
  replaced or removed. Register a collation again to free that memory.
- **The update hook** reports each row written to a rowid table, also rows that triggers write. It
  must not use the database. The commit hook runs before a write transaction commits.

## The store underneath

`Database::env()` returns the `nosql::Env` the tables live in, and
`Transaction::txn()` the `nosql::Txn` a transaction runs on. They exist so other
libnosql layers can share the file: `nosql::BlobStorage::open(db.env(), "images")`
keeps bulk payloads in a side-car tar archive with its index in this database,
and `blobs.beginWrite(t.txn())` puts the appends under the same commit as the
rows that describe them. Both are borrowed -- valid while the database is open
and the transaction live. The sub-database names `sql_catalog`, `t#*` and
`i#*` belong to libsql.

The catalog stores each object's `CREATE` statement, exactly as
`sqlite_schema.sql` shows it, and re-reads the schema from that text. This
release changed the format of keys, rows and the catalog, and runs on
libnosql's format 7: a store written by libsql 0.1, or by an earlier 0.2
development build, is refused rather than misread.

libnosql verifies a page's checksum when it reads it. libsql turns on its
read cache: a page whose checksum this process has verified since it was last
written, or that this process wrote and sealed itself, is not re-hashed on the next read, which roughly halves the cost of a
point lookup and of every probe inside a join. The trade is that damage done to
the file from outside is noticed on the next re-verification -- every minute by
default, `cacheReadChecksums(true, interval)` to change it -- rather than the
next read; writes always verify. `Database::configure().cacheReadChecksums(false)`
verifies every page on every read; `revalidateAfter(interval)` sets the
interval alone.

How the store flushes, and how it uses memory, are libnosql's settings, which
`Database::Options` passes through:

```cpp
sql::Database db = sql::Database::configure()
                       .durability(nosql::Durability::Lazy)       // any libnosql mode
                       .syncInterval(std::chrono::seconds(1))
                       .pageSize(4096)
                       .initialSize(64ull << 20)
                       .growthStep(16ull << 20)
                       .bufferCache(16ull << 20)
                       .dirtyLimit(64ull << 20)
                       .open(path);
```

`durable(true)`, the default, is `nosql::Durability::Safe`: every commit is
flushed. `durable(false)` is `nosql::Durability::None`: commits reach the
device only on `nosql::Env::sync()`, on close, or when libnosql decides to, and
a crash loses the ones since then. After a process crash the store reopens on
a consistent snapshot either way. After a power loss it does so only with a
libnosql that keeps the newest meta page in memory until a sync (deferred
meta); with an older one, `None` leaves meta and data pages unordered on the
device, so do not open a store that must survive a power cut with
`durable(false)` there. `durability(mode)` takes any `nosql::Durability` value
(`Safe`, `NoMetaSync`, `None`, `Lazy`, ...) and wins over `durable`;
`syncInterval` is the interval of `Lazy`. `flushDriveCache(false)` ends a commit
on macOS with a write barrier and not with a flush of the drive's own cache: a
power loss can then lose the newest commits. `PRAGMA fullfsync` reads and sets
this on an open database, for all its handles.

`PRAGMA synchronous` changes the durability of an open database, for all its
handles. `FULL` and `EXTRA` are `Safe`. `NORMAL` and `OFF` are `Lazy` with a
sync thread: commits are flushed together, one time in each `syncInterval`
(1 second by default), and a crash of the process or of the machine can lose
the commits of that last interval. The file always opens on a complete commit.
This is not SQLite's promise for `NORMAL` in WAL mode, where a crash of the
process alone loses nothing. `PRAGMA wal_checkpoint` puts every commit on the
disk at once. Inside a transaction the pragma takes effect when the transaction
ends. A database opened with `durable(false)` or `NoMetaSync` keeps its mode.

The others are as libnosql documents
them: the page size of a new store, the size a new file starts at and the least
it grows by, the page buffers kept between transactions, and the most dirty
bytes one write transaction may hold (more fails with
`nosql::ErrorCode::OutOfMemory`). Left unset, each keeps libnosql's default.

## Python

[python/](python/) is a pybind11 binding of the engine and of `BlobStorage`,
built with `-DSQL_BUILD_PYTHON=ON` or `pip install ./python`. Blobs come out
as zero-copy buffers (`numpy.frombuffer`, `torch.frombuffer`), batches of keys
resolve in one pass, and the next batch's pages can be prefetched -- the shape
a training loader wants. See [python/README.md](python/README.md) and
[python/examples/](python/examples/).

## C#

`-DSQL_BUILD_C_API=ON` builds `libsql_c`, a C interface ([include/sql/sql_c.h](include/sql/sql_c.h)) that
[bindings/csharp](bindings/csharp) wraps for .NET (net10.0). One `Database` is a local file (`Database.Open`) or a server
(`Database.Connect("ws://host:port/api/v1/ws/sql")`, `wss://`, or `unix:///path` for the shared-memory transport) and is used the
same way on both; remote errors keep their `ErrorCode` and `Constraint`.

```csharp
using LibSql;

using var db = Database.Open("app.db");                       // or Database.Connect("unix:///run/app.sock")
db.Run("CREATE TABLE people (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, born DATETIME)");

using (var tx = db.Begin())                                   // disposing without Commit rolls back
{
    using var insert = db.Prepare("INSERT INTO people (name, born) VALUES (?, ?)");
    insert.Bind("Ann", new DateTime(1990, 5, 17, 0, 0, 0, DateTimeKind.Utc)).Exec(tx).Dispose();
    tx.Commit();
}

using var r = db.Exec("SELECT id, name, born FROM people WHERE name = ?", "Ann");
foreach (var row in r.Rows)
    Console.WriteLine($"{row.GetInt64(0)} {row.GetString(1)} {row["born"]}");
// text and blob cells can be read in place: row.Cell(1).Bytes is a ReadOnlySpan<byte> into the result

try { db.Run("INSERT INTO people (name) VALUES ('Ann')"); }
catch (SqlException e) when (e.Constraint == Constraint.Unique) { /* ... */ }
```

Parameters may be `null`, `bool`, the integer types, `float`/`double`, `DateTime`/`DateTimeOffset`, `string` and `byte[]`.
`Interrupt()` stops a statement running on another thread; `OpenReader()` gives a reading thread its own handle; `Tables()` and
`Table(name)` are the catalog. The loader finds `libsql_c` next to the application or on the library path; `SQL_LIBRARY` names it
explicitly. Tests (local, over WebSocket, over a Unix socket, with a token): `dotnet run --project bindings/csharp/LibSql.Tests --
<work dir> <sql tool>`, or `ctest -R csharp_binding`. The service itself is also available to .NET without the native library: `rpcc --cs -I include/sql/wire` on
`include/sql/wire/resultset.bufs` and on `remote.bufs` (one schema per call) generates a client for the `Sql` service on
[librpc/cs](deps/librpc/cs); it compiles, but unlike `Database.Connect` it is not covered by a test yet.

## The `sql` tool

```
sql <database> [options]

  -c SQL        run SQL, then exit; may be repeated
  -f FILE       run the statements in FILE; may be repeated
  -i            keep reading stdin after any -c or -f
  --mode M      output as table (default), csv or list
  --no-header   leave the column names out
  --readonly    open an existing database and refuse to write to it
  --import FILE load the SQLite 3 database FILE into the database, before any -c or -f
  --export FILE write the database as the SQLite 3 database FILE, after any -c or -f; FILE must not exist
  --listen PORT serve a web interface on PORT, after any -c or -f
  --host ADDR   with --listen, bind to ADDR (default 127.0.0.1; there is no login)
  --public DIR  with --listen, serve the files of DIR instead of the built-in page
```

With no `-c` and no `-f` it reads statements from stdin -- a statement ends at
a `;` outside quotes, comments and trigger bodies -- and offers `.tables`,
`.schema [TABLE]` (the `CREATE` statements as they were written), `.dump
[TABLE]` (a script that rebuilds the schema and the rows), `.indexes [TABLE]`,
`.mode`, `.headers`, `.help` and `.quit`.

```
$ sql catalog.db --mode table -c "SELECT title, price FROM book ORDER BY price"
+----------------------+-------+
| title                | price |
+----------------------+-------+
| A Wizard of Earthsea | 9.99  |
| The Dispossessed     | 12.5  |
+----------------------+-------+
2 rows
```

Exit status: 0 ok, 1 bad usage, 2 statement or store error.

`--import` and `--export` move a database between libsql and SQLite 3:

```
sql catalog.db --import old.sqlite     # a libsql database from an SQLite file
sql catalog.db --export copy.sqlite    # an SQLite file from a libsql database
```

The tool reads and writes SQLite's file format itself; it has no SQLite in it.

- **Import** reads any page size, UTF-8 and UTF-16 text, rowid and `WITHOUT ROWID` tables and
  overflow pages. It keeps rowids, `AUTOINCREMENT` counters, `user_version` and `application_id`.
  It checks every page number, offset and length, so a damaged file gives an error. It stops when
  a `-wal` file with changes or a hot journal is beside the file: checkpoint or close the database
  with SQLite first. It skips virtual tables with a warning.
- **Export** writes a file for which SQLite's `PRAGMA integrity_check` reports `ok`: one b-tree
  for each table and each index, the automatic indexes of `UNIQUE` and `PRIMARY KEY` constraints
  included. A `DATETIME` value becomes text. It does not overwrite a file.
- The test `sqlite_file` checks both directions against SQLite 3.45.1 itself, and gives the
  import truncated files, cycles of page pointers and random bytes.

[tools/sql/README.md](tools/sql/README.md#sqlite-files) has the limits of both.

`--listen PORT` serves a browser front end that works like DB Browser for
SQLite: the structure of the database, a grid to browse and edit a table, the
pragmas, and an Execute SQL tab. See [tools/sql/README.md](tools/sql/README.md).

## Performance

`benchmarks/bench_sql` runs a fixed set of statement shapes over a 200,000-row
table with two indexes and a 400,000-row joined table, and reports the median
ns/op of each together with the heap allocations it made. Run it pinned to a
core in Release; `--json` and `--csv` write the figures out, `--only` picks
workloads, `--no-cache` turns the read-checksum cache off and `--durable`
fsyncs every commit.

`benchmarks/bench_vs_sqlite` (built when both `SQL_BUILD_BENCHMARKS` and
`SQL_BUILD_CONFORMANCE` are on) runs the same kind of workloads, on the same
data and schema, against libsql and against the SQLite 3.45.1 amalgamation the
conformance harness fetches, and prints the two side by side. Each engine gets
its fastest honest setup: libsql with `durable(false)`; SQLite in WAL mode with
`synchronous=OFF`, a 256 MiB page cache, a 1 GiB mmap and `THREADSAFE=0`. Both
read every column of every row in place -- `sqlite3_column_*` on one side,
`Statement::each` on the other (`--materialize` makes libsql build a `Result`
instead). On a Xeon Gold 5420+ VM (GCC 13.3, one pinned core), with libsql
built plain Release and with profile-guided optimization (`tools/pgo-build.sh`,
see Building):

| workload | libsql | libsql PGO | SQLite | PGO / SQLite |
|---|---:|---:|---:|---:|
| `INSERT`, 2 indexes, prepared, batches of 1,000 | 3.89 µs | 3.63 µs | 4.85 µs | 0.75x |
| the same, one transaction per row | 9.2 µs | 8.9 µs | 11.9 µs | 0.75x |
| `INSERT` prepared and run once each | 9.3 µs | 8.9 µs | 14.3 µs | 0.63x |
| `SELECT ... WHERE id = ?`, prepared, own transaction | 1.45 µs | 1.27 µs | 1.86 µs | 0.68x |
| the same inside one read transaction | 0.53 µs | 0.48 µs | 0.72 µs | 0.67x |
| `SELECT ... WHERE id = ?` prepared and run once each | 1.46 µs | 1.35 µs | 4.18 µs | 0.32x |
| `SELECT id FROM item WHERE name = ?` | 1.82 µs | 1.66 µs | 2.03 µs | 0.82x |
| index equality returning ~200 rows | 55 µs | 44 µs | 72 µs | 0.61x |
| rowid range of 100 rows | 8.9 µs | 7.8 µs | 7.9 µs | 0.98x |
| index equality, `ORDER BY name LIMIT 10` | 69 µs | 54 µs | 83 µs | 0.64x |
| `count(*)` of ~200 rows through an index | 1.76 µs | 1.56 µs | 6.5 µs | 0.24x |
| `count(*)` of the whole table | constant | constant | 0.1 ns/row | |
| full scan with a predicate, per row | 24.1 ns | 24.7 ns | 34.7 ns | 0.71x |
| `GROUP BY` over a full scan, per row | 140 ns | 121 ns | 376 ns | 0.32x |
| `ORDER BY price LIMIT 100` over a full scan, per row | 53 ns | 51 ns | 54 ns | 0.95x |
| covering index scan returning 100,000 names, per row | 21.1 ns | 18.8 ns | 19.4 ns | 0.97x |
| `SELECT DISTINCT cat` (1,000 values) over 200,000 rows, per row | 2.1 ns | 1.7 ns | 1.9 ns | 0.89x |
| full sort of 200,000 rows, per row | 524 ns | 483 ns | 693 ns | 0.70x |
| join through an index, ~400 output rows | 265 µs | 237 µs | 368 µs | 0.64x |
| join with `GROUP BY` over 1,000 items | 1.16 ms | 0.91 ms | 1.29 ms | 0.71x |
| `UPDATE ... WHERE id = ?`, batches of 1,000 | 2.7 µs | 2.4 µs | 4.3 µs | 0.55x |
| `UPDATE` of an indexed column, batches of 1,000 | 6.1 µs | 5.8 µs | 10.4 µs | 0.55x |
| `UPDATE ... WHERE id = ?`, one transaction each | 7.3 µs | 6.7 µs | 7.8 µs | 0.86x |
| `DELETE` + re-`INSERT` by key, batches of 1,000 | 12.6 µs | 12.3 µs | 23.1 µs | 0.53x |
| `prepare` and discard a `SELECT` | 2.7 µs | 1.9 µs | 2.5 µs | 0.75x |
| `prepare` and discard a join | 3.7 µs | 2.6 µs | 5.2 µs | 0.51x |
| a trivial statement run once | 1.48 µs | 1.23 µs | 3.23 µs | 0.38x |

The SQLite column is from the plain build's tree, which compiles the
amalgamation with LTO; the PGO tree compiles it with `-fprofile-use`, no
profile and no LTO, which makes it 10-20% slower, so its own SQLite figures
are not used. A plain build is ahead on 23 of the 27, a PGO build on all 27.

On 2026-12-05 the store's read path and small commits were made faster (libnosql `docs/design.md`,
"Read path and small commits"). On a Cortex-X925 core (GCC 13.3, plain Release, one pinned core) the
same benchmark gives, before and after, with SQLite 3.45.1 beside them:

| workload | before | after | SQLite |
|---|---:|---:|---:|
| `SELECT ... WHERE id = ?`, prepared, own transaction | 684 ns | 568 ns | 997 ns |
| `SELECT ... WHERE id = ?` prepared and run once each | 590 ns | 514 ns | 1,925 ns |
| `SELECT id FROM item WHERE name = ?` | 801 ns | 724 ns | 985 ns |
| `count(*)` of ~200 rows through an index | 709 ns | 626 ns | 3,982 ns |
| `UPDATE ... WHERE id = ?`, one transaction each | 2,845 ns | 2,637 ns | 4,611 ns |
| a trivial statement run once | 559 ns | 466 ns | 1,482 ns |

The other rows did not change by more than the noise of 3 repetitions. A plain build is ahead of
SQLite on all 24 shared-database workloads on this host.

That table predates the work listed under "Measured again" below, which changed
most of the read paths; it stays as the record of the Xeon and of what PGO adds.

### Measured again, 2026-11-16

The same benchmark on a Cortex-X925 (aarch64, 3.9 GHz, GCC 13.3, one pinned
core), libsql built plain Release without LTO or PGO, median of five:

| workload | libsql | SQLite | libsql / SQLite |
|---|---:|---:|---:|
| `INSERT`, 2 indexes, prepared, batches of 1,000 | 1.76 µs | 2.60 µs | 0.68x |
| the same, one transaction per row | 4.50 µs | 6.79 µs | 0.66x |
| `INSERT` prepared and run once each | 4.54 µs | 7.73 µs | 0.59x |
| `SELECT ... WHERE id = ?`, prepared, own transaction | 0.56 µs | 0.99 µs | 0.57x |
| the same inside one read transaction | 0.27 µs | 0.37 µs | 0.74x |
| `SELECT ... WHERE id = ?` prepared and run once each | 0.57 µs | 1.91 µs | 0.30x |
| `SELECT id FROM item WHERE name = ?` | 0.79 µs | 0.97 µs | 0.82x |
| index equality returning ~200 rows | 22.2 µs | 36.8 µs | 0.60x |
| rowid range of 100 rows | 4.08 µs | 4.42 µs | 0.92x |
| index equality, `ORDER BY name LIMIT 10` | 26.9 µs | 40.2 µs | 0.67x |
| `count(*)` of ~200 rows through an index | 0.73 µs | 3.96 µs | 0.18x |
| `count(*)` of the whole table | constant | 0.1 ns/row | |
| full scan with a predicate, per row | 15.9 ns | 22.5 ns | 0.70x |
| `GROUP BY` over a full scan, per row | 90 ns | 180 ns | 0.50x |
| `ORDER BY price LIMIT 100` over a full scan, per row | 17.2 ns | 31.0 ns | 0.55x |
| covering index scan returning 100,000 names, per row | 12.6 ns | 13.4 ns | 0.94x |
| `SELECT DISTINCT cat` (1,000 values) over 200,000 rows, per row | 0.5 ns | 0.9 ns | 0.53x |
| full sort of 200,000 rows, per row | 160 ns | 334 ns | 0.48x |
| join through an index, ~400 output rows | 151 µs | 156 µs | 0.97x |
| join with `GROUP BY` over 1,000 items | 529 µs | 622 µs | 0.85x |
| `UPDATE ... WHERE id = ?`, batches of 1,000 | 1.35 µs | 2.85 µs | 0.47x |
| `UPDATE` of an indexed column, batches of 1,000 | 3.21 µs | 6.56 µs | 0.49x |
| `UPDATE ... WHERE id = ?`, one transaction each | 2.79 µs | 4.57 µs | 0.61x |
| `DELETE` + re-`INSERT` by key, batches of 1,000 | 7.21 µs | 15.4 µs | 0.47x |
| `prepare` and discard a `SELECT`, the same text again and again | 0.05 µs | 1.04 µs | 0.05x |
| `prepare` and discard a join, likewise | 0.05 µs | 2.25 µs | 0.02x |
| a trivial statement run once | 0.57 µs | 1.50 µs | 0.38x |

Ahead on all 27; the 24 that share one database came out ahead in each of
eight runs in a row, the closest being the join through an index (0.95x to
0.97x), the covering index scan and the rowid range. Before this round of work
the same build on the same machine was ahead on 17 (measured on one of its
slower Cortex-A725 cores, where the ranking is the same). The last three it
trailed on, and what changed:

- **Autocommit writes** were the commit path. The benchmark runs without
  `durable()`, and there every commit also rewrote one to three pages of
  libnosql's free-list tree. It now lists the few pages it retires in the meta
  page it writes anyway, the next commit takes them from there, and a
  single-row `UPDATE` writes its three tree pages and nothing else (5.80 µs to
  2.79 µs; the autocommit `INSERT`s gained a quarter the same way).
- **`SELECT DISTINCT` over an index** steps from one value to the next with a
  seek. The seek now tries the leaves next to the cursor's before searching a
  branch page whole, and a distinct that the index already decides keeps no
  set of the values seen: 2,857 instructions a value to 1,745.
- **`prepare` of a text prepared before** takes over the parsed and planned
  form of the statement that was discarded (see "Statements are kept" below).
  The two `prepare` rows measure that, since they prepare one text repeatedly;
  SQLite compiles it each time. A text libsql has not seen is parsed, which
  takes 1.15 µs for the `SELECT` of the first row against SQLite's 1.04 µs to
  parse and compile it: on a text that never repeats libsql is 10% behind.

The benchmark's workloads all had a usable plan already. Most of what this
round changed is plans that had none, which it does not show. On the same
200,000 items and 400,000 sales, per statement, one pinned Cortex-A725 core
(about half the speed of the X925 above):

| statement | before | after |
|---|---:|---:|
| 2,000 sales `JOIN item ON i.ts = s.ts - k`, no index on `ts` | 36.8 s | 49 ms |
| 2,000 sales `JOIN (SELECT id, ts FROM item) i ON i.id = s.item_id` | 4.5 s | 33 ms |
| 2,000 items `LEFT JOIN (SELECT item_id, sum(qty) ... GROUP BY item_id)` | 4.5 s | 113 ms |
| 300 items `LEFT JOIN sale s ON s.ts = i.ts`, no index on `ts` | 2.7 s | 87 ms |
| `SELECT name FROM item_v WHERE id = ?` (a view with a `WHERE`) | 15 ms | 3.0 µs |
| `SELECT qty FROM item_sales WHERE id = ?` (a view of a join) | 202 ms | 1.5 µs |
| `SELECT s.qty FROM sale s JOIN item_v v ON v.id = s.item_id WHERE s.id = ?` | 11 ms | under 0.2 ms |
| `SELECT count(*) FROM sale WHERE item_id IN (SELECT id FROM item WHERE cat < 10)` | 50 ms | 0.8 ms |
| `SELECT id FROM item WHERE cat = 5 OR cat = 7` | 7 ms | 41 µs |
| `SELECT id, price FROM item ORDER BY price` | 110 ms | 46 ms |
| `SELECT name FROM item ORDER BY name` | 67 ms | 38 ms |
| `SELECT id, name FROM item ORDER BY price LIMIT 100` | 13.8 ms | 6.6 ms |
| `SELECT id FROM item` | 10.5 ms | 7.6 ms |
| `SELECT * FROM item WHERE id >= ? AND id < ?` (100 rows) | 11.0 µs | 7.9 µs |
| `SELECT id, name, price FROM item WHERE price < 500` | 15.9 ms | 13.0 ms |

Tried and left out: fetching the rows an index names in batches, asking the
processor for their pages ahead (the batched key lookup of larger engines). On
this data it was slower on both kinds of core, and on a 1 GB table at most 14%
faster on the fast ones; the lookups it adds to find the pages cost about what
the overlapped cache misses save. Link-time optimization (`SQL_LTO`) is worth a
few percent on writes and nothing on reads.

What the engine does to get there:

- **Statements are kept.** A text run through `exec` is parsed and planned
  once and found again by its text. A prepared statement that is discarded
  leaves its parsed and planned form in a pool of the same size
  (`statementCacheSize`, 32 by default; 0 turns both off), and `prepare` of
  that text takes it out again instead of parsing: the plan cache of a server
  engine, keyed by statement text. A form in the pool belongs to no statement,
  so two live statements never share one, and it follows schema changes as a
  statement the caller kept does.
- **Checksums verified once.** libnosql checksums every page; libsql turns on
  its read cache by default, so a page verified since it was last written is
  not re-hashed on every read (every remembered check expires after a minute,
  and writes always verify). `cacheReadChecksums(false)` restores
  verify-every-read.
- **Rows decode in two phases.** A row record starts with a header of type
  codes, so a column is found without parsing the ones before it. A scan
  decodes first only the columns its filters (or an `ORDER BY ... LIMIT`'s
  sort keys) read, and the rest only for rows that pass; columns nothing reads
  are never decoded.
- **Filters test the stored row.** A comparison of a column with a numeric
  constant is tested on the row's record before the row is decoded: the scan
  walks the type codes to that column and compares the stored integer or real
  where it lies, so a row the filter rejects is never decoded. The predicate
  scan, which rejects 199 of every 200 rows, went from 41.5 ns to 24 ns a row.
- **Comparisons without the interpreter.** `column <op> constant` and
  `column <op> column` compare the two values directly when affinity cannot
  change either, instead of evaluating three expression nodes.
- **Index-only scans and exact windows.** When an index holds every column a
  query reads, the table is never touched; equality and ranges on key and
  index parts become exact key windows that are not re-checked per row.
- **The store counts.** Every branch page in libnosql records how many entries
  lie under each child, so `count(*)` over an exact window, and an `OFFSET`
  over one, take O(log n) instead of visiting the entries (an `OFFSET` of
  150,000: 2.2 µs).
- **Top-N.** `ORDER BY ... LIMIT n` keeps only rows that can still make the
  cut; a row that cannot is dropped after its sort keys are computed, before
  the rest of it is decoded or copied. When the first sort term is a stored
  column, such a row is dropped earlier still: its stored number is compared
  with the last row kept before anything is decoded.
- **Sorting compares bytes.** Each row's `ORDER BY` values are encoded once
  into one string that orders as the rows do -- NULL placement, collation and
  direction included -- and the sort compares the first eight bytes of two
  such keys as one integer, looking further only when they agree.
- **One call per row.** A row read from a table reaches the caller's
  `Statement::each` callback through one out-of-line call into the scan and
  one out of it; the record and key decoders are inlined into the scan.
  `SELECT id FROM t` went from 646 instructions a row to 392.
- **No sort the key already makes.** An `ORDER BY` of the key parts after the
  pinned ones streams the rows as the window yields them (backward for
  `DESC` over a unique key), and a lone `min()` or `max()` of such a part is
  one seek. isvc's `WHERE record_id = ? ORDER BY slot` over 50 rows of 512-byte
  blobs went from 50 allocations to none through `each`, and its
  `MAX(slot)` from a scan of the record to one row.
- **Hash joins.** An equality join with no usable index on the inner side
  reads that side once and buckets it by the join key -- SQLite's automatic
  index -- instead of re-reading it for every outer row. The inner side may be
  a table of any size (up to 1 GiB of cached cells; the statement memory limit
  applies), the rows of a sub-query, view or CTE, and the right side of a
  `LEFT JOIN`.
- **Filters go into views.** The terms of a `WHERE` that read only a view or a
  `FROM` sub-query are applied inside it, so it reads by its own keys and
  indexes and returns only the rows the outer query keeps; a view joined on a
  key of its table runs once per outer row with the join term inside it, like
  a join to the table. This holds for a plain `SELECT ... FROM ... WHERE`; a
  sub-query with `GROUP BY`, `DISTINCT`, a window, `ORDER BY`, `LIMIT` or a
  compound operator, and a CTE, are materialized whole as before.
- **`IN (SELECT ...)` and `OR` probe.** `c IN (SELECT ...)` with an
  uncorrelated sub-query looks `c` up for each value the sub-query returns
  instead of reading the table (unless the values number more than an eighth
  of its rows), and `c = 1 OR c = 2` is planned as `c IN (1, 2)`.
- **Flat hash tables.** `GROUP BY`, `DISTINCT`, `count(DISTINCT ...)` and
  `IN (SELECT ...)` key sets are open-addressing tables over one byte buffer,
  reused from run to run.
- **Nearby seeks stay in the leaf.** A source keeps its cursor between opens,
  and a seek that lands in the cursor's current leaf skips the descent from
  the root. One that misses the leaf but lands under a branch page of the
  cursor's path starts there instead of at the root (read transactions), which
  is where the rows an index range names, a join's probes and an `IN` list's
  values usually land.
- **Page searches guess first.** A descent knows the separators either side
  of the page it enters, so it guesses the target's slot from them and
  gallops out from the guess. Rowid keys and most index keys land within one
  or two probes, where a binary search takes six or seven dependent cache
  misses; keys compare eight bytes at a time, inline. A join through an index
  went from 420 µs to 252 µs.
- **Cheap commits.** A small commit records the pages it frees, and the roots
  of up to six recently written tables, in the meta page it writes anyway,
  so it rewrites neither a free-list page nor the catalog: an autocommit
  `UPDATE` went from 13.1 µs to 7.5 µs.
- **Cheap prepare.** Statement trees live in a per-statement arena, keywords
  are recognized through one small static table, and a per-connection cache of
  parsed batches means `exec` of a repeated text plans once.
- **Text stays in the page.** A `SELECT` leaves the text and blobs it reads
  where the store keeps them: a `Value` can borrow its bytes, so a table or
  index read sets a pointer and a length instead of copying. Rows reach a
  `Statement::each` callback that way; a `Result`, a sort, a cache or a copy
  takes its own bytes.
- **Small cells.** A `Value` is a 32-byte tagged union rather than a
  `std::variant` of a string and a vector: up to 24 bytes of text sit inside
  the cell, and copying, swapping or resetting one is a few stores. With
  borrowed text, a rowid range went from 13.7 µs to 8.9 µs and a covering scan
  from 24.8 ns to 21.1 ns per row (plain build).
- **No copies on the way out.** Result rows hold up to four values inline and
  wider rows share a few chunks of their `Result`; an output that is a plain
  column takes or borrows its value from the row instead of copying it, and
  outputs that are a consecutive run of one table's columns go out as the row
  itself; `Statement::each` skips building a `Result` altogether.

## Long runs

A database is expected to stay up for months, so "does not grow" is treated as a
correctness property rather than a nicety. `tests/test_soak.cpp` replaces
`operator new` to count live bytes and blocks exactly, reads the allocator's own
footprint through `mallinfo2`, and watches the store file on disk. It brackets a
warm-up phase and a much longer measured phase and compares them.

At a fixed data size, every workload measured comes out at **zero** growth in
live bytes, live blocks and allocator footprint, and the store file does not move
a byte. That holds at the default length and unchanged at twenty times it:

| workload | measured phase at `LIBSQL_SOAK_SCALE=20` |
| --- | --- |
| one-off `exec`, parsed and planned every call | 480,000 statements |
| prepared statements re-run | 480,000 executions |
| statements prepared and discarded per request | 160,000 prepares |
| random insert/update/delete over a bounded key space | 20,000 transactions, 400,000 operations |
| 512 KiB blob rewritten and read back | 8,000 rounds |
| join with `GROUP BY` over 1,000 rows | 24,000 queries |
| `FOR JSON` and a reused `JsonWriter` over a join | 80,000 renders |
| `CREATE TABLE` / load / `DROP TABLE` cycles | 4,000 |

Set `LIBSQL_SOAK_SCALE=20` (or higher) to lengthen the measured phase; the whole
run above takes forty seconds. Under a sanitizer the same test runs a short
version and reports without asserting, because the sanitizer supplies the
allocator the figures would be about — there it is looking for memory errors and
leaks, and the measuring is left to the ordinary build.

Two things do grow, both on purpose. A database that gets bigger needs a bigger
working set: a deeper tree dirties more pages per commit, and libnosql keeps some
of those buffers to reuse. That cost converges rather than keeping pace with the
traffic — the soak does the same work twice over a growing table and requires the
second half to cost no more than the first. And a transaction holds its dirty
pages until it commits, so a single enormous transaction needs memory in
proportion; libnosql caps that at its `dirtyLimit` and raises `OutOfMemory`
rather than letting the process run away. Both bounds are the store's, and
neither depends on how long the process has been up.

Fragmentation is measured, not assumed: allocator footprint is sampled
separately from live bytes, so a heap that grew while holding the same amount of
data would fail even though nothing leaked. The store's file mapping does not go
through `malloc`, so neither figure is disturbed by how much of the file happens
to be paged in.

`FOR JSON` is built to the same rule. The renderer counts the document before
it writes it, so the output buffer is sized once and exactly instead of doubling
its way there, and it formats numbers, datetimes and blobs into stack buffers
rather than into temporary strings. The clause keeps one writer per thread for
the life of the process, which is why running the same query a million times
leaves the plan and the buffers where they were.

Scratch that outlives a statement is bounded so that one unusual query cannot
pin memory for the life of the process: a plan's sort buffer, group table and
DISTINCT/IN key sets are given back after a run that made them larger than the
connection's `scratchRetain` (see Memory below), as are a join's row cache and
hash table and a sort's encoded keys, a result is pre-sized from the
previous run only up to 65,536 rows, the parser's per-thread token buffers are
kept only up to 4,096 tokens and four at a time, and an `ORDER BY` larger than
the sort memory goes to a temporary file rather than the heap. A statement's
parse tree lives in a few arena blocks of its own, freed together, so dropping
statements leaves no small holes behind.

The flat key sets used for grouping and DISTINCT/IN grow only for a new key,
not for a repeated key at the load limit. A failed allocation while adding key
bytes cannot publish a partial member. The soak suite injects these failures
and checks that existing keys survive and insertion can be retried; it also
requires zero allocations and unchanged retained bytes for repeated keys at
the load limit.

### Memory

What a `Database` keeps between statements so as not to allocate it again is
set by a profile, and each figure can be set on its own as well (an explicit
setting wins whatever order it is given in):

```cpp
sql::Database db = sql::Database::configure()
                       .memoryProfile(sql::MemoryProfile::Compact)
                       .statementCacheSize(16)
                       .open(path);
```

| profile | `statementCacheSize` | `scratchRetain` | `sortMemoryLimit` | `arenaBlockSize` |
|---|---:|---:|---:|---:|
| `Compact` | 8 | 64 KiB | 8 MiB | 1 KiB |
| `Balanced` (default) | 32 | 2 MiB | 64 MiB | 4 KiB |
| `Throughput` | 128 | 16 MiB | 256 MiB | 16 KiB |

- `statementCacheSize`: one-off statement texts kept parsed and planned, per
  `Database` and per transaction; 0 turns the cache off.
- `scratchRetain`: per-run working memory a statement keeps for its next run.
- `sortMemoryLimit`: what an `ORDER BY` holds before it spills to a temporary
  file.
- `arenaBlockSize`: the block size of each parsed statement's arena.
- `statementMemoryLimit`: the working memory one statement (group tables, `DISTINCT` key sets, materialized rows) may
  use before it fails with an error instead of the process running out of memory. Approximate, since row text is
  not counted. 0 (no limit) by default; `Compact` sets 128 MiB. `PRAGMA hard_heap_limit` sets the same limit.

A reader from `openReader()` keeps the figures of the `Database` it came from. `openHandle()` is the same for a
writable handle: another connection to the open store, with its own transactions, statements and counters, that takes
turns with the others on the writer slot (waiting up to `busyTimeout`).

The soak also re-checks, at every sample point, that each index returns exactly
what a full scan finds. A stale index entry is the failure mode that a long run
produces and a short one hides.

### Settings for a small device

These values are starting points for a small device. They were not tuned on real hardware, so adjust them to the device; the defaults suit a large machine.

```cpp
auto db = sql::Database::configure()
    .memoryProfile(sql::MemoryProfile::Compact) // includes the 128 MiB statement limit
    .dirtyLimit(32u << 20)                      // default 256 MiB
    .bufferCache(4u << 20)                      // default 32 MiB
    .open(path);
```

## Errors

Everything the SQL layer rejects throws `sql::Error`, carrying a
`sql::ErrorCode`: `SyntaxError`, `Unsupported`, `InvalidArgument`,
`NoSuchTable`, `TableExists`, `NoSuchColumn`, `AmbiguousColumn`, `NoSuchIndex`,
`IndexExists`, `TypeMismatch`, `ConstraintViolation`, `BadTransaction`,
`ReadOnly`, `Runtime`, `Busy`, `Interrupted`, `Internal`, and, for remote
databases, `Connection`, `Protocol` and `PermissionDenied`. A
`ConstraintViolation` also says which kind through `Error::constraint()`
(`PrimaryKey`, `Unique`, `NotNull`, `Check`, `ForeignKey`, `Trigger`, ...).
Messages are SQLite's where SQLite has one ("UNIQUE constraint failed: t.a",
"no such column: x"); the PostgreSQL build words constraint errors as
PostgreSQL does (see docs/postgresql.md). Planning errors are `InvalidArgument`, errors while
running are `Runtime`, an unknown function is `Unsupported`. Storage-level
failures keep arriving as `nosql::Error`.

## Where it differs from SQLite

Deliberately, and nowhere else:

- the `DATETIME` storage class and `FOR JSON`, above;
- `Database::exec` runs a batch without transaction control as one
  transaction (`sqlite3_exec` commits each statement);
- primary key columns are always `NOT NULL`; tables with a declared key are
  clustered by it, so an unordered scan comes out in key order; their hidden
  rowids are never reused;
- double-quoted strings are always identifiers, never string literals
  (SQLite's recommended `DQS=0`);
- `EXPLAIN` lists libsql's plan operators rather than VDBE byte code, and
  `EXPLAIN QUERY PLAN` wording is close to SQLite's but not identical;
  `sqlite_schema.rootpage` is the object's id;
- attached databases are separate libnosql stores and commit one after the
  other, not atomically together (as SQLite in WAL mode);
- only `ORDER BY` spills to a temporary file; grouping, `DISTINCT`, compound
  selects, window partitions and materialized sub-queries stay in memory;
- `BEGIN EXCLUSIVE` does not block readers, which are lock-free snapshots;
  `PRAGMA busy_timeout = 0` (the default) makes a writer wait for the writer
  slot as long as it takes rather than fail at once, since the threads sharing
  a `Database` expect to take turns; `VACUUM` compacts nothing in place
  (`VACUUM INTO` copies).
- an unordered scan may come out in index order: a scan that a narrower index
  covers reads that index, as SQLite does.

Not implemented: `CREATE VIRTUAL TABLE` and every module (FTS, R*Tree,
`generate_series`, ...), `load_extension()`, a built-in `REGEXP` function (register one
named `regexp` and the operator works), SQLite's file format inside the library (the `sql`
tool converts both ways), and the parts of the `sqlite3_*` C interface that [In place of SQLite](#in-place-of-sqlite) lists. Each is reported as an error
("no such module: fts5") rather than misread.

## The Transact-SQL dialect

A build with `-DSQL_DIALECT=mssql` reads Transact-SQL, the language of Microsoft SQL Server, in place of the
language of SQLite: `TOP`, `[names]`, `IDENTITY`, `ISNULL`, `CONVERT`, `DATEADD`, `OUTPUT`; batches with variables,
`IF`, `WHILE`, `TRY ... CATCH`, `THROW` and transactions; stored procedures with `OUTPUT` parameters; and
functions that queries call. The storage, the planner and the C++ interface are the same.

```tsql
CREATE PROCEDURE Transfer @From INT, @To INT, @Amount DECIMAL(18, 2) AS
BEGIN TRY
    BEGIN TRAN
    UPDATE Accounts SET Balance -= @Amount WHERE Id = @From
    IF (SELECT Balance FROM Accounts WHERE Id = @From) < 0
        THROW 50001, 'not enough money', 1
    UPDATE Accounts SET Balance += @Amount WHERE Id = @To
    COMMIT
END TRY
BEGIN CATCH
    IF @@TRANCOUNT > 0 ROLLBACK;
    THROW
END CATCH
```

`db.exec("EXEC Transfer 1, 2, 40")` runs it. The build also reads cursors, table variables, table-valued functions
with `CROSS APPLY`, `MERGE`, `UPDATE ... FROM`, `FORMAT`, and the catalog views (`sys.objects`,
`INFORMATION_SCHEMA`), triggers with `inserted` and `deleted`, `OPENJSON` and `GOTO`. A text compares without regard to case, as in SQL Server. `Database::execAll` gives all
result sets of a batch.

The `sql` tool of this build serves a database over TDS (`--tds PORT`). The server is compatible with SQL Server
clients: Microsoft.Data.SqlClient, System.Data.SqlClient, sqlcmd and python-tds are tested, also with TLS. Each
connection has its own session. Writers take turns on the writer slot and do not fail: a batch that can write
waits for it at its first statement, and a transaction that only read sees the newest data when it starts to write
(READ COMMITTED). The requests of the connection that holds the slot never wait behind the writers that wait for it,
so many clients cannot hang the server.

A database file belongs to the dialect that made it: a build for another dialect refuses it.
[docs/mssql.md](docs/mssql.md) lists what the build reads, where it differs from SQL Server (types, dates,
transactions), what is left (exact decimals, `PIVOT`, bulk load), and how to add a dialect.

## The PostgreSQL dialect

A build with `-DSQL_DIALECT=postgresql` reads the SQL of PostgreSQL 16 and PL/pgSQL in place of the language of
SQLite: `x::type`, `SERIAL` and `IDENTITY`, `ILIKE`, `SIMILAR TO` and `~`, `= ANY (array)`, arrays, dates with
intervals, `ON CONFLICT`, `RETURNING`, `DELETE ... USING`, `SELECT DISTINCT ON`, `FETCH FIRST`,
`ALTER TABLE ... ALTER COLUMN ... TYPE ... USING`, `ADD | DROP | VALIDATE | RENAME CONSTRAINT`, sequences
(`CREATE SEQUENCE`, `nextval`, `currval`, `setval`), foreign keys that are always checked, NULLs that sort last,
dollar-quoted strings, `LATERAL`, `WITH ORDINALITY`, set-returning functions in the select list,
`GROUP BY ROLLUP | CUBE | GROUPING SETS`, `WITHIN GROUP`, the jsonb operators (`@>`, `?`, `#>`, `||`, `-`),
enum types (`CREATE TYPE ... AS ENUM`, ordered by their labels), domains (`CREATE DOMAIN` with `NOT NULL`, `CHECK
(VALUE ...)` and `DEFAULT`), `MERGE`, `INSERT`, `UPDATE` and `DELETE ... RETURNING` in a `WITH`, the views of
`information_schema` and `pg_catalog` that programs read most, and the
functions of PostgreSQL (`to_char`, `date_trunc`, `age`, `split_part`, `format`, `generate_series`, `unnest`,
`string_agg`, `regexp_matches`, `jsonb_each`, ...). Names fold to lower case and result columns have PostgreSQL's
names (`count`, `?column?`). `INSERT` and `UPDATE` convert values to the column's type as PostgreSQL does
(`varchar(n)`, `numeric(p, s)`, `smallint`, `boolean`, `date`, arrays, `jsonb`), with PostgreSQL's errors.

```sql
CREATE TABLE accounts (id SERIAL PRIMARY KEY, owner TEXT NOT NULL, balance NUMERIC(18, 2) NOT NULL DEFAULT 0);

CREATE PROCEDURE transfer(src INT, dst INT, amount NUMERIC) LANGUAGE plpgsql AS $$
DECLARE
    left_over NUMERIC;
BEGIN
    UPDATE accounts SET balance = balance - amount WHERE id = src RETURNING balance INTO left_over;
    IF left_over < 0 THEN
        RAISE EXCEPTION 'not enough money in account %', src USING ERRCODE = 'check_violation';
    END IF;
    UPDATE accounts SET balance = balance + amount WHERE id = dst;
END
$$;
```

`db.exec("CALL transfer(1, 2, 40)")` runs it; the exception rolls back the statement. `DO $$ ... $$` runs a block
at once. PL/pgSQL has variables, `IF`, `CASE`, the loops, `FOR r IN query`, `RETURN NEXT` and `RETURN QUERY`,
`EXECUTE ... INTO ... USING`, cursors, `GET DIAGNOSTICS`, and `BEGIN ... EXCEPTION WHEN unique_violation THEN ...`,
which undoes the work of the block. `RAISE NOTICE` goes to `Database::setMessageHook`. Errors carry their
SQLSTATE. `SET`, `SHOW` and `current_setting` keep the settings of the connection.

The `sql` tool of a PostgreSQL build reads `$$` bodies at its prompt and in `-f` scripts, and its web page (`--listen`)
names the dialect, colors PostgreSQL and writes PostgreSQL types; `demo/sales_demo_postgresql.sqldb` is the demo
database for it.

A database file belongs to the dialect that made it. [docs/postgresql.md](docs/postgresql.md) lists what the
build reads, the types and how they are stored (`numeric` is not exact, arrays are JSON, dates are text), where
it differs from PostgreSQL, and what is left (composite types, the rest of `pg_catalog`, the wire protocol).

## Building

libnosql, libbufs, libhttp, librpc and libcore are git submodules in `deps/`. Run
`git submodule update --init` after the clone. To build against other checkouts,
set `SQL_NOSQL_DIR`, `SQL_BUFS_DIR`, `SQL_HTTP_DIR`, `SQL_RPC_DIR` and
`SQL_LIBCORE_DIR`. An installed libnosql wins over the submodule.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

Options: `SQL_DIALECT` (`sqlite`, `mssql` or `postgresql`; see [The Transact-SQL dialect](#the-transact-sql-dialect) and [The PostgreSQL dialect](#the-postgresql-dialect)), `SQL_WITH_REPORTS` (the `sql` tool's report designer, runner and PDF, Excel, Word and CSV export; on, and needs `SQL_WITH_REMOTE`; see
[docs/reports.md](docs/reports.md)), `SQL_BUILD_TESTS`, `SQL_BUILD_EXAMPLES`, `SQL_BUILD_TOOLS`,
`SQL_BUILD_BENCHMARKS`, `SQL_BUILD_PYTHON`, `SQL_BUILD_SQLITE3_API` (`libsqlite3`: libsql behind the C interface of
SQLite, see [In place of SQLite](#in-place-of-sqlite)), `SQL_BUILD_CONFORMANCE` (the
SQLite differential harness; downloads the SQLite 3.45.1 amalgamation as a
test-only oracle), `SQL_ENABLE_ASAN`, `SQL_LTO` (link-time optimization; off,
since it measured slower on scans here), `SQL_PGO` (`GENERATE` or `USE`, with
`SQL_PGO_DIR` for the profiles). Benchmarks and
the Python binding are off by default; the binding is experimental and has not
been through the robustness review the C++ library has. When libsql builds
libnosql itself it compiles only the pieces it needs (`NOSQL_WITH_BLOB` for
the tests and the binding; `NOSQL_WITH_MQ` and `NOSQL_WITH_REPLICATION` off).
A profile-guided build is 5-40% faster than a plain one (see Performance);
`tools/pgo-build.sh <builddir> [cmake args]` configures with
`SQL_PGO=GENERATE`, trains on `bench_sql` and rebuilds the same tree with
`SQL_PGO=USE`. Train and ship from the same build tree: the profiles are keyed
by object paths.

On Windows, build with clang-cl and Ninja 1.10 or later. All tests pass there
(2026-12-02; the Transact-SQL build 2026-12-06), except the browser tests of the web page. Obey these rules on
Windows:

1. Give each thread that runs deep statements an 8 MB stack. libsql's own
   executables link with `/STACK:8388608`.
2. Do not expect `VACUUM` to make the file smaller. libnosql cannot cut a
   mapped file there, and it uses the free pages again.
3. Give `--public` to the `sql` tool to serve its web page. The Windows build
   does not put the page into the executable, and the browser tests need it
   there.

C++17, 64-bit,
Linux and Windows, no third-party dependencies beyond libnosql itself. GCC 9.4
with CMake 3.16 -- NVIDIA JetPack 5.1.2's Ubuntu 20.04 -- is the oldest
toolchain the code is written for; nothing beyond C++17 is used.

## License

Apache License 2.0; see [LICENSE](LICENSE) and [NOTICE](NOTICE).

libsql is not affiliated with or endorsed by Microsoft. "SQL Server" and "T-SQL" are trademarks of Microsoft.

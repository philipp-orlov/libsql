# libsql and SQLite: the differences and what is left

State on 2026-12-05, libsql 1.0.26.1205, compared with SQLite 3.45.1.

This document is a record. It lists each known difference in function between libsql and SQLite, and each
part of SQLite that libsql does not have, with the reason and the place to start. The README has the
short lists; this document has the reasons.

## 1. What is the same

- The SQL language of SQLite 3.45 and its results. All 5.9 million records of the sqllogictest corpus pass
  against SQLite 3.45.1. A differential fuzzer compares the two engines.
- 172 functions of the C interface, with SQLite's result codes and messages. `tests/sqlite3_api/test_sqlite3_api.c`
  (484 checks) is compiled against libsql and against SQLite; both runs must pass.
- SQLite 3 database files, through the `sql` tool: `--import` reads one and `--export` writes one. The
  test `sqlite_file` checks both directions against SQLite.

## 2. Differences in function

### 2.1 The file

| Subject | SQLite | libsql |
|---|---|---|
| File format | SQLite 3 pages and records | libnosql store: copy-on-write pages, XXH3-64 checksum on each page |
| Files beside the database | `-wal`, `-shm` or `-journal` | none |
| An SQLite file given to the library | opens | refused with `SQLITE_NOTADB`; convert it with `sql --import` |
| `PRAGMA journal_mode` | changes the journal | accepted; reports `wal`; nothing to do |
| `PRAGMA wal_checkpoint` | copies the log into the file | puts every commit on the disk (`nosql::Env::sync`) |
| `PRAGMA synchronous` | for one connection; `NORMAL` in WAL mode loses commits only at a power loss | for the store and all its handles; `FULL`, `EXTRA`: each commit is flushed; `NORMAL`, `OFF`: one flush in each sync interval (1 second), and a crash of the process can also lose that interval |
| `PRAGMA fullfsync` | macOS: off; on, a commit empties the drive's cache | the same, for the store and all its handles; on unless `Options::flushDriveCache(false)` |
| `VACUUM` | rebuilds the file in place | compacts nothing in place; `VACUUM INTO` copies |
| `sqlite_schema.rootpage` | root page number | the id of the object |
| `sqlite_sequence` | a table that SQL can write | kept in the catalog; SQL reads it and cannot write it |

### 2.2 The language

- **Storage classes:** libsql adds `DATETIME`. The export to an SQLite file writes it as text.
- **`FOR JSON`:** libsql adds the clause. SQLite does not have it.
- **Primary keys:** Primary key columns are always `NOT NULL`. SQLite permits NULL in a primary key of a rowid
  table. An import stops at such a row.
- **Clustered tables:** A table with a declared key is clustered by it, so an unordered scan comes out in key
  order. Hidden rowids of such tables are never reused.
- **Double quotes:** A double-quoted string is always an identifier (SQLite's `DQS=0`). SQLite, by default,
  reads it as a string literal when no column has that name.
- **`EXPLAIN`:** It lists libsql's plan operators, not VDBE byte code. `EXPLAIN QUERY PLAN` wording is close
  to SQLite's and not identical.
- **Attached databases:** Each is a separate store. A transaction over two of them commits one after the other,
  not atomically together. SQLite in WAL mode behaves the same; SQLite with a rollback journal is atomic.
- **Memory of a statement:** Only `ORDER BY` spills to a temporary file. Grouping, `DISTINCT`, compound
  selects, window partitions and materialized sub-queries stay in memory.
- **Locking:** `BEGIN EXCLUSIVE` does not block readers. A reader is a lock-free snapshot.
- **`busy_timeout = 0`:** A writer waits for the writer slot. SQLite fails at once.
- **`PRAGMA synchronous` inside a transaction:** It takes effect when the transaction ends. SQLite refuses it.
- **Scan order:** An unordered scan can come out in index order when a narrower index covers it. SQLite does
  the same, but not always for the same statements.
- **Index keys:** An index key has a size limit of about 1000 bytes. SQLite has no such limit.
- **`REGEXP`:** No built-in function, as in SQLite. A function named `regexp` that the caller registers gives
  the operator.
- **`Database::exec` (C++):** A batch with no transaction control runs as one transaction. `sqlite3_exec`
  commits each statement, in both libraries.

### 2.3 The C interface

- **A statement runs whole at its first `sqlite3_step`.** Its rows wait in memory for the steps that follow.
  SQLite computes one row for each step. Effects: memory for a large result; `sqlite3_interrupt` stops a statement only during
  its first step; a write statement that returns rows has done all its writes after step one.
- **`sqlite3_column_decltype`** answers after the first step, not before it.
- **`sqlite3_busy_timeout(db, 0)`** waits for the writer.
- **The busy handler** is asked outside transactions only. Inside `BEGIN`, a writer that lost its place gets
  `SQLITE_BUSY` at once, because a new try cannot succeed.
- **Collations of the caller's** order comparisons, `ORDER BY`, `GROUP BY`, `DISTINCT` and joins. They
  cannot order a `PRIMARY KEY`, a `UNIQUE` constraint or an index: the `CREATE` statement fails. Reason: a
  stored key is a byte string that must compare the same in every process, and a callback can change.
- **A collation belongs to the process,** not to one connection. The last registration of a name serves all
  connections. A collation keeps a label for each distinct text it compared, until it is replaced or removed.
- **Functions of the caller's** receive text as UTF-8. `sqlite3_get_auxdata` always returns NULL, which
  SQLite permits. The parser accepts a function name that any connection of the process registered; the
  planner then reports "no such function" for a connection that does not have it.
- **`sqlite3_blob_*`** works on a copy of the value. A write stores the whole value again.
- **`sqlite3_backup_step`** copies everything at the first call, in one transaction, through SQL. Only
  `main` can be copied. The page counts it reports are not pages.
- **`sqlite3_trace_v2`** reports the statements the caller runs, not the statements inside triggers. The
  profile time is the time of the first step.
- **`sqlite3_limit`** keeps the numbers and does not enforce them.
- **`sqlite3_db_config`, `sqlite3_config`** accept the calls; most options have no effect.
- **The memory functions** (`sqlite3_memory_used` and relatives) are stubs.
- **Two `sqlite3_open` calls on one file in one process** share one store. In SQLite each has its own page
  cache and they lock each other.

### 2.4 Import and export of SQLite files

- The import stops when a `-wal` file with changes or a hot journal is beside the file.
- The import skips virtual tables and their shadow tables, statistics tables, and any index, view or trigger
  that libsql refuses. It prints a warning for each.
- The import is not one transaction. A failed import keeps what it loaded.
- The export writes 4096-byte pages, UTF-8, schema format 4, no free pages. It does not overwrite a file.
- The export skips a `STRICT` table with a `DATETIME` column, objects that use `FOR JSON`, and expression
  or partial indexes on tables that hold `DATETIME` values.
- Known defect: a column written `UNIQUE PRIMARY KEY DESC` can get the wrong order in its automatic index.
- Not checked by the export: a view or trigger that calls a function SQLite does not have.

## 3. What is left

A program that calls a missing function does not compile or link. It never fails at run time for this reason.
The size words (small, medium, large) are estimates; no item was measured.

### 3.1 Small: wrappers on what the engine has

| Item | Reason it is missing | Where to start |
|---|---|---|
| `sqlite3_strglob`, `sqlite3_strlike` | Left out for scope only. | The `GLOB` and `LIKE` matchers of the engine; a wrapper in `src/sqlite3_api.cpp`. |
| `sqlite3_collation_needed`, `16` | Left out for scope only. | The planner's "no such collation sequence" error in `plan_select.cpp`: call the callback, then plan one more time. The callback registers on a connection, and a collation here belongs to the process. |
| `sqlite3_status`, `db_status`, `stmt_status` | Most counters describe SQLite internals that libsql does not have (lookaside, page cache, VM steps). A 0 that looks like a measurement can mislead a monitor. | Return 0 for those. Real numbers exist for memory (the allocator) and for the store (libnosql statistics). |

### 3.2 Medium: a bounded engine change

A durability mode with SQLite's promise for `synchronous = NORMAL` in WAL mode is also in this group: no flush
at a commit, and nothing lost when only the process stops. libnosql keeps the newest meta page in memory under
`Lazy` and `None`, so a stopped process loses the commits since the last sync. The start is a meta page written
at each commit with no flush, with the manifest of a sealed commit to detect a meta whose data did not arrive.

| Item | Reason it is missing | Where to start |
|---|---|---|
| `sqlite3_progress_handler` | SQLite calls it every N opcodes of its virtual machine. libsql has no virtual machine. | A counter in the row loops of the executor, at the points that serve `sqlite3_interrupt`. N then counts rows, not opcodes. |
| `sqlite3_set_authorizer` | SQLite calls it during prepare for each table read, column read, write and function call, with about 30 action codes. The planner has no such events. | A call at each name resolution in `plan_*.cpp` and in the DDL paths. A change of authorizer must make prepared statements plan again (see `functionStamp`). |
| `sqlite3_serialize`, `deserialize` | They exchange the bytes of an SQLite file. libsql's file is another format. | `tools/sql/src/sqlite_file.cpp` converts both ways. Move it into the library and let the writer write to memory. The same move lets `sqlite3_open` import an SQLite file. |
| Pointer values and subtypes (`bind_pointer`, `value_pointer`, `result_pointer`, `result_subtype`, `value_subtype`) | They attach data to a value that travels between functions. A value in libsql has no place for it; a new field is a cost on the hot path of the evaluator. | A side slot in `FuncContext` for a result that goes straight into the next function call. Users are mostly extensions. |
| `sqlite3_preupdate_hook` | Needs the old row before each write. Only the session extension uses it. | `Writer::update` and `remove` in `dml.cpp`, beside the update hook. |
| Row-at-a-time `sqlite3_step` | The C layer runs a statement whole. | `Statement::each` streams in C++. A stepping cursor needs a statement that can stop and continue, or a second thread. |
| Collations of the caller's in stored keys | A stored key must not depend on a callback. | Possible as an opt-in: store the text, compare through the callback, and refuse to open the store when the collation is not registered. This needs a comparator in libnosql trees. |
| `sqlite3_backup` in steps, and of attached databases | The copy is one SQL transaction. | A page-level copy of the libnosql store from one snapshot. |

### 3.3 Large, or a bad fit for the design

| Item | Reason it is missing |
|---|---|
| Virtual tables (`sqlite3_create_module`, `CREATE VIRTUAL TABLE`) | The engine needs four things it does not have: the statement in the parser and catalog; a planner that negotiates with `xBestIndex`; writes through `xUpdate`; the module's part in commit and rollback. Read-only table functions are the cheap part: the planner already has row generators (pragma functions, `sqlite_sequence`). |
| FTS3, FTS4, FTS5, R*Tree, `generate_series`, `dbstat` | These are SQLite source that uses SQLite internals, not modules to load. libsql needs its own full-text and spatial indexes behind those names. `generate_series` alone is small. |
| `sqlite3_load_extension`, `load_extension()` | An extension calls SQLite through a table of about 300 function pointers. libsql has 172 functions; a missing entry is a crash inside the extension. Most extensions also need virtual tables or pointer values. |
| Sessions (`sqlite3session_*`, changesets) | A separate extension with its own binary format. Standard SQLite builds do not include it. |
| Snapshots (`sqlite3_snapshot_*`) | They save a position in the WAL. libsql has no WAL. A saved snapshot must hold old pages until it is freed, and the store offers that only to an open read transaction. Standard SQLite builds do not include it. |
| VFS (`sqlite3_vfs_register`), custom allocators, mutex methods | libsql does its I/O in libnosql with memory maps. There is no layer to replace. |
| WAL hooks, `sqlite3_unlock_notify`, shared cache | They describe machinery that libsql does not have. |
| SQLite's file format as the native store | It gives up the checksum on each page, the lock-free readers and the commit with no log. |

## 4. Order to do them in

1. Section 3.1, in one change.
2. `serialize` and `deserialize`, with the converter moved into the library.
3. The progress handler.
4. The authorizer, when a program needs it.
5. Section 3.3 only for a concrete program. Start with read-only table functions and `generate_series`.

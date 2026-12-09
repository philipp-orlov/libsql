# The PostgreSQL dialect

A build with `-DSQL_DIALECT=postgresql` reads the SQL of PostgreSQL 16 and PL/pgSQL. `postgres` and `pg` are
other names for the same value.

1. Configure the build: `cmake -S . -B build-pg -DSQL_DIALECT=postgresql`.
2. Build it: `cmake --build build-pg`.
3. Run the tests: `ctest --test-dir build-pg`. `tests/test_postgres.cpp` holds the tests of the dialect.

The storage, the planner, the executor and the C++ interface are the same as in the other builds.

WARNING: A database file belongs to the dialect that made it. A build for another dialect refuses the file.

The build reads PostgreSQL in addition to the SQLite forms that do not conflict with it. Thus `PRAGMA`,
`ATTACH`, `VACUUM` and the SQLite triggers stay. This document lists what the build reads, where it differs from
PostgreSQL, and what is left.

## Names and text

- An unquoted name folds to lower case: `CREATE TABLE T (A INT)` makes `t` with a column `a`. A quoted name
  (`"A"`) keeps its case.
- `LIKE` respects case and `ILIKE` ignores it, as in PostgreSQL. `=` on text respects case.
- `'it''s'`, `E'tab\t'`, `$$text$$` and `$tag$text$tag$` are strings. `X'1F'` is a blob.
- A result column with no alias has the name that PostgreSQL gives it: `count`, `now`, `?column?` for an operator,
  `int4` for `1::int`, `case` for `CASE`.
- The schemas `public` and `pg_catalog` are the main database: `public.t` is `t`. `pg_temp` is `temp`.

## Queries and data

| PostgreSQL | Notes |
|---|---|
| `x::type`, `CAST(x AS type)`, `type 'literal'` | See the types. |
| `SELECT DISTINCT ON (a, ...) ... ORDER BY a, ...` | The first row of each group, in ORDER BY order. As in PostgreSQL the terms must match the first ORDER BY terms ("SELECT DISTINCT ON expressions must match initial ORDER BY expressions"); without ORDER BY the rows come out in key order. A term may be a position or an alias. Over an index that gives the order, the rows are not sorted again, and only one key is held. |
| `ORDER BY` | NULL sorts as larger than any value: last when ascending, first when descending, as in PostgreSQL. `NULLS FIRST` and `NULLS LAST` change it. This holds in window and aggregate `ORDER BY` too. |
| `LIMIT ALL`, `OFFSET n ROWS`, `FETCH FIRST n ROWS ONLY` | `FOR UPDATE` and `FOR SHARE` are read, with no effect: a writer has the database to itself. |
| `ILIKE`, `SIMILAR TO`, `~`, `~*`, `!~`, `!~*` | The regular expressions use the ECMAScript syntax of `std::regex`. |
| `x = ANY (array or subquery)`, `x <> ALL (...)`, `x > ANY (...)` | |
| `ARRAY[1, 2]`, `ARRAY(SELECT ...)`, `'{1,2}'::int[]`, `a[i]`, `@>`, `<@`, `&&`, `\|\|` | An array is stored as a JSON array. `\|\|` joins two arrays, or adds an element at either end. |
| `+`, `-`, `*` and `/` with `DATE`, `TIMESTAMP` and `INTERVAL` | `date + integer` adds days, `date - date` gives days, `interval * 2` scales. |
| `EXTRACT(field FROM x)`, `POSITION(a IN b)`, `SUBSTRING(s FROM n FOR m)`, `SUBSTRING(s FROM pattern)`, `TRIM(BOTH x FROM s)`, `OVERLAY(...)` | |
| `->`, `->>`, `#>`, `#>>`, `#-`, `?`, `?\|`, `?&`, `@>`, `<@`, `\|\|`, `-` on `json` and `jsonb` | `\|\|` merges two objects or joins arrays; `-` removes a key, the strings of a `text[]`, or an element by its index. The planner takes `\|\|` and `-` for jsonb when an operand is a json, jsonb or array column, a cast to one, or a JSON function; otherwise they are text and arithmetic. |
| `f(x) AS t`, `f(x) AS t(a, b)`, `t AS x(a, b)`, `f(x) WITH ORDINALITY` in `FROM` | A function of one column that is only aliased names its column after the alias. The arguments of a function may read the items to its left (`FROM t, unnest(t.tags) AS tag`), as in PostgreSQL. |
| `LATERAL (SELECT ...)`, `JOIN LATERAL ... ON true` | The sub-query reads the items to its left and runs again for each of their rows. |
| `SELECT generate_series(1, 3)`, `SELECT id, unnest(tags) FROM t` | A function that returns rows, in the select list, gives a row for each of its rows. One such function per select list, and not in a query that aggregates. |
| `GROUP BY ROLLUP (...)`, `CUBE (...)`, `GROUPING SETS (...)`, `grouping(a, b)` | Each grouping set is a part of a `UNION ALL`, so an `ORDER BY` names output columns. |
| `percentile_cont(f)`, `percentile_disc(f)`, `mode()` `WITHIN GROUP (ORDER BY x)` | |
| `x BETWEEN SYMMETRIC a AND b`, `(a, b) IN ((1, 2), (3, 4))`, `CURRENT_TIMESTAMP(0)` | |
| `INSERT ... ON CONFLICT ... DO UPDATE / DO NOTHING`, `RETURNING` | `excluded` is the row that was not inserted. |
| `MERGE INTO t [AS a] USING source [AS s] ON ... WHEN MATCHED [AND ...] THEN UPDATE SET ... \| DELETE \| DO NOTHING`, `WHEN NOT MATCHED [BY TARGET] ... THEN INSERT [(...)] VALUES (...) \| DO NOTHING`, `WHEN NOT MATCHED BY SOURCE ... THEN UPDATE \| DELETE \| DO NOTHING` | The clause each row takes is decided from the rows as they are before any change, as in PostgreSQL; a row of the target that two rows of the source would change is an error (`MERGE command cannot affect row a second time`). The MERGE is one change or none. The source is a table, a sub-query or `VALUES`. The count of the statement is the rows that the clauses changed. `RETURNING`, `INSERT DEFAULT VALUES` and `OVERRIDING` are not read. |
| `WITH d AS (DELETE \| UPDATE \| INSERT ... RETURNING ...) SELECT ... FROM d` | Each data-modifying statement of the `WITH` runs first, in order, and the query reads its `RETURNING` rows. The whole is one change or none. Unlike PostgreSQL, the query and later statements see what the earlier ones changed. |
| `DELETE ... USING` | |
| `SELECT ... INTO [TEMP] table` | Makes the table. In PL/pgSQL it sets variables. |
| `TABLE t`, `SHOW name`, `EXPLAIN` | `EXPLAIN` gives the plan of libsql. |
| `string_agg([DISTINCT] x, ',' ORDER BY y)`, `array_agg`, `bool_and`, `bool_or`, `every`, `stddev`, `variance` | |
| `WITH RECURSIVE`, window functions, `FILTER (WHERE ...)` | As in the SQLite build. |

### Functions

In addition to the functions of the SQLite build:

- Strings: `substr`, `substring`, `position`, `strpos`, `split_part`, `lpad`, `rpad`, `btrim`, `initcap`,
  `repeat`, `reverse`, `left`, `right`, `chr`, `ascii`, `md5`, `to_hex`, `encode`, `decode`, `quote_ident`,
  `quote_literal`, `quote_nullable`, `format`, `concat`, `concat_ws`, `starts_with`, `translate`, `bit_length`,
  `octet_length`, `regexp_replace`, `regexp_match`, `regexp_count`, `regexp_split_to_array`, `regexp_like`,
  `greatest`, `least`.
- Numbers: `div`, `mod`, `trunc`, `cbrt`, `factorial`, `gcd`, `lcm`, `random`, `power`.
- Dates: `now`, `current_date`, `current_timestamp`, `localtimestamp`, `clock_timestamp`, `date_trunc`,
  `date_part`, `extract`, `age`, `to_char`, `to_date`, `to_timestamp`, `make_date`, `make_timestamp`,
  `make_interval`, `justify_hours`, `justify_days`, `justify_interval`.
- Arrays and JSON: `array_length`, `cardinality`, `array_append`, `array_prepend`, `array_cat`, `array_position`,
  `array_remove`, `array_to_string`, `string_to_array`, `json_build_object`, `json_build_array`, `to_json`,
  `jsonb_extract_path_text`, `jsonb_set`, `jsonb_pretty`, `jsonb_strip_nulls`, `row_to_json(t)` and `to_jsonb(t)`
  of a row, and the `jsonb_` forms of them.
- Table functions, in `FROM` or the select list: `generate_series` (integers, numbers, timestamps with an interval
  step), `unnest`, `regexp_matches`, `regexp_split_to_table`, `jsonb_each`, `jsonb_each_text`,
  `jsonb_array_elements`, `jsonb_array_elements_text`, `jsonb_object_keys`, and their `json_` forms.
- The session: `gen_random_uuid`, `version`, `current_setting`, `set_config`, `pg_typeof`, `pg_sleep`,
  `current_user`, `current_database`.

### Types

The engine stores integers, floating-point numbers, texts and blobs. Each PostgreSQL type maps to one of them.
`INSERT` and `UPDATE` convert a value to the type of its column as PostgreSQL's assignment does, with PostgreSQL's
errors: `'12'` into an `integer` is 12, `'yes'` into a `boolean` is 1, `'2024-1-5'` into a `date` is
`2024-01-05`, `'{a,b}'` into a `text[]` is an array, and `'abcd'` into a `varchar(3)` is `value too long for type
character varying(3)`. A `STRICT` table keeps SQLite's rules.

| Type | Stored as | What a conversion does |
|---|---|---|
| `smallint`, `integer`, `bigint`, `serial`, `bigserial` | Integer | Rounds a fraction, and checks the range (`integer` is 32 bits). |
| `boolean` | Integer 1 or 0 | Reads `true`, `yes`, `on`, `1`, `t` and the opposites. |
| `numeric(p, s)`, `decimal(p, s)` | Number | Rounds to `s` digits; more than `p - s` digits before the point is `numeric field overflow`. |
| `real`, `double precision`, `float` | Floating-point number | |
| `text`, `varchar(n)`, `char(n)`, `uuid`, `citext` | Text (UTF-8) | A cast to `varchar(n)` cuts to `n` characters; a write of a longer value is an error, but for trailing spaces. `char(n)` is not padded. |
| `date` | Text `YYYY-MM-DD` | |
| `timestamp`, `timestamptz` | Text `YYYY-MM-DD HH:MM:SS[.ffffff]` | A time zone is read and the time is kept in UTC. |
| `time`, `interval` | Text | `interval` prints as PostgreSQL does: `1 year 2 mons 3 days 04:05:06`. |
| `json`, `jsonb` | Text | A write checks the JSON; `jsonb` is stored compact (`{"a":1}`, where PostgreSQL prints `{"a": 1}`). |
| `type[]` | Text: a JSON array | `'{1,2}'` reads as an array. |
| `bytea` | Blob | |

## DDL

- `CREATE TABLE` with `SERIAL`, `BIGSERIAL`, `GENERATED ALWAYS | BY DEFAULT AS IDENTITY`, `DEFAULT now()`,
  `REFERENCES schema.t`, columns after the table constraints, `IF NOT EXISTS`, `TEMP`, `UNLOGGED`,
  `ON COMMIT PRESERVE ROWS`, `WITH (...)` and `TABLESPACE`. The storage options have no effect.
- `CREATE [UNIQUE] INDEX [CONCURRENTLY] [IF NOT EXISTS] [name] ON [ONLY] t [USING btree | hash] (...)`
  with `INCLUDE`, `WITH`, `TABLESPACE` and `WHERE`. An index with no name is named as PostgreSQL names it
  (`t_col_idx`, `t_col_key`).
- `ALTER TABLE ... ADD COLUMN [IF NOT EXISTS]`, `DROP COLUMN [IF EXISTS]`, `RENAME COLUMN`, `RENAME TO`,
  `ALTER COLUMN`, and more than one action in one statement. `OWNER TO` is read, with no effect.
- `ALTER [COLUMN] c [SET DATA] TYPE type [COLLATE c] [USING expression]` converts every row, and the indexes and
  constraints follow: a value that breaks a UNIQUE or CHECK stops the change and leaves the table as it was. No
  trigger fires. Without `USING` only the conversions PostgreSQL makes on assignment are allowed (between numbers,
  to text, between dates and times); text to a number needs `USING` (`column "c" cannot be cast automatically to
  type integer`). A text longer than a new `varchar(n)` stops the change (`value too long`). A key column takes
  its rows to their new keys. The integer key of a table (`SERIAL`, `INTEGER PRIMARY KEY`) is 64 bits whatever its
  type: `TYPE bigint` on it changes nothing, and another type is refused.
- `ALTER [COLUMN] c SET DEFAULT expression | DROP DEFAULT`: rows that took the old default when the column was
  added keep it. `SET NOT NULL` checks the rows first (`column "c" of relation "t" contains null values`).
  `DROP NOT NULL` is refused on a primary key column. `SET STATISTICS`, `SET STORAGE` and `SET (...)` are read,
  with no effect.
- `ALTER TABLE ... ADD [CONSTRAINT name] CHECK (...) | FOREIGN KEY (...) REFERENCES ... | UNIQUE (...) |
  PRIMARY KEY (...)`. The rows there are checked first (`check constraint "c" of relation "t" is violated by some
  row`, `insert or update on table "t" violates foreign key constraint "c"`), unless the constraint is `NOT VALID`;
  `VALIDATE CONSTRAINT` checks them later. A foreign key needs a unique key in the parent (`there is no unique
  constraint matching given keys`). `UNIQUE` makes a unique index of the constraint's name. `PRIMARY KEY` moves
  the rows to a table keyed by it, with the indexes, triggers and sequences of the old one.
- `DROP CONSTRAINT [IF EXISTS] name` and `RENAME CONSTRAINT a TO b`, for the constraints of `CREATE TABLE` and
  those added later. A constraint with no name has the name PostgreSQL gives it: `t_pkey`, `t_a_key`,
  `t_a_check`, `t_a_fkey`. A write that breaks a constraint says which one, in PostgreSQL's words: `duplicate key
  value violates unique constraint "t_pkey"`, `null value in column "c" of relation "t" violates not-null
  constraint`, `new row for relation "t" violates check constraint "t_a_check"`, `insert or update on table "t"
  violates foreign key constraint "t_a_fkey"` and `update or delete on table "p" violates foreign key constraint
  "t_a_fkey" on table "t"`, also for a deferred key at `COMMIT`. A primary key or `UNIQUE` that a foreign key needs is not dropped (`cannot drop
  constraint ... because other objects depend on it`). `ALTER CONSTRAINT` is read, with no effect.
- `CREATE [TEMP] SEQUENCE [IF NOT EXISTS] s [AS smallint | integer | bigint] [INCREMENT [BY] n] [MINVALUE n | NO
  MINVALUE] [MAXVALUE n | NO MAXVALUE] [START [WITH] n] [CACHE n] [[NO] CYCLE] [OWNED BY t.c | NONE]`,
  `ALTER SEQUENCE [IF EXISTS] s` with the same options, `RESTART [WITH n]` and `RENAME TO`, and
  `DROP SEQUENCE [IF EXISTS] a, b`. `nextval`, `currval`, `setval(s, n [, is_called])`, `lastval` and
  `pg_get_serial_sequence` work as in PostgreSQL, also in a `DEFAULT nextval('s')`. A sequence `OWNED BY` a column
  goes with its table. A `SERIAL` or `IDENTITY` column has the sequence `t_c_seq`, whose next value is the table's
  next key.
- `CREATE TYPE name AS ENUM ('a', 'b', ...)`. A column of the type takes only its labels (`invalid input value for
  enum mood: "x"`), and `'a'::mood` checks one. Enum values order and compare (`<`, `>`, `ORDER BY`, `min`,
  `max`) by the order of their labels, as in PostgreSQL; `=` compares the text. `enum_first(NULL::mood)`,
  `enum_last` and `enum_range(NULL::mood)` or `enum_range(a, b)` give the labels. `ALTER TYPE mood ADD VALUE
  [IF NOT EXISTS] 'x' [BEFORE | AFTER 'y']` and `RENAME TO` (for a type no column uses) change it.
  `DROP TYPE [IF EXISTS] a, b` refuses a type that a column uses (`cannot drop type mood because other objects
  depend on it`).
- `CREATE DOMAIN name [AS] type [DEFAULT expression] [[CONSTRAINT c] NOT NULL | NULL | CHECK (VALUE ...)]...`. A
  column of the domain converts to its type, takes its default when it has none of its own, and keeps its rules:
  `domain d does not allow null values`, `value for domain d violates check constraint "d_check"` (a CHECK with
  no name is `d_check`, then `d_check1`). `x::d` converts and checks NOT NULL. `ALTER DOMAIN d SET DEFAULT | DROP
  DEFAULT | SET NOT NULL | DROP NOT NULL | ADD [CONSTRAINT c] CHECK (...) [NOT VALID] | DROP CONSTRAINT [IF
  EXISTS] c`; `SET NOT NULL` and `ADD CHECK` check the rows there first (`column "c" of table "t" contains null
  values`, `... contains values that violate the new constraint`). `DROP DOMAIN` refuses a domain a column uses.
- `CREATE OR REPLACE VIEW`, `DROP TABLE | VIEW | INDEX | FUNCTION | PROCEDURE [IF EXISTS] a, b [CASCADE]`.
- `TRUNCATE a, b [RESTART IDENTITY | CONTINUE IDENTITY] [CASCADE]`.
- Read, with no effect: `CREATE EXTENSION`, `CREATE SCHEMA`, `CREATE ROLE`, `COMMENT ON`, `GRANT`, `REVOKE`,
  `LOCK`, `ANALYZE`, `CLUSTER`, `CHECKPOINT`, `DISCARD`, `LISTEN`, `NOTIFY`, `SET ROLE`, `SET TRANSACTION`.

## Transactions and settings

- `BEGIN`, `START TRANSACTION [ISOLATION LEVEL ...]`, `COMMIT`, `END`, `ROLLBACK`, `ABORT`, `SAVEPOINT`,
  `RELEASE [SAVEPOINT]`, `ROLLBACK TO [SAVEPOINT]`. As in PostgreSQL, a `BEGIN` in a transaction and a `COMMIT`
  outside one are only warnings, and every transaction is serializable.
- `SET name = value`, `SET name TO value`, `SET LOCAL`, `RESET name`, `SHOW name`, `current_setting` and
  `set_config`. The settings belong to the connection. `search_path`, `TIME ZONE` and the like are kept and
  shown, but change nothing.

## PL/pgSQL

`DO $$ ... $$`, `CREATE [OR REPLACE] FUNCTION` and `CREATE [OR REPLACE] PROCEDURE` with `LANGUAGE plpgsql` or
`LANGUAGE sql`, and `CALL`:

```sql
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

CALL transfer(1, 2, 40);
```

- Blocks: `DECLARE` with `CONSTANT`, `NOT NULL`, `:=`, `=` and `DEFAULT`; `%TYPE`, `RECORD` and `%ROWTYPE`
  variables; labels; nested blocks.
- Control: `IF ... ELSIF ... ELSE`, `CASE` (both forms), `LOOP`, `WHILE`, `FOR i IN [REVERSE] a..b [BY n]`,
  `FOR r IN query`, `FOREACH x IN ARRAY a`, `EXIT [label] [WHEN]`,
  `CONTINUE [label] [WHEN]`, `RETURN`, `RETURN NEXT`, `RETURN QUERY`, `NULL`.
- Data: `SELECT ... INTO [STRICT]`, `INSERT | UPDATE | DELETE ... RETURNING ... INTO`, `PERFORM`, `FOUND`,
  `GET DIAGNOSTICS n = ROW_COUNT`.
- Dynamic SQL: `EXECUTE text [INTO ...] [USING ...]` with `$1` parameters, usually with `format('%I', ...)`.
- Cursors: `c CURSOR FOR query`, `refcursor`, `OPEN`, `OPEN ... FOR query`, `FETCH [NEXT FROM] ... INTO`,
  `CLOSE`.
- Errors: `RAISE [DEBUG | LOG | INFO | NOTICE | WARNING | EXCEPTION] 'format %', args [USING ERRCODE = ...,
  MESSAGE = ..., DETAIL = ..., HINT = ...]`, `RAISE` again in a handler, `ASSERT`.
  `BEGIN ... EXCEPTION WHEN unique_violation OR SQLSTATE '23505' OR others THEN ... END` undoes the work of the
  block, as a savepoint does. In a handler `SQLSTATE`, `SQLERRM` and `GET STACKED DIAGNOSTICS` give the error.
  The engine's errors carry their SQLSTATE: `23505`, `23502`, `23503`, `23514`, `22012`, `42P01`, `42703`, and
  more.
- Messages below `EXCEPTION` go to `Database::setMessageHook`.
- Functions: `RETURNS type`, `RETURNS TABLE (...)`, `RETURNS SETOF type`, `RETURNS void`, parameters with names,
  with only types (`$1`), and with `DEFAULT`; named arguments in `CALL` (`a => 1`, `a := 1`); `RETURN expression`
  as the whole body (SQL standard). A function that returns rows goes in `FROM`.
- The words `IMMUTABLE`, `STABLE`, `VOLATILE`, `STRICT`, `SECURITY DEFINER`, `PARALLEL SAFE`, `COST` and `ROWS`
  are read, with no effect.

## Catalog views

`information_schema.tables`, `columns` (with PostgreSQL's `data_type`, `udt_name`, `character_maximum_length`,
`numeric_precision`, `numeric_scale`, `domain_name` and `is_identity`), `views`, `routines`, `schemata` and
`sequences`, and `pg_tables`, `pg_views`, `pg_indexes`, `pg_sequences`, `pg_type` (the enum types and domains)
and `pg_enum`, also as `pg_catalog.pg_tables`. They show the main database as the schema `public`.

## Differences from PostgreSQL

- `numeric` is not exact: it is a number with SQLite's affinity, so `12.00` prints as `12`. Use integers of cents
  for money.
- A boolean is 1 or 0, and an array prints as JSON (`[1,2]`, not `{1,2}`).
- Dates and times are texts. A comparison of two timestamps compares their texts, which sort in time order when
  both have the same form.
- A function that a query calls reads the database but does not write it, but for `nextval` and `setval`. A
  procedure, a `DO` block and a function in `FROM` can write.
- A sequence's value moves in the transaction: a rolled-back `nextval` gives its value again, where PostgreSQL
  leaves a gap. Two connections never get the same value, since one writer at a time holds the database.
- Foreign keys are checked, as in PostgreSQL (`PRAGMA foreign_keys` starts on); `NOT VALID` only skips the rows
  there when the constraint is added.
- A `SERIAL` or `IDENTITY` column must be the primary key of its table.
- Regular expressions use the ECMAScript syntax: `\m`, `\M`, `[[:<:]]` and the other PostgreSQL extensions are
  missing.
- Text compares by bytes (the `C` collation).

## What is left

- Composite and range types, `ALTER TYPE ... RENAME VALUE`, a domain over another domain or an enum, the CHECK of
  a domain in a cast (`x::d` checks only NOT NULL), `DROP TYPE ... CASCADE` of a type a column uses, a column
  whose type is not known (it is taken as SQLite takes it, where PostgreSQL refuses it), materialized views, `EXCLUDE` constraints,
  `ADD CONSTRAINT ... USING INDEX`, dropping the primary key of a `SERIAL` column, `DISTINCT ON` in a compound
  `SELECT`, `ALTER COLUMN ... TYPE` of a generated column, `ADD`/`DROP IDENTITY`.
- `MERGE ... RETURNING`, more than one set-returning function in a select list, a
  set-returning function in a query that aggregates, `ROWS FROM (...)`, array slices (`a[1:2]`).
- `INOUT`, `OUT` and `VARIADIC` parameters, overloaded functions, triggers written in PL/pgSQL, named arguments
  in a function call in a query, cursors with parameters, `MOVE`, `FOR r IN EXECUTE`.
- `U&''` and `B''` literals, the operators `@` (absolute value), `|/` and `||/`.
- `PREPARE` and `EXECUTE` as SQL statements (use `Statement`), `COPY`, `LISTEN` that delivers.
- The rest of `pg_catalog` (`pg_class`, `pg_attribute`, `pg_constraint`, ...) and of `information_schema`
  (`table_constraints`, `key_column_usage`, ...): use `sqlite_master` and the views below.
- The PostgreSQL wire protocol: a program uses the C++ interface, the C interface or the remote client.

## How it works

The build defines `SQL_DIALECT_POSTGRESQL`. The properties of the dialect are in `src/internal/dialect.hpp`
(`kLikeHonorsCase`, `kFoldNamesToLower`, `kExpressionColumnNames`, `kDollarQuotes`, `kStoredFunctions`,
`kScripts`). The lexer reads dollar quotes, `E''` strings, `::`, `$1` and the operators. The parser reads the
PostgreSQL forms in `src/internal/parser_pg.inc` and turns each one into the tree of the engine: `ILIKE` becomes
`lower(a) LIKE lower(b)`, `= ANY (array)` becomes `IN (SELECT value FROM unnest(...))`, a date operation becomes a
call of a function in `src/internal/func_pg.cpp`.

PL/pgSQL turns into the flat list of steps that the script runner of the Transact-SQL build runs
(`src/tsql_script.inc`): variables are parameters of the statements, loops are jumps, and an `EXCEPTION` block is a
savepoint that the handler rolls back to. The catalog keeps the text of each `CREATE FUNCTION` and reads it again
when the database opens.

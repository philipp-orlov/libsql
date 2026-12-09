// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The PostgreSQL dialect (SQL_DIALECT=postgresql): queries, types and casts, DDL, transactions, DO blocks,
// PL/pgSQL and SQL functions and procedures.

#include <string>
#include <vector>

#include "sql_test.hpp"

using namespace sql;
using tst::flatten;
using tst::only;

TEST(queriesReadThePostgresForms)
{
    tst::Scratch scratch("pg-query");
    Database db = scratch.open();
    db.exec("CREATE TABLE public.people (id SERIAL PRIMARY KEY, name VARCHAR(50) NOT NULL, age INTEGER, "
            "joined TIMESTAMPTZ DEFAULT now(), tags TEXT[])");
    db.exec("INSERT INTO people (name, age) VALUES ('Ann', 31), ('Bob', 25), ('Cid', 40), ('Dee', NULL)");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people ORDER BY age DESC NULLS LAST LIMIT 2")), "Cid;Ann");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people ORDER BY id OFFSET 1 ROWS FETCH FIRST 2 ROWS ONLY")), "Bob;Cid");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people ORDER BY id LIMIT ALL OFFSET 3")), "Dee");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE name ILIKE 'a%' OR name ~ '^C'")), "Ann;Cid");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE name LIKE 'a%'")), "");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE name !~* '^[abc]'")), "Dee");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE id = ANY(ARRAY[1, 3]) ORDER BY id")), "Ann;Cid");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE id <> ALL(SELECT id FROM people WHERE age > 30) ORDER BY id")),
             "Bob;Dee");
    CHECK_EQ(flatten(db.exec("SELECT name FROM people WHERE age > ANY(SELECT age FROM people WHERE name = 'Ann')")), "Cid");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM people WHERE age IS NULL")), "1");
    CHECK_EQ(only(db.exec("SELECT '42'::int + 1")), "43");
    CHECK_EQ(only(db.exec("SELECT CAST('7' AS bigint) * 2")), "14");
    CHECK_EQ(only(db.exec("SELECT 3.14159::numeric(10,2)")), "3.14");
    CHECK_EQ(only(db.exec("SELECT 'abcdef'::varchar(3)")), "abc");
    CHECK_EQ(only(db.exec("SELECT 2 ^ 10")), "1024");
    CHECK_EQ(only(db.exec("SELECT 'yes'::boolean")), "1");
    CHECK_EQ(only(db.exec("SELECT position('lo' IN 'hello')")), "4");
    CHECK_EQ(only(db.exec("SELECT substring('hello world' FROM 7 FOR 3)")), "wor");
    CHECK_EQ(only(db.exec("SELECT substring('abc123def' FROM '[0-9]+')")), "123");
    CHECK_EQ(only(db.exec("SELECT trim(both 'x' FROM 'xxhixx')")), "hi");
    CHECK_EQ(only(db.exec("SELECT trim(leading FROM '  hi')")), "hi");
    CHECK_EQ(only(db.exec("SELECT overlay('Txxxxas' PLACING 'hom' FROM 2 FOR 4)")), "Thomas");
    CHECK_EQ(only(db.exec("SELECT extract(year FROM DATE '2024-03-05')")), "2024");
    CHECK_EQ(only(db.exec("SELECT EXTRACT(DOW FROM TIMESTAMP '2024-03-05 10:00:00')")), "2");
    CHECK_EQ(only(db.exec("SELECT DATE '2024-02-27' + 3")), "2024-03-01");
    CHECK_EQ(only(db.exec("SELECT DATE '2024-03-01' - DATE '2024-02-01'")), "29");
    CHECK_EQ(only(db.exec("SELECT TIMESTAMP '2024-01-31 10:00' + INTERVAL '1 month'")), "2024-02-29 10:00:00");
    CHECK_EQ(only(db.exec("SELECT TIMESTAMP '2024-01-01 00:00' - INTERVAL '90 minutes'")), "2023-12-31 22:30:00");
    CHECK_EQ(only(db.exec("SELECT INTERVAL '1 day' * 1.5")), "1 day 12:00:00");
    CHECK_EQ(only(db.exec("SELECT INTERVAL '3 months' / 2")), "1 mon 15 days");
    CHECK_EQ(only(db.exec("SELECT DATE '2026-01-31' + 2 * INTERVAL '1 month'")), "2026-03-31 00:00:00");
    CHECK_EQ(flatten(db.exec("SELECT g FROM generate_series(1, 3) AS g WHERE g <> 2")), "1;3");
    CHECK_EQ(flatten(db.exec("SELECT x FROM unnest(ARRAY['a', 'b']) AS x")), "a;b");
    CHECK_EQ(only(db.exec("SELECT ARRAY[1, 2, 3] @> ARRAY[3, 1]")), "1");
    CHECK_EQ(only(db.exec("SELECT ARRAY[4] <@ ARRAY[1, 2]")), "0");
    CHECK_EQ(only(db.exec("SELECT ARRAY[1, 2] && ARRAY[2, 9]")), "1");
    CHECK_EQ(db.exec("SELECT 'abc' ~ 'b'").columns()[0], std::string("?column?"));
    CHECK_EQ(only(db.exec("SELECT INTERVAL '1 day 2 hours' + INTERVAL '30 min'")), "1 day 02:30:00");
    CHECK_EQ(only(db.exec("SELECT date_trunc('month', TIMESTAMP '2024-03-15 12:34:56')")), "2024-03-01 00:00:00");
    CHECK_EQ(only(db.exec("SELECT to_char(TIMESTAMP '2024-03-05 14:07:09', 'YYYY-MM-DD HH24:MI:SS')")),
             "2024-03-05 14:07:09");
    CHECK_EQ(only(db.exec("SELECT age(TIMESTAMP '2024-03-01', TIMESTAMP '2023-01-15')")), "1 year 1 mon 15 days");
    CHECK_EQ(only(db.exec("SELECT greatest(1, NULL, 3, 2)")), "3");
    CHECK_EQ(only(db.exec("SELECT concat_ws('-', 'a', NULL, 'b')")), "a-b");
    CHECK_EQ(only(db.exec("SELECT split_part('a,b,c', ',', 2)")), "b");
    CHECK_EQ(only(db.exec("SELECT lpad('7', 3, '0') || rpad('x', 3, '.')")), "007x..");
    CHECK_EQ(only(db.exec("SELECT initcap('hello wORLD')")), "Hello World");
    CHECK_EQ(only(db.exec("SELECT md5('abc')")), "900150983cd24fb0d6963f7d28e17f72");
    CHECK_EQ(only(db.exec("SELECT format('%s is %L, %I', 'x', 'it''s', 'My Col')")), "x is 'it''s', \"My Col\"");
    CHECK_EQ(only(db.exec("SELECT regexp_replace('a1b22c', '[0-9]+', '#', 'g')")), "a#b#c");
    CHECK_EQ(only(db.exec("SELECT length(gen_random_uuid()::text)")), "36");
    CHECK_EQ(only(db.exec("SELECT string_agg(name, ',' ORDER BY name DESC) FROM people")), "Dee,Cid,Bob,Ann");
    CHECK_EQ(only(db.exec("SELECT array_to_string(ARRAY[1, 2, 3], '-')")), "1-2-3");
    CHECK_EQ(only(db.exec("SELECT (ARRAY['a', 'b', 'c'])[2]")), "b");
    CHECK_EQ(only(db.exec("SELECT cardinality('{1,2,3}'::int[])")), "3");
    CHECK_EQ(flatten(db.exec("SELECT * FROM unnest(ARRAY[3, 1]) AS u(x) ORDER BY x")), "1;3");
    CHECK_EQ(flatten(db.exec("SELECT generate_series FROM generate_series(1, 7, 3)")), "1;4;7");
    CHECK_EQ(only(db.exec("SELECT sum(x) FROM generate_series(1, 10) AS g(x)")), "55");
    CHECK_EQ(only(db.exec("SELECT bool_and(age > 20) FROM people")), "1");
    CHECK_EQ(only(db.exec("SELECT array_agg(id ORDER BY id) FROM people")), "[1,2,3,4]");
    CHECK_EQ(only(db.exec("SELECT json_build_object('a', 1)->>'a'")), "1");
    CHECK_EQ(only(db.exec("SELECT jsonb_extract_path_text('{\"a\":{\"b\":2}}'::jsonb, 'a', 'b')")), "2");
    db.exec("UPDATE people SET tags = ARRAY['x', 'y'] WHERE name = 'Ann'");
    CHECK_EQ(only(db.exec("SELECT tags[1] FROM people WHERE name = 'Ann'")), "x");
}

TEST(resultColumnsAreNamedAsPostgresNamesThem)
{
    tst::Scratch scratch("pg-names");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (A INT, \"B\" INT)");
    db.exec("INSERT INTO t VALUES (1, 2)");
    Result r = db.exec("SELECT a, \"B\", a + 1, count(*), 1::int, a::text, CASE WHEN a = 1 THEN 1 END FROM t GROUP BY a, \"B\"");
    std::vector<std::string> names = r.columns();
    CHECK_EQ(names.size(), std::size_t(7));
    CHECK_EQ(names[0], std::string("a"));
    CHECK_EQ(names[1], std::string("B"));
    CHECK_EQ(names[2], std::string("?column?"));
    CHECK_EQ(names[3], std::string("count"));
    CHECK_EQ(names[4], std::string("int4"));
    CHECK_EQ(names[5], std::string("a"));
    CHECK_EQ(names[6], std::string("case"));
    CHECK_EQ(db.exec("SELECT now()").columns()[0], std::string("now"));
}

TEST(ddlReadsThePostgresForms)
{
    tst::Scratch scratch("pg-ddl");
    Database db = scratch.open();
    db.exec("CREATE EXTENSION IF NOT EXISTS pgcrypto");
    db.exec("CREATE TABLE IF NOT EXISTS items (id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, "
            "sku TEXT UNIQUE NOT NULL, price NUMERIC(10, 2) DEFAULT 0, created TIMESTAMP WITH TIME ZONE DEFAULT now(), "
            "meta JSONB, CONSTRAINT price_ok CHECK (price >= 0)) WITH (fillfactor = 70)");
    db.exec("CREATE INDEX ON items (price)");
    db.exec("CREATE UNIQUE INDEX CONCURRENTLY IF NOT EXISTS items_lower_sku ON public.items USING btree (lower(sku))");
    db.exec("INSERT INTO items (sku, price) VALUES ('a', 1.5), ('b', 2)");
    CHECK_EQ(flatten(db.exec("INSERT INTO items (sku) VALUES ('c') RETURNING id, sku")), "3|c");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM sqlite_master WHERE name = 'items_price_idx'")), "1");
    db.exec("ALTER TABLE items ADD COLUMN IF NOT EXISTS note TEXT, ADD COLUMN IF NOT EXISTS note TEXT");
    db.exec("ALTER TABLE items DROP COLUMN IF EXISTS gone");
    db.exec("ALTER TABLE items RENAME COLUMN note TO remark");
    db.exec("ALTER TABLE items OWNER TO someone");
    CHECK_EQ(only(db.exec("SELECT count(remark) FROM items")), "0");
    db.exec("CREATE OR REPLACE VIEW cheap AS SELECT sku FROM items WHERE price < 2");
    db.exec("CREATE OR REPLACE VIEW cheap AS SELECT sku FROM items WHERE price <= 2");
    CHECK_EQ(flatten(db.exec("SELECT sku FROM cheap ORDER BY sku")), "a;b;c");
    db.exec("CREATE TEMP TABLE scratch_rows (x INT) ON COMMIT PRESERVE ROWS");
    db.exec("INSERT INTO scratch_rows SELECT generate_series FROM generate_series(1, 3)");
    db.exec("TRUNCATE scratch_rows, items RESTART IDENTITY CASCADE");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM items")), "0");
    db.exec("DROP TABLE IF EXISTS scratch_rows, no_such_table CASCADE");
    db.exec("COMMENT ON TABLE items IS 'stock'");
    db.exec("GRANT SELECT ON items TO PUBLIC");
    CHECK_THROWS(db.exec("CREATE TABLE bad (id SERIAL, x INT)"), ErrorCode::Unsupported);
    // The database keeps working across a reopen: the stored DDL reads again.
    db = Database();
    db = scratch.open();
    db.exec("INSERT INTO items (sku) VALUES ('z')");
    CHECK_EQ(only(db.exec("SELECT id FROM items WHERE sku = 'z'")), "1");
}

TEST(transactionsAndSettings)
{
    tst::Scratch scratch("pg-txn");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (x INT)");
    db.exec("BEGIN; INSERT INTO t VALUES (1); SAVEPOINT a; INSERT INTO t VALUES (2); ROLLBACK TO SAVEPOINT a; COMMIT");
    CHECK_EQ(flatten(db.exec("SELECT x FROM t")), "1");
    db.exec("START TRANSACTION ISOLATION LEVEL SERIALIZABLE; INSERT INTO t VALUES (3); ABORT");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM t")), "1");
    db.exec("COMMIT");  // only a warning in PostgreSQL
    db.exec("SET search_path TO public");
    db.exec("SET application_name = 'tests'");
    CHECK_EQ(only(db.exec("SHOW application_name")), "tests");
    CHECK_EQ(only(db.exec("SELECT current_setting('application_name')")), "tests");
    db.exec("RESET application_name");
    CHECK_EQ(only(db.exec("SHOW application_name")), "");
    CHECK_EQ(only(db.exec("SHOW server_version")), "16.0");
    CHECK_EQ(flatten(db.exec("TABLE t")), "1");
}

TEST(doBlocksRunPlpgsql)
{
    tst::Scratch scratch("pg-do");
    Database db = scratch.open();
    std::vector<std::string> notices;
    db.setMessageHook([&](std::string_view m) { notices.emplace_back(m); });
    db.exec("CREATE TABLE log (n INT, msg TEXT)");
    db.exec(R"(DO $$
DECLARE
    i INTEGER := 0;
    total INT = 0;
    r RECORD;
BEGIN
    WHILE i < 5 LOOP
        i := i + 1;
        CONTINUE WHEN i = 2;
        total := total + i;
    END LOOP;
    INSERT INTO log VALUES (total, 'while');
    FOR k IN 1..3 LOOP
        INSERT INTO log VALUES (k, 'for');
    END LOOP;
    FOR k IN REVERSE 10..1 BY 4 LOOP
        INSERT INTO log VALUES (k, 'reverse');
    END LOOP;
    FOR r IN SELECT n, msg FROM log WHERE msg = 'for' ORDER BY n LOOP
        RAISE NOTICE 'row % %', r.n, r.msg;
    END LOOP;
    IF total > 10 THEN
        RAISE NOTICE 'big %', total;
    ELSIF total > 5 THEN
        RAISE NOTICE 'medium';
    ELSE
        RAISE NOTICE 'small';
    END IF;
    <<outer>>
    LOOP
        i := i - 1;
        EXIT outer WHEN i <= 0;
    END LOOP outer;
    CASE i
        WHEN 0 THEN RAISE NOTICE 'zero';
        ELSE RAISE NOTICE 'other';
    END CASE;
END
$$)");
    CHECK_EQ(flatten(db.exec("SELECT n FROM log WHERE msg = 'while'")), "13");
    CHECK_EQ(flatten(db.exec("SELECT n FROM log WHERE msg = 'for' ORDER BY n")), "1;2;3");
    CHECK_EQ(flatten(db.exec("SELECT n FROM log WHERE msg = 'reverse' ORDER BY n DESC")), "10;6;2");
    CHECK_EQ(notices.size(), std::size_t(5));
    if (notices.size() == 5) {
        CHECK_EQ(notices[0], std::string("row 1 for"));
        CHECK_EQ(notices[3], std::string("big 13"));
        CHECK_EQ(notices[4], std::string("zero"));
    }
}

TEST(exceptionBlocksUndoTheirWork)
{
    tst::Scratch scratch("pg-exc");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v TEXT)");
    db.exec("INSERT INTO t VALUES (1, 'one')");
    db.exec(R"(DO $$
DECLARE
    msg TEXT;
    code TEXT;
BEGIN
    BEGIN
        INSERT INTO t VALUES (2, 'two');
        INSERT INTO t VALUES (1, 'dup');
    EXCEPTION
        WHEN unique_violation THEN
            GET STACKED DIAGNOSTICS msg = MESSAGE_TEXT, code = RETURNED_SQLSTATE;
            INSERT INTO t VALUES (10, code);
    END;
    BEGIN
        PERFORM 1 / 0;
    EXCEPTION WHEN division_by_zero OR others THEN
        INSERT INTO t VALUES (11, SQLSTATE);
    END;
    BEGIN
        RAISE EXCEPTION 'custom %', 42 USING ERRCODE = 'P0099';
    EXCEPTION WHEN SQLSTATE 'P0099' THEN
        INSERT INTO t VALUES (12, SQLERRM);
    END;
END $$)");
    CHECK_EQ(flatten(db.exec("SELECT id, v FROM t ORDER BY id")), "1|one;10|23505;11|22012;12|custom 42");
    try {
        db.exec("DO $$ BEGIN RAISE EXCEPTION 'nope: %', 'x'; END $$");
        CHECK(false);
    } catch (const Error& e) {
        CHECK_EQ(std::string(e.what()), std::string("nope: x"));
    }
    try {
        db.exec("DO $$ DECLARE n INT; BEGIN SELECT id INTO STRICT n FROM t WHERE id > 100; END $$");
        CHECK(false);
    } catch (const Error& e) {
        CHECK_EQ(std::string(e.what()), std::string("query returned no rows"));
    }
}

TEST(functionsAndProcedures)
{
    tst::Scratch scratch("pg-func");
    Database db = scratch.open();
    db.exec("CREATE TABLE accounts (id SERIAL PRIMARY KEY, owner TEXT, balance NUMERIC(12, 2) DEFAULT 0)");
    db.exec("INSERT INTO accounts (owner, balance) VALUES ('ann', 100), ('bob', 50)");
    db.exec(R"(CREATE OR REPLACE FUNCTION add_tax(amount NUMERIC, rate NUMERIC DEFAULT 0.2)
RETURNS NUMERIC
LANGUAGE plpgsql IMMUTABLE
AS $$
BEGIN
    RETURN round(amount * (1 + rate), 2);
END;
$$)");
    CHECK_EQ(only(db.exec("SELECT add_tax(10)")), "12");
    CHECK_EQ(only(db.exec("SELECT add_tax(10, 0.5)")), "15");
    db.exec("CREATE FUNCTION double_it(integer) RETURNS integer AS 'SELECT $1 * 2' LANGUAGE sql");
    CHECK_EQ(only(db.exec("SELECT double_it(21)")), "42");
    db.exec("CREATE FUNCTION add_ints(a int, b int) RETURNS int LANGUAGE sql RETURN a + b");
    CHECK_EQ(only(db.exec("SELECT add_ints(2, 3)")), "5");
    db.exec(R"(CREATE FUNCTION rich(min_balance NUMERIC)
RETURNS TABLE (who TEXT, amount NUMERIC)
LANGUAGE plpgsql AS $$
DECLARE
    r RECORD;
BEGIN
    FOR r IN SELECT owner, balance FROM accounts ORDER BY id LOOP
        IF r.balance >= min_balance THEN
            who := upper(r.owner);
            amount := r.balance;
            RETURN NEXT;
        END IF;
    END LOOP;
    RETURN QUERY SELECT 'total', sum(balance) FROM accounts;
END $$)");
    CHECK_EQ(flatten(db.exec("SELECT who, amount FROM rich(60)")), "ANN|100;total|150");
    db.exec(R"(CREATE FUNCTION owners() RETURNS SETOF TEXT LANGUAGE sql STABLE AS $$
        SELECT owner FROM accounts ORDER BY owner
    $$)");
    CHECK_EQ(flatten(db.exec("SELECT * FROM owners()")), "ann;bob");
    db.exec(R"(CREATE PROCEDURE transfer(src INT, dst INT, amount NUMERIC)
LANGUAGE plpgsql AS $$
DECLARE
    have NUMERIC;
BEGIN
    SELECT balance INTO have FROM accounts WHERE id = src;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'no account %', src;
    END IF;
    IF have < amount THEN
        RAISE EXCEPTION 'insufficient funds' USING ERRCODE = 'check_violation';
    END IF;
    UPDATE accounts SET balance = balance - amount WHERE id = src;
    UPDATE accounts SET balance = balance + amount WHERE id = dst;
END $$)");
    db.exec("CALL transfer(1, 2, 30)");
    CHECK_EQ(flatten(db.exec("SELECT balance FROM accounts ORDER BY id")), "70;80");
    db.exec("CALL transfer(src => 2, dst => 1, amount => 5)");
    CHECK_EQ(flatten(db.exec("SELECT balance FROM accounts ORDER BY id")), "75;75");
    CHECK_THROWS(db.exec("CALL transfer(1, 2, 1000)"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("CALL transfer(9, 2, 1)"), ErrorCode::Runtime);
    CHECK_EQ(flatten(db.exec("SELECT balance FROM accounts ORDER BY id")), "75;75");
    db.exec("DROP FUNCTION IF EXISTS add_tax(numeric, numeric)");
    db.exec("DROP PROCEDURE transfer");
    CHECK_THROWS(db.exec("CALL transfer(1, 2, 1)"), ErrorCode::Runtime);
    // A function with no RETURN at its end is an error at the call.
    db.exec("CREATE FUNCTION broken() RETURNS int LANGUAGE plpgsql AS $$ BEGIN END $$");
    CHECK_THROWS(db.exec("SELECT broken()"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("CREATE FUNCTION bad() RETURNS int LANGUAGE plpgsql AS $$ BEGIN SELECT 1; END $$"),
                 ErrorCode::SyntaxError);
}

TEST(dynamicSqlAndCursors)
{
    tst::Scratch scratch("pg-exec");
    Database db = scratch.open();
    db.exec("CREATE TABLE kv (k TEXT PRIMARY KEY, v INT)");
    db.exec(R"(DO $$
DECLARE
    n INT;
    c CURSOR FOR SELECT k, v FROM kv ORDER BY k;
    kk TEXT;
    vv INT;
    acc TEXT := '';
BEGIN
    FOR i IN 1..3 LOOP
        EXECUTE format('INSERT INTO %I VALUES ($1, $2)', 'kv') USING 'k' || i, i * 10;
    END LOOP;
    EXECUTE 'SELECT count(*) FROM kv WHERE v > $1' INTO n USING 10;
    INSERT INTO kv VALUES ('count', n);
    OPEN c;
    LOOP
        FETCH c INTO kk, vv;
        EXIT WHEN NOT FOUND;
        acc := acc || kk || '=' || vv || ' ';
    END LOOP;
    CLOSE c;
    INSERT INTO kv VALUES (trim(acc), 0);
END $$)");
    CHECK_EQ(only(db.exec("SELECT v FROM kv WHERE k = 'count'")), "2");
    CHECK_EQ(only(db.exec("SELECT k FROM kv WHERE v = 0")), "count=2 k1=10 k2=20 k3=30");
}

TEST(distinctOnKeepsTheFirstRowOfEachKey)
{
    tst::Scratch scratch("pg-distinct-on");
    Database db = scratch.open();
    db.exec("CREATE TABLE w (city TEXT, day INT, temp INT)");
    db.exec("INSERT INTO w VALUES ('a', 1, 10), ('a', 2, 15), ('b', 1, 20), ('b', 3, 5), (NULL, 1, 1), (NULL, 2, 2), "
            "('c', 1, NULL), ('c', 2, 7)");
    // NULL sorts last ascending and first descending, as in PostgreSQL.
    CHECK_EQ(flatten(db.exec("SELECT x FROM (VALUES (1), (NULL), (3)) v(x) ORDER BY x")), "1;3;NULL");
    CHECK_EQ(flatten(db.exec("SELECT x FROM (VALUES (1), (NULL), (3)) v(x) ORDER BY x DESC")), "NULL;3;1");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (city) city, day, temp FROM w ORDER BY city, day DESC")),
             "a|2|15;b|3|5;c|2|7;NULL|2|2");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (city) city, temp FROM w ORDER BY city, temp DESC")),
             "a|15;b|20;c|NULL;NULL|2");
    // With no ORDER BY the rows come out in key order.
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (city) city FROM w")), "a;b;c;NULL");
    // A position and an alias name the key; OFFSET and LIMIT count the rows that are left.
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (1) city AS c, day FROM w ORDER BY 1, day LIMIT 2 OFFSET 1")),
             "b|1;c|1");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (c) city AS c, day FROM w ORDER BY c, day DESC")),
             "a|2;b|3;c|2;NULL|2");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (upper(city), day > 1) day FROM w ORDER BY upper(city), day > 1, day")),
             "1;2;1;3;1;2;1;2");
    CHECK_THROWS(db.exec("SELECT DISTINCT ON (city) city FROM w ORDER BY day"), ErrorCode::InvalidArgument);
    // An outer filter does not reach inside: it applies to the rows DISTINCT ON kept.
    CHECK_EQ(flatten(db.exec("SELECT * FROM (SELECT DISTINCT ON (city) city, temp FROM w ORDER BY city, temp) s "
                             "WHERE temp > 5")),
             "a|10;c|7");
    // Over an index walk the rows arrive in order and are not sorted again.
    db.exec("CREATE TABLE e (id SERIAL PRIMARY KEY, dept TEXT NOT NULL, pay INT NOT NULL)");
    db.exec("CREATE INDEX ON e (dept, pay)");
    db.exec("INSERT INTO e (dept, pay) VALUES ('x', 5), ('x', 9), ('y', 3), ('y', 1), ('z', 4)");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (dept) dept, pay FROM e WHERE dept > 'a' ORDER BY dept, pay")),
             "x|5;y|1;z|4");
    CHECK_EQ(flatten(db.exec("SELECT DISTINCT ON (dept) dept, pay FROM e ORDER BY dept DESC, pay DESC")),
             "z|4;y|3;x|9");
}

TEST(alterColumnChangesTypeDefaultAndNullability)
{
    tst::Scratch scratch("pg-alter-column");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id SERIAL PRIMARY KEY, code TEXT UNIQUE, qty TEXT, price NUMERIC(10, 2) DEFAULT 1.5, "
            "note VARCHAR(20))");
    db.exec("CREATE INDEX ON t (qty)");
    db.exec("CREATE TABLE audit (n INT)");
    db.exec("CREATE TRIGGER tr AFTER UPDATE ON t BEGIN INSERT INTO audit VALUES (1); END");
    db.exec("INSERT INTO t (code, qty, note) VALUES ('a', '10', 'hello'), ('b', ' 7', 'world!!'), ('c', NULL, NULL)");
    // Text to integer needs USING, as in PostgreSQL.
    CHECK_THROWS(db.exec("ALTER TABLE t ALTER COLUMN qty TYPE integer"), ErrorCode::TypeMismatch);
    db.exec("ALTER TABLE t ALTER COLUMN qty TYPE integer USING trim(qty)::integer");
    CHECK_EQ(flatten(db.exec("SELECT qty, typeof(qty) FROM t ORDER BY id")), "10|integer;7|integer;NULL|null");
    CHECK_EQ(only(db.exec("SELECT code FROM t WHERE qty = 7")), "b");  // through the rewritten index
    CHECK_EQ(only(db.exec("SELECT count(*) FROM audit")), "0");       // no trigger fires
    CHECK_THROWS(db.exec("ALTER TABLE t ALTER note TYPE varchar(5)"), ErrorCode::InvalidArgument);
    db.exec("ALTER TABLE t ALTER note TYPE varchar(7)");
    db.exec("ALTER TABLE t ALTER COLUMN price SET DATA TYPE numeric(10, 0)");
    CHECK_EQ(only(db.exec("SELECT price FROM t WHERE code = 'a'")), "2");
    // NOT NULL: checked against the rows, then kept.
    CHECK_THROWS(db.exec("ALTER TABLE t ALTER COLUMN qty SET NOT NULL"), ErrorCode::ConstraintViolation);
    db.exec("ALTER TABLE t ALTER COLUMN code SET NOT NULL");
    CHECK_THROWS(db.exec("INSERT INTO t (code) VALUES (NULL)"), ErrorCode::ConstraintViolation);
    db.exec("ALTER TABLE t ALTER COLUMN code DROP NOT NULL, ALTER COLUMN price SET DEFAULT 2 + 3");
    CHECK_EQ(only(db.exec("INSERT INTO t (code) VALUES (NULL) RETURNING price")), "5");
    db.exec("ALTER TABLE t ALTER COLUMN price DROP DEFAULT");
    CHECK_EQ(flatten(db.exec("INSERT INTO t (code) VALUES ('z') RETURNING price")), "NULL");
    CHECK_THROWS(db.exec("ALTER TABLE t ALTER COLUMN id DROP NOT NULL"), ErrorCode::InvalidArgument);
    db.exec("ALTER TABLE t ALTER COLUMN id TYPE bigint");  // the integer key: already 64 bits
    db.exec("ALTER TABLE t ALTER COLUMN code SET STATISTICS 100");
    CHECK_EQ(only(db.exec("SELECT sql FROM sqlite_master WHERE name = 't'")),
             "CREATE TABLE t (id SERIAL PRIMARY KEY, code TEXT UNIQUE, qty integer, price numeric(10, 0), note varchar(7))");
    // A column added later: its rows keep the DEFAULT they had when it changes.
    db.exec("CREATE TABLE p (id INT PRIMARY KEY, v TEXT)");
    db.exec("INSERT INTO p VALUES (1, 'a'), (2, 'b')");
    db.exec("ALTER TABLE p ADD COLUMN flag INT DEFAULT 7");
    db.exec("ALTER TABLE p ALTER COLUMN flag SET DEFAULT 9");
    db.exec("INSERT INTO p (id, v) VALUES (3, 'c')");
    CHECK_EQ(flatten(db.exec("SELECT flag FROM p ORDER BY id")), "7;7;9");
    // A key column: the rows move to their new keys; a duplicate stops the change and keeps the table as it was.
    db.exec("ALTER TABLE p ALTER COLUMN id TYPE text");
    CHECK_EQ(flatten(db.exec("SELECT typeof(id) FROM p ORDER BY id")), "text;text;text");
    db.exec("CREATE TABLE q (k TEXT UNIQUE)");
    db.exec("INSERT INTO q VALUES ('1'), ('01')");
    CHECK_THROWS(db.exec("ALTER TABLE q ALTER k TYPE int USING k::int"), ErrorCode::ConstraintViolation);
    CHECK_EQ(flatten(db.exec("SELECT k FROM q ORDER BY k")), "01;1");
    CHECK_EQ(only(db.exec("PRAGMA integrity_check")), "ok");
    // The stored definition reads again.
    db = Database();
    db = scratch.open();
    CHECK_EQ(flatten(db.exec("SELECT qty FROM t WHERE qty IS NOT NULL ORDER BY qty")), "7;10");
    CHECK_EQ(only(db.exec("SELECT typeof(id) FROM p WHERE v = 'a'")), "text");
}

TEST(sequencesGiveNumbers)
{
    tst::Scratch scratch("pg-sequences");
    Database db = scratch.open();
    db.exec("CREATE SEQUENCE s START WITH 10 INCREMENT BY 5");
    CHECK_THROWS(db.exec("SELECT currval('s')"), ErrorCode::Runtime);
    CHECK_EQ(flatten(db.exec("SELECT nextval('s'), nextval('s'), currval('s'), lastval()")), "10|15|15|15");
    CHECK_EQ(only(db.exec("SELECT setval('public.s', 100)")), "100");
    CHECK_EQ(only(db.exec("SELECT nextval('\"s\"')")), "105");
    CHECK_EQ(flatten(db.exec("SELECT setval('s', 7, false), nextval('s')")), "7|7");
    db.exec("ALTER SEQUENCE s RESTART");
    CHECK_EQ(only(db.exec("SELECT nextval('s')")), "10");
    CHECK_THROWS(db.exec("CREATE SEQUENCE s"), ErrorCode::TableExists);
    db.exec("CREATE SEQUENCE IF NOT EXISTS s");
    // Bounds and CYCLE.
    db.exec("CREATE SEQUENCE down INCREMENT -1 MINVALUE 1 MAXVALUE 3 CYCLE");
    CHECK_EQ(flatten(db.exec("SELECT nextval('down'), nextval('down'), nextval('down'), nextval('down')")), "3|2|1|3");
    db.exec("CREATE SEQUENCE small AS smallint MAXVALUE 2");
    CHECK_EQ(flatten(db.exec("SELECT nextval('small'), nextval('small')")), "1|2");
    CHECK_THROWS(db.exec("SELECT nextval('small')"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("SELECT setval('small', 0)"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("CREATE SEQUENCE bad AS smallint MAXVALUE 40000"), ErrorCode::Runtime);
    // A DEFAULT that takes the next value; a sequence owned by a column goes with its table.
    db.exec("CREATE TABLE orders (id BIGINT DEFAULT nextval('order_ids') PRIMARY KEY, item TEXT)");
    db.exec("CREATE SEQUENCE order_ids START 1000 OWNED BY orders.id");
    db.exec("INSERT INTO orders (item) VALUES ('a'), ('b')");
    CHECK_EQ(flatten(db.exec("SELECT id FROM orders ORDER BY id")), "1000;1001");
    CHECK_EQ(only(db.exec("SELECT pg_get_serial_sequence('orders', 'id')")), "public.order_ids");
    // A SERIAL column has its implicit sequence: nextval() takes a key the next insert will not.
    db.exec("CREATE TABLE t (id SERIAL PRIMARY KEY, v TEXT)");
    db.exec("INSERT INTO t (v) VALUES ('a')");
    CHECK_EQ(flatten(db.exec("SELECT pg_get_serial_sequence('t', 'id'), nextval('t_id_seq')")), "public.t_id_seq|2");
    CHECK_EQ(only(db.exec("INSERT INTO t (v) VALUES ('b') RETURNING id")), "3");
    // The value moves in the transaction: a rolled-back savepoint takes back what it gave.
    db.exec("BEGIN");
    CHECK_EQ(only(db.exec("SELECT nextval('s')")), "15");
    db.exec("SAVEPOINT a");
    CHECK_EQ(only(db.exec("SELECT nextval('s')")), "20");
    db.exec("ROLLBACK TO SAVEPOINT a");
    CHECK_EQ(only(db.exec("SELECT nextval('s')")), "20");
    db.exec("COMMIT");
    db.exec("ALTER SEQUENCE s RENAME TO s2");
    db.exec("ALTER SEQUENCE s2 INCREMENT BY 1 OWNER TO someone");
    CHECK_THROWS(db.exec("DROP SEQUENCE s2, nosuch"), ErrorCode::NoSuchTable);
    // The sequences and their values are kept across a reopen.
    db = Database();
    db = scratch.open();
    CHECK_EQ(only(db.exec("SELECT nextval('s2')")), "21");
    db.exec("INSERT INTO orders (item) VALUES ('c')");
    CHECK_EQ(only(db.exec("SELECT max(id) FROM orders")), "1002");
    db.exec("DROP TABLE orders");
    CHECK_THROWS(db.exec("SELECT nextval('order_ids')"), ErrorCode::NoSuchTable);
    db.exec("DROP SEQUENCE IF EXISTS s2, nosuch");
    CHECK_THROWS(db.exec("SELECT nextval('s2')"), ErrorCode::NoSuchTable);
    CHECK_EQ(only(db.exec("PRAGMA integrity_check")), "ok");
}

TEST(constraintsAreAddedAndDropped)
{
    tst::Scratch scratch("pg-constraints");
    Database db = scratch.open();
    db.exec("CREATE TABLE parent (id INT, code TEXT)");
    db.exec("INSERT INTO parent VALUES (1, 'a'), (2, 'b')");
    db.exec("CREATE INDEX parent_code ON parent (code)");
    db.exec("CREATE TABLE log (id INT)");
    db.exec("CREATE TRIGGER parent_log AFTER INSERT ON parent BEGIN INSERT INTO log VALUES (new.id); END");
    // A primary key: the rows move to a table keyed by it; indexes and triggers stay.
    db.exec("ALTER TABLE parent ADD PRIMARY KEY (id)");
    CHECK_EQ(only(db.exec("SELECT sql FROM sqlite_master WHERE name = 'parent'")),
             "CREATE TABLE parent (id INT, code TEXT, PRIMARY KEY (id))");
    CHECK_THROWS(db.exec("INSERT INTO parent VALUES (1, 'x')"), ErrorCode::ConstraintViolation);
    db.exec("INSERT INTO parent VALUES (3, 'c')");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM log")), "1");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM sqlite_master WHERE name = 'parent_code'")), "1");
    CHECK_THROWS(db.exec("ALTER TABLE parent ADD PRIMARY KEY (code)"), ErrorCode::InvalidArgument);
    // UNIQUE: a unique index of the constraint's name.
    db.exec("ALTER TABLE parent ADD UNIQUE (code)");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM sqlite_master WHERE name = 'parent_code_key'")), "1");
    CHECK_THROWS(db.exec("INSERT INTO parent VALUES (4, 'a')"), ErrorCode::ConstraintViolation);
    // FOREIGN KEY and CHECK: checked against the rows unless NOT VALID; VALIDATE checks them later.
    db.exec("CREATE TABLE child (id SERIAL PRIMARY KEY, pid INT, qty INT)");
    db.exec("INSERT INTO child (pid, qty) VALUES (1, 5), (9, -1)");
    CHECK_THROWS(db.exec("ALTER TABLE child ADD CONSTRAINT child_parent FOREIGN KEY (pid) REFERENCES parent (id)"),
                 ErrorCode::ConstraintViolation);
    db.exec("ALTER TABLE child ADD CONSTRAINT child_parent FOREIGN KEY (pid) REFERENCES parent (id) NOT VALID");
    CHECK_THROWS(db.exec("ALTER TABLE child VALIDATE CONSTRAINT child_parent"), ErrorCode::ConstraintViolation);
    CHECK_THROWS(db.exec("INSERT INTO child (pid, qty) VALUES (8, 1)"), ErrorCode::ConstraintViolation);
    CHECK_THROWS(db.exec("ALTER TABLE child ADD CHECK (qty > 0)"), ErrorCode::ConstraintViolation);
    db.exec("ALTER TABLE child ADD CHECK (qty > 0) NOT VALID");
    CHECK_THROWS(db.exec("INSERT INTO child (pid, qty) VALUES (1, 0)"), ErrorCode::ConstraintViolation);
    db.exec("DELETE FROM child WHERE pid = 9");
    db.exec("ALTER TABLE child VALIDATE CONSTRAINT child_parent, VALIDATE CONSTRAINT child_qty_check");
    CHECK_THROWS(db.exec("ALTER TABLE child ADD FOREIGN KEY (qty) REFERENCES log (id)"), ErrorCode::InvalidArgument);
    // The parent's key cannot go while a foreign key needs it.
    CHECK_THROWS(db.exec("ALTER TABLE parent DROP CONSTRAINT parent_pkey"), ErrorCode::InvalidArgument);
    db.exec("ALTER TABLE child RENAME CONSTRAINT child_qty_check TO qty_positive");
    CHECK_EQ(only(db.exec("SELECT sql FROM sqlite_master WHERE name = 'child'")),
             "CREATE TABLE child (id SERIAL PRIMARY KEY, pid INT, qty INT, CONSTRAINT child_parent FOREIGN KEY (pid) "
             "REFERENCES parent (id), CONSTRAINT qty_positive CHECK (qty > 0))");
    db.exec("ALTER TABLE child DROP CONSTRAINT child_parent, DROP CONSTRAINT qty_positive, "
            "DROP CONSTRAINT IF EXISTS no_such");
    CHECK_THROWS(db.exec("ALTER TABLE child DROP CONSTRAINT no_such"), ErrorCode::NoSuchIndex);
    CHECK_EQ(only(db.exec("SELECT sql FROM sqlite_master WHERE name = 'child'")),
             "CREATE TABLE child (id SERIAL PRIMARY KEY, pid INT, qty INT)");
    db.exec("INSERT INTO child (pid, qty) VALUES (7, -7)");
    db.exec("ALTER TABLE parent DROP CONSTRAINT parent_pkey, DROP CONSTRAINT parent_code_key");
    db.exec("INSERT INTO parent VALUES (1, 'a')");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM parent")), "4");
    // Column constraints have their names too.
    db.exec("CREATE TABLE item (sku TEXT CONSTRAINT sku_ok CHECK (length(sku) > 1), price INT CHECK (price >= 0))");
    db.exec("ALTER TABLE item DROP CONSTRAINT item_price_check");
    db.exec("INSERT INTO item VALUES ('ab', -1)");
    db.exec("ALTER TABLE item DROP CONSTRAINT sku_ok");
    db.exec("INSERT INTO item VALUES ('a', 1)");
    CHECK_EQ(only(db.exec("PRAGMA integrity_check")), "ok");
    db = Database();
    db = scratch.open();
    CHECK_EQ(only(db.exec("SELECT count(*) FROM item")), "2");
    CHECK_EQ(only(db.exec("SELECT count(*) FROM child")), "2");
}

TEST(scriptsSplitOutsideDollarQuotes)
{
    // A ';' inside $$ ... $$ does not end the statement (the command line's prompt, sqlite3_complete).
    CHECK(!sql::complete("DO $$ BEGIN INSERT INTO t VALUES (1);"));
    CHECK(!sql::complete("CREATE FUNCTION f() RETURNS int AS $body$ BEGIN RETURN 1;"));
    CHECK(sql::complete("DO $$ BEGIN INSERT INTO t VALUES (1); END $$;"));
    CHECK(sql::complete("SELECT '$$';"));
    CHECK(sql::complete("SELECT $1 + $2;"));
    CHECK(!sql::complete("SELECT $tag$ a; b"));
    // The ';' after the closing $$ ends the DO, with or without one after END.
    tst::Scratch scratch("pg-dollar");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (v TEXT)");
    db.exec("DO $$ BEGIN INSERT INTO t VALUES ('a;'); END $$;");
    db.exec("DO $$ BEGIN INSERT INTO t VALUES ('b'); END; $$;");
    CHECK_EQ(flatten(db.exec("SELECT v FROM t ORDER BY v")), "a;;b");
}

/// The message of the error `sql` raises; empty when it raises none.
static std::string errorOf(Database& db, const char* sql)
{
    try {
        db.exec(sql);
    } catch (const Error& e) {
        return e.what();
    }
    return std::string();
}

TEST(constraintErrorsNameTheConstraint)
{
    tst::Scratch scratch("pg-constraint-errors");
    Database db = scratch.open();
    db.exec("CREATE TABLE p (id INT PRIMARY KEY, code TEXT UNIQUE, n INT CHECK (n > 0), CONSTRAINT small CHECK (n < 100))");
    db.exec("INSERT INTO p VALUES (1, 'a', 5)");
    CHECK_EQ(errorOf(db, "INSERT INTO p VALUES (1, 'b', 5)"), "duplicate key value violates unique constraint \"p_pkey\"");
    CHECK_EQ(errorOf(db, "INSERT INTO p VALUES (2, 'a', 5)"), "duplicate key value violates unique constraint \"p_code_key\"");
    CHECK_EQ(errorOf(db, "INSERT INTO p VALUES (2, 'b', 0)"), "new row for relation \"p\" violates check constraint \"p_n_check\"");
    CHECK_EQ(errorOf(db, "INSERT INTO p VALUES (2, 'b', 500)"), "new row for relation \"p\" violates check constraint \"small\"");
    db.exec("CREATE TABLE c (id SERIAL PRIMARY KEY, pid INT REFERENCES p (id), x INT NOT NULL)");
    CHECK_EQ(errorOf(db, "INSERT INTO c (pid, x) VALUES (9, 1)"),
             "insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"");
    CHECK_EQ(errorOf(db, "INSERT INTO c (pid, x) VALUES (1, NULL)"),
             "null value in column \"x\" of relation \"c\" violates not-null constraint");
    db.exec("INSERT INTO c (pid, x) VALUES (1, 1)");
    CHECK_EQ(errorOf(db, "DELETE FROM p"),
             "update or delete on table \"p\" violates foreign key constraint \"c_pid_fkey\" on table \"c\"");
    db.exec("CREATE UNIQUE INDEX c_x ON c (x)");
    CHECK_EQ(errorOf(db, "INSERT INTO c (pid, x) VALUES (1, 1)"), "duplicate key value violates unique constraint \"c_x\"");
    CHECK_EQ(errorOf(db, "ALTER TABLE p ADD COLUMN q INT DEFAULT 0 CHECK (q > 0)"),
             "check constraint \"p_q_check\" of relation \"p\" is violated by some row");
    // A deferred violation names its constraint at COMMIT.
    db.exec("BEGIN");
    db.exec("PRAGMA defer_foreign_keys = 1");
    db.exec("INSERT INTO c (pid, x) VALUES (77, 5)");
    CHECK_EQ(errorOf(db, "COMMIT"), "insert or update on table \"c\" violates foreign key constraint \"c_pid_fkey\"");
    db.exec("ROLLBACK");
    // The SQLSTATE follows the kind of constraint.
    CHECK_EQ(only(db.exec("DO $$ BEGIN INSERT INTO p VALUES (1, 'z', 1); EXCEPTION WHEN unique_violation THEN "
                          "RAISE NOTICE 'dup'; END $$; SELECT 'ok'")),
             "ok");
}

TEST(writesConvertToTheColumnType)
{
    tst::Scratch scratch("pg-assign");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(3), b BOOLEAN, n NUMERIC(5,1), d DATE, ts TIMESTAMP, "
            "a TEXT[], j JSONB, i SMALLINT)");
    db.exec("INSERT INTO t VALUES (1, 'ab  ', 'yes', 1.26, '2024-1-5', '2024/01/05 1:2:3', '{x,\"y z\"}', "
            "'{\"a\": 1}', '12')");
    CHECK_EQ(flatten(db.exec("SELECT v, b, n, d, ts, a, j, i, typeof(i) FROM t")),
             "ab |1|1.3|2024-01-05|2024-01-05 01:02:03|[\"x\",\"y z\"]|{\"a\":1}|12|integer");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, v) VALUES (2, 'abcd')"), "value too long for type character varying(3)");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, n) VALUES (2, 12345.6)"), "numeric field overflow");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, i) VALUES (2, 70000)"), "smallint out of range");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, i) VALUES (2, 'x')"), "invalid input syntax for type smallint: \"x\"");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, b) VALUES (2, 'maybe')"), "invalid input syntax for type boolean: \"maybe\"");
    CHECK_EQ(errorOf(db, "INSERT INTO t (id, j) VALUES (2, '{bad')"), "invalid input syntax for type json");
    CHECK_EQ(errorOf(db, "UPDATE t SET d = 'soon'"), "invalid input syntax for type date: \"soon\"");
    CHECK_EQ(flatten(db.exec("UPDATE t SET v = 42, d = '2024-02-29 13:00' RETURNING v, d")), "42|2024-02-29");
}

TEST(jsonbAndArrayOperators)
{
    tst::Scratch scratch("pg-jsonb");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, tags TEXT[], meta JSONB)");
    db.exec("INSERT INTO t VALUES (1, ARRAY['x','y'], '{\"a\":1,\"n\":{\"m\":3},\"arr\":[1,2]}'), (2, '{z}', '{\"c\":3}')");
    CHECK_EQ(flatten(db.exec("SELECT tags || 'w', tags || ARRAY['q'], ARRAY[1] || ARRAY[2], 0 || ARRAY[1] FROM t WHERE id = 1")),
             "[\"x\",\"y\",\"w\"]|[\"x\",\"y\",\"q\"]|[1,2]|[0,1]");
    CHECK_EQ(flatten(db.exec("SELECT meta || '{\"b\":2}', meta - 'a', meta #> '{n,m}', meta #>> '{arr,1}', meta #- '{n}' "
                             "FROM t WHERE id = 1")),
             "{\"a\":1,\"n\":{\"m\":3},\"arr\":[1,2],\"b\":2}|{\"n\":{\"m\":3},\"arr\":[1,2]}|3|2|{\"a\":1,\"arr\":[1,2]}");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE meta ? 'a'")), "1");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE meta ?| ARRAY['c','zz']")), "2");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE meta ?& '{a,n}'")), "1");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE meta @> '{\"n\":{\"m\":3}}'")), "1");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE '{\"c\":3}'::jsonb <@ meta")), "2");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t WHERE tags @> ARRAY['x']")), "1");
    CHECK_EQ(flatten(db.exec("SELECT 'a' || 'b', '{\"a\":1}'::jsonb || '{\"b\":2}'::jsonb, '{\"a\":1,\"b\":2}'::jsonb - 'a'")),
             "ab|{\"a\":1,\"b\":2}|{\"b\":2}");
    CHECK_EQ(flatten(db.exec("SELECT jsonb_pretty('{\"a\":[1]}'), jsonb_strip_nulls('{\"a\":null,\"b\":[null,{\"c\":null}]}')")),
             "{\n    \"a\": [\n        1\n    ]\n}|{\"b\":[null,{}]}");
    CHECK_EQ(flatten(db.exec("SELECT * FROM jsonb_each('{\"a\":1,\"b\":\"x\"}')")), "a|1;b|\"x\"");
    CHECK_EQ(flatten(db.exec("SELECT * FROM jsonb_each_text('{\"a\":1,\"b\":\"x\",\"c\":true}')")), "a|1;b|x;c|true");
    CHECK_EQ(flatten(db.exec("SELECT value FROM jsonb_array_elements_text('[1,\"a\"]')")), "1;a");
    CHECK_EQ(flatten(db.exec("SELECT * FROM jsonb_object_keys('{\"a\":1,\"b\":2}')")), "a;b");
    CHECK_EQ(flatten(db.exec("SELECT row_to_json(t) FROM t WHERE id = 2")), "{\"id\":2,\"tags\":[\"z\"],\"meta\":{\"c\":3}}");
    CHECK_EQ(errorOf(db, "SELECT * FROM jsonb_each('[1]')"), "cannot call jsonb_each on a non-object");
}

TEST(lateralAndSetReturningFunctions)
{
    tst::Scratch scratch("pg-lateral");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, a INT, tags TEXT[])");
    db.exec("INSERT INTO t VALUES (1, 2, ARRAY['x','y']), (2, 1, '{z}'), (3, 0, '{}')");
    CHECK_EQ(flatten(db.exec("SELECT t.id, u FROM t, unnest(t.tags) u")), "1|x;1|y;2|z");
    CHECK_EQ(flatten(db.exec("SELECT t.id, u.* FROM t JOIN unnest(t.tags) WITH ORDINALITY AS u(v, n) ON true")),
             "1|x|1;1|y|2;2|z|1");
    CHECK_EQ(flatten(db.exec("SELECT t.id, v FROM t LEFT JOIN LATERAL unnest(t.tags) AS v ON true ORDER BY 1, 2")),
             "1|x;1|y;2|z;3|NULL");
    CHECK_EQ(flatten(db.exec("SELECT t.id, d.x FROM t, LATERAL (SELECT t.a * 10 AS x) d ORDER BY 1")), "1|20;2|10;3|0");
    CHECK_EQ(flatten(db.exec("SELECT t.id, top.g FROM t CROSS JOIN LATERAL (SELECT g FROM generate_series(1, t.a) g "
                             "ORDER BY g DESC LIMIT 1) top ORDER BY 1")),
             "1|2;2|1");
    CHECK_EQ(flatten(db.exec("SELECT g.n FROM generate_series(1, 3) AS g(n)")), "1;2;3");
    CHECK_EQ(flatten(db.exec("SELECT x.p, x.q FROM t AS x(p, q) WHERE x.p = 1")), "1|2");
    CHECK_EQ(flatten(db.exec("SELECT generate_series(1, 3)")), "1;2;3");
    CHECK_EQ(flatten(db.exec("SELECT id, unnest(tags) AS tag FROM t ORDER BY 1, 2")), "1|x;1|y;2|z");
    const Result named = db.exec("SELECT unnest(ARRAY[1])");
    CHECK_EQ(named.columns()[0], std::string("unnest"));
    CHECK_EQ(errorOf(db, "SELECT count(*), unnest(ARRAY[1])"),
             "a set-returning function in the select list of an aggregate query is not supported");
    CHECK_EQ(errorOf(db, "SELECT * FROM t AS x(a, b, c, d)"), "table \"x\" has 3 columns available but 4 columns specified");
}

TEST(regexpGroupingSetsAndOrderedSets)
{
    tst::Scratch scratch("pg-more");
    Database db = scratch.open();
    CHECK_EQ(flatten(db.exec("SELECT regexp_match('abc123', '([a-z]+)([0-9]+)'), regexp_count('a1b2c3', '[0-9]'), "
                             "regexp_split_to_array('a, b,c', ',\\s*'), regexp_split_to_array('abc', '')")),
             "[\"abc\",\"123\"]|3|[\"a\",\"b\",\"c\"]|[\"a\",\"b\",\"c\"]");
    CHECK_EQ(flatten(db.exec("SELECT regexp_matches('k=v; x=y', '(\\w+)=(\\w+)', 'g')")), "[\"k\",\"v\"];[\"x\",\"y\"]");
    CHECK_EQ(flatten(db.exec("SELECT * FROM regexp_split_to_table('a b  c', '\\s+')")), "a;b;c");
    db.exec("CREATE TABLE s (region TEXT, product TEXT, amount INT)");
    db.exec("INSERT INTO s VALUES ('e','a',1), ('e','b',2), ('w','a',3)");
    CHECK_EQ(flatten(db.exec("SELECT region, product, sum(amount) FROM s GROUP BY ROLLUP (region, product) "
                             "ORDER BY region NULLS LAST, product NULLS LAST")),
             "e|a|1;e|b|2;e|NULL|3;w|a|3;w|NULL|3;NULL|NULL|6");
    CHECK_EQ(flatten(db.exec("SELECT grouping(region, product) AS g, sum(amount) FROM s GROUP BY CUBE (region, product) "
                             "ORDER BY g, 2")),
             "0|1;0|2;0|3;1|3;1|3;2|2;2|4;3|6");
    CHECK_EQ(flatten(db.exec("SELECT region, sum(amount) FROM s GROUP BY GROUPING SETS ((region), ()) ORDER BY 1")),
             "e|3;w|3;NULL|6");
    CHECK_EQ(flatten(db.exec("SELECT percentile_cont(0.5) WITHIN GROUP (ORDER BY amount), percentile_disc(0.5) WITHIN GROUP "
                             "(ORDER BY amount), mode() WITHIN GROUP (ORDER BY region) FROM s")),
             "2|2|e");
    CHECK_EQ(flatten(db.exec("SELECT string_agg(DISTINCT region, ',' ORDER BY region) FROM s")), "e,w");
    CHECK_EQ(flatten(db.exec("SELECT ARRAY(SELECT amount FROM s ORDER BY amount DESC), ARRAY(SELECT 1 WHERE false)")),
             "[3,2,1]|[]");
    CHECK_EQ(flatten(db.exec("SELECT 5 BETWEEN SYMMETRIC 10 AND 1, (1, 2) IN ((1, 2), (3, 4)), "
                             "length(CURRENT_TIMESTAMP(0)::text)")),
             "1|1|22");
    CHECK_EQ(flatten(db.exec("SELECT justify_hours(interval '27 hours'), justify_days(interval '35 days'), "
                             "to_char(1234.5, 'FM9,999.00')")),
             "1 day 03:00:00|1 mon 5 days|1,234.50");
}

TEST(enumTypes)
{
    tst::Scratch scratch("pg-enum");
    {
        Database db = scratch.open();
        db.exec("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')");
        db.exec("CREATE TABLE p (n TEXT, m mood)");
        db.exec("INSERT INTO p VALUES ('a', 'happy'), ('b', 'sad'), ('c', 'ok'), ('d', NULL)");
        CHECK_EQ(errorOf(db, "INSERT INTO p VALUES ('e', 'meh')"), "invalid input value for enum mood: \"meh\"");
        CHECK_EQ(errorOf(db, "CREATE TYPE mood AS ENUM ('x')"), "type \"mood\" already exists");
    }
    Database db = scratch.open();  // the type outlives the connection
    CHECK_EQ(flatten(db.exec("SELECT n FROM p ORDER BY m")), "b;c;a;d");
    CHECK_EQ(flatten(db.exec("SELECT n FROM p ORDER BY m DESC NULLS LAST")), "a;c;b;d");
    CHECK_EQ(flatten(db.exec("SELECT n FROM p WHERE m > 'sad' ORDER BY n")), "a;c");
    CHECK_EQ(flatten(db.exec("SELECT min(m), max(m) FROM p")), "sad|happy");
    CHECK_EQ(flatten(db.exec("SELECT enum_first(NULL::mood), enum_last(NULL::mood), enum_range(NULL::mood), "
                             "enum_range('ok'::mood, NULL)")),
             "sad|happy|[\"sad\",\"ok\",\"happy\"]|[\"ok\",\"happy\"]");
    CHECK_EQ(flatten(db.exec("SELECT 'ok'::mood")), "ok");
    CHECK_EQ(errorOf(db, "SELECT 'nope'::mood"), "invalid input value for enum mood: \"nope\"");
    db.exec("ALTER TYPE mood ADD VALUE 'ecstatic' AFTER 'happy'");
    db.exec("ALTER TYPE mood ADD VALUE 'awful' BEFORE 'sad'");
    db.exec("ALTER TYPE mood ADD VALUE IF NOT EXISTS 'ok'");
    CHECK_EQ(flatten(db.exec("SELECT enum_range(NULL::mood)")), "[\"awful\",\"sad\",\"ok\",\"happy\",\"ecstatic\"]");
    db.exec("INSERT INTO p VALUES ('f', 'awful')");
    CHECK_EQ(flatten(db.exec("SELECT n FROM p ORDER BY m LIMIT 2")), "f;b");
    CHECK_EQ(errorOf(db, "DROP TYPE mood"), "cannot drop type mood because other objects depend on it");
    db.exec("DROP TABLE p");
    db.exec("DROP TYPE mood");
    db.exec("DROP TYPE IF EXISTS mood");
    CHECK_EQ(errorOf(db, "DROP TYPE mood"), "type \"mood\" does not exist");
    CHECK_EQ(errorOf(db, "CREATE TYPE pt AS (x int, y int)"),
             "composite types are not supported; CREATE TYPE ... AS ENUM is");
}

TEST(domains)
{
    tst::Scratch scratch("pg-domain");
    Database db = scratch.open();
    db.exec("CREATE DOMAIN posint AS integer NOT NULL DEFAULT 1 CHECK (VALUE > 0)");
    db.exec("CREATE DOMAIN email TEXT CONSTRAINT email_at CHECK (VALUE LIKE '%@%')");
    db.exec("CREATE TABLE u (id INT, n posint, e email)");
    db.exec("INSERT INTO u (id) VALUES (1)");
    db.exec("INSERT INTO u VALUES (2, '7', 'a@b')");
    CHECK_EQ(flatten(db.exec("SELECT id, n, n + 1, e FROM u ORDER BY id")), "1|1|2|NULL;2|7|8|a@b");
    CHECK_EQ(errorOf(db, "INSERT INTO u VALUES (3, -1, NULL)"), "value for domain posint violates check constraint \"posint_check\"");
    CHECK_EQ(errorOf(db, "INSERT INTO u VALUES (3, NULL, NULL)"), "domain posint does not allow null values");
    CHECK_EQ(errorOf(db, "INSERT INTO u VALUES (3, 5, 'nope')"), "value for domain email violates check constraint \"email_at\"");
    CHECK_EQ(errorOf(db, "UPDATE u SET n = 0"), "value for domain posint violates check constraint \"posint_check\"");
    CHECK_EQ(errorOf(db, "INSERT INTO u VALUES (3, 'x', NULL)"), "invalid input syntax for type integer: \"x\"");
    CHECK_EQ(flatten(db.exec("SELECT '12'::posint + 1")), "13");
    CHECK_EQ(errorOf(db, "ALTER DOMAIN email SET NOT NULL"), "column \"e\" of table \"u\" contains null values");
    CHECK_EQ(errorOf(db, "ALTER DOMAIN email ADD CONSTRAINT short CHECK (length(VALUE) < 3)"),
             "column \"e\" of table \"u\" contains values that violate the new constraint");
    db.exec("ALTER DOMAIN email ADD CONSTRAINT short CHECK (length(VALUE) < 10)");
    CHECK_EQ(errorOf(db, "INSERT INTO u VALUES (4, 5, 'abcdefg@hij')"), "value for domain email violates check constraint \"short\"");
    db.exec("ALTER DOMAIN email DROP CONSTRAINT short");
    db.exec("INSERT INTO u VALUES (4, 5, 'abcdefg@hij')");
    db.exec("ALTER DOMAIN posint SET DEFAULT 42");
    db.exec("INSERT INTO u (id) VALUES (5)");
    CHECK_EQ(flatten(db.exec("SELECT n FROM u WHERE id = 5")), "42");
    db.exec("ALTER TABLE u ADD COLUMN m posint");
    CHECK_EQ(errorOf(db, "UPDATE u SET m = -3"), "value for domain posint violates check constraint \"posint_check\"");
    CHECK_EQ(errorOf(db, "DROP DOMAIN posint"), "cannot drop type posint because other objects depend on it");
    db.exec("CREATE TYPE color AS ENUM ('red')");
    CHECK_EQ(errorOf(db, "DROP DOMAIN color"), "\"color\" is not a domain");
}

TEST(merge)
{
    tst::Scratch scratch("pg-merge");
    Database db = scratch.open();
    db.exec("CREATE TABLE stock (item TEXT PRIMARY KEY, qty INT)");
    db.exec("INSERT INTO stock VALUES ('a', 10), ('b', 5), ('c', 1)");
    db.exec("CREATE TABLE delta (item TEXT, n INT)");
    db.exec("INSERT INTO delta VALUES ('a', -10), ('b', 3), ('d', 7), ('c', -1)");
    // The clause a row takes is decided before any change: an update does not move a row to a later clause.
    db.exec("MERGE INTO stock s USING delta d ON s.item = d.item "
            "WHEN MATCHED AND s.qty + d.n <= 0 THEN DELETE "
            "WHEN MATCHED THEN UPDATE SET qty = s.qty + d.n "
            "WHEN NOT MATCHED THEN INSERT VALUES (d.item, d.n)");
    CHECK_EQ(flatten(db.exec("SELECT * FROM stock ORDER BY item")), "b|8;d|7");
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v TEXT)");
    db.exec("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    db.exec("MERGE INTO t USING (VALUES (1, 'x'), (4, 'y')) AS s(id, v) ON t.id = s.id "
            "WHEN MATCHED THEN UPDATE SET v = s.v "
            "WHEN NOT MATCHED THEN INSERT (id, v) VALUES (s.id, s.v) "
            "WHEN NOT MATCHED BY SOURCE AND t.id = 3 THEN DELETE "
            "WHEN NOT MATCHED BY SOURCE THEN UPDATE SET v = upper(t.v)");
    CHECK_EQ(flatten(db.exec("SELECT * FROM t ORDER BY id")), "1|x;2|B;4|y");
    CHECK_EQ(errorOf(db, "MERGE INTO t USING (VALUES (1), (1)) AS s(id) ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 'z'"),
             "MERGE command cannot affect row a second time");
    // A MERGE is one change: an error undoes the whole of it.
    CHECK_EQ(errorOf(db, "MERGE INTO t USING (VALUES (1, 'q'), (5, 'r')) AS s(id, v) ON t.id = s.id "
                         "WHEN MATCHED THEN UPDATE SET v = s.v WHEN NOT MATCHED THEN INSERT VALUES (2, s.v)"),
             "duplicate key value violates unique constraint \"t_pkey\"");
    CHECK_EQ(flatten(db.exec("SELECT * FROM t ORDER BY id")), "1|x;2|B;4|y");
    db.exec("MERGE INTO t USING (SELECT $1::int AS id, $2 AS v) AS s ON t.id = s.id "
            "WHEN MATCHED THEN DO NOTHING WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.v)",
            {Value(std::int64_t(7)), Value("p")});
    CHECK_EQ(flatten(db.exec("SELECT v FROM t WHERE id = 7")), "p");
    CHECK_EQ(errorOf(db, "MERGE INTO t USING t AS s ON t.id = s.id WHEN MATCHED THEN INSERT VALUES (1, 'x')"),
             "near \"INSERT\": syntax error");
}

TEST(dataModifyingWith)
{
    tst::Scratch scratch("pg-with-dml");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id SERIAL PRIMARY KEY, v TEXT)");
    db.exec("INSERT INTO t (v) VALUES ('a'), ('b'), ('c')");
    CHECK_EQ(flatten(db.exec("WITH d AS (DELETE FROM t WHERE id = 2 RETURNING *) SELECT * FROM d")), "2|b");
    CHECK_EQ(flatten(db.exec("WITH n AS (INSERT INTO t (v) VALUES ('x'), ('y') RETURNING id, upper(v) AS u) "
                             "SELECT u, id FROM n ORDER BY id")),
             "X|4;Y|5");
    db.exec("CREATE TABLE arch (id INT, v TEXT)");
    const Result moved = db.exec("WITH m AS (DELETE FROM t WHERE id > 3 RETURNING id, v) INSERT INTO arch SELECT * FROM m");
    CHECK_EQ(moved.changes(), std::uint64_t(2));
    CHECK_EQ(flatten(db.exec("SELECT * FROM arch ORDER BY id")), "4|x;5|y");
    CHECK_EQ(flatten(db.exec("WITH u AS (UPDATE t SET v = v || '!' RETURNING id), c AS (SELECT count(*) AS n FROM u) "
                             "SELECT n FROM c")),
             "2");
    CHECK_EQ(flatten(db.exec("WITH d (k) AS (DELETE FROM t WHERE id = $1 RETURNING id) SELECT k FROM d",
                             {Value(std::int64_t(1))})),
             "1");
    // One change or none: the DELETE comes back when the statement fails.
    CHECK_EQ(errorOf(db, "WITH d AS (DELETE FROM t RETURNING id) INSERT INTO t (id, v) SELECT 3, 'dup' UNION ALL SELECT 3, 'dup'"),
             "duplicate key value violates unique constraint \"t_pkey\"");
    CHECK_EQ(flatten(db.exec("SELECT id, v FROM t")), "3|c!");
}

TEST(catalogViews)
{
    tst::Scratch scratch("pg-catalog");
    Database db = scratch.open();
    db.exec("CREATE TYPE mood AS ENUM ('a', 'b')");
    db.exec("CREATE DOMAIN pint AS int NOT NULL");
    db.exec("CREATE TABLE t (id serial PRIMARY KEY, v varchar(10), n numeric(8,2), m mood, p pint, x int[])");
    db.exec("CREATE INDEX t_v ON t (v)");
    db.exec("CREATE VIEW tv AS SELECT id FROM t");
    db.exec("CREATE SEQUENCE s START 5");
    CHECK_EQ(flatten(db.exec("SELECT column_name, data_type, is_nullable, character_maximum_length, numeric_precision, "
                             "numeric_scale, udt_name, domain_name FROM information_schema.columns "
                             "WHERE table_name = 't' ORDER BY ordinal_position")),
             "id|integer|NO|NULL|32|0|int4|NULL;v|character varying|YES|10|NULL|NULL|varchar|NULL;"
             "n|numeric|YES|NULL|8|2|numeric|NULL;m|USER-DEFINED|YES|NULL|NULL|NULL|mood|NULL;"
             "p|integer|NO|NULL|32|0|int4|pint;x|ARRAY|YES|NULL|NULL|NULL|_int4|NULL");
    CHECK_EQ(flatten(db.exec("SELECT table_schema, table_name, table_type FROM information_schema.tables ORDER BY 2")),
             "public|t|BASE TABLE;public|tv|VIEW");
    CHECK_EQ(flatten(db.exec("SELECT schemaname, tablename FROM pg_tables")), "public|t");
    CHECK_EQ(flatten(db.exec("SELECT indexname, indexdef FROM pg_catalog.pg_indexes")), "t_v|CREATE INDEX t_v ON t (v)");
    CHECK_EQ(flatten(db.exec("SELECT viewname FROM pg_views")), "tv");
    CHECK_EQ(flatten(db.exec("SELECT sequencename, start_value FROM pg_sequences")), "s|5");
    CHECK_EQ(flatten(db.exec("SELECT t.typname, e.enumlabel FROM pg_type t JOIN pg_enum e ON e.enumtypid = t.oid "
                             "ORDER BY e.enumsortorder")),
             "mood|a;mood|b");
    CHECK_EQ(flatten(db.exec("SELECT 'abc' SIMILAR TO 'a%'")), "1");
    CHECK_EQ(db.exec("SELECT 'abc' SIMILAR TO 'a%'").columns()[0], std::string("?column?"));
}

int main()
{
    return tst::runAll("postgres");
}

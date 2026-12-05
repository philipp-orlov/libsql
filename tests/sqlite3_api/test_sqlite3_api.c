/* Copyright (c) 2026 Philipp Orlov
 * SPDX-License-Identifier: Apache-2.0
 *
 * A C program written for SQLite's C interface. The same file builds against libsql's sqlite3.h and library, and,
 * when the conformance harness has SQLite's amalgamation, against SQLite itself: both runs must pass, so each check
 * here is behavior that the two share.
 *
 * usage: test_sqlite3_api <directory for the database files>
 */
#include <sqlite3.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static int checks = 0;

#define CHECK(x)                                                         \
    do {                                                                 \
        ++checks;                                                        \
        if (!(x)) {                                                      \
            ++failures;                                                  \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);         \
        }                                                                \
    } while (0)
#define CHECK_INT(x, want)                                                                        \
    do {                                                                                          \
        long long got_ = (long long)(x);                                                          \
        ++checks;                                                                                 \
        if (got_ != (long long)(want)) {                                                          \
            ++failures;                                                                           \
            fprintf(stderr, "FAIL line %d: %s is %lld, not %lld\n", __LINE__, #x, got_, (long long)(want)); \
        }                                                                                         \
    } while (0)
#define CHECK_STR(x, want)                                                                 \
    do {                                                                                   \
        const char* got_ = (const char*)(x);                                               \
        ++checks;                                                                          \
        if (!got_ || strcmp(got_, (want)) != 0) {                                          \
            ++failures;                                                                    \
            fprintf(stderr, "FAIL line %d: %s is \"%s\", not \"%s\"\n", __LINE__, #x, got_ ? got_ : "(null)", (want)); \
        }                                                                                  \
    } while (0)

static int ok(sqlite3* db, const char* sql)
{
    char* err = NULL;
    const int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK)
        fprintf(stderr, "  %s: %s\n", sql, err ? err : "?");
    sqlite3_free(err);
    return rc == SQLITE_OK;
}

static long long one(sqlite3* db, const char* sql)
{
    sqlite3_stmt* s = NULL;
    long long v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
        v = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return v;
}

struct Seen
{
    int rows;
    char text[256];
};

static int gather(void* arg, int n, char** values, char** names)
{
    struct Seen* seen = (struct Seen*)arg;
    int i;
    for (i = 0; i < n; ++i) {
        strncat(seen->text, names[i], sizeof seen->text - strlen(seen->text) - 1);
        strncat(seen->text, "=", sizeof seen->text - strlen(seen->text) - 1);
        strncat(seen->text, values[i] ? values[i] : "NULL", sizeof seen->text - strlen(seen->text) - 1);
        strncat(seen->text, ";", sizeof seen->text - strlen(seen->text) - 1);
    }
    return ++seen->rows == 2 && strstr(seen->text, "stop") ? 1 : 0;
}

static int freed = 0;
static void countFree(void* p)
{
    ++freed;
    free(p);
}

static void library(void)
{
    CHECK(sqlite3_libversion_number() >= 3045000);
    CHECK(strncmp(sqlite3_libversion(), "3.", 2) == 0);
    CHECK(sqlite3_threadsafe() >= 0);
    CHECK_INT(sqlite3_complete("SELECT 1;"), 1);
    CHECK_INT(sqlite3_complete("SELECT 1"), 0);
    CHECK_INT(sqlite3_complete("SELECT ';'"), 0);
    CHECK_STR(sqlite3_errstr(SQLITE_BUSY), "database is locked");
    CHECK_STR(sqlite3_errstr(SQLITE_CONSTRAINT), "constraint failed");
}

static void text(void)
{
    char buf[32];
    char* s = sqlite3_mprintf("%s has %d of %lld (%.2f) %q|%Q|%Q|%w", "it", 3, 5000000000LL, 1.5, "o'neil", "o'neil",
                              (char*)NULL, "a\"b");
    CHECK_STR(s, "it has 3 of 5000000000 (1.50) o''neil|'o''neil'|NULL|a\"\"b");
    sqlite3_free(s);
    CHECK_STR(sqlite3_snprintf((int)sizeof buf, buf, "%05d-%s", 42, "abcdefghijklmnopqrstuvwxyz0123456789"),
              "00042-abcdefghijklmnopqrstuvwxy");
    s = sqlite3_mprintf("%z and %c", sqlite3_mprintf("%d", 7), 'x');
    CHECK_STR(s, "7 and x");
    sqlite3_free(s);
    s = (char*)sqlite3_malloc(16);
    CHECK(s != NULL);
    s = (char*)sqlite3_realloc(s, 64);
    CHECK(s != NULL);
    sqlite3_free(s);
    sqlite3_free(NULL);
}

static void bindsAndColumns(sqlite3* db)
{
    sqlite3_stmt* ins = NULL;
    sqlite3_stmt* sel = NULL;
    const char* tail = NULL;
    static const char kept[] = "kept by the caller";
    const unsigned char bytes[4] = {0, 1, 254, 255};
    char* owned = (char*)malloc(8);
    strcpy(owned, "owned");

    CHECK(ok(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, score REAL, data BLOB, n)"));
    CHECK_INT(sqlite3_prepare_v2(db, "INSERT INTO t (name, score, data, n) VALUES (:name, ?2, @data, $n)  ; SELECT 1", -1,
                                 &ins, &tail),
              SQLITE_OK);
    CHECK(ins != NULL);
    CHECK_STR(tail, " SELECT 1");
    CHECK_INT(sqlite3_bind_parameter_count(ins), 4);
    CHECK_INT(sqlite3_bind_parameter_index(ins, ":name"), 1);
    CHECK_INT(sqlite3_bind_parameter_index(ins, "@data"), 3);
    CHECK_INT(sqlite3_bind_parameter_index(ins, "$n"), 4);
    CHECK_INT(sqlite3_bind_parameter_index(ins, ":none"), 0);
    CHECK_STR(sqlite3_bind_parameter_name(ins, 1), ":name");
    CHECK_STR(sqlite3_bind_parameter_name(ins, 2), "?2");
    CHECK(sqlite3_bind_parameter_name(ins, 9) == NULL);
    CHECK_INT(sqlite3_stmt_readonly(ins), 0);
    CHECK(sqlite3_db_handle(ins) == db);
    CHECK(strncmp(sqlite3_sql(ins), "INSERT INTO t", 13) == 0);
    CHECK_INT(sqlite3_column_count(ins), 0);

    CHECK_INT(sqlite3_bind_text(ins, 1, "first, and long enough to need a buffer", -1, SQLITE_TRANSIENT), SQLITE_OK);
    CHECK_INT(sqlite3_bind_double(ins, 2, 1.5), SQLITE_OK);
    CHECK_INT(sqlite3_bind_blob(ins, 3, bytes, 4, SQLITE_TRANSIENT), SQLITE_OK);
    CHECK_INT(sqlite3_bind_int64(ins, 4, 5000000000LL), SQLITE_OK);
    CHECK_INT(sqlite3_bind_int(ins, 5, 1), SQLITE_RANGE);
    CHECK_INT(sqlite3_bind_int(ins, 0, 1), SQLITE_RANGE);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);
    CHECK_INT(sqlite3_changes(db), 1);
    CHECK_INT(sqlite3_last_insert_rowid(db), 1);

    CHECK_INT(sqlite3_reset(ins), SQLITE_OK);
    CHECK_INT(sqlite3_clear_bindings(ins), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 1, kept, 4, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 4, "12abc", -1, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);

    /* A statement that ran takes new values only after its reset. */
    CHECK_INT(sqlite3_bind_int(ins, 4, 1), SQLITE_MISUSE);
    CHECK_INT(sqlite3_reset(ins), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 1, owned, -1, countFree), SQLITE_OK);
    CHECK_INT(sqlite3_bind_zeroblob(ins, 3, 3), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 4, " 2.5e1x", -1, SQLITE_TRANSIENT), SQLITE_OK);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);
    CHECK_INT(sqlite3_last_insert_rowid(db), 3);
    CHECK_INT(sqlite3_total_changes(db), 3);
    CHECK_INT(sqlite3_finalize(ins), SQLITE_OK);
    CHECK_INT(freed, 1);

    CHECK_INT(sqlite3_prepare_v2(db, "SELECT id, name, score, data, n, id * 2 AS twice FROM t ORDER BY id", -1, &sel, NULL),
              SQLITE_OK);
    CHECK_INT(sqlite3_stmt_readonly(sel), 1);
    CHECK_INT(sqlite3_column_count(sel), 6);
    CHECK_STR(sqlite3_column_name(sel, 0), "id");
    CHECK_STR(sqlite3_column_name(sel, 5), "twice");
    CHECK(sqlite3_column_name(sel, 6) == NULL);
    CHECK_INT(sqlite3_data_count(sel), 0);
    CHECK_INT(sqlite3_stmt_busy(sel), 0);

    CHECK_INT(sqlite3_step(sel), SQLITE_ROW);
    CHECK_INT(sqlite3_stmt_busy(sel), 1);
    CHECK_INT(sqlite3_data_count(sel), 6);
    CHECK_INT(sqlite3_column_type(sel, 0), SQLITE_INTEGER);
    CHECK_INT(sqlite3_column_type(sel, 1), SQLITE_TEXT);
    CHECK_INT(sqlite3_column_type(sel, 2), SQLITE_FLOAT);
    CHECK_INT(sqlite3_column_type(sel, 3), SQLITE_BLOB);
    CHECK_INT(sqlite3_column_type(sel, 4), SQLITE_INTEGER);
    CHECK_INT(sqlite3_column_int(sel, 0), 1);
    CHECK_STR(sqlite3_column_text(sel, 1), "first, and long enough to need a buffer");
    CHECK_INT(sqlite3_column_bytes(sel, 1), 39);
    CHECK(sqlite3_column_double(sel, 2) == 1.5);
    CHECK_INT(sqlite3_column_int(sel, 2), 1);
    CHECK_STR(sqlite3_column_text(sel, 2), "1.5");
    CHECK_INT(sqlite3_column_bytes(sel, 3), 4);
    CHECK(memcmp(sqlite3_column_blob(sel, 3), bytes, 4) == 0);
    CHECK_INT(sqlite3_column_int64(sel, 4), 5000000000LL);
    CHECK_STR(sqlite3_column_text(sel, 4), "5000000000");
    CHECK(sqlite3_column_double(sel, 4) == 5000000000.0);
    CHECK_INT(sqlite3_column_int(sel, 5), 2);
    CHECK_STR(sqlite3_column_decltype(sel, 1), "TEXT");
    CHECK(sqlite3_column_decltype(sel, 5) == NULL);
    /* Out of range: NULL, not a crash. */
    CHECK_INT(sqlite3_column_type(sel, 17), SQLITE_NULL);
    CHECK(sqlite3_column_text(sel, 17) == NULL);

    CHECK_INT(sqlite3_step(sel), SQLITE_ROW);
    CHECK_STR(sqlite3_column_text(sel, 1), "kept");
    CHECK_INT(sqlite3_column_type(sel, 2), SQLITE_NULL);
    CHECK(sqlite3_column_text(sel, 2) == NULL);
    CHECK(sqlite3_column_blob(sel, 3) == NULL);
    CHECK_INT(sqlite3_column_bytes(sel, 3), 0);
    CHECK_INT(sqlite3_column_int(sel, 2), 0);
    CHECK(sqlite3_column_double(sel, 2) == 0.0);
    CHECK_INT(sqlite3_column_type(sel, 4), SQLITE_TEXT);
    CHECK_INT(sqlite3_column_int(sel, 4), 12);
    CHECK(sqlite3_column_double(sel, 4) == 12.0);

    CHECK_INT(sqlite3_step(sel), SQLITE_ROW);
    CHECK_STR(sqlite3_column_text(sel, 1), "owned");
    CHECK_INT(sqlite3_column_bytes(sel, 3), 3);
    CHECK(memcmp(sqlite3_column_blob(sel, 3), "\0\0\0", 3) == 0);
    CHECK_INT(sqlite3_column_int(sel, 4), 2);
    CHECK(sqlite3_column_double(sel, 4) == 25.0);
    CHECK_INT(sqlite3_step(sel), SQLITE_DONE);
    CHECK_INT(sqlite3_data_count(sel), 0);
    CHECK_INT(sqlite3_reset(sel), SQLITE_OK);
    CHECK_INT(sqlite3_step(sel), SQLITE_ROW);
    CHECK_INT(sqlite3_column_int(sel, 0), 1);
    CHECK_INT(sqlite3_finalize(sel), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(NULL), SQLITE_OK);
}

static void values(sqlite3* db)
{
    sqlite3_stmt* sel = NULL;
    sqlite3_stmt* ins = NULL;
    sqlite3_value* copy;
    CHECK(ok(db, "CREATE TABLE v (a, b)"));
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT name, score FROM t WHERE id = 1", -1, &sel, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_prepare_v2(db, "INSERT INTO v VALUES (?, ?)", -1, &ins, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_step(sel), SQLITE_ROW);
    CHECK_INT(sqlite3_bind_value(ins, 1, sqlite3_column_value(sel, 0)), SQLITE_OK);
    copy = sqlite3_value_dup(sqlite3_column_value(sel, 1));
    CHECK_INT(sqlite3_finalize(sel), SQLITE_OK);
    CHECK_INT(sqlite3_value_type(copy), SQLITE_FLOAT);
    CHECK(sqlite3_value_double(copy) == 1.5);
    CHECK_STR(sqlite3_value_text(copy), "1.5");
    CHECK_INT(sqlite3_value_bytes(copy), 3);
    CHECK_INT(sqlite3_bind_value(ins, 2, copy), SQLITE_OK);
    sqlite3_value_free(copy);
    sqlite3_value_free(NULL);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);
    CHECK_INT(sqlite3_finalize(ins), SQLITE_OK);
    CHECK_INT(one(db, "SELECT count(*) FROM v WHERE a LIKE 'first%' AND b = 1.5"), 1);
}

static void transactions(sqlite3* db)
{
    sqlite3_stmt* begin = NULL;
    sqlite3_stmt* commit = NULL;
    sqlite3_stmt* ins = NULL;
    CHECK_INT(sqlite3_get_autocommit(db), 1);
    CHECK(ok(db, "BEGIN"));
    CHECK_INT(sqlite3_get_autocommit(db), 0);
    CHECK_INT(sqlite3_prepare_v2(db, "INSERT INTO t (name) VALUES (?)", -1, &ins, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 1, "rolled back", -1, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 4);
    CHECK(ok(db, "ROLLBACK"));
    CHECK_INT(sqlite3_get_autocommit(db), 1);
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 3);

    CHECK_INT(sqlite3_prepare_v2(db, "BEGIN IMMEDIATE", -1, &begin, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_prepare_v2(db, "COMMIT", -1, &commit, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_step(begin), SQLITE_DONE);
    CHECK_INT(sqlite3_reset(begin), SQLITE_OK);
    CHECK_INT(sqlite3_get_autocommit(db), 0);
    CHECK_INT(sqlite3_reset(ins), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(ins, 1, "committed", -1, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_step(ins), SQLITE_DONE);
    CHECK_INT(sqlite3_step(commit), SQLITE_DONE);
    CHECK_INT(sqlite3_get_autocommit(db), 1);
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 4);

    CHECK(ok(db, "SAVEPOINT s; DELETE FROM t WHERE name = 'committed'; ROLLBACK TO s; RELEASE s"));
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 4);
    CHECK_INT(sqlite3_finalize(begin), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(commit), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(ins), SQLITE_OK);
}

static void errors(sqlite3* db)
{
    sqlite3_stmt* s = NULL;
    char* err = NULL;
    CHECK_INT(sqlite3_errcode(db), SQLITE_OK);
    CHECK_STR(sqlite3_errmsg(db), "not an error");

    CHECK_INT(sqlite3_prepare_v2(db, "SELEC 1", -1, &s, NULL), SQLITE_ERROR);
    CHECK(s == NULL);
    CHECK_STR(sqlite3_errmsg(db), "near \"SELEC\": syntax error");
    CHECK_INT(sqlite3_errcode(db), SQLITE_ERROR);
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT * FROM missing", -1, &s, NULL), SQLITE_ERROR);
    CHECK_STR(sqlite3_errmsg(db), "no such table: missing");
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT nope FROM t", -1, &s, NULL), SQLITE_ERROR);
    CHECK_STR(sqlite3_errmsg(db), "no such column: nope");

    CHECK_INT(sqlite3_exec(db, "INSERT INTO t (name) VALUES ('kept')", NULL, NULL, &err), SQLITE_CONSTRAINT);
    CHECK_STR(err, "UNIQUE constraint failed: t.name");
    sqlite3_free(err);
    CHECK_INT(sqlite3_errcode(db), SQLITE_CONSTRAINT);
    CHECK_INT(sqlite3_extended_errcode(db), SQLITE_CONSTRAINT_UNIQUE);

    CHECK_INT(sqlite3_prepare_v2(db, "INSERT INTO t (id, name) VALUES (?, ?)", -1, &s, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_bind_int(s, 1, 1), SQLITE_OK);
    CHECK_INT(sqlite3_bind_text(s, 2, "another", -1, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_step(s), SQLITE_CONSTRAINT);
    CHECK_INT(sqlite3_extended_errcode(db), SQLITE_CONSTRAINT_PRIMARYKEY);
    CHECK_STR(sqlite3_errmsg(db), "UNIQUE constraint failed: t.id");
    CHECK_INT(sqlite3_reset(s), SQLITE_CONSTRAINT);
    CHECK_INT(sqlite3_extended_result_codes(db, 1), SQLITE_OK);
    CHECK_INT(sqlite3_bind_int(s, 1, 50), SQLITE_OK);
    CHECK_INT(sqlite3_bind_null(s, 2), SQLITE_OK);
    CHECK_INT(sqlite3_step(s), SQLITE_CONSTRAINT_NOTNULL);
    CHECK_STR(sqlite3_errmsg(db), "NOT NULL constraint failed: t.name");
    CHECK_INT(sqlite3_extended_result_codes(db, 0), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(s), SQLITE_CONSTRAINT);
    /* The failed statements changed nothing, and the connection goes on. */
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 4);
    CHECK_INT(sqlite3_errcode(db), SQLITE_OK);
}

static void batches(sqlite3* db)
{
    const char* sql = "  -- a comment\n CREATE TABLE b (x); /* two */ INSERT INTO b VALUES (1);;\n"
                      "INSERT INTO b VALUES ('a;b'); CREATE TRIGGER tr AFTER INSERT ON b BEGIN "
                      "INSERT INTO v VALUES (new.x, 'trigger;'); END; INSERT INTO b VALUES (3);  ";
    const char* at = sql;
    int statements = 0, empty = 0;
    struct Seen seen;
    char** table = NULL;
    char* err = NULL;
    int rows = 0, columns = 0;

    while (*at) {
        sqlite3_stmt* s = NULL;
        CHECK_INT(sqlite3_prepare_v2(db, at, -1, &s, &at), SQLITE_OK);
        if (!s) {
            ++empty;
            continue;
        }
        CHECK_INT(sqlite3_step(s), SQLITE_DONE);
        CHECK_INT(sqlite3_finalize(s), SQLITE_OK);
        ++statements;
    }
    CHECK_INT(statements, 5);
    /* The empty statement in the middle goes with the one after it; the blanks at the end are no statement. */
    CHECK_INT(empty, 1);
    CHECK_INT(one(db, "SELECT count(*) FROM b"), 3);
    CHECK_INT(one(db, "SELECT count(*) FROM v WHERE b = 'trigger;'"), 1);

    /* The length given, not the terminator, ends the text. */
    {
        sqlite3_stmt* s = NULL;
        CHECK_INT(sqlite3_prepare_v2(db, "SELECT 12345", 10, &s, &at), SQLITE_OK);
        CHECK_INT(sqlite3_step(s), SQLITE_ROW);
        CHECK_INT(sqlite3_column_int(s, 0), 123);
        CHECK_INT(sqlite3_finalize(s), SQLITE_OK);
    }

    memset(&seen, 0, sizeof seen);
    CHECK_INT(sqlite3_exec(db, "SELECT x, NULL AS none FROM b ORDER BY rowid; SELECT 'second' AS s", gather, &seen, NULL),
              SQLITE_OK);
    CHECK_INT(seen.rows, 4);
    CHECK_STR(seen.text, "x=1;none=NULL;x=a;b;none=NULL;x=3;none=NULL;s=second;");
    memset(&seen, 0, sizeof seen);
    CHECK_INT(sqlite3_exec(db, "SELECT 'stop' AS s; SELECT 2 AS s; SELECT 3 AS s", gather, &seen, &err), SQLITE_ABORT);
    CHECK_INT(seen.rows, 2);
    sqlite3_free(err);
    err = NULL;
    CHECK_INT(sqlite3_exec(db, "INSERT INTO b VALUES (4); INSERT INTO missing VALUES (1); INSERT INTO b VALUES (5)", NULL,
                           NULL, &err),
              SQLITE_ERROR);
    CHECK_STR(err, "no such table: missing");
    sqlite3_free(err);
    /* The statements before the error ran; the ones after it did not. */
    CHECK_INT(one(db, "SELECT count(*) FROM b"), 4);

    CHECK_INT(sqlite3_get_table(db, "SELECT x, typeof(x) AS kind FROM b WHERE x IN (1, 3) ORDER BY x", &table, &rows,
                                &columns, NULL),
              SQLITE_OK);
    CHECK_INT(rows, 2);
    CHECK_INT(columns, 2);
    CHECK_STR(table[0], "x");
    CHECK_STR(table[1], "kind");
    CHECK_STR(table[2], "1");
    CHECK_STR(table[5], "integer");
    sqlite3_free_table(table);
}

/* What programs written for SQLite send at start: none of it may fail. */
static void habits(sqlite3* db)
{
    int logFrames = -1, checkpointed = -1;
    CHECK(ok(db, "PRAGMA journal_mode = WAL"));
    CHECK(ok(db, "PRAGMA synchronous = NORMAL"));
    CHECK(ok(db, "PRAGMA foreign_keys = ON"));
    CHECK(ok(db, "PRAGMA cache_size = -8000"));
    CHECK(ok(db, "PRAGMA temp_store = MEMORY"));
    CHECK_INT(sqlite3_busy_timeout(db, 2000), SQLITE_OK);
    CHECK_INT(sqlite3_wal_checkpoint(db, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &logFrames, &checkpointed), SQLITE_OK);
    CHECK_INT(sqlite3_wal_autocheckpoint(db, 1000), SQLITE_OK);
    CHECK_INT(one(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 't'"), 1);
    CHECK(ok(db, "CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY)"));
    CHECK(ok(db, "CREATE INDEX IF NOT EXISTS t_score ON t (score)"));
    CHECK(ok(db, "INSERT OR REPLACE INTO v VALUES ('k', 1)"));
    CHECK(ok(db, "VACUUM"));
    CHECK(ok(db, "ANALYZE"));
}

static void handles(const char* dir)
{
    char path[1024], missing[1024];
    sqlite3* db = NULL;
    sqlite3* other = NULL;
    sqlite3_stmt* s = NULL;
    sqlite3_stmt* s2 = NULL;
    snprintf(path, sizeof path, "%s/api.db", dir);
    snprintf(missing, sizeof missing, "%s/missing.db", dir);
    remove(path);

    CHECK_INT(sqlite3_open(path, &db), SQLITE_OK);
    CHECK(db != NULL);
    CHECK(strstr(sqlite3_db_filename(db, "main"), "api.db") != NULL);
    CHECK_INT(sqlite3_db_readonly(db, "main"), 0);
    bindsAndColumns(db);
    values(db);
    transactions(db);
    errors(db);
    batches(db);
    habits(db);

    CHECK(sqlite3_next_stmt(db, NULL) == NULL);
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT 1", -1, &s, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_prepare_v3(db, "SELECT 2", -1, SQLITE_PREPARE_PERSISTENT, &s2, NULL), SQLITE_OK);
    CHECK(sqlite3_next_stmt(db, NULL) != NULL);
    CHECK_INT(sqlite3_close(db), SQLITE_BUSY);
    CHECK_INT(sqlite3_finalize(s), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(s2), SQLITE_OK);
    CHECK_INT(sqlite3_close(db), SQLITE_OK);
    CHECK_INT(sqlite3_close(NULL), SQLITE_OK);

    /* The data is in the file. */
    CHECK_INT(sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_db_readonly(db, "main"), 1);
    CHECK_INT(one(db, "SELECT count(*) FROM t"), 4);
    CHECK_INT(one(db, "SELECT n FROM t WHERE name = 'first, and long enough to need a buffer'"), 5000000000LL);
    CHECK_INT(sqlite3_exec(db, "DELETE FROM t", NULL, NULL, NULL), SQLITE_READONLY);
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT name FROM t ORDER BY id", -1, &s, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    /* close_v2 with a statement left: the connection closes with the statement. */
    CHECK_INT(sqlite3_close_v2(db), SQLITE_OK);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_STR(sqlite3_column_text(s, 0), "kept");
    CHECK_INT(sqlite3_finalize(s), SQLITE_OK);

    /* No file, and no leave to make one. */
    CHECK_INT(sqlite3_open_v2(missing, &other, SQLITE_OPEN_READWRITE, NULL), SQLITE_CANTOPEN);
    CHECK(other != NULL);
    CHECK_INT(sqlite3_errcode(other), SQLITE_CANTOPEN);
    CHECK_INT(sqlite3_close(other), SQLITE_OK);

    /* A private store in memory. */
    CHECK_INT(sqlite3_open(":memory:", &db), SQLITE_OK);
    CHECK(ok(db, "CREATE TABLE m (x); INSERT INTO m VALUES (1), (2), (3)"));
    CHECK_INT(one(db, "SELECT sum(x) FROM m"), 6);
    CHECK_INT(sqlite3_changes(db), 3);
    CHECK_INT(sqlite3_close(db), SQLITE_OK);
    remove(path);
}

/* A statement that runs many times: the same rows each time. */
static void repeated(void)
{
    sqlite3* db = NULL;
    sqlite3_stmt* ins = NULL;
    sqlite3_stmt* sel = NULL;
    int i, round;
    long long sum = 0;
    CHECK_INT(sqlite3_open(":memory:", &db), SQLITE_OK);
    CHECK(ok(db, "CREATE TABLE r (id INTEGER PRIMARY KEY, name TEXT)"));
    CHECK_INT(sqlite3_prepare_v2(db, "INSERT INTO r VALUES (?, ?)", -1, &ins, NULL), SQLITE_OK);
    CHECK(ok(db, "BEGIN"));
    for (i = 1; i <= 2000; ++i) {
        char name[48];
        snprintf(name, sizeof name, "a name that is longer than a cell, %d", i);
        sqlite3_bind_int(ins, 1, i);
        sqlite3_bind_text(ins, 2, name, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(ins) != SQLITE_DONE)
            break;
        sqlite3_reset(ins);
    }
    CHECK_INT(i, 2001);
    CHECK(ok(db, "COMMIT"));
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT id, name FROM r WHERE id BETWEEN ? AND ? ORDER BY id", -1, &sel, NULL),
              SQLITE_OK);
    for (round = 0; round < 200; ++round) {
        sqlite3_bind_int(sel, 1, round * 10 + 1);
        sqlite3_bind_int(sel, 2, round * 10 + 10);
        while (sqlite3_step(sel) == SQLITE_ROW)
            sum += sqlite3_column_int(sel, 0) + sqlite3_column_bytes(sel, 1);
        sqlite3_reset(sel);
    }
    CHECK_INT(sum, 2001000LL + 2000LL * 35 + 9 + 90 * 2 + 900 * 3 + 1001 * 4);
    CHECK_INT(sqlite3_finalize(ins), SQLITE_OK);
    CHECK_INT(sqlite3_finalize(sel), SQLITE_OK);
    CHECK_INT(sqlite3_close(db), SQLITE_OK);
}

int main(int argc, char** argv)
{
    library();
    text();
    handles(argc > 1 ? argv[1] : ".");
    repeated();
    printf("%s: %d checks, %d failed\n", sqlite3_sourceid(), checks, failures);
    return failures ? 1 : 0;
}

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

/* ---- what the caller adds: functions, collations, hooks ---- */

static char* str(sqlite3* db, const char* sql)
{
    static char buffer[512];
    sqlite3_stmt* s = NULL;
    buffer[0] = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK) {
        while (sqlite3_step(s) == SQLITE_ROW) {
            const char* t = (const char*)sqlite3_column_text(s, 0);
            strncat(buffer, t ? t : "NULL", sizeof buffer - strlen(buffer) - 1);
            strncat(buffer, ";", sizeof buffer - strlen(buffer) - 1);
        }
    }
    sqlite3_finalize(s);
    return buffer;
}

static int destroyed = 0;
static void countDestroy(void* p)
{
    (void)p;
    ++destroyed;
}

static void twice(sqlite3_context* c, int n, sqlite3_value** v)
{
    (void)n;
    if (sqlite3_value_type(v[0]) == SQLITE_NULL)
        sqlite3_result_null(c);
    else if (sqlite3_value_type(v[0]) == SQLITE_FLOAT)
        sqlite3_result_double(c, 2 * sqlite3_value_double(v[0]));
    else
        sqlite3_result_int64(c, 2 * sqlite3_value_int64(v[0]) + *(int*)sqlite3_user_data(c));
}

static void joined(sqlite3_context* c, int n, sqlite3_value** v)
{
    char* text = (char*)malloc(256);
    int i;
    text[0] = 0;
    for (i = 0; i < n; ++i)
        strncat(text, (const char*)sqlite3_value_text(v[i]), 255 - strlen(text));
    sqlite3_result_text(c, text, -1, countFree);
}

static void refuse(sqlite3_context* c, int n, sqlite3_value** v)
{
    (void)n;
    if (sqlite3_value_int(v[0]) == 1)
        sqlite3_result_error(c, "one is refused", -1);
    else if (sqlite3_value_int(v[0]) == 2)
        sqlite3_result_error_code(c, SQLITE_FULL);
    else if (sqlite3_value_int(v[0]) == 3)
        sqlite3_result_error_toobig(c);
    else
        sqlite3_result_blob(c, "\1\2\3", 3, SQLITE_TRANSIENT);
}

static void kinds(sqlite3_context* c, int n, sqlite3_value** v)
{
    (void)n;
    sqlite3_result_int(c, sqlite3_value_numeric_type(v[0]) * 10 + (sqlite3_context_db_handle(c) != NULL));
}

struct Product
{
    sqlite3_int64 product;
    int rows;
};

static void productStep(sqlite3_context* c, int n, sqlite3_value** v)
{
    struct Product* p = (struct Product*)sqlite3_aggregate_context(c, sizeof *p);
    (void)n;
    if (p->rows++ == 0)
        p->product = 1;
    p->product *= sqlite3_value_int64(v[0]);
}

static void productInverse(sqlite3_context* c, int n, sqlite3_value** v)
{
    struct Product* p = (struct Product*)sqlite3_aggregate_context(c, sizeof *p);
    (void)n;
    --p->rows;
    p->product /= sqlite3_value_int64(v[0]);
}

static void productValue(sqlite3_context* c)
{
    struct Product* p = (struct Product*)sqlite3_aggregate_context(c, 0);
    if (p && p->rows)
        sqlite3_result_int64(c, p->product);
    else
        sqlite3_result_null(c);
}

static void functions(sqlite3* db)
{
    static int bias = 1;
    sqlite3_stmt* s = NULL;
    CHECK(ok(db, "CREATE TABLE f (g INTEGER, a INTEGER); INSERT INTO f VALUES (1, 2), (1, 3), (2, 5), (2, 7)"));
    CHECK_INT(sqlite3_create_function_v2(db, "twice", 1, SQLITE_UTF8 | SQLITE_DETERMINISTIC, &bias, twice, NULL, NULL,
                                         countDestroy), SQLITE_OK);
    CHECK_INT(one(db, "SELECT twice(20)"), 41);
    CHECK_INT(one(db, "SELECT sum(twice(a)) FROM f"), 38);
    CHECK_STR(str(db, "SELECT twice(1.5)"), "3.0;");
    CHECK_STR(str(db, "SELECT twice(NULL)"), "NULL;");
    CHECK_STR(str(db, "SELECT a FROM f WHERE twice(a) > 10 ORDER BY twice(a) DESC"), "7;5;");
    CHECK(sqlite3_prepare_v2(db, "SELECT twice(1, 2)", -1, &s, NULL) != SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT nobody(1)", -1, &s, NULL) != SQLITE_OK);
    /* A new registration replaces the old one, whose destructor runs; a prepared statement sees the new one. */
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT twice(?)", -1, &s, NULL), SQLITE_OK);
    sqlite3_bind_int(s, 1, 5);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_INT(sqlite3_column_int(s, 0), 11);
    sqlite3_reset(s);
    destroyed = 0;
    bias = 0;
    CHECK_INT(sqlite3_create_function_v2(db, "twice", 1, SQLITE_UTF8, &bias, twice, NULL, NULL, countDestroy), SQLITE_OK);
    CHECK_INT(destroyed, 1);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_INT(sqlite3_column_int(s, 0), 10);
    sqlite3_finalize(s);
    /* Any number of arguments, and a result the library frees. */
    freed = 0;
    CHECK_INT(sqlite3_create_function(db, "joined", -1, SQLITE_UTF8, NULL, joined, NULL, NULL), SQLITE_OK);
    CHECK_STR(str(db, "SELECT joined('a', 1, 'b')"), "a1b;");
    CHECK_STR(str(db, "SELECT joined()"), ";");
    CHECK_INT(freed, 2);
    /* Errors. */
    CHECK_INT(sqlite3_create_function(db, "refuse", 1, SQLITE_UTF8, NULL, refuse, NULL, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT refuse(?)", -1, &s, NULL), SQLITE_OK);
    sqlite3_bind_int(s, 1, 1);
    CHECK_INT(sqlite3_step(s), SQLITE_ERROR);
    CHECK_STR(sqlite3_errmsg(db), "one is refused");
    sqlite3_reset(s);
    sqlite3_bind_int(s, 1, 2);
    CHECK_INT(sqlite3_step(s), SQLITE_FULL);
    sqlite3_reset(s);
    sqlite3_bind_int(s, 1, 3);
    CHECK_INT(sqlite3_step(s), SQLITE_TOOBIG);
    sqlite3_reset(s);
    sqlite3_bind_int(s, 1, 4);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_INT(sqlite3_column_type(s, 0), SQLITE_BLOB);
    CHECK_INT(sqlite3_column_bytes(s, 0), 3);
    sqlite3_finalize(s);
    CHECK_INT(sqlite3_create_function(db, "kinds", 1, SQLITE_UTF8, NULL, kinds, NULL, NULL), SQLITE_OK);
    CHECK_STR(str(db, "SELECT kinds(1) || kinds('12') || kinds('1.5') || kinds('x') || kinds(NULL)"), "1111213151;");
    /* Wrong combinations of callbacks. */
    CHECK_INT(sqlite3_create_function(db, "bad", 1, SQLITE_UTF8, NULL, twice, productStep, NULL), SQLITE_MISUSE);
    CHECK_INT(sqlite3_create_function(db, "bad", 1, SQLITE_UTF8, NULL, NULL, productStep, NULL), SQLITE_MISUSE);
    CHECK_INT(sqlite3_create_function(db, "bad", 128, SQLITE_UTF8, NULL, twice, NULL, NULL), SQLITE_MISUSE);
    /* An aggregate. */
    CHECK_INT(sqlite3_create_function(db, "product", 1, SQLITE_UTF8, NULL, NULL, productStep, productValue), SQLITE_OK);
    CHECK_INT(one(db, "SELECT product(a) FROM f"), 210);
    CHECK_STR(str(db, "SELECT product(a) FROM f GROUP BY g ORDER BY g"), "6;35;");
    CHECK_STR(str(db, "SELECT product(a) FROM f WHERE g = 9"), "NULL;");
    CHECK(sqlite3_prepare_v2(db, "SELECT product(a) OVER (ORDER BY a) FROM f", -1, &s, NULL) != SQLITE_OK ||
          sqlite3_step(s) != SQLITE_ROW);
    sqlite3_finalize(s);
    /* The same as a window function. */
    CHECK_INT(sqlite3_create_window_function(db, "wproduct", 1, SQLITE_UTF8, NULL, productStep, productValue, productValue,
                                             productInverse, NULL), SQLITE_OK);
    CHECK_STR(str(db, "SELECT wproduct(a) OVER (ORDER BY a ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM f"), "2;6;15;35;");
    CHECK_STR(str(db, "SELECT wproduct(a) OVER (ORDER BY a) FROM f"), "2;6;30;210;");
    CHECK_INT(one(db, "SELECT wproduct(a) FROM f"), 210);
    /* Removal. */
    CHECK_INT(sqlite3_create_function(db, "joined", -1, SQLITE_UTF8, NULL, NULL, NULL, NULL), SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT joined('a')", -1, &s, NULL) != SQLITE_OK);
    CHECK(ok(db, "DROP TABLE f"));
}

static int byLength(void* arg, int n1, const void* a, int n2, const void* b)
{
    int c;
    ++*(int*)arg;
    if (n1 != n2)
        return n1 - n2;
    c = memcmp(a, b, (size_t)n1);
    return c;
}

/* 16-bit units in the machine's order: compares the last unit of each text. */
static int byLastUnit(void* arg, int n1, const void* a, int n2, const void* b)
{
    unsigned short x = 0, y = 0;
    (void)arg;
    if (n1 >= 2)
        memcpy(&x, (const char*)a + n1 - 2, 2);
    if (n2 >= 2)
        memcpy(&y, (const char*)b + n2 - 2, 2);
    return (int)x - (int)y;
}

static void collations(sqlite3* db)
{
    static int calls = 0;
    sqlite3_stmt* s = NULL;
    CHECK(ok(db, "CREATE TABLE c (a TEXT); INSERT INTO c VALUES ('ccc'), ('a'), ('bb'), ('dd'), (NULL)"));
    CHECK(sqlite3_prepare_v2(db, "SELECT a FROM c ORDER BY a COLLATE bylength", -1, &s, NULL) != SQLITE_OK);
    destroyed = 0;
    CHECK_INT(sqlite3_create_collation_v2(db, "bylength", SQLITE_UTF8, &calls, byLength, countDestroy), SQLITE_OK);
    CHECK_STR(str(db, "SELECT a FROM c ORDER BY a COLLATE bylength"), "NULL;a;bb;dd;ccc;");
    CHECK_STR(str(db, "SELECT a FROM c ORDER BY a COLLATE BYLENGTH DESC"), "ccc;dd;bb;a;NULL;");
    CHECK(calls > 0);
    CHECK_INT(one(db, "SELECT 'ab' < 'b' COLLATE bylength"), 0);
    CHECK_INT(one(db, "SELECT count(*) FROM c WHERE a > 'zz' COLLATE bylength"), 1);
    CHECK_STR(str(db, "SELECT max(a COLLATE bylength) FROM c"), "ccc;");
    CHECK_INT(one(db, "SELECT count(DISTINCT a COLLATE bylength) FROM c"), 4);
    CHECK(ok(db, "CREATE TABLE c2 (a TEXT COLLATE bylength); INSERT INTO c2 SELECT a FROM c"));
    CHECK_STR(str(db, "SELECT a FROM c2 ORDER BY a"), "NULL;a;bb;dd;ccc;");
    CHECK_STR(str(db, "SELECT a FROM c2 WHERE a >= 'dd' ORDER BY a"), "dd;ccc;");
    /* 16-bit text. */
    CHECK_INT(sqlite3_create_collation(db, "lastunit", SQLITE_UTF16, NULL, byLastUnit), SQLITE_OK);
    CHECK_STR(str(db, "SELECT a FROM c WHERE a IS NOT NULL ORDER BY a COLLATE lastunit, a"), "a;bb;ccc;dd;");
    /* A new registration replaces the old one, and its destructor runs. */
    CHECK_INT(destroyed, 0);
    CHECK_INT(sqlite3_create_collation_v2(db, "bylength", SQLITE_UTF8, &calls, byLength, NULL), SQLITE_OK);
    CHECK_INT(destroyed, 1);
    CHECK_INT(sqlite3_create_collation(db, "bylength", SQLITE_UTF8, NULL, NULL), SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT a FROM c ORDER BY a COLLATE bylength", -1, &s, NULL) != SQLITE_OK);
    CHECK(ok(db, "DROP TABLE c; DROP TABLE c2"));
}

static char hookLog[256];
static void onUpdate(void* arg, int op, char const* schema, char const* table, sqlite3_int64 rowid)
{
    char line[64];
    (void)arg;
    snprintf(line, sizeof line, "%s%s.%s:%lld ", op == SQLITE_INSERT ? "I" : op == SQLITE_UPDATE ? "U" : "D", schema,
             table, (long long)rowid);
    strncat(hookLog, line, sizeof hookLog - strlen(hookLog) - 1);
}

static int commits = 0, rollbacks = 0, refuseCommit = 0;
static int onCommit(void* arg)
{
    (void)arg;
    ++commits;
    return refuseCommit;
}
static void onRollback(void* arg)
{
    (void)arg;
    ++rollbacks;
}

static void hooks(sqlite3* db)
{
    static int a = 1, b = 2;
    CHECK(ok(db, "CREATE TABLE h (id INTEGER PRIMARY KEY, v)"));
    CHECK(sqlite3_update_hook(db, onUpdate, &a) == NULL);
    CHECK(ok(db, "INSERT INTO h VALUES (5, 'a'), (6, 'b'); UPDATE h SET v = 'c' WHERE id = 6; DELETE FROM h WHERE id = 5"));
    CHECK_STR(hookLog, "Imain.h:5 Imain.h:6 Umain.h:6 Dmain.h:5 ");
    CHECK(sqlite3_update_hook(db, NULL, &b) == &a);
    CHECK(sqlite3_update_hook(db, NULL, NULL) == &b);
    CHECK(ok(db, "INSERT INTO h VALUES (9, 'z')"));
    CHECK_STR(hookLog, "Imain.h:5 Imain.h:6 Umain.h:6 Dmain.h:5 ");

    CHECK(sqlite3_commit_hook(db, onCommit, &a) == NULL);
    CHECK(sqlite3_rollback_hook(db, onRollback, &b) == NULL);
    CHECK(ok(db, "INSERT INTO h VALUES (10, 'x')"));
    CHECK_INT(commits, 1);
    CHECK_INT(rollbacks, 0);
    CHECK(ok(db, "BEGIN; INSERT INTO h VALUES (11, 'y'); ROLLBACK"));
    CHECK_INT(commits, 1);
    CHECK_INT(rollbacks, 1);
    refuseCommit = 1;
    sqlite3_extended_result_codes(db, 1);
    CHECK_INT(sqlite3_exec(db, "INSERT INTO h VALUES (12, 'w')", NULL, NULL, NULL), SQLITE_CONSTRAINT_COMMITHOOK);
    sqlite3_extended_result_codes(db, 0);
    refuseCommit = 0;
    CHECK_INT(commits, 2);
    CHECK_INT(rollbacks, 2);
    CHECK_INT(one(db, "SELECT count(*) FROM h"), 3);
    CHECK(sqlite3_commit_hook(db, NULL, NULL) == &a);
    CHECK(sqlite3_rollback_hook(db, NULL, NULL) == &b);
    CHECK(ok(db, "DROP TABLE h"));
}

static int traced[4];
static char tracedSql[128];
static int onTrace(unsigned kind, void* arg, void* p, void* x)
{
    (void)arg;
    if (kind == SQLITE_TRACE_STMT) {
        ++traced[0];
        snprintf(tracedSql, sizeof tracedSql, "%s", sqlite3_sql((sqlite3_stmt*)p));
        (void)x;
    } else if (kind == SQLITE_TRACE_PROFILE) {
        ++traced[1];
        if (*(sqlite3_int64*)x < 0)
            traced[1] = -100;
    } else if (kind == SQLITE_TRACE_ROW) {
        ++traced[2];
    } else if (kind == SQLITE_TRACE_CLOSE) {
        ++traced[3];
    }
    return 0;
}

static void tracing(sqlite3* db)
{
    sqlite3_stmt* s = NULL;
    char* text;
    CHECK_INT(sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_ROW, onTrace, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_prepare_v2(db, "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3", -1, &s, NULL), SQLITE_OK);
    CHECK_INT(traced[0], 0);
    while (sqlite3_step(s) == SQLITE_ROW) {
    }
    sqlite3_reset(s);
    CHECK_INT(traced[0], 1);
    CHECK_INT(traced[1], 1);
    CHECK_INT(traced[2], 3);
    CHECK_STR(tracedSql, "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3");
    sqlite3_finalize(s);
    CHECK_INT(sqlite3_trace_v2(db, 0, NULL, NULL), SQLITE_OK);
    CHECK_INT(one(db, "SELECT 1"), 1);
    CHECK_INT(traced[0], 1);

    CHECK_INT(sqlite3_prepare_v2(db, "SELECT ?, ?2, :name, '?' /* ? */, ?, ?5 -- ?", -1, &s, NULL), SQLITE_OK);
    sqlite3_bind_int(s, 1, 7);
    sqlite3_bind_text(s, 2, "it's", -1, SQLITE_STATIC);
    sqlite3_bind_blob(s, 4, "\1\253", 2, SQLITE_STATIC);
    sqlite3_bind_double(s, 5, 2.5);
    text = sqlite3_expanded_sql(s);
    CHECK_STR(text, "SELECT 7, 'it''s', NULL, '?' /* ? */, x'01ab', 2.5 -- ?");
    sqlite3_free(text);
    sqlite3_finalize(s);
}

static void utf16(sqlite3* db)
{
    /* "SELECT ?, 'é€𝄞' AS n; SELECT 2" in the machine's order. */
    static const unsigned short sql[] = {'S', 'E', 'L', 'E', 'C', 'T', ' ', '?', ',', ' ', '\'', 0xe9, 0x20ac, 0xd834, 0xdd1e,
                                         '\'', ' ', 'A', 'S', ' ', 'n', ';', ' ', 'S', 'E', 'L', 'E', 'C', 'T', ' ', '2', 0};
    static const unsigned short bound[] = {0x4f60, 0x597d, 0};
    static const unsigned short bad[] = {'S', 'E', 'L', 'E', 'C', 'T', ' ', 'F', 'R', 'O', 'M', 0};
    sqlite3_stmt* s = NULL;
    const void* tail = NULL;
    const unsigned short* t;
    CHECK_INT(sqlite3_prepare16_v2(db, sql, -1, &s, &tail), SQLITE_OK);
    CHECK(tail == (const void*)(sql + 22));
    CHECK_INT(sqlite3_bind_text16(s, 1, bound, -1, SQLITE_STATIC), SQLITE_OK);
    CHECK_INT(sqlite3_step(s), SQLITE_ROW);
    CHECK_STR(sqlite3_column_text(s, 0), "\xe4\xbd\xa0\xe5\xa5\xbd");
    CHECK_INT(sqlite3_column_bytes(s, 0), 6);
    t = (const unsigned short*)sqlite3_column_text16(s, 0);
    CHECK(t && t[0] == 0x4f60 && t[1] == 0x597d && t[2] == 0);
    CHECK_INT(sqlite3_column_bytes16(s, 0), 4);
    t = (const unsigned short*)sqlite3_column_text16(s, 1);
    CHECK(t && t[0] == 0xe9 && t[1] == 0x20ac && t[2] == 0xd834 && t[3] == 0xdd1e && t[4] == 0);
    CHECK_INT(sqlite3_column_bytes16(s, 1), 8);
    CHECK_STR(sqlite3_column_text(s, 1), "\xc3\xa9\xe2\x82\xac\xf0\x9d\x84\x9e");
    t = (const unsigned short*)sqlite3_column_name16(s, 1);
    CHECK(t && t[0] == 'n' && t[1] == 0);
    sqlite3_finalize(s);
    CHECK(sqlite3_prepare16_v2(db, bad, -1, &s, NULL) != SQLITE_OK);
    t = (const unsigned short*)sqlite3_errmsg16(db);
    CHECK(t && t[0] != 0);
    CHECK_INT(sqlite3_complete16(sql), 0);
}

static void blobs(sqlite3* db)
{
    sqlite3_blob* b = NULL;
    char buffer[8];
    CHECK(ok(db, "CREATE TABLE bl (id INTEGER PRIMARY KEY, data); INSERT INTO bl VALUES (1, x'0001020304050607'), "
                 "(2, 'abcdef'), (3, 42), (4, zeroblob(3))"));
    CHECK_INT(sqlite3_blob_open(db, "main", "bl", "data", 1, 1, &b), SQLITE_OK);
    CHECK_INT(sqlite3_blob_bytes(b), 8);
    CHECK_INT(sqlite3_blob_read(b, buffer, 3, 2), SQLITE_OK);
    CHECK(memcmp(buffer, "\2\3\4", 3) == 0);
    CHECK_INT(sqlite3_blob_read(b, buffer, 3, 6), SQLITE_ERROR);
    CHECK_INT(sqlite3_blob_write(b, "\xff\xfe", 2, 6), SQLITE_OK);
    CHECK_INT(sqlite3_blob_write(b, "\xff\xfe", 2, 7), SQLITE_ERROR);
    CHECK_STR(str(db, "SELECT hex(data) FROM bl WHERE id = 1"), "000102030405FFFE;");
    CHECK_INT(sqlite3_blob_reopen(b, 2), SQLITE_OK);
    CHECK_INT(sqlite3_blob_bytes(b), 6);
    CHECK_INT(sqlite3_blob_write(b, "XY", 2, 0), SQLITE_OK);
    CHECK_STR(str(db, "SELECT data || typeof(data) FROM bl WHERE id = 2"), "XYcdeftext;");
    CHECK(sqlite3_blob_reopen(b, 3) != SQLITE_OK);
    CHECK_INT(sqlite3_blob_read(b, buffer, 1, 0), SQLITE_ABORT);
    CHECK_INT(sqlite3_blob_close(b), SQLITE_OK);
    CHECK_INT(sqlite3_blob_open(db, "main", "bl", "data", 4, 0, &b), SQLITE_OK);
    CHECK_INT(sqlite3_blob_write(b, "x", 1, 0), SQLITE_READONLY);
    sqlite3_blob_close(b);
    CHECK(sqlite3_blob_open(db, "main", "bl", "data", 99, 0, &b) != SQLITE_OK);
    CHECK(b == NULL);
    CHECK(sqlite3_blob_open(db, "main", "bl", "nothing", 1, 0, &b) != SQLITE_OK);
    CHECK(ok(db, "DROP TABLE bl"));
}

static void backups(void)
{
    sqlite3* from = NULL;
    sqlite3* to = NULL;
    sqlite3_backup* b;
    CHECK_INT(sqlite3_open(":memory:", &from), SQLITE_OK);
    CHECK_INT(sqlite3_open(":memory:", &to), SQLITE_OK);
    CHECK(ok(from, "CREATE TABLE p (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT UNIQUE, n AS (length(name)));"
                   "CREATE TABLE q (a, b); CREATE INDEX qa ON q(a); CREATE TABLE w (k TEXT PRIMARY KEY, v) WITHOUT ROWID;"
                   "CREATE VIEW pv AS SELECT name FROM p; CREATE TRIGGER tq AFTER INSERT ON q BEGIN "
                   "INSERT INTO p(name) VALUES (new.a); END;"
                   "INSERT INTO p(name) VALUES ('one'), ('two'); INSERT INTO q VALUES ('three', x'00'), ('four', 1.5);"
                   "DELETE FROM q WHERE a = 'three'; INSERT INTO q VALUES ('five', NULL);"
                   "INSERT INTO w VALUES ('k1', 1), ('k2', 2); DELETE FROM p WHERE id = 5; PRAGMA user_version = 7"));
    CHECK(ok(to, "CREATE TABLE old (x); INSERT INTO old VALUES (1); CREATE TABLE q (z)"));
    b = sqlite3_backup_init(to, "main", from, "main");
    CHECK(b != NULL);
    if (b) {
        CHECK_INT(sqlite3_backup_step(b, -1), SQLITE_DONE);
        CHECK_INT(sqlite3_backup_remaining(b), 0);
        CHECK_INT(sqlite3_backup_finish(b), SQLITE_OK);
    }
    CHECK_STR(str(to, "SELECT name || n FROM p ORDER BY id"), "one3;two3;three5;four4;");
    CHECK_STR(str(to, "SELECT rowid || a FROM q ORDER BY rowid"), "2four;3five;");
    CHECK_STR(str(to, "SELECT k || v FROM w ORDER BY k"), "k11;k22;");
    CHECK_INT(one(to, "SELECT count(*) FROM pv"), 4);
    CHECK_INT(one(to, "SELECT count(*) FROM sqlite_schema WHERE name = 'old'"), 0);
    CHECK_INT(one(to, "PRAGMA user_version"), 7);
    CHECK(ok(to, "INSERT INTO q VALUES ('six', 0)"));
    CHECK_STR(str(to, "SELECT id || name FROM p ORDER BY id DESC LIMIT 1"), "6six;");
    CHECK(sqlite3_backup_init(to, "main", to, "main") == NULL);
    sqlite3_close(from);
    sqlite3_close(to);
}

static int busyCalls = 0;
static int onBusy(void* arg, int count)
{
    (void)arg;
    ++busyCalls;
    return count < 2;
}

static void rest(sqlite3* db, const char* dir)
{
    char path[1024];
    sqlite3* a = NULL;
    sqlite3* b = NULL;
    const char* type = NULL;
    const char* coll = NULL;
    int notNull = -1, key = -1, autoinc = -1, on = -1;
    CHECK_INT(sqlite3_limit(db, SQLITE_LIMIT_FUNCTION_ARG, -1), 127);
    CHECK_INT(sqlite3_limit(db, SQLITE_LIMIT_COLUMN, 100), 2000);
    CHECK_INT(sqlite3_limit(db, SQLITE_LIMIT_COLUMN, 2000), 100);
    CHECK_INT(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, &on), SQLITE_OK);
    CHECK_INT(on, 1);
    CHECK_INT(one(db, "PRAGMA foreign_keys"), 1);
    CHECK_INT(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 0, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, -1, &on), SQLITE_OK);
    CHECK_INT(on, 0);
    CHECK(ok(db, "CREATE TABLE m (id INTEGER PRIMARY KEY AUTOINCREMENT, name VARCHAR(20) NOT NULL COLLATE NOCASE, x)"));
    CHECK_INT(sqlite3_table_column_metadata(db, NULL, "m", "name", &type, &coll, &notNull, &key, &autoinc), SQLITE_OK);
    CHECK_STR(type, "VARCHAR(20)");
    CHECK_STR(coll, "NOCASE");
    CHECK_INT(notNull, 1);
    CHECK_INT(key, 0);
    CHECK_INT(autoinc, 0);
    CHECK_INT(sqlite3_table_column_metadata(db, "main", "m", "id", &type, &coll, &notNull, &key, &autoinc), SQLITE_OK);
    CHECK_STR(type, "INTEGER");
    CHECK_STR(coll, "BINARY");
    CHECK_INT(key, 1);
    CHECK_INT(autoinc, 1);
    CHECK_INT(sqlite3_table_column_metadata(db, NULL, "m", "nothing", NULL, NULL, NULL, NULL, NULL), SQLITE_ERROR);
    CHECK_INT(sqlite3_table_column_metadata(db, NULL, "nothing", NULL, NULL, NULL, NULL, NULL, NULL), SQLITE_ERROR);
    CHECK_INT(sqlite3_table_column_metadata(db, NULL, "m", NULL, NULL, NULL, NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_txn_state(db, NULL), SQLITE_TXN_NONE);
    CHECK(ok(db, "BEGIN; INSERT INTO m(name) VALUES ('a')"));
    CHECK_INT(sqlite3_txn_state(db, "main"), SQLITE_TXN_WRITE);
    CHECK(ok(db, "COMMIT; DROP TABLE m"));
    CHECK_INT(sqlite3_stricmp("Hello", "hELLO"), 0);
    CHECK(sqlite3_stricmp("a", "b") < 0);
    CHECK_INT(sqlite3_strnicmp("HELLO there", "hello WORLD", 5), 0);
    CHECK_INT(sqlite3_error_offset(db), -1);

    /* The busy handler: a second connection writes while the first holds the writer. */
    snprintf(path, sizeof path, "%s/busy.db", dir);
    remove(path);
    CHECK_INT(sqlite3_open(path, &a), SQLITE_OK);
    CHECK_INT(sqlite3_open(path, &b), SQLITE_OK);
    CHECK(ok(a, "CREATE TABLE t (x)"));
    CHECK(ok(a, "BEGIN IMMEDIATE; INSERT INTO t VALUES (1)"));
    CHECK_INT(sqlite3_busy_handler(b, onBusy, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_exec(b, "INSERT INTO t VALUES (2)", NULL, NULL, NULL), SQLITE_BUSY);
    CHECK_INT(busyCalls, 3);
    CHECK(ok(a, "COMMIT"));
    CHECK(ok(b, "INSERT INTO t VALUES (2)"));
    CHECK_INT(one(a, "SELECT count(*) FROM t"), 2);
    sqlite3_close(a);
    CHECK(ok(b, "INSERT INTO t VALUES (3)"));
    CHECK_INT(one(b, "SELECT count(*) FROM t"), 3);
    sqlite3_close(b);
}

static void extensions(const char* dir)
{
    sqlite3* db = NULL;
    static int bias = 0;
    CHECK_INT(sqlite3_open(":memory:", &db), SQLITE_OK);
    functions(db);
    collations(db);
    hooks(db);
    tracing(db);
    utf16(db);
    blobs(db);
    rest(db, dir);
    /* Closing the connection runs the destructors of its functions and collations, and the close trace. */
    destroyed = 0;
    CHECK_INT(sqlite3_create_function_v2(db, "last", 0, SQLITE_UTF8, &bias, twice, NULL, NULL, countDestroy), SQLITE_OK);
    CHECK_INT(sqlite3_create_collation_v2(db, "lastc", SQLITE_UTF8, &bias, byLength, countDestroy), SQLITE_OK);
    CHECK_INT(sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE, onTrace, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_close(db), SQLITE_OK);
    CHECK_INT(destroyed, 3); /* these two and the function twice */
    CHECK_INT(traced[3], 1);
    backups();
}

int main(int argc, char** argv)
{
    library();
    text();
    handles(argc > 1 ? argv[1] : ".");
    repeated();
    extensions(argc > 1 ? argv[1] : ".");
    printf("%s: %d checks, %d failed\n", sqlite3_sourceid(), checks, failures);
    return failures ? 1 : 0;
}

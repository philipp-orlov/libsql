// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// SQLite database files: what exportFile() writes and importFile() reads, checked with the real SQLite.

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "nosql/error.hpp"
#include "sql_test.hpp"
#include "sqlite_file.hpp"

namespace {

using namespace sql;
namespace fs = std::filesystem;

/// The rows of a result, each as one line.
using Rows = std::vector<std::string>;

std::string hex(const void* data, std::size_t size)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char c = static_cast<const unsigned char*>(data)[i];
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

std::string real(double d)
{
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "r%.17g", d);
    return buffer;
}

/// A cell with its storage class, so that 1, 1.0 and '1' differ. A DATETIME reads as the text the export writes.
std::string cell(const Value& v)
{
    switch (v.type()) {
        case Type::Null: return "NULL";
        case Type::Integer: return "i" + std::to_string(v.integer());
        case Type::Real: return real(v.real());
        case Type::Datetime: return "t" + formatDatetime(v.datetime());
        case Type::Text: return "t" + std::string(v.text());
        default: return "b" + hex(v.blob().data(), v.blob().size());
    }
}

Rows rowsOf(Database& db, const std::string& sql)
{
    Rows out;
    for (const Row& row : db.exec(sql)) {
        std::string line;
        for (const Value& v : row)
            line += cell(v) + "|";
        out.push_back(std::move(line));
    }
    return out;
}

/// The real SQLite.
class Lite
{
public:
    explicit Lite(const fs::path& path)
    {
        if (sqlite3_open(path.string().c_str(), &db_) != SQLITE_OK)
            throw std::runtime_error("SQLite cannot open " + path.string());
    }
    ~Lite() { sqlite3_close(db_); }
    Lite(const Lite&) = delete;

    sqlite3* handle() { return db_; }

    /// Runs every statement of sql. Returns the rows of all of them.
    Rows query(const std::string& sql)
    {
        Rows out;
        const char* rest = sql.c_str();
        while (*rest) {
            sqlite3_stmt* s = nullptr;
            if (sqlite3_prepare_v2(db_, rest, -1, &s, &rest) != SQLITE_OK)
                throw std::runtime_error(std::string("SQLite: ") + sqlite3_errmsg(db_));
            if (!s)
                continue;
            int rc;
            while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
                std::string line;
                for (int i = 0; i < sqlite3_column_count(s); ++i) {
                    switch (sqlite3_column_type(s, i)) {
                        case SQLITE_NULL: line += "NULL"; break;
                        case SQLITE_INTEGER:
                            line += "i" + std::to_string(sqlite3_column_int64(s, i));
                            break;
                        case SQLITE_FLOAT: line += real(sqlite3_column_double(s, i)); break;
                        case SQLITE_TEXT:
                            line +=
                                "t" + std::string(
                                          reinterpret_cast<const char*>(sqlite3_column_text(s, i)),
                                          std::size_t(sqlite3_column_bytes(s, i)));
                            break;
                        default:
                            line += "b" + hex(sqlite3_column_blob(s, i),
                                              std::size_t(sqlite3_column_bytes(s, i)));
                    }
                    line += "|";
                }
                out.push_back(std::move(line));
            }
            sqlite3_finalize(s);
            if (rc != SQLITE_DONE)
                throw std::runtime_error(std::string("SQLite: ") + sqlite3_errmsg(db_));
        }
        return out;
    }

private:
    sqlite3* db_ = nullptr;
};

/// Fails unless a and b hold the same rows; sorted: in any order.
void expectSame(Rows a, Rows b, const std::string& what, bool sorted = true)
{
    if (sorted) {
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
    }
    if (a == b)
        return;
    std::string message =
        what + ": " + std::to_string(a.size()) + " rows against " + std::to_string(b.size());
    for (std::size_t i = 0; i < a.size() || i < b.size(); ++i) {
        const std::string left = i < a.size() ? a[i] : "(none)",
                          right = i < b.size() ? b[i] : "(none)";
        if (left != right) {
            message += "\n    first difference, row " + std::to_string(i) + ":\n    " +
                       left.substr(0, 300) + "\n    " + right.substr(0, 300);
            break;
        }
    }
    tst::fail(__FILE__, __LINE__, message);
}

// ------------------------------------------------------------ the data ----

/// Makes SQL literals of every storage class. The same seed gives the same values.
struct Literals
{
    std::mt19937_64 rng{20261205};

    std::uint64_t pick(std::uint64_t n) { return rng() % n; }

    std::string integer()
    {
        switch (pick(8)) {
            case 0: return "0";
            case 1: return "1";
            case 2: return "-1";
            case 3: return std::to_string(std::int64_t(pick(400)) - 200);
            case 4: return std::to_string(std::int64_t(pick(1ull << 40)) - (1ll << 39));
            case 5: return "9223372036854775807";
            case 6: return "(-9223372036854775807 - 1)";
            default: return std::to_string(std::int64_t(rng() >> 1) * (pick(2) ? 1 : -1));
        }
    }

    std::string real()
    {
        static const char* fixed[] = {"0.5", "-3.25", "1e300",  "-1e-300", "123456789.0",
                                      "3.0", "1e15",  "2.5e10", "0.0"};
        if (pick(3) == 0)
            return std::to_string(pick(1000000)) + "." + std::to_string(pick(1000));
        return fixed[pick(9)];
    }

    /// Words that differ in case and trailing spaces only, for the NOCASE and RTRIM collations.
    std::string word()
    {
        static const char* words[] = {"'Alpha'",
                                      "'alpha'",
                                      "'ALPHA'",
                                      "'alpha  '",
                                      "'Beta'",
                                      "'beta '",
                                      "'gamma'",
                                      "'Delta'",
                                      "''",
                                      "'it''s'",
                                      "'\xc5\xbelu\xc5\xa5ou\xc4\x8dk\xc3\xbd'",
                                      "'\xf0\x9f\x98\x80 smile'"};
        return words[pick(12)];
    }

    std::string text(std::size_t size)
    {
        std::string out = "'";
        for (std::size_t i = 0; i < size; ++i)
            out += char('a' + pick(26));
        return out + "'";
    }

    std::string blob(std::size_t size)
    {
        std::string bytes;
        for (std::size_t i = 0; i < size; ++i)
            bytes += char(pick(256));
        return "X'" + hex(bytes.data(), bytes.size()) + "'";
    }

    std::string any()
    {
        switch (pick(6)) {
            case 0: return "NULL";
            case 1: return integer();
            case 2: return real();
            case 3: return word();
            case 4: return text(pick(30));
            default: return blob(pick(20));
        }
    }
};

const char* const kTables[] = {"plain", "ipk", "keyed", "wr", "auto", "gen", "dup", "log", "empty"};

/// Statements that make the test database: every kind of table and index, and values that
/// need interior pages and overflow pages. SQLite and libsql both run them.
std::vector<std::string> script(int scale)
{
    std::vector<std::string> out = {
        "CREATE TABLE plain(a, b TEXT, c REAL, d BLOB, e NUMERIC, f INT, t TEXT)",
        "CREATE TABLE ipk(id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, score REAL, tag TEXT "
        "COLLATE NOCASE, "
        "UNIQUE(score, tag))",
        "CREATE TABLE keyed(k1 TEXT, k2 INT, v, PRIMARY KEY(k1, k2))",
        "CREATE TABLE wr(a TEXT COLLATE NOCASE, b INT, c, d UNIQUE, p, PRIMARY KEY(a, b DESC)) "
        "WITHOUT ROWID",
        "CREATE TABLE auto(id INTEGER PRIMARY KEY AUTOINCREMENT, v)",
        "CREATE TABLE gen(a INT, b AS (a * 2) STORED, c AS (a + 1) VIRTUAL, d TEXT)",
        // A repeated constraint makes no index and takes no number.
        "CREATE TABLE dup(a TEXT PRIMARY KEY, b, c, UNIQUE(a), UNIQUE(b), UNIQUE(c, b), UNIQUE(b))",
        "CREATE TABLE log(n)",
        "CREATE TABLE empty(x, y)",
        "CREATE INDEX plain_multi ON plain(b, a DESC)",
        "CREATE INDEX plain_nocase ON plain(b COLLATE NOCASE, f)",
        "CREATE INDEX plain_rtrim ON plain(b COLLATE RTRIM)",
        "CREATE INDEX plain_mixed ON plain(a)",
        "CREATE INDEX plain_partial ON plain(c) WHERE c > 0",
        "CREATE INDEX plain_expr ON plain(length(b), abs(f))",
        "CREATE UNIQUE INDEX keyed_v ON keyed(v DESC)",
        "CREATE INDEX ipk_id ON ipk(score, id DESC)",
        "CREATE INDEX wr_c ON wr(c, a)",
        "CREATE INDEX gen_c ON gen(c, b)",
        "CREATE VIEW totals AS SELECT count(*) AS n, sum(f) AS s FROM plain",
        "CREATE TRIGGER auto_log AFTER INSERT ON auto BEGIN INSERT INTO log VALUES(new.id); END",
    };
    Literals lit;
    auto number = [](int i) { return std::to_string(i); };
    std::string batch;
    auto add = [&](const std::string& statement) {
        batch += statement + ";";
        if (batch.size() > 60000) {
            out.push_back(std::move(batch));
            batch.clear();
        }
    };
    for (int i = 0; i < 40 * scale; ++i) {
        // One row in a hundred has values larger than a page, and some larger than many pages. libsql
        // limits an index key to about 1000 bytes, so the indexed column b stays below that: enough
        // for overflow pages in an index of a SQLite file with small pages.
        const bool large = i % 100 == 7;
        const std::string b = i % 20 == 7 ? lit.text(300 + lit.pick(300)) : lit.word();
        const std::string t = large ? lit.text(3000 + lit.pick(i % 1000 == 7 ? 120000 : 9000))
                              : lit.pick(3) ? lit.word()
                                            : "NULL";
        const std::string c = lit.pick(4) == 0   ? "NULL"
                              : lit.pick(3) == 0 ? number(int(lit.pick(50)))
                                                 : lit.real();
        const std::string d = large ? lit.blob(5000 + lit.pick(i % 1000 == 107 ? 70000 : 4000))
                              : lit.pick(5) ? lit.blob(lit.pick(40))
                                            : "NULL";
        static const char* numerics[] = {"12", "'12'", "'1.50'", "'abc'", "7.25", "NULL", "4.0"};
        const std::string f = lit.pick(6) ? number(int(lit.pick(2000)) - 1000) : "NULL";
        add("INSERT INTO plain VALUES(" + lit.any() + "," + b + "," + c + "," + d + "," +
            numerics[lit.pick(7)] + "," + f + "," + t + ")");
    }
    for (int i = 0; i < 30 * scale; ++i) {
        const std::string score = i % 9 == 0 ? "NULL" : number(i % 50) + (i % 2 ? ".5" : ".0");
        add("INSERT INTO ipk VALUES(" + number(i < 5 ? -i - 1 : i * 2 + 1) + ",'n" + number(i) +
            "'," + score + ",'" + (i % 2 ? "T" : "t") + number(i) + "')");
    }
    for (int i = 0; i < 20 * scale; ++i) {
        add("INSERT INTO keyed VALUES('k" + number(i % 40) + "'," + number(i) + "," + number(i) +
            ")");
        add(std::string("INSERT INTO wr VALUES('") + (i % 3 ? "key" : "KEY") + number(i % 25) +
            "'," + number(i) + "," + number(i % 100) + "," +
            (i % 10 ? "'d" + number(i) + "'" : "NULL") + "," +
            (i % 10 == 3 ? lit.blob(2000 + lit.pick(4000)) : "NULL") + ")");
    }
    for (int i = 0; i < 50; ++i)
        add("INSERT INTO auto(v) VALUES('v" + number(i) + "')");
    for (int i = 0; i < 5 * scale; ++i)
        add("INSERT INTO gen(a, d) VALUES(" + number(i - 250) + "," + lit.word() + ")");
    for (int i = 0; i < 2 * scale; ++i)
        add("INSERT INTO dup VALUES('a" + number(i) + "'," + number(i) + "," + number(i % 7) + ")");
    out.push_back(std::move(batch));
    return out;
}

void run(Database& db, const std::vector<std::string>& statements)
{
    Transaction txn = db.begin();
    for (const std::string& s : statements)
        txn.exec(s);
    txn.commit();
}

void run(Lite& lite, const std::vector<std::string>& statements)
{
    lite.query("BEGIN");
    for (const std::string& s : statements)
        lite.query(s);
    lite.query("COMMIT");
}

std::vector<std::string> noWarnings;
const sqlitefile::Warn kFailOnWarning = [](const std::string& text) {
    tst::fail(__FILE__, __LINE__, "warning: " + text);
};

/// Fails unless every table holds the same rows, with the same rowids, in libsql and in SQLite.
void expectSameTables(Database& db, Lite& lite)
{
    for (const char* table : kTables) {
        const std::string select = std::string("SELECT ") +
                                   (std::string(table) == "wr" ? "" : "rowid, ") + "* FROM " +
                                   table;
        expectSame(rowsOf(db, select), lite.query(select), table);
    }
}

std::string readFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeFile(const fs::path& path, const std::string& bytes)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(bytes.data(), std::streamsize(bytes.size()));
}

}  // namespace

// -------------------------------------------------------------- export ----

TEST(exportedFilePassesSqlitesIntegrityCheck)
{
    tst::Scratch s("sqlitefile-export");
    Database db = s.open();
    run(db, script(100));
    // What SQLite cannot hold: DATETIME values become text, and the objects that need libsql are skipped.
    db.exec("CREATE TABLE dt(x DATETIME, y)");
    db.exec("INSERT INTO dt VALUES(?, ?)", {Value(Datetime{1704164645000000}), Value("new year")});
    db.exec("CREATE INDEX dt_x ON dt(x)");
    db.exec("CREATE INDEX dt_expr ON dt(length(y))");
    db.exec("CREATE TABLE strict_dt(x DATETIME) STRICT");
    db.exec(
        "CREATE TRIGGER strict_dt_log AFTER INSERT ON strict_dt BEGIN INSERT INTO log VALUES(1); "
        "END");
    db.exec("CREATE VIEW as_json AS SELECT n FROM log FOR JSON PATH");
    db.exec("PRAGMA user_version = 7");
    db.exec("PRAGMA application_id = 99");

    std::vector<std::string> warnings;
    const fs::path out = s.file("out.sqlite");
    sqlitefile::exportFile(db, out.string(), [&](const std::string& w) { warnings.push_back(w); });
    CHECK_EQ(warnings.size(), std::size_t(4));
    CHECK(!fs::exists(out.string() + ".tmp"));

    Lite lite(out);
    expectSame(lite.query("PRAGMA integrity_check"), {"tok|"}, "integrity_check");
    expectSame(lite.query("PRAGMA foreign_key_check"), {}, "foreign_key_check");
    expectSameTables(db, lite);
    expectSame(lite.query("SELECT typeof(x), x, y FROM dt"),
               {"ttext|t2024-01-02 03:04:05|tnew year|"}, "dt");
    expectSame(lite.query("SELECT name FROM sqlite_schema WHERE name IN ('dt_expr', 'strict_dt', "
                          "'strict_dt_log', 'as_json')"),
               {}, "skipped objects");
    expectSame(
        lite.query("PRAGMA user_version; PRAGMA application_id; PRAGMA page_size; PRAGMA encoding"),
        {"i7|", "i99|", "i4096|", "tUTF-8|"}, "header", false);

    // The names SQLite gives the indexes of the constraints are the names in the file.
    expectSame(lite.query("SELECT name FROM sqlite_schema WHERE name LIKE 'sqlite_autoindex%'"),
               {"tsqlite_autoindex_ipk_1|", "tsqlite_autoindex_ipk_2|",
                "tsqlite_autoindex_keyed_1|", "tsqlite_autoindex_wr_1|", "tsqlite_autoindex_dup_1|",
                "tsqlite_autoindex_dup_2|", "tsqlite_autoindex_dup_3|"},
               "automatic indexes");

    // A query through each index gives the rows libsql gives. %s is where SQLite is told which index to use.
    const struct
    {
        const char* index;
        const char* query;
    } lookups[] = {
        {"plain_multi", "SELECT rowid, a, f FROM plain %s WHERE b = 'Alpha'"},
        {"plain_multi", "SELECT rowid FROM plain %s WHERE b > 'b' AND b < 'h'"},
        {"plain_nocase",
         "SELECT rowid, b FROM plain %s WHERE b COLLATE NOCASE = 'alpha' AND f > 0"},
        {"plain_rtrim", "SELECT rowid, b FROM plain %s WHERE b COLLATE RTRIM = 'alpha'"},
        {"plain_mixed", "SELECT rowid, a FROM plain %s WHERE a > -100 AND a < 1e12"},
        {"plain_mixed", "SELECT rowid, a FROM plain %s WHERE a >= 'Beta'"},
        {"plain_mixed", "SELECT rowid FROM plain %s WHERE a IS NULL"},
        {"plain_partial", "SELECT rowid, c FROM plain %s WHERE c > 0 AND c < 100"},
        {"plain_expr", "SELECT rowid, b, f FROM plain %s WHERE length(b) = 5 AND abs(f) < 300"},
        {"sqlite_autoindex_ipk_1", "SELECT * FROM ipk %s WHERE name IN ('n0', 'n17', 'n2999')"},
        {"sqlite_autoindex_ipk_2", "SELECT * FROM ipk %s WHERE score = 7.5 AND tag > 'T100'"},
        {"sqlite_autoindex_ipk_2", "SELECT * FROM ipk %s WHERE score IS NULL"},
        {"ipk_id", "SELECT * FROM ipk %s WHERE score = 7.5 AND id > 1000"},
        {"sqlite_autoindex_keyed_1", "SELECT rowid, * FROM keyed %s WHERE k1 = 'k7' AND k2 > 300"},
        {"keyed_v", "SELECT rowid, * FROM keyed %s WHERE v > 10 AND v < 500"},
        {"", "SELECT * FROM wr %s WHERE a = 'key5' AND b < 1000"},
        {"sqlite_autoindex_wr_1", "SELECT * FROM wr %s WHERE d IN ('d9', 'd1999')"},
        {"sqlite_autoindex_wr_1", "SELECT a, b FROM wr %s WHERE d IS NULL"},
        {"wr_c", "SELECT * FROM wr %s WHERE c = 12 AND a > 'key1'"},
        {"gen_c", "SELECT rowid, * FROM gen %s WHERE c BETWEEN -5 AND 8"},
        {"sqlite_autoindex_dup_1", "SELECT * FROM dup %s WHERE a = 'a150'"},
        {"sqlite_autoindex_dup_2", "SELECT * FROM dup %s WHERE b = 150"},
        {"sqlite_autoindex_dup_3", "SELECT * FROM dup %s WHERE c = 3 AND b > 100"},
        {"dt_x", "SELECT * FROM dt %s WHERE x > '2024'"},
    };
    for (const auto& lookup : lookups) {
        std::string forSqlite = lookup.query, forLibsql = lookup.query;
        // No index: the key of a WITHOUT ROWID table, which is the table itself.
        forSqlite.replace(
            forSqlite.find("%s"), 2,
            *lookup.index ? std::string("INDEXED BY ") + lookup.index : "NOT INDEXED");
        forLibsql.replace(forLibsql.find("%s"), 2, "");
        const Rows expected = rowsOf(db, forLibsql);
        if (expected.empty())
            tst::fail(__FILE__, __LINE__, "the lookup finds no row: " + forLibsql);
        expectSame(expected, lite.query(forSqlite), forSqlite);
    }

    // The entries of an index are in the order SQLite sorts them in. The rowid ends each
    // order, so there is one right answer.
    const struct
    {
        const char* index;
        const char* order;
    } orders[] = {
        {"plain_multi", "b, a DESC, rowid"},
        {"plain_nocase", "b COLLATE NOCASE, f, rowid"},
        {"plain_rtrim", "b COLLATE RTRIM, rowid"},
        {"plain_mixed", "a, rowid"},
    };
    for (const auto& order : orders) {
        const std::string tail = std::string(" ORDER BY ") + order.order;
        expectSame(
            lite.query(std::string("SELECT rowid FROM plain INDEXED BY ") + order.index + tail),
            lite.query("SELECT rowid FROM plain NOT INDEXED" + tail), order.index, false);
    }

    // The view, the trigger and the AUTOINCREMENT counter work in SQLite as in libsql.
    expectSame(rowsOf(db, "SELECT * FROM totals"), lite.query("SELECT * FROM totals"), "view");
    db.exec("DELETE FROM auto WHERE id > 40");
    const fs::path second = s.file("second.sqlite");
    sqlitefile::exportFile(db, second.string(), [](const std::string&) {});
    Lite lite2(second);
    db.exec("INSERT INTO auto(v) VALUES('next')");
    lite2.query("INSERT INTO auto(v) VALUES('next')");
    expectSame(rowsOf(db, "SELECT * FROM auto WHERE id > 40"), {"i51|tnext|"}, "libsql counter");
    expectSame(lite2.query("SELECT * FROM auto WHERE id > 40"), {"i51|tnext|"}, "SQLite counter");
    expectSame(rowsOf(db, "SELECT count(*), max(n) FROM log"),
               lite2.query("SELECT count(*), max(n) FROM log"), "trigger");
    expectSame(lite2.query("PRAGMA integrity_check"), {"tok|"}, "integrity_check after an insert");
}

TEST(exportDoesNotOverwrite)
{
    tst::Scratch s("sqlitefile-overwrite");
    Database db = s.open();
    const fs::path out = s.file("out.sqlite");
    sqlitefile::exportFile(db, out.string(), kFailOnWarning);
    {
        // A database without a table is a file SQLite opens.
        Lite lite(out);
        expectSame(lite.query("PRAGMA integrity_check; SELECT count(*) FROM sqlite_schema"),
                   {"tok|", "i0|"}, "empty", false);
    }
    bool refused = false;
    try {
        sqlitefile::exportFile(db, out.string(), kFailOnWarning);
    } catch (const sqlitefile::FileError&) {
        refused = true;
    }
    CHECK(refused);
}

/// sqlite_schema starts on page 1, which is 100 bytes smaller: each size of the schema near a page is a case of its own.
TEST(exportedSchemaOfAnySizeFitsPageOne)
{
    tst::Scratch s("sqlitefile-schema");
    for (int length = 3700; length <= 4200; length += 5) {
        const fs::path store = s.file("store.sqldb"), out = s.file("out.sqlite");
        fs::remove(store);
        fs::remove(out);
        Database db(store);
        db.exec("CREATE TABLE t(a INTEGER PRIMARY KEY, b /* " +
                std::string(std::size_t(length), 'x') + " */)");
        db.exec("INSERT INTO t VALUES(1, 'one')");
        sqlitefile::exportFile(db, out.string(), kFailOnWarning);
        Lite lite(out);
        expectSame(lite.query("PRAGMA integrity_check; SELECT * FROM t; SELECT length(sql) > 3700 "
                              "FROM sqlite_schema"),
                   {"tok|", "i1|tone|", "i1|"}, "schema of " + std::to_string(length) + " bytes",
                   false);
    }
    // A schema of many pages.
    Database db(s.file("many.sqldb"));
    Transaction txn = db.begin();
    for (int i = 0; i < 120; ++i) {  // libsql holds about 500 tables and indexes
        txn.exec("CREATE TABLE t" + std::to_string(i) + "(a, b UNIQUE, c)");
        txn.exec("CREATE INDEX i" + std::to_string(i) + " ON t" + std::to_string(i) + "(c)");
        txn.exec("INSERT INTO t" + std::to_string(i) + " VALUES(1, 2, 3)");
    }
    txn.commit();
    sqlitefile::exportFile(db, s.file("many.sqlite").string(), kFailOnWarning);
    Lite lite(s.file("many.sqlite"));
    expectSame(lite.query("PRAGMA integrity_check; SELECT count(*) FROM sqlite_schema; SELECT * "
                          "FROM t119 INDEXED BY i119 WHERE c = 3"),
               {"tok|", "i360|", "i1|i2|i3|"}, "many tables", false);
}

// -------------------------------------------------------------- import ----

/// Makes with SQLite the file that the import tests read. setup runs before the first table.
void makeSqliteFile(const fs::path& path, const std::string& setup, int reservedBytes, int scale)
{
    Lite lite(path);
    if (reservedBytes)
        sqlite3_file_control(lite.handle(), "main", SQLITE_FCNTL_RESERVE_BYTES, &reservedBytes);
    lite.query(setup);
    run(lite, script(scale));
    // Rows written before ALTER TABLE ADD COLUMN are shorter than the table.
    lite.query(
        "ALTER TABLE plain ADD COLUMN g TEXT DEFAULT 'dflt';"
        "ALTER TABLE plain ADD COLUMN h INT DEFAULT 7;"
        "ALTER TABLE wr ADD COLUMN e DEFAULT 2.5;"
        "INSERT INTO plain(a, g, h) VALUES('late', 'set', 9);"
        "INSERT INTO wr VALUES('late', 1, 2, 'late', NULL, 'set');"
        // Free pages, gaps in the rowids, a counter above the largest rowid, and statistics.
        "DELETE FROM plain WHERE rowid % 7 = 3;"
        "DELETE FROM auto WHERE id > 40;"
        "ANALYZE;"
        "PRAGMA user_version = 7; PRAGMA application_id = 99;");
}

/// Imports the file into a new database and compares it with what SQLite reads from the file.
void expectImportEqualsSqlite(const tst::Scratch& s, const fs::path& file, Database& db)
{
    sqlitefile::importFile(db, file.string(), kFailOnWarning);
    Lite lite(file);
    expectSameTables(db, lite);
    const char* objects =
        "SELECT type, name, tbl_name FROM sqlite_schema WHERE name NOT LIKE 'sqlite@_%' ESCAPE '@'";
    expectSame(rowsOf(db, objects), lite.query(objects), "schema");
    expectSame(rowsOf(db, "SELECT * FROM totals"), lite.query("SELECT * FROM totals"), "view");
    expectSame(rowsOf(db, "PRAGMA user_version"), {"i7|"}, "user_version");
    expectSame(rowsOf(db, "PRAGMA application_id"), {"i99|"}, "application_id");
    expectSame(rowsOf(db, "SELECT name FROM sqlite_schema WHERE name LIKE 'sqlite_stat%'"), {},
               "statistics");
    expectSame(rowsOf(db, "SELECT * FROM sqlite_sequence"), {"tauto|i50|"}, "sqlite_sequence");
    (void)s;
}

TEST(importReadsWhatSqliteWrote)
{
    const struct
    {
        const char* name;
        const char* setup;
        int reservedBytes;
        int scale;
        const char* header;  ///< bytes 16 to 20 of the file, and its text encoding
    } variants[] = {
        {"default", "", 0, 100, "1000010100 1"},
        {"page-1024", "PRAGMA page_size = 1024", 0, 100, "0400010100 1"},
        {"page-512", "PRAGMA page_size = 512", 0, 30, "0200010100 1"},
        {"page-65536", "PRAGMA page_size = 65536", 0, 100, "0001010100 1"},
        {"utf16le", "PRAGMA encoding = 'UTF-16le'", 0, 100, "1000010100 2"},
        {"utf16be", "PRAGMA encoding = 'UTF-16be'", 0, 30, "1000010100 3"},
        {"auto-vacuum", "PRAGMA auto_vacuum = FULL", 0, 30, "1000010100 1"},
        {"reserved-bytes", "PRAGMA page_size = 1024", 40, 30, "0400010128 1"},
        {"wal", "PRAGMA journal_mode = WAL", 0, 30, "1000020200 1"},
    };
    for (const auto& v : variants) {
        tst::Scratch s("sqlitefile-import");
        const fs::path file = s.file("in.sqlite");
        makeSqliteFile(file, v.setup, v.reservedBytes, v.scale);
        const std::string bytes = readFile(file).substr(0, 100);
        CHECK_EQ(hex(bytes.data() + 16, 5) + " " + std::to_string(int(bytes[59])),
                 std::string(v.header));
        Database db = s.open();
        try {
            expectImportEqualsSqlite(s, file, db);
        } catch (const std::exception& e) {
            tst::fail(__FILE__, __LINE__, std::string(v.name) + ": " + e.what());
        }
        // The trigger was made after the rows, and the counter goes on where SQLite's would.
        Lite lite(file);
        db.exec("INSERT INTO auto(v) VALUES('next')");
        lite.query("INSERT INTO auto(v) VALUES('next')");
        expectSame(rowsOf(db, "SELECT * FROM auto WHERE id > 40"),
                   lite.query("SELECT * FROM auto WHERE id > 40"), "counter");
        expectSame(rowsOf(db, "SELECT * FROM log"), lite.query("SELECT * FROM log"), "trigger");
    }
}

TEST(importSkipsWhatLibsqlCannotHold)
{
    tst::Scratch s("sqlitefile-virtual");
    const fs::path file = s.file("in.sqlite");
    {
        // This SQLite has no FTS5, so the test writes the schema row of a virtual table itself.
        Lite lite(file);
        lite.query(
            "CREATE TABLE docs_data(id INTEGER PRIMARY KEY, block BLOB);"
            "CREATE INDEX docs_data_block ON docs_data(block);"
            "CREATE TABLE kept(a);"
            "INSERT INTO kept VALUES(1);"
            // libsql has no index key of this size.
            "CREATE TABLE big(x);"
            "INSERT INTO big VALUES(zeroblob(5000));"
            "CREATE INDEX big_x ON big(x);"
            "PRAGMA writable_schema = ON;"
            "INSERT INTO sqlite_schema VALUES('table', 'docs', 'docs', 0, 'CREATE VIRTUAL TABLE "
            "docs USING fts5(body)');");
    }
    Database db = s.open();
    std::vector<std::string> warnings;
    sqlitefile::importFile(db, file.string(), [&](const std::string& w) { warnings.push_back(w); });
    CHECK_EQ(warnings.size(), std::size_t(4));
    expectSame(rowsOf(db, "SELECT name FROM sqlite_schema"), {"tkept|", "tbig|"}, "tables");
    expectSame(rowsOf(db, "SELECT a FROM kept UNION ALL SELECT length(x) FROM big"),
               {"i1|", "i5000|"}, "rows");
}

TEST(importRefusesAFileWithALogOrAJournal)
{
    tst::Scratch s("sqlitefile-wal");
    const fs::path file = s.file("in.sqlite");
    auto import = [&]() -> std::string {
        const fs::path store = s.file("store.sqldb");
        fs::remove(store);
        Database db(store);
        try {
            sqlitefile::importFile(db, file.string(), kFailOnWarning);
        } catch (const sqlitefile::FileError& e) {
            return e.what();
        }
        return "imported " + tst::only(db.exec("SELECT count(*) FROM t"));
    };
    {
        Lite lite(file);
        lite.query("PRAGMA journal_mode = WAL; CREATE TABLE t(a); INSERT INTO t VALUES(1), (2)");
        CHECK(import().find("-wal). Checkpoint or close") != std::string::npos);
    }
    // SQLite wrote the log into the file when it closed it.
    CHECK_EQ(import(), std::string("imported 2"));
    writeFile(file.string() + "-journal",
              std::string("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7", 8) + std::string(504, '\0'));
    CHECK(import().find("has a rollback journal") != std::string::npos);
}

/// The SQL of a schema row comes from the file. It runs only as the CREATE statement of that row.
TEST(importRunsOnlyCreateStatements)
{
    tst::Scratch s("sqlitefile-sql");
    const fs::path file = s.file("in.sqlite");
    auto make = [&](const char* change) {
        fs::remove(file);
        Lite lite(file);
        lite.query(
            "CREATE TABLE kept(a); CREATE INDEX kept_a ON kept(a); INSERT INTO kept VALUES(1);"
            "PRAGMA writable_schema = ON;");
        lite.query(change);
    };
    make("UPDATE sqlite_schema SET sql = 'DROP TABLE kept' WHERE name = 'kept_a'");
    {
        Database db(s.file("first.sqldb"));
        std::vector<std::string> warnings;
        sqlitefile::importFile(db, file.string(),
                               [&](const std::string& w) { warnings.push_back(w); });
        CHECK_EQ(warnings.size(), std::size_t(1));
        expectSame(rowsOf(db, "SELECT name FROM sqlite_schema"), {"tkept|"}, "tables");
    }
    make(
        "UPDATE sqlite_schema SET sql = 'CREATE TABLE kept(a); CREATE TABLE more(b)' WHERE name = "
        "'kept'");
    {
        Database db(s.file("second.sqldb"));
        std::string error;
        try {
            sqlitefile::importFile(db, file.string(), kFailOnWarning);
        } catch (const sqlitefile::FileError& e) {
            error = e.what();
        }
        CHECK(error.find("cannot create the table kept") == 0);
        expectSame(rowsOf(db, "SELECT name FROM sqlite_schema"), {}, "tables");
    }
}

// ---------------------------------------------------------- round trip ----

TEST(roundTripKeepsEveryRow)
{
    tst::Scratch s("sqlitefile-roundtrip");
    const fs::path first = s.file("first.sqlite"), second = s.file("second.sqlite");
    makeSqliteFile(first, "PRAGMA page_size = 8192", 0, 100);
    Database db = s.open();
    sqlitefile::importFile(db, first.string(), kFailOnWarning);
    sqlitefile::exportFile(db, second.string(), kFailOnWarning);

    Lite a(first), b(second);
    expectSame(b.query("PRAGMA integrity_check"), {"tok|"}, "integrity_check");
    for (const char* table : kTables) {
        const std::string select = std::string("SELECT ") +
                                   (std::string(table) == "wr" ? "" : "rowid, ") + "* FROM " +
                                   table;
        expectSame(a.query(select), b.query(select), table);
    }
    for (const char* select :
         {"SELECT type, name, tbl_name FROM sqlite_schema WHERE name NOT LIKE 'sqlite_stat%'",
          "SELECT * FROM sqlite_sequence", "SELECT * FROM totals", "PRAGMA user_version",
          "SELECT rowid FROM plain INDEXED BY plain_multi ORDER BY b, a DESC, rowid"})
        expectSame(a.query(select), b.query(select), select);
}

// ------------------------------------------------------- damaged files ----

/// Imports bytes as a SQLite file. Returns "ok" or the error; a damaged file must give one of the two.
std::string importBytes(const tst::Scratch& s, const std::string& bytes)
{
    const fs::path file = s.file("damaged.sqlite"), store = s.file("damaged.sqldb");
    fs::remove(store);
    writeFile(file, bytes);
    Database db = Database::configure().durable(false).open(store);
    try {
        sqlitefile::importFile(db, file.string(), [](const std::string&) {});
    } catch (const sqlitefile::FileError& e) {
        return e.what();
    } catch (const sql::Error& e) {
        return e.what();  // the rows are damaged: a constraint of the table refuses them
    } catch (const nosql::Error& e) {
        return e.what();  // or the store does: a key above its size limit
    }
    return "ok";
}

TEST(damagedFilesGiveAnErrorNotACrash)
{
    tst::Scratch s("sqlitefile-damaged");
    const fs::path file = s.file("in.sqlite");
    makeSqliteFile(file, "PRAGMA page_size = 1024", 0, 4);
    const std::string good = readFile(file);
    CHECK_EQ(importBytes(s, good), std::string("ok"));
    auto contains = [](const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    };

    // Truncated.
    for (const std::size_t size :
         {std::size_t(0), std::size_t(1), std::size_t(99), std::size_t(100), std::size_t(1024),
          std::size_t(1500), good.size() / 2, good.size() - 1024, good.size() - 1})
        CHECK(importBytes(s, good.substr(0, size)) != "ok");

    // A header that is not SQLite 3.x.
    std::string bad = good;
    bad[0] = 's';
    CHECK(contains(importBytes(s, bad), "is not a SQLite 3 database"));
    bad = good;
    bad[18] = bad[19] = 3;
    CHECK(contains(importBytes(s, bad), "file format version 3"));
    bad = good;
    bad[47] = 5;
    CHECK(contains(importBytes(s, bad), "schema format 5"));
    bad = good;
    bad[16] = 0;
    bad[17] = 3;
    CHECK(contains(importBytes(s, bad), "page size"));
    bad = good;
    bad[16] = 2;  // pages of 512 bytes
    bad[20] = char(0xff);
    CHECK(contains(importBytes(s, bad), "usable bytes"));

    // Page pointers that make a cycle or leave the file. The right-most pointer of an interior
    // page (offset 8) and the next pointer of an overflow page (offset 0) are changed, in every
    // page that can be one, one after the other. The import does not read the b-trees of the
    // indexes or the free pages, so a change there is not seen. 40 pages of each kind are enough.
    const std::size_t pages = good.size() / 1024;
    std::size_t interiorPages = 0, overflowPages = 0, treeCycles = 0, chainCycles = 0;
    for (std::size_t page = 1; page < pages; ++page) {
        const std::size_t at = page * 1024;
        const bool interior = good[at] == 0x05 || good[at] == 0x02;
        const bool overflow = good[at] == 0 && good[at + 1] == 0;  // the next page number is small
        if (!(interior && ++interiorPages <= 40) && !(overflow && ++overflowPages <= 40))
            continue;
        const std::uint32_t targets[] = {std::uint32_t(page + 1), 1, 0xffffffffu};
        for (const std::uint32_t target : targets) {
            bad = good;
            for (int i = 0; i < 4; ++i)
                bad[at + (interior ? 8 : 0) + std::size_t(i)] = char(target >> (24 - 8 * i));
            const std::string result = importBytes(s, bad);
            if (contains(result, "is used twice"))
                ++(interior ? treeCycles : chainCycles);
            else
                CHECK(result == "ok" || contains(result, "is not in the file"));
        }
    }
    CHECK(treeCycles > 3);
    CHECK(chainCycles > 3);

    // Random bytes: in the page headers and cell pointers, where the structure is, and anywhere.
    std::size_t errors = 0;
    for (unsigned seed = 0; seed < 600; ++seed) {
        std::mt19937 rng(seed);
        bad = good;
        for (unsigned flips = 1 + rng() % 4; flips > 0; --flips) {
            const std::size_t page = rng() % (good.size() / 1024);
            const std::size_t offset = seed % 2 ? rng() % 1024 : (page == 0 ? 100 : 0) + rng() % 24;
            bad[page * 1024 + offset] = char(rng());
        }
        if (importBytes(s, bad) != "ok")
            ++errors;
    }
    CHECK(errors > 50);
}

int main()
{
    return tst::runAll("sqlite_file");
}

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the caller adds to a database: SQL functions, aggregates, collations and the hooks.

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#include "internal/types.hpp"
#include "sql_test.hpp"

using namespace sql;

namespace {

int byLength(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return a.size() < b.size() ? -1 : 1;
    return a.compare(b);
}

/// Digits compare as numbers: "a2" before "a10".
int natural(std::string_view a, std::string_view b)
{
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) {
            unsigned long long x = 0, y = 0;
            while (i < a.size() && std::isdigit(static_cast<unsigned char>(a[i])))
                x = x * 10 + unsigned(a[i++] - '0');
            while (j < b.size() && std::isdigit(static_cast<unsigned char>(b[j])))
                y = y * 10 + unsigned(b[j++] - '0');
            if (x != y)
                return x < y ? -1 : 1;
        } else {
            if (a[i] != b[j])
                return a[i] < b[j] ? -1 : 1;
            ++i;
            ++j;
        }
    }
    return (i < a.size()) - (j < b.size());
}

class Product final : public Aggregate
{
public:
    void step(const Value* const* args, int) override
    {
        if (!args[0]->isNull())
            product_ *= args[0]->integer();
    }
    void inverse(const Value* const* args, int) override
    {
        if (!args[0]->isNull())
            product_ /= args[0]->integer();
    }
    void result(Value& out) override { out = Value(product_); }

private:
    std::int64_t product_ = 1;
};

}  // namespace

TEST(scalar_function)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.createFunction("twice", 1, [](const Value* const* a, int, Value& out) { out = Value(a[0]->integer() * 2); });
    db.createFunction("joined", -1, [](const Value* const* a, int n, Value& out) {
        std::string text;
        for (int i = 0; i < n; ++i)
            text += a[i]->toText();
        out = Value(text);
    });
    CHECK_EQ(tst::only(db.exec("SELECT twice(21)")), std::string("42"));
    CHECK_EQ(tst::only(db.exec("SELECT joined('a', 1, 'b')")), std::string("a1b"));
    CHECK_EQ(tst::only(db.exec("SELECT joined()")), std::string(""));
    db.exec("CREATE TABLE t(a INTEGER)");
    db.exec("INSERT INTO t VALUES (1), (2), (3)");
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t WHERE twice(a) > 2 ORDER BY twice(a) DESC")), std::string("3;2"));
    CHECK_THROWS(db.exec("SELECT twice(1, 2)"), ErrorCode::InvalidArgument);
    CHECK_EQ(tst::flatten(db.exec("SELECT type FROM pragma_function_list WHERE name = 'twice'")), std::string("s"));
}

TEST(function_with_a_quoted_name)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.createFunction("two words", 1, [](const Value* const* args, int, Value& out) { out = *args[0]; });
    CHECK_EQ(tst::only(db.exec("SELECT \"two words\"(7) + \"abs\"(-1)")), std::string("8"));
    CHECK_THROWS(db.exec("SELECT \"no such\"(1)"), ErrorCode::Unsupported);
}

TEST(function_replaces_and_goes)
{
    tst::Scratch s("extend");
    Database db = s.open();
#if !defined(SQL_DIALECT_MSSQL) && !defined(SQL_DIALECT_POSTGRESQL)  // these builds look for a function of the database when the statement runs
    CHECK_THROWS(db.prepare("SELECT f(1)"), ErrorCode::Unsupported);
#endif
    db.createFunction("f", 1, [](const Value* const*, int, Value& out) { out = Value(std::int64_t(1)); });
    Statement st = db.prepare("SELECT f(1)");
    CHECK_EQ(tst::only(st.exec()), std::string("1"));
    db.createFunction("f", 1, [](const Value* const*, int, Value& out) { out = Value(std::int64_t(2)); });
    CHECK_EQ(tst::only(st.exec()), std::string("2"));
    CHECK(db.removeFunction("F", 1));
    CHECK(!db.removeFunction("f", 1));
    CHECK_THROWS(st.exec(), ErrorCode::Unsupported);
    // A built-in gives way to a function with the same name and argument count, and comes back.
    db.createFunction("upper", 1, [](const Value* const*, int, Value& out) { out = Value("mine"); });
    CHECK_EQ(tst::only(db.exec("SELECT upper('x')")), std::string("mine"));
    db.removeFunction("upper", 1);
    CHECK_EQ(tst::only(db.exec("SELECT upper('x')")), std::string("X"));
    // Each handle has its own functions.
    db.createFunction("mine", 0, [](const Value* const*, int, Value& out) { out = Value(std::int64_t(7)); });
    Database other = db.openHandle();
    CHECK_THROWS(other.exec("SELECT mine()"), ErrorCode::Unsupported);
}

TEST(function_fails_the_statement)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.createFunction("refuse", 1, [](const Value* const* a, int, Value&) {
        if (a[0]->integer() == 2)
            throw Error(ErrorCode::Runtime, "two is refused");
    });
    db.exec("CREATE TABLE t(a INTEGER)");
    db.exec("INSERT INTO t VALUES (1), (2), (3)");
    try {
        db.exec("UPDATE t SET a = a + 10 WHERE refuse(a) IS NULL");
        CHECK(false);
    } catch (const Error& e) {
        CHECK_EQ(std::string(e.what()).find("two is refused") != std::string::npos, true);
    }
    CHECK_EQ(tst::only(db.exec("SELECT sum(a) FROM t")), std::string("6"));
}

TEST(regexp_operator_uses_the_callers_function)
{
    tst::Scratch s("extend");
    Database db = s.open();
    CHECK_THROWS(db.exec("SELECT 'abc' REGEXP 'b'"), ErrorCode::InvalidArgument);
    db.createFunction("regexp", 2, [](const Value* const* a, int, Value& out) {
        out = Value(std::int64_t(a[1]->toText().find(a[0]->toText()) != std::string::npos));
    }, {true, false});
    CHECK_EQ(tst::flatten(db.exec("SELECT 'abc' REGEXP 'b', 'abc' REGEXP 'x', 'abc' NOT REGEXP 'x'")), std::string("1|0|1"));
}

TEST(deterministic_function_in_an_index)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.createFunction("half", 1, [](const Value* const* a, int, Value& out) { out = Value(a[0]->integer() / 2); });
    db.exec("CREATE TABLE t(a INTEGER)");
    CHECK_THROWS(db.exec("CREATE INDEX i ON t(half(a))"), ErrorCode::InvalidArgument);
    db.createFunction("half", 1, [](const Value* const* a, int, Value& out) { out = Value(a[0]->integer() / 2); }, {true, false});
    db.exec("CREATE INDEX i ON t(half(a))");
    db.exec("INSERT INTO t VALUES (10), (20), (30)");
    CHECK_EQ(tst::only(db.exec("SELECT a FROM t WHERE half(a) = 10")), std::string("20"));
}

TEST(aggregate_function)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.createAggregate("product", 1, [] { return std::make_unique<Product>(); });
    db.exec("CREATE TABLE t(g INTEGER, a INTEGER)");
    db.exec("INSERT INTO t VALUES (1, 2), (1, 3), (2, 5), (2, 7), (2, NULL)");
    CHECK_EQ(tst::only(db.exec("SELECT product(a) FROM t")), std::string("210"));
    CHECK_EQ(tst::flatten(db.exec("SELECT g, product(a) FROM t GROUP BY g ORDER BY g")), std::string("1|6;2|35"));
    CHECK_EQ(tst::only(db.exec("SELECT product(a) FROM t WHERE g = 9")), std::string("1"));
    CHECK_EQ(tst::only(db.exec("SELECT product(DISTINCT g) FROM t")), std::string("2"));
    CHECK_THROWS(db.exec("SELECT product(a) OVER (ORDER BY a) FROM t"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db.exec("SELECT a FROM t WHERE product(a) > 1"), ErrorCode::InvalidArgument);
    // With the window option the same aggregate runs over frames.
    db.createAggregate("product", 1, [] { return std::make_unique<Product>(); }, {false, true});
    db.exec("DELETE FROM t WHERE a IS NULL");
    CHECK_EQ(tst::flatten(db.exec("SELECT product(a) OVER (ORDER BY a ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t")),
             std::string("2;6;15;35"));
    CHECK_EQ(tst::flatten(db.exec("SELECT product(a) OVER (ORDER BY a) FROM t")), std::string("2;6;30;210"));
}

TEST(collation_orders_and_groups)
{
    tst::Scratch s("extend");
    Database db = s.open();
    Database::createCollation("bylength", byLength);
    Database::createCollation("natural", natural);
    db.exec("CREATE TABLE t(a TEXT, b TEXT COLLATE natural)");
    db.exec("INSERT INTO t VALUES ('ccc', 'x10'), ('a', 'x9'), ('bb', 'x100'), ('dd', 'x09'), (NULL, NULL)");
#ifndef SQL_DIALECT_POSTGRESQL  // PostgreSQL sorts NULL as larger than any value
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t ORDER BY a COLLATE bylength")), std::string("NULL;a;bb;dd;ccc"));
#else
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t ORDER BY a COLLATE bylength")), std::string("a;bb;dd;ccc;NULL"));
#endif
#ifndef SQL_DIALECT_POSTGRESQL  // PostgreSQL sorts NULL as larger than any value
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t ORDER BY a COLLATE bylength DESC")), std::string("ccc;dd;bb;a;NULL"));
#else
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t ORDER BY a COLLATE bylength DESC")), std::string("NULL;ccc;dd;bb;a"));
#endif
    CHECK_EQ(tst::flatten(db.exec("SELECT b FROM t WHERE b IS NOT NULL ORDER BY b, a")), std::string("x9;x09;x10;x100"));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t WHERE b = 'x9'")), std::string("2"));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t WHERE b < 'x10'")), std::string("2"));
    CHECK_EQ(tst::only(db.exec("SELECT count(DISTINCT b) FROM t")), std::string("3"));
    CHECK_EQ(tst::flatten(db.exec("SELECT count(*) FROM t WHERE b IS NOT NULL GROUP BY b ORDER BY b")), std::string("2;1;1"));
    CHECK_EQ(tst::only(db.exec("SELECT max(b) FROM t")), std::string("x100"));
    CHECK_EQ(tst::only(db.exec("SELECT 'x9' = 'x09' COLLATE natural")), std::string("1"));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t x JOIN t y ON x.b = y.b")), std::string("6"));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t WHERE b IN ('x009', 'x0100')")), std::string("3"));
    CHECK_EQ(tst::flatten(db.exec("SELECT name FROM pragma_collation_list WHERE name IN ('bylength', 'natural') ORDER BY 1")),
             std::string("bylength;natural"));
    CHECK_THROWS(db.exec("SELECT a FROM t ORDER BY a COLLATE nobody"), ErrorCode::InvalidArgument);
    CHECK_THROWS(Database::createCollation("NOCASE", byLength), ErrorCode::InvalidArgument);
}

TEST(collation_many_texts_keep_their_order)
{
    tst::Scratch s("extend");
    Database db = s.open();
    Database::createCollation("natural", natural);
    db.exec("CREATE TABLE t(a TEXT)");
    {
        db.exec("BEGIN");
        Statement ins = db.prepare("INSERT INTO t VALUES (?)");
        std::uint64_t x = 88172645463325252ull;
        for (int i = 0; i < 20000; ++i) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            ins.bind(1, "k" + std::to_string(x % 1000003));
            ins.exec();
        }
        db.exec("COMMIT");
    }
    // Three statements see the texts in three different orders, and each must sort them the same way.
    for (const char* q : {"SELECT a FROM t ORDER BY a COLLATE natural", "SELECT a FROM t GROUP BY a COLLATE natural ORDER BY a COLLATE natural",
                          "SELECT DISTINCT a COLLATE natural FROM t ORDER BY 1 DESC"}) {
        Result r = db.exec(q);
        CHECK(r.size() > 10000);
        for (std::size_t i = 1; i < r.size(); ++i) {
            const int c = natural(r[i - 1][0].toText(), r[i][0].toText());
            CHECK(q[7] == 'D' ? c > 0 : c <= 0);
        }
    }
}

TEST(collation_sorted_texts_between_two_others)
{
    // Texts that arrive in order between two texts seen before must not make the keys grow with each text.
    tst::Scratch s("extend");
    Database db = s.open();
    Database::createCollation("natural", natural);
    db.exec("CREATE TABLE t(a TEXT)");
    db.exec("INSERT INTO t VALUES ('k0'), ('k9999999')");
    CHECK_EQ(tst::only(db.exec("SELECT count(DISTINCT a COLLATE natural) FROM t")), std::string("2"));
    db.exec("BEGIN");
    Statement ins = db.prepare("INSERT INTO t VALUES (?)");
    for (int i = 1; i <= 50000; ++i) {
        ins.bind(1, "k" + std::to_string(i));
        ins.exec();
    }
    db.exec("COMMIT");
    for (const char* q : {"SELECT a FROM t ORDER BY a COLLATE natural", "SELECT a FROM t ORDER BY a COLLATE natural DESC"}) {
        Result r = db.exec(q);
        CHECK_EQ(r.size(), std::size_t(50002));
        for (std::size_t i = 1; i < r.size(); ++i) {
            const int c = natural(r[i - 1][0].toText(), r[i][0].toText());
            CHECK(q[std::strlen(q) - 1] == 'C' ? c > 0 : c < 0);
        }
    }
    {
        std::string key;
        sql::internal::customKey(key, "k25000", *sql::internal::collationOfName("natural"));
        CHECK(key.size() <= 16);  // one or two 8-byte numbers, whatever the count of texts
    }
    // The descending statement gave no new labels; a descending arrival does.
    db.exec("CREATE TABLE u(a TEXT)");
    db.exec("INSERT INTO u SELECT 'j' || a FROM t ORDER BY rowid DESC");
    Result r = db.exec("SELECT a FROM u ORDER BY a COLLATE natural");
    for (std::size_t i = 1; i < r.size(); ++i)
        CHECK(natural(r[i - 1][0].toText(), r[i][0].toText()) < 0);
}

TEST(collation_cannot_order_a_stored_key)
{
    tst::Scratch s("extend");
    Database db = s.open();
    Database::createCollation("natural", natural);
    db.exec("CREATE TABLE t(a TEXT COLLATE natural, b TEXT)");
    CHECK_THROWS(db.exec("CREATE INDEX i ON t(a)"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db.exec("CREATE INDEX i ON t(b COLLATE natural)"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db.exec("CREATE TABLE u(a TEXT COLLATE natural PRIMARY KEY)"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db.exec("CREATE TABLE u(a TEXT COLLATE natural UNIQUE)"), ErrorCode::InvalidArgument);
    db.exec("CREATE INDEX i ON t(a COLLATE BINARY)");
    db.exec("INSERT INTO t VALUES ('x9', ''), ('x09', '')");
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t WHERE a = 'x9'")), std::string("2"));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t WHERE a = 'x9' COLLATE BINARY")), std::string("1"));
}

TEST(collation_registered_after_the_open)
{
    tst::Scratch s("extend");
    Database::createCollation("late", byLength);
    {
        Database db = s.open();
        db.exec("CREATE TABLE t(a TEXT COLLATE late)");
        db.exec("INSERT INTO t VALUES ('bbb'), ('c'), ('aa')");
    }
    CHECK(Database::removeCollation("late"));
    CHECK(!Database::removeCollation("late"));
    Database db = s.open();  // the schema names a collation nobody has registered
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t")), std::string("3"));
    CHECK_THROWS(db.exec("SELECT a FROM t ORDER BY a"), ErrorCode::InvalidArgument);
    Database::createCollation("late", byLength);
    CHECK_EQ(tst::flatten(db.exec("SELECT a FROM t ORDER BY a")), std::string("c;aa;bbb"));
}

TEST(direct_only_function_not_in_views_and_triggers)
{
    tst::Scratch s("extend");
    Database db = s.open();
    FunctionOptions direct;
    direct.directOnly = true;
    db.createFunction("direct", 0, [](const Value* const*, int, Value& out) { out = Value(std::int64_t(1)); }, direct);
    db.createFunction("open", 0, [](const Value* const*, int, Value& out) { out = Value(std::int64_t(2)); });
    db.exec("CREATE TABLE t(a)");
    db.exec("CREATE TABLE log(a)");
    db.exec("CREATE VIEW v AS SELECT direct() AS a");
    db.exec("CREATE VIEW n AS SELECT a FROM (SELECT direct() AS a)");
    db.exec("CREATE VIEW ok AS SELECT open() AS a");
    CHECK_EQ(tst::only(db.exec("SELECT direct() + (SELECT a FROM ok)")), std::string("3"));
    CHECK_THROWS(db.exec("SELECT a FROM v"), ErrorCode::InvalidArgument);
    CHECK_THROWS(db.exec("SELECT a FROM n"), ErrorCode::InvalidArgument);
    CHECK_EQ(tst::only(db.exec("SELECT direct()")), std::string("1"));
    db.exec("CREATE TRIGGER tr AFTER INSERT ON t BEGIN INSERT INTO log VALUES (direct()); END");
    CHECK_THROWS(db.exec("INSERT INTO t VALUES (1)"), ErrorCode::InvalidArgument);
    db.exec("DROP TRIGGER tr");
    db.exec("CREATE TRIGGER tr AFTER INSERT ON t WHEN direct() = 1 BEGIN INSERT INTO log VALUES (1); END");
    CHECK_THROWS(db.exec("INSERT INTO t VALUES (1)"), ErrorCode::InvalidArgument);
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t")), std::string("0"));
}

TEST(update_hook_reports_each_row)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, a)");
    db.exec("CREATE TABLE w(k TEXT PRIMARY KEY, a) WITHOUT ROWID");
    std::string seen;
    db.setUpdateHook([&](RowChange change, std::string_view schema, std::string_view table, std::int64_t rowid) {
        seen += "IUD"[int(change)] + std::string(schema) + "." + std::string(table) + ":" + std::to_string(rowid) + " ";
    });
    db.exec("INSERT INTO t VALUES (5, 'a'), (6, 'b')");
    db.exec("UPDATE t SET a = 'c' WHERE id = 6");
    db.exec("DELETE FROM t WHERE id = 5");
    db.exec("INSERT INTO w VALUES ('k', 1)");
    CHECK_EQ(seen, std::string("Imain.t:5 Imain.t:6 Umain.t:6 Dmain.t:5 "));
    seen.clear();
    db.exec("INSERT OR REPLACE INTO t VALUES (6, 'd')");
    db.exec("DELETE FROM t");
    CHECK_EQ(seen, std::string("Imain.t:6 "));
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t")), std::string("0"));
    seen.clear();
    db.exec("INSERT INTO t VALUES (7, 'e')");
    db.exec("DELETE FROM t RETURNING id");
    CHECK_EQ(seen, std::string("Imain.t:7 Dmain.t:7 "));
    seen = "Imain.t:5 Imain.t:6 Umain.t:6 Dmain.t:5 ";
    db.setUpdateHook(nullptr);
    db.exec("INSERT INTO t VALUES (9, 'z')");
    CHECK_EQ(seen, std::string("Imain.t:5 Imain.t:6 Umain.t:6 Dmain.t:5 "));
}

TEST(commit_and_rollback_hooks)
{
    tst::Scratch s("extend");
    Database db = s.open();
    db.exec("CREATE TABLE t(a)");
    int commits = 0, rollbacks = 0;
    bool allow = true;
    db.setCommitHook([&] {
        ++commits;
        return allow;
    });
    db.setRollbackHook([&] { ++rollbacks; });
    db.exec("INSERT INTO t VALUES (1)");
    CHECK_EQ(commits, 1);
    CHECK_EQ(rollbacks, 0);
    db.exec("SELECT * FROM t");  // a read commits nothing
    CHECK_EQ(commits, 1);
    db.exec("BEGIN; INSERT INTO t VALUES (2); ROLLBACK");
    CHECK_EQ(commits, 1);
    CHECK_EQ(rollbacks, 1);
    allow = false;
    CHECK_THROWS(db.exec("INSERT INTO t VALUES (3)"), ErrorCode::ConstraintViolation);
    CHECK_EQ(commits, 2);
    CHECK_EQ(rollbacks, 2);
    allow = true;
    CHECK_EQ(tst::only(db.exec("SELECT count(*) FROM t")), std::string("1"));
    {
        Transaction tx = db.begin();
        tx.exec("INSERT INTO t VALUES (4)");
        tx.commit();
    }
    CHECK_EQ(commits, 3);
    CHECK_EQ(rollbacks, 2);
}

int main()
{
    return tst::runAll("extend");
}

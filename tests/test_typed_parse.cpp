// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// ParseOptions::typed of the PostgreSQL dialect: the tree keeps the types and the operators as written.

#include <string>

#include "internal/parser.hpp"
#include "sql_test.hpp"

using namespace sql;
using namespace sql::internal;

namespace {

ParsedBatch typed(const std::string& text)
{
    ParseOptions options;
    options.typed = true;
    return parse(text, nullptr, options);
}

/// The first select core of the one statement of a batch.
const SelectCore& core(const ParsedBatch& b)
{
    return std::get<SelectStmt>(b.statements.at(0).body).cores.at(0);
}

}  // namespace

TEST(castsKeepTheNameOfTheType)
{
    const ParsedBatch b = typed("SELECT a::decimal(15,2), CAST(b AS varchar(10)), DATE '1998-12-01', INTERVAL '3' MONTH, x::int[1]");
    const SelectCore& c = core(b);
    CHECK(c.columns[0].expr->kind == ExprKind::Cast);
    CHECK_EQ(c.columns[0].expr->name, "decimal(15,2)");
    CHECK(c.columns[0].alias.empty());
    CHECK_EQ(c.columns[1].expr->name, "varchar(10)");
    CHECK_EQ(c.columns[2].expr->name, "DATE");
    CHECK_EQ(c.columns[2].expr->lhs->literal.toText(), "1998-12-01");
    CHECK_EQ(c.columns[3].expr->name, "INTERVAL");
    CHECK_EQ(c.columns[3].expr->lhs->literal.toText(), "3 month");
}

TEST(arithmeticStaysArithmetic)
{
    const ParsedBatch b = typed("SELECT DATE '1998-12-01' - INTERVAL '90 day', 2 * INTERVAL '1 day', a // b");
    const SelectCore& c = core(b);
    CHECK(c.columns[0].expr->kind == ExprKind::Binary);
    CHECK(BinaryOp(c.columns[0].expr->op) == BinaryOp::Sub);
    CHECK(c.columns[1].expr->kind == ExprKind::Binary);
    CHECK_EQ(c.columns[2].expr->name, "//");
}

TEST(powersGoFromLeftToRight)
{
    const ParsedBatch b = typed("SELECT a ^ b ** c * d");
    const Expr& product = *core(b).columns[0].expr;
    CHECK(BinaryOp(product.op) == BinaryOp::Mul);
    CHECK_EQ(product.lhs->name, "**");
    CHECK_EQ(product.lhs->list[0]->name, "^");
}

TEST(namesKeepTheirCase)
{
    const ParsedBatch b = typed("SELECT Total, MyCol AS MyName FROM MyTable");
    const SelectCore& c = core(b);
    CHECK_EQ(c.columns[0].expr->name, "Total");
    CHECK_EQ(c.columns[1].expr->name, "MyCol");
    CHECK_EQ(c.columns[1].alias, "MyName");
    CHECK_EQ(c.from[0].name, "MyTable");
}

TEST(predicatesAreAsWritten)
{
    const ParsedBatch b = typed("SELECT a IS TRUE, a IS NOT FALSE, a IS NOT DISTINCT FROM b, a ILIKE 'x%', a NOT LIKE 'x%'");
    const SelectCore& c = core(b);
    CHECK(c.columns[0].expr->kind == ExprKind::Is && !c.columns[0].expr->distinct && !c.columns[0].expr->negated);
    CHECK(c.columns[1].expr->kind == ExprKind::Is && c.columns[1].expr->negated);
    CHECK(c.columns[2].expr->kind == ExprKind::Is && c.columns[2].expr->distinct);
    CHECK(c.columns[3].expr->kind == ExprKind::Like && c.columns[3].expr->distinct);
    CHECK(c.columns[3].expr->lhs->kind == ExprKind::Column);
    CHECK(c.columns[4].expr->kind == ExprKind::Like && !c.columns[4].expr->distinct);
}

TEST(orderByAllAndNullsAreAsWritten)
{
    const ParsedBatch b = typed("SELECT a FROM t ORDER BY ALL DESC NULLS FIRST");
    const std::vector<OrderTerm>& all = std::get<SelectStmt>(b.statements.at(0).body).order;
    CHECK(all.size() == 1 && all[0].expr->star && all[0].desc && all[0].nulls == 1);
    const ParsedBatch d = typed("SELECT a FROM t ORDER BY a DESC, b");
    for (const OrderTerm& t : std::get<SelectStmt>(d.statements.at(0).body).order)
        CHECK_EQ(int(t.nulls), 0);
}

TEST(aDerivedTableKeepsItsColumnNames)
{
    const ParsedBatch b = typed("SELECT * FROM (VALUES (1, 2)) t(a), (SELECT * FROM u) v(b, c)");
    const SelectCore& c = core(b);
    CHECK_EQ(c.from[0].columnNames.size(), 1u);
    CHECK_EQ(c.from[1].columnNames.at(1), "c");
    CHECK_EQ(c.from[0].subquery->cores.at(0).values.size(), 1u);
}

TEST(callsKeepTheirNames)
{
    const ParsedBatch b = typed("SELECT date_diff('day', a, b), greatest(a, b), bool_and(x), generate_series(1, 3)");
    const SelectCore& c = core(b);
    CHECK_EQ(c.columns[0].expr->name, "date_diff");
    CHECK_EQ(c.columns[1].expr->name, "greatest");
    CHECK_EQ(c.columns[2].expr->name, "bool_and");
    CHECK_EQ(c.columns[3].expr->name, "generate_series");
    CHECK(c.from.empty());
}

TEST(groupingSetsStayInOneCore)
{
    const ParsedBatch b = typed("SELECT a, b, grouping(a), sum(c) FROM t GROUP BY ROLLUP (a, b)");
    CHECK_EQ(std::get<SelectStmt>(b.statements.at(0).body).cores.size(), 1u);
    const SelectCore& c = core(b);
    CHECK_EQ(c.groupBy.size(), 2u);
    CHECK_EQ(c.groupingSets.size(), 3u);
    CHECK_EQ(c.groupingSets[0].size(), 2u);
    CHECK_EQ(c.groupingSets[2].size(), 0u);
    CHECK(core(typed("SELECT a, sum(b) FROM t GROUP BY ALL")).groupByAll);
    CHECK(core(typed("SELECT a FROM t GROUP BY a")).groupingSets.empty());
}

TEST(analyticalClausesAreRead)
{
    const ParsedBatch b = typed("SELECT * EXCLUDE (a, b), t.* EXCLUDE c FROM t QUALIFY row_number() OVER (ORDER BY a) = 1");
    const SelectCore& c = core(b);
    CHECK_EQ(c.columns[0].exclude.size(), 2u);
    CHECK_EQ(c.columns[1].exclude.at(0), "c");
    CHECK(c.from.at(0).alias.empty());
    CHECK(c.qualify != nullptr);
    const ParsedBatch f = typed("SELECT * FROM read_csv('a.csv', delim => '|', header = true)");
    const FromItem& item = core(f).from.at(0);
    CHECK_EQ(item.args.size(), 3u);
    CHECK_EQ(item.argNames.at(0), "");
    CHECK_EQ(item.argNames.at(1), "delim");
    CHECK_EQ(item.argNames.at(2), "header");
}

TEST(copyAndSettingsAreRead)
{
    const ParsedBatch b = typed("COPY t (a, b) FROM 'x.csv' WITH (HEADER, DELIMITER '|');"
                                "COPY (SELECT 1) TO 'x.parquet' (FORMAT parquet, ROW_GROUP_SIZE 1000);"
                                "SET threads = 4; DESCRIBE t; SHOW TABLES; EXPLAIN ANALYZE SELECT 1; EXPLAIN SELECT 1");
    CHECK_EQ(b.statements.size(), 7u);
    const CopyStmt& in = std::get<CopyStmt>(b.statements[0].body);
    CHECK(in.from);
    CHECK_EQ(in.table, "t");
    CHECK_EQ(in.columns.size(), 2u);
    CHECK_EQ(in.path, "x.csv");
    CHECK_EQ(in.options.at(0).first, "header");
    CHECK(in.options.at(0).second == nullptr);
    CHECK_EQ(in.options.at(1).second->literal.toText(), "|");
    const CopyStmt& out = std::get<CopyStmt>(b.statements[1].body);
    CHECK(!out.from && out.select);
    CHECK_EQ(out.options.at(0).second->literal.toText(), "parquet");
    CHECK_EQ(out.options.at(1).second->literal.toInteger(), 1000);
    CHECK_EQ(std::get<PragmaStmt>(b.statements[2].body).schema, "set");
    CHECK_EQ(std::get<PragmaStmt>(b.statements[2].body).name, "threads");
    CHECK_EQ(std::get<PragmaStmt>(b.statements[3].body).schema, "describe");
    CHECK_EQ(std::get<PragmaStmt>(b.statements[4].body).schema, "show");
    CHECK(std::get<ExplainStmt>(b.statements[5].body).analyze);
    CHECK(!std::get<ExplainStmt>(b.statements[6].body).analyze);
}

TEST(windowsSetsCastsAndIntervalsAreRead)
{
    ParsedBatch b = typed("SELECT lag(a IGNORE NULLS) OVER w, first_value(a) IGNORE NULLS OVER (ORDER BY b), lag(a RESPECT NULLS) OVER w, TRY_CAST(a AS int), "
                          "CAST(a AS int), INTERVAL 5 DAY, INTERVAL (a + 1) MONTHS, INTERVAL -2 hour, INTERVAL '3' DAY FROM t WINDOW w AS (ORDER BY b)");
    const auto column = [&](std::size_t i) -> const Expr& { return *core(b).columns[i].expr; };
    CHECK(column(0).window->ignoreNulls && column(1).window->ignoreNulls && !column(2).window->ignoreNulls);
    CHECK(column(3).kind == ExprKind::Cast && column(3).distinct);
    CHECK(column(4).kind == ExprKind::Cast && !column(4).distinct);
    CHECK_EQ(column(5).name, "to_days");
    CHECK_EQ(column(6).name, "to_months");
    CHECK_EQ(column(7).name, "to_hours");
    CHECK_EQ(column(7).list.at(0)->literal.toInteger(), -2);
    CHECK(column(8).kind == ExprKind::Cast);
    b = typed("SELECT 1 EXCEPT ALL SELECT 2 INTERSECT SELECT 3 INTERSECT ALL SELECT 4");
    const SelectStmt& s = std::get<SelectStmt>(b.statements[0].body);
    CHECK(s.cores[1].compoundAll && !s.cores[2].compoundAll && s.cores[3].compoundAll);
    CHECK_THROWS(typed("SELECT lag(a) IGNORE NULLS FROM t"), ErrorCode::SyntaxError);
    CHECK_THROWS(typed("SELECT INTERVAL 5 bananas"), ErrorCode::SyntaxError);
}

TEST(concatIsBelowArithmetic)
{
    ParsedBatch b = typed("SELECT 'a' || x % 9 + 1 || 'b' = 'c'");
    const Expr& eq = *core(b).columns[0].expr;
    CHECK(eq.kind == ExprKind::Binary && BinaryOp(eq.op) == BinaryOp::Eq);
    CHECK(BinaryOp(eq.lhs->op) == BinaryOp::Concat);
    CHECK(BinaryOp(eq.lhs->lhs->op) == BinaryOp::Concat);
    CHECK(BinaryOp(eq.lhs->lhs->rhs->op) == BinaryOp::Add);
}

TEST(withoutTheOptionNothingChanges)
{
    CHECK_THROWS(parse("COPY t FROM 'x.csv'"), ErrorCode::Unsupported);
    const ParsedBatch b = parse("SELECT a::int, a::decimal(15,2) FROM t");
    CHECK_EQ(core(b).columns[0].expr->name, "pg_cast_int");
    CHECK_EQ(core(b).columns[1].expr->name, "pg_numeric");
}

int main()
{
    return tst::runAll("typed_parse");
}

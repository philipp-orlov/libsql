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
const SelectCore& core(const ParsedBatch& b, std::size_t statement = 0)
{
    return std::get<SelectStmt>(b.statements.at(statement).body).cores.at(0);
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
    CHECK_EQ(c.columns[0].starMods->exclude.size(), 2u);
    CHECK_EQ(c.columns[1].starMods->exclude.at(0), "c");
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

TEST(selectCanStartWithFrom)
{
    ParsedBatch b = typed("FROM t; FROM t SELECT DISTINCT a WHERE b > 1; SELECT x FROM (FROM t LIMIT 3) q WHERE x IN (FROM u); INSERT INTO t BY NAME FROM u; SELECT a, b, FROM t");
    CHECK(core(b).columns.at(0).star && core(b).from.size() == 1 && !core(b).where);
    const SelectCore& second = std::get<SelectStmt>(b.statements[1].body).cores[0];
    CHECK(second.distinct && second.where && second.columns.at(0).expr->name == "a");
    CHECK(std::get<InsertStmt>(b.statements[3].body).byName);
    CHECK_EQ(std::get<SelectStmt>(b.statements[4].body).cores[0].columns.size(), 2u);
    CHECK_THROWS(typed("FROM t WHERE a SELECT b"), ErrorCode::SyntaxError);
    CHECK_THROWS(parse("FROM t"), ErrorCode::SyntaxError);
}

TEST(starsHaveOptions)
{
    ParsedBatch b = typed("SELECT * EXCLUDE (a) REPLACE (b + 1 AS b, 2 AS c) RENAME (d AS e), t.* REPLACE 1 AS x, * NOT ILIKE 'a%', "
                          "COLUMNS('x.*') + 1, COLUMNS(t.* EXCLUDE (a, b)), n: 1 + 2 FROM t");
    const std::vector<ResultColumn>& c = core(b).columns;
    CHECK_EQ(c.size(), 6u);
    CHECK(c[0].starMods->exclude.at(0) == "a" && c[0].starMods->replace.at(1).first == "c" && c[0].starMods->rename.at(0).second == "e");
    CHECK(c[1].starTable == "t" && c[1].starMods->replace.size() == 1);
    CHECK(c[2].starMods->like && c[2].starMods->like->negated && c[2].starMods->like->distinct && c[2].starMods->like->rhs->literal.toText() == "a%");
    CHECK(c[3].expr->lhs->name == "columns" && !c[3].expr->lhs->star);
    CHECK(c[4].expr->star && c[4].expr->table == "t" && c[4].expr->list.size() == 2);
    CHECK_EQ(c[5].alias, "n");
}

TEST(limitsSamplesAndJoinsOfDuckdbAreRead)
{
    ParsedBatch b = typed("SELECT 1 UNION ALL BY NAME SELECT 2 LIMIT 10% OFFSET 2; SELECT * FROM t LIMIT 5 + 5 PERCENT; "
                          "SELECT * FROM t TABLESAMPLE reservoir(20 ROWS) REPEATABLE (42), u SEMI JOIN v USING (a) ANTI JOIN w ON a = b "
                          "POSITIONAL JOIN x WHERE a USING SAMPLE 10% (bernoulli, 7)");
    const SelectStmt& s = std::get<SelectStmt>(b.statements[0].body);
    CHECK(s.limitPercent && s.offset && s.cores[1].byName && s.ops[0] == CompoundOp::UnionAll);
    CHECK(std::get<SelectStmt>(b.statements[1].body).limitPercent);
    const SelectCore& c = std::get<SelectStmt>(b.statements[2].body).cores[0];
    CHECK(c.from.at(0).sample && !c.from[0].sample->percent && c.from[0].sample->method == "reservoir" && c.from[0].sample->seed);
    CHECK(c.from.at(2).join == JoinType::Semi && c.from.at(3).join == JoinType::Anti && c.from.at(4).join == JoinType::Positional);
    CHECK(c.where && c.sample && c.sample->percent && c.sample->method == "bernoulli" && c.sample->seed);
}

TEST(methodsSlicesAndUnderscoresAreRead)
{
    ParsedBatch b = typed("SELECT s.upper().left(2), t.s.lower(), ('a' || 'b').length(), s[1:2], s[:-1], s[2:], s[3], 1_000.5, 1_000");
    const auto column = [&](std::size_t i) -> const Expr& { return *core(b).columns.at(i).expr; };
    CHECK(column(0).name == "left" && column(0).list.size() == 2 && column(0).list[0]->name == "upper");
    CHECK(column(1).name == "lower" && column(1).list.at(0)->table == "t");
    CHECK_EQ(column(2).name, "length");
    CHECK(column(3).name == "array_slice" && column(3).list.size() == 3);
    CHECK(column(4).list.at(1)->literal.type() == Type::Null && column(5).list.at(2)->literal.type() == Type::Null);
    CHECK(column(6).name == "array_extract" && column(6).list.size() == 2);
    CHECK_EQ(column(7).literal.toReal(), 1000.5);
    CHECK_EQ(column(8).literal.toInteger(), 1000);
}

TEST(describeSummarizePrepareAndReplaceAreRead)
{
    ParsedBatch b = typed("DESCRIBE SELECT 1; SUMMARIZE t; DESCRIBE t; PREPARE p AS SELECT ?, $2, $2; EXECUTE p(1, 2); EXECUTE q(a := 1); DEALLOCATE p; "
                          "CREATE OR REPLACE TABLE t AS FROM u; CREATE OR REPLACE TEMP TABLE t (a INT); INSERT INTO t VALUES (1) RETURNING *, a + 1 AS b");
    CHECK(!std::get<DescribeStmt>(b.statements.at(0).body).summarize);
    CHECK(std::get<DescribeStmt>(b.statements.at(1).body).summarize && std::get<DescribeStmt>(b.statements[1].body).select);
    CHECK_EQ(std::get<PragmaStmt>(b.statements.at(2).body).schema, "describe");
    CHECK_EQ(std::get<PrepareStmt>(b.statements.at(3).body).parameters.size(), 2u);
    CHECK_EQ(std::get<ExecuteStmt>(b.statements.at(4).body).args.size(), 2u);
    CHECK_EQ(std::get<ExecuteStmt>(b.statements.at(5).body).argNames.at(0), "a");
    CHECK(std::get<ExecuteStmt>(b.statements.at(6).body).deallocate);
    CHECK(std::get<CreateTableStmt>(b.statements.at(7).body).replace && std::get<CreateTableStmt>(b.statements[7].body).asSelect);
    CHECK(std::get<CreateTableStmt>(b.statements.at(8).body).replace && std::get<CreateTableStmt>(b.statements[8].body).temp);
    CHECK_EQ(std::get<InsertStmt>(b.statements.at(9).body).returning.at(1).alias, "b");
}

TEST(defaultsAndInsertsNeedFewerParentheses)
{
    ParsedBatch b = typed("CREATE TABLE t (a VARCHAR DEFAULT 'x' || 'y' NOT NULL, b INT DEFAULT (1 + 2) * 3, c INT DEFAULT -1); INSERT INTO t (SELECT 1, 2, 3); "
                          "INSERT INTO t BY NAME (SELECT 1 AS b); (SELECT 1) UNION ALL (SELECT 2 LIMIT 1); SELECT ((SELECT 1) + 1), 1 IN ((SELECT 1) UNION (SELECT 2)); (SELECT 1) ORDER BY 1");
    const auto& t = std::get<CreateTableStmt>(b.statements.at(0).body);
    CHECK(t.columns.at(0).notNull && t.columns[0].defaultExpr->kind == ExprKind::Binary);
    CHECK(t.columns.at(1).defaultExpr && t.columns.at(2).defaultExpr);
    CHECK(std::get<InsertStmt>(b.statements.at(1).body).columns.empty() && std::get<InsertStmt>(b.statements[1].body).select);
    CHECK_EQ(std::get<SelectStmt>(b.statements.at(3).body).cores.size(), 2u);
    CHECK(core(b, 4).columns.at(0).expr->kind == ExprKind::Binary && core(b, 4).columns.at(1).expr->kind == ExprKind::InSelect);
    CHECK_EQ(std::get<SelectStmt>(b.statements.at(5).body).order.size(), 1u);
    CHECK(std::get<InsertStmt>(b.statements.at(2).body).byName && std::get<InsertStmt>(b.statements[2].body).select);
}

TEST(operatorsOfLikeAndPrefix)
{
    const ParsedBatch b = typed("SELECT a ~~ 'x%', a !~~* 'x%' ESCAPE '!', a ~~~ 'x*', a ^@ 'b' || 'c', add(1, 2), a !~ 'x'");
    const auto& c = core(b).columns;
    CHECK(c.at(0).expr->kind == ExprKind::Like && !c[0].expr->negated && !c[0].expr->distinct);
    CHECK(c.at(1).expr->kind == ExprKind::Like && c[1].expr->negated && c[1].expr->distinct && c[1].expr->extra);
    CHECK(c.at(2).expr->kind == ExprKind::Like && LikeKind(c[2].expr->op) == LikeKind::Glob);
    CHECK(c.at(3).expr->kind == ExprKind::Binary && c[3].expr->lhs->name == "^@");
    CHECK_EQ(c.at(4).expr->name, "add");
    CHECK(c.at(5).expr->kind == ExprKind::Unary);
}

TEST(timeZones)
{
    const ParsedBatch b = typed("SELECT a::date AT TIME ZONE 'UTC' + b, a AT TIME ZONE 'UTC' AT TIME ZONE z, a AT; SET TIME ZONE 'UTC'; SET TimeZone = 'UTC'");
    const auto& c = core(b).columns;
    CHECK(c.at(0).expr->kind == ExprKind::Binary && c[0].expr->lhs->name == "timezone");
    CHECK_EQ(c[0].expr->lhs->list.size(), 2u);
    CHECK_EQ(c.at(1).expr->name, "timezone");
    CHECK_EQ(c[1].expr->list.at(1)->name, "timezone");
    CHECK_EQ(c.at(2).alias, "AT");
    for (std::size_t i = 1; i < 3; ++i) {
        CHECK_EQ(std::get<PragmaStmt>(b.statements.at(i).body).schema, "set");
        CHECK_EQ(std::get<PragmaStmt>(b.statements[i].body).name, "timezone");
    }
}

TEST(listsStructsAndMaps)
{
    const ParsedBatch b = typed("SELECT [1, 2], {'a': 1, B: [2]}, MAP {'k': 1}, ARRAY[3], [], x[1].f.g, struct_pack(a := 1), s.a.b.c, 1 IN [1], "
                                "3 > ANY([1]), ARRAY(SELECT 1)");
    const auto& c = core(b).columns;
    CHECK_EQ(c.at(0).expr->name, "list_value");
    CHECK_EQ(c[0].expr->list.size(), 2u);
    const Expr& s = *c.at(1).expr;
    CHECK_EQ(s.name, "struct_pack");
    CHECK_EQ(s.list.at(1)->name, ":=");
    CHECK_EQ(s.list[1]->list.at(0)->literal.toText(), "B");
    CHECK_EQ(s.list[1]->list.at(1)->name, "list_value");
    CHECK_EQ(c.at(2).expr->name, "map");
    CHECK_EQ(c.at(3).expr->name, "list_value");
    CHECK(c.at(4).expr->list.empty());
    CHECK_EQ(c.at(5).expr->name, "struct_extract");
    CHECK_EQ(c[5].expr->list.at(0)->list.at(0)->name, "array_extract");
    CHECK_EQ(c.at(6).expr->list.at(0)->name, ":=");
    CHECK_EQ(c.at(7).expr->name, "struct_extract");
    CHECK_EQ(c[7].expr->list.at(0)->schema, "s");
    CHECK_EQ(c.at(8).expr->name, "contains");
    CHECK_EQ(c.at(9).expr->name, "list_any");
    CHECK(c.at(10).expr->kind == ExprKind::Subquery);
}

TEST(slicesRowsAndListOperators)
{
    const ParsedBatch b = typed("SELECT l[2:4:2], l[:-:2], ROW(1), l && m, l @> m, l <@ m, (a, b) IN ((1, 2), (3, 4))");
    const auto& c = core(b).columns;
    CHECK_EQ(c.at(0).expr->list.size(), 4u);
    CHECK_EQ(c.at(1).expr->list.size(), 4u);
    CHECK(c.at(2).expr->kind == ExprKind::RowValue);
    CHECK_EQ(c.at(3).expr->name, "&&");
    CHECK_EQ(c.at(4).expr->name, "@>");
    CHECK_EQ(c.at(5).expr->name, "<@");
    CHECK(c.at(6).expr->kind == ExprKind::InList);
}

TEST(nestedTypeNames)
{
    const ParsedBatch b = typed("SELECT x::STRUCT(a INTEGER, b MAP(VARCHAR, INT[]))[]; CREATE TABLE t (a INT[], s STRUCT(a INT, \"b c\" VARCHAR(5)) NOT NULL)");
    CHECK_EQ(core(b).columns[0].expr->name, "STRUCT(a INTEGER, b MAP(VARCHAR, INT[]))[]");
    const auto& t = std::get<CreateTableStmt>(b.statements.at(1).body);
    CHECK_EQ(t.columns.at(0).type, "INT[]");
    CHECK_EQ(t.columns.at(1).type, "STRUCT(a INT, \"b c\" VARCHAR(5))");
}

TEST(lambdas)
{
    const ParsedBatch b = typed("SELECT list_transform(l, lambda x, i: x + i), [x * 2 FOR x IN l IF x > 1], lambda FROM t");
    const auto& c = core(b).columns;
    const Expr& f = *c.at(0).expr->list.at(1);
    CHECK_EQ(f.name, "lambda");
    CHECK_EQ(f.list.size(), 3u);
    CHECK_EQ(f.list[1]->name, "i");
    CHECK_EQ(c.at(1).expr->name, "list_transform");
    CHECK_EQ(c[1].expr->list.at(0)->name, "list_filter");
    CHECK(c.at(2).expr->kind == ExprKind::Column);
}

TEST(pivotUnpivotAndAsof)
{
    const ParsedBatch b = typed("PIVOT c ON year IN (2000 AS a, 2010), x || 'y' USING sum(p) AS s, max(p) GROUP BY country ORDER BY 1 LIMIT 2;"
                                "FROM c PIVOT (sum(p) FOR year IN (1, 2) x IN ('a') GROUP BY k) AS q (a, b);"
                                "UNPIVOT m ON (jan, feb) AS q1, COLUMNS('x') INTO NAME n VALUE v, w;"
                                "SELECT * FROM m UNPIVOT INCLUDE NULLS (v FOR n IN (jan AS j, feb)) u;"
                                "SELECT * FROM a ASOF LEFT JOIN b ON a.t >= b.t ASOF JOIN c USING (k, t)");
    const auto& p = std::get<SelectStmt>(b.statements.at(0).body);
    CHECK_EQ(p.order.size(), 1u);
    const auto pivotOf = [&](std::size_t i) -> const PivotClause& { return *std::get<SelectStmt>(b.statements.at(i).body).cores.at(0).from.at(0).pivot; };
    CHECK_EQ(pivotOf(0).on.size(), 2u);
    CHECK_EQ(pivotOf(0).on[0].names.at(0), "a");
    CHECK_EQ(pivotOf(0).on[0].in.size(), 2u);
    CHECK(!pivotOf(0).on[1].hasIn);
    CHECK_EQ(pivotOf(0).columns.at(0).alias, "s");
    CHECK_EQ(pivotOf(0).groupBy.at(0), "country");
    CHECK_EQ(pivotOf(1).on.size(), 2u);
    CHECK_EQ(std::get<SelectStmt>(b.statements.at(1).body).cores[0].from[0].columnNames.size(), 2u);
    CHECK(pivotOf(2).unpivot);
    CHECK(pivotOf(2).columns.at(0).expr->kind == ExprKind::RowValue);
    CHECK_EQ(pivotOf(2).valueColumns.size(), 2u);
    CHECK(pivotOf(3).includeNulls);
    CHECK_EQ(pivotOf(3).nameColumn, "n");
    const auto& j = std::get<SelectStmt>(b.statements.at(4).body).cores.at(0).from;
    CHECK(j.at(1).asof && j[1].join == JoinType::Left);
    CHECK(j.at(2).asof && j[2].usingColumns.size() == 2);
}

TEST(schemasTypesAndMacros)
{
    const ParsedBatch b = typed(
        "CREATE SCHEMA IF NOT EXISTS s; CREATE TYPE s.mood AS ENUM ('a', 'b'); CREATE TYPE e AS ENUM (SELECT x FROM t);"
        "CREATE OR REPLACE MACRO s.add(a, b := 5) AS a + b, (a) AS a; CREATE TEMP MACRO f(n) AS TABLE SELECT * FROM range(n);"
        "DROP SCHEMA s CASCADE; DROP TYPE IF EXISTS s.mood; DROP MACRO f; USE db.s; SELECT * FROM db.s.t; RESET threads; CHECKPOINT");
    using Kind = CreateObjectStmt::Kind;
    const auto object = [&](std::size_t i) -> const CreateObjectStmt& { return std::get<CreateObjectStmt>(b.statements.at(i).body); };
    CHECK(object(0).kind == Kind::Schema && object(0).ifNotExists);
    CHECK_EQ(object(0).name, "s");
    CHECK(object(1).kind == Kind::Type);
    CHECK_EQ(object(1).schema, "s");
    CHECK_EQ(object(1).type, "ENUM('a', 'b')");
    CHECK(object(2).values != nullptr);
    CHECK(object(3).kind == Kind::Macro && object(3).replace);
    CHECK_EQ(object(3).forms.size(), 2u);
    CHECK_EQ(object(3).forms[0].parameters.at(1), "b");
    CHECK(!object(3).forms[0].defaults.at(0) && object(3).forms[0].defaults.at(1));
    CHECK(object(4).temp && object(4).forms.at(0).table);
    const auto drop = [&](std::size_t i) -> const DropStmt& { return std::get<DropStmt>(b.statements.at(i).body); };
    CHECK(drop(5).kind == DropStmt::Kind::Schema && drop(5).cascade);
    CHECK(drop(6).kind == DropStmt::Kind::Type && drop(6).ifExists && !drop(6).cascade);
    CHECK(drop(7).kind == DropStmt::Kind::Macro);
    CHECK_EQ(std::get<PragmaStmt>(b.statements.at(8).body).name, "db.s");
    CHECK_EQ(core(b, 9).from.at(0).schema, "db.s");
    CHECK_EQ(std::get<PragmaStmt>(b.statements.at(10).body).schema, "reset");
    CHECK_EQ(std::get<PragmaStmt>(b.statements.at(11).body).schema, "checkpoint");
    CHECK_THROWS(typed("CREATE MACRO f(a) AS"), ErrorCode::Syntax);
}

TEST(secrets)
{
    const ParsedBatch b = typed("CREATE OR REPLACE SECRET aws (TYPE s3, KEY_ID 'k', SECRET 'x', USE_SSL false); CREATE PERSISTENT SECRET (TYPE s3); DROP SECRET IF EXISTS aws");
    const auto& s = std::get<CreateObjectStmt>(b.statements.at(0).body);
    CHECK(s.kind == CreateObjectStmt::Kind::Secret && s.replace && !s.persistent);
    CHECK_EQ(s.name, "aws");
    CHECK_EQ(s.options.size(), 4u);
    CHECK_EQ(s.options.at(2).first, "secret");
    CHECK_EQ(s.options.at(2).second->literal.toText(), "x");
    CHECK(std::get<CreateObjectStmt>(b.statements.at(1).body).persistent);
    CHECK(std::get<DropStmt>(b.statements.at(2).body).kind == DropStmt::Kind::Secret);
}

TEST(withoutTheOptionNothingChanges)
{
    CHECK_THROWS(parse("COPY t FROM 'x.csv'"), ErrorCode::Unsupported);
    const ParsedBatch b = parse("SELECT a::int, a::decimal(15,2) FROM t");
    CHECK_EQ(core(b).columns[0].expr->name, "pg_cast_int");
    CHECK_EQ(core(b).columns[1].expr->name, "pg_numeric");
}

TEST(aCastAfterANamedParameter)
{
    const ParsedBatch b = typed("SELECT $a::INTEGER, $b::VARCHAR");
    CHECK_EQ(b.parameterNames.size(), 2u);
    CHECK_EQ(b.parameterNames.at(0), std::string("$a"));
    CHECK_EQ(b.parameterNames.at(1), std::string("$b"));
}

int main()
{
    return tst::runAll("typed_parse");
}

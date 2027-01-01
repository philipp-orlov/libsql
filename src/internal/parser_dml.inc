// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): INSERT, UPDATE, DELETE.

    Conflict conflictAction()
    {
        if (acceptKeyword("ROLLBACK"))
            return Conflict::Rollback;
        if (acceptKeyword("ABORT"))
            return Conflict::Abort;
        if (acceptKeyword("FAIL"))
            return Conflict::Fail;
        if (acceptKeyword("IGNORE"))
            return Conflict::Ignore;
        if (acceptKeyword("REPLACE"))
            return Conflict::Replace;
        fail();
    }

    std::vector<ResultColumn> returningClause()
    {
        std::vector<ResultColumn> out;
        if (!(cur().isKeyword("RETURNING")))
            return out;
        ++at_;
        do {
            ResultColumn rc;
            rc.begin = cur().offset;
            if (typed_) {
                rc = resultColumn();
            } else if (acceptPunct("*")) {
                rc.star = true;
            } else {
                rc.expr = expr();
                rc.end = prevEnd();
                if (acceptKeyword("AS"))
                    rc.alias = alias();
                else if (atAlias())
                    rc.alias = alias();
                else if (kExpressionColumnNames && rc.expr->kind != ExprKind::Column)
                    rc.alias = pgAlias(*rc.expr);
            }
            out.push_back(std::move(rc));
        } while (acceptPunct(","));
        // RETURNING ... INTO targets, in a PL/pgSQL body.
        if (kPostgresql && plpgsql_ && cur().isKeyword("INTO"))
            plIntoClause();
        return out;
    }

    std::vector<SetClause> setList()
    {
        std::vector<SetClause> out;
        do {
            SetClause sc;
            if (acceptPunct("(")) {
                do
                    sc.columns.push_back(name());
                while (acceptPunct(","));
                expectPunct(")");
            } else {
                sc.columns.push_back(name());
                // `SET t.a = 1` is not SQLite; a qualified name is an error.
                if (cur().isPunct(".")) {
                    if (!kMssql)
                        fail();
                    ++at_;
                    sc.columns.back() = name();
                }
            }
            if (kMssql && sc.columns.size() == 1 && isCompoundAssign(cur())) {
                // a += x
                const Token& op = take();
                ExprPtr now = makeExpr(ExprKind::Column);
                now->name = sc.columns[0];
                now->begin = op.offset;
                now->end = op.offset;
                sc.value = binary(compoundOp(op.text[0]), std::move(now), expr());
                out.push_back(std::move(sc));
                continue;
            }
            expectPunct("=");
            sc.value = expr();
            out.push_back(std::move(sc));
        } while (acceptPunct(","));
        return out;
    }

    std::vector<IndexedColumn> indexedColumns()
    {
        std::vector<IndexedColumn> out;
        expectPunct("(");
        do {
            IndexedColumn ic;
            ic.begin = cur().offset;
            ExprPtr e = expr();
            // A trailing COLLATE belongs to the indexed column, not the
            // expression.
            if (e->kind == ExprKind::Collate) {
                ic.collation = e->name;
                ExprPtr inner = std::move(e->lhs);
                e = std::move(inner);
            }
            ic.expr = std::move(e);
            ic.end = prevEnd();
            if (acceptKeyword("DESC"))
                ic.desc = true;
            else
                acceptKeyword("ASC");
            out.push_back(std::move(ic));
        } while (acceptPunct(","));
        expectPunct(")");
        return out;
    }

    InsertStmt insert(std::unique_ptr<WithClause> with)
    {
        InsertStmt s;
        s.with = std::move(with);
        if (acceptKeyword("REPLACE")) {
            s.orAction = Conflict::Replace;
        } else {
            expectKeyword("INSERT");
            if (acceptKeyword("OR"))
                s.orAction = conflictAction();
        }
        if (kMssql)
            acceptKeyword("INTO");
        else
            expectKeyword("INTO");
        qualifiedName(s.schema, s.table);
        if (acceptKeyword("AS"))
            s.alias = name();
        if (!(typed_ && isSelect(peek())) && acceptPunct("(")) {
            do
                s.columns.push_back(name());
            while (acceptPunct(","));
            expectPunct(")");
        }
        if (typed_ && cur().isKeyword("BY") && (peek().isKeyword("NAME") || peek().isKeyword("POSITION"))) {
            s.byName = peek().isKeyword("NAME");
            at_ += 2;
        }
        std::vector<ResultColumn> output = outputClause(true, false);
        if (cur().isKeyword("DEFAULT")) {
            ++at_;
            expectKeyword("VALUES");
            s.defaultValues = true;
        } else if (atSelect() || atSelectInParens(true)) {
            s.select = std::make_unique<SelectStmt>(selectStatement());
        } else {
            fail();
        }
        while (cur().isKeyword("ON") && peek().isKeyword("CONFLICT")) {
            at_ += 2;
            Upsert u;
            if (cur().isPunct("(")) {
                u.target = indexedColumns();
                if (acceptKeyword("WHERE"))
                    u.targetWhere = expr();
            }
            expectKeyword("DO");
            if (acceptKeyword("NOTHING")) {
                u.doNothing = true;
            } else {
                expectKeyword("UPDATE");
                expectKeyword("SET");
                u.set = setList();
                if (acceptKeyword("WHERE"))
                    u.where = expr();
            }
            if (!s.upserts.empty() && s.upserts.back().target.empty())
                failWith("unsupported use of ON CONFLICT clause");
            s.upserts.push_back(std::move(u));
        }
        if (s.defaultValues && !s.upserts.empty())
            fail();
        s.returning = returningClause();
        if (!output.empty())
            s.returning = std::move(output);
        if (s.select)
            attachWith(*s.select, std::move(s.with));
        return s;
    }

    void qualifiedTarget(std::string& schema, std::string& table, std::string& al,
                         std::string& indexedBy, bool& notIndexed)
    {
        qualifiedName(schema, table);
        if (acceptKeyword("AS"))
            al = name();
        if (cur().isKeyword("INDEXED")) {
            ++at_;
            expectKeyword("BY");
            indexedBy = name();
        } else if (cur().isKeyword("NOT") && peek().isKeyword("INDEXED")) {
            at_ += 2;
            notIndexed = true;
        }
    }

    void orderLimit(std::vector<OrderTerm>& order, ExprPtr& limit, ExprPtr& offset)
    {
        if (cur().isKeyword("ORDER") && peek().isKeyword("BY")) {
            at_ += 2;
            order = orderTerms();
        }
        if (acceptKeyword("LIMIT")) {
            limit = expr();
            if (acceptKeyword("OFFSET")) {
                offset = expr();
            } else if (acceptPunct(",")) {
                offset = std::move(limit);
                limit = expr();
            }
        }
        if (!order.empty() && !limit)
            failWith("ORDER BY without LIMIT on UPDATE or DELETE");
    }

    UpdateStmt update(std::unique_ptr<WithClause> with)
    {
        UpdateStmt s;
        s.with = std::move(with);
        expectKeyword("UPDATE");
        if (acceptKeyword("OR"))
            s.orAction = conflictAction();
        ExprPtr top = dmlTop();
        qualifiedTarget(s.schema, s.table, s.alias, s.indexedBy, s.notIndexed);
        expectKeyword("SET");
        s.set = setList();
        std::vector<ResultColumn> output = outputClause(true, true);
        if (acceptKeyword("FROM"))
            s.from = fromClause();
        if (acceptKeyword("WHERE"))
            s.where = expr();
        if (kMssql && !s.from.empty())
            takeTarget(s.from, s.schema, s.table, s.alias, s.where);
        s.returning = returningClause();
        if (!output.empty())
            s.returning = std::move(output);
        orderLimit(s.order, s.limit, s.offset);
        if (top)
            s.limit = std::move(top);
        return s;
    }

    DeleteStmt remove(std::unique_ptr<WithClause> with)
    {
        DeleteStmt s;
        s.with = std::move(with);
        expectKeyword("DELETE");
        ExprPtr top = dmlTop();
        if (kMssql)
            acceptKeyword("FROM");
        else
            expectKeyword("FROM");
        const std::uint32_t begin = cur().offset;
        qualifiedTarget(s.schema, s.table, s.alias, s.indexedBy, s.notIndexed);
        std::vector<ResultColumn> output = outputClause(false, true);
        std::vector<FromItem> from;
        if (kMssql && acceptKeyword("FROM"))
            from = fromClause();
        const bool usingList = kPostgresql && acceptKeyword("USING");
        if (usingList)
            from = fromClause();
        if (acceptKeyword("WHERE"))
            s.where = expr();
        if (usingList) {
            // DELETE FROM t USING u WHERE ...: the rows of t for which a row of u meets the condition.
            ExprPtr e = makeExpr(ExprKind::Exists);
            e->begin = begin;
            e->end = prevEnd();
            auto sel = std::make_unique<SelectStmt>();
            SelectCore core;
            core.columns.push_back(column(literal(Value(std::int64_t(1)), begin)));
            core.from = std::move(from);
            core.where = std::move(s.where);
            sel->cores.push_back(std::move(core));
            e->select = std::move(sel);
            s.where = std::move(e);
        } else if (!from.empty()) {
            // DELETE a FROM t AS a JOIN u ON ...: the rows of the target that the join gives.
            takeTarget(from, s.schema, s.table, s.alias, s.where);
            if (!from.empty()) {
                ExprPtr e = makeExpr(ExprKind::Exists);
                e->begin = begin;
                e->end = prevEnd();
                auto sel = std::make_unique<SelectStmt>();
                SelectCore core;
                core.columns.push_back(column(literal(Value(std::int64_t(1)), begin)));
                core.from = std::move(from);
                core.where = std::move(s.where);
                sel->cores.push_back(std::move(core));
                e->select = std::move(sel);
                s.where = std::move(e);
            }
        }
        s.returning = returningClause();
        if (!output.empty())
            s.returning = std::move(output);
        orderLimit(s.order, s.limit, s.offset);
        if (top)
            s.limit = std::move(top);
        return s;
    }

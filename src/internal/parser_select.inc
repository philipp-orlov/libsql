// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): SELECT and its clauses.

    /// May the current token be read as an alias? Quoted names and strings
    /// always may; a bare word may unless it is reserved or starts a clause.
    bool atAlias() const
    {
        const Token& t = cur();
        if (t.kind == Tok::String)
            return true;
        if (t.kind != Tok::Identifier)
            return false;
        if (t.quoted)
            return true;
        if (t.reserved || t.joinWord || t.isKeyword("INDEXED"))
            return false;
        if (t.isKeyword("FOR") && peek().isKeyword("JSON"))
            return false;
        if (t.isKeyword("WINDOW") && peek().kind == Tok::Identifier && peek(2).isKeyword("AS"))
            return false;
        if (t.isKeyword("RETURNING") || (typed_ && (t.isKeyword("QUALIFY") || t.isKeyword("TABLESAMPLE") || t.isKeyword("WITH"))) || atTypedJoin() || atAsof() || (typed_ && isPivot(t)))
            return false;
        if (kMssql && (atStatementStart() || t.isKeyword("OPTION") || t.isKeyword("OUTPUT") || t.isKeyword("OFFSET")))
            return false;
        if (kPostgresql && (t.isKeyword("OFFSET") || t.isKeyword("FETCH") || t.isKeyword("FOR") || t.isKeyword("LOOP") ||
                            t.isKeyword("LIMIT") || t.isKeyword("INTO") || t.isKeyword("THEN") || t.isKeyword("USING")))
            return false;
        return true;
    }

    /// A SELECT starts here. In a typed parse it can start with FROM.
    bool atSelect() const { return isSelect(cur()) || atSelectInParens(false); }
    /// Typed parse: is there a query in parentheses, with UNION, EXCEPT or INTERSECT after them? With `alone`, they can
    /// be the complete query, or ORDER BY, LIMIT or OFFSET can follow.
    bool atSelectInParens(bool alone) const
    {
        if (!typed_ || !cur().isPunct("("))
            return false;
        std::size_t i = at_;
        while (toks_[i].isPunct("("))
            ++i;
        if (!isSelect(toks_[i]))
            return false;
        std::size_t depth = 0;
        for (i = at_; toks_[i].kind != Tok::End; ++i) {
            depth += toks_[i].isPunct("(");
            if (toks_[i].isPunct(")") && --depth == 0)
                break;
        }
        const Token& next = toks_[std::min(i + 1, toks_.size() - 1)];
        return next.isKeyword("UNION") || next.isKeyword("EXCEPT") || next.isKeyword("INTERSECT") ||
               (alone && (next.kind == Tok::End || next.isPunct(";") || next.isKeyword("ORDER") || next.isKeyword("LIMIT") ||
                          next.isKeyword("OFFSET") || next.isKeyword("RETURNING")));
    }
    bool isSelect(const Token& t) const
    {
        return t.isKeyword("SELECT") || t.isKeyword("VALUES") || t.isKeyword("WITH") || (typed_ && (t.isKeyword("FROM") || isPivot(t)));
    }
    static bool isPivot(const Token& t)
    {
        return t.isKeyword("PIVOT") || t.isKeyword("UNPIVOT") || t.isKeyword("PIVOT_WIDER") || t.isKeyword("PIVOT_LONGER");
    }
    bool atAsof() const
    {
        const Token& n = peek();
        return typed_ && cur().isKeyword("ASOF") && (n.isKeyword("JOIN") || n.isKeyword("LEFT") || n.isKeyword("RIGHT") || n.isKeyword("FULL") ||
                                                     n.isKeyword("INNER") || n.isKeyword("SEMI") || n.isKeyword("ANTI"));
    }

    /// Typed parse: the words of a join that are not in the shared grammar.
    bool atTypedJoin() const
    {
        const Token& t = cur();
        return typed_ && peek().isKeyword("JOIN") && (t.isKeyword("SEMI") || t.isKeyword("ANTI") || t.isKeyword("POSITIONAL"));
    }

    std::string alias()
    {
        const Token& t = take();
        return t.kind == Tok::String ? std::string(t.value.text()) : t.text;
    }

    SelectStmt selectStatement()
    {
        std::unique_ptr<WithClause> with;
        if (cur().isKeyword("WITH"))
            with = withClause();
        return selectAfterWith(std::move(with));
    }

    SelectStmt selectAfterWith(std::unique_ptr<WithClause> with)
    {
        enter();
        SelectStmt s;
        s.with = std::move(with);
        ExprPtr top;
        ++selectNest_;
        s.cores.push_back(selectCore(&top));
        // GROUP BY ROLLUP, CUBE and GROUPING SETS: a core for each grouping set, joined by UNION ALL.
        const auto takeGroupingCores = [&] {
            for (SelectCore& c : pgPendingCores_) {
                s.ops.push_back(CompoundOp::UnionAll);
                s.cores.push_back(std::move(c));
            }
            pgPendingCores_.clear();
        };
        takeGroupingCores();
        for (;;) {
            CompoundOp op;
            if (cur().isKeyword("UNION")) {
                ++at_;
                op = acceptKeyword("ALL") ? CompoundOp::UnionAll : CompoundOp::Union;
            } else if (acceptKeyword("INTERSECT")) {
                op = CompoundOp::Intersect;
            } else if (acceptKeyword("EXCEPT")) {
                op = CompoundOp::Except;
            } else {
                break;
            }
            const bool byName = typed_ && (op == CompoundOp::Union || op == CompoundOp::UnionAll) && cur().isKeyword("BY") && peek().isKeyword("NAME");
            if (byName)
                at_ += 2;
            if (s.cores.size() >= kMaxCompound)
                failWith("too many terms in compound SELECT");
            const bool all = typed_ && (op == CompoundOp::Intersect || op == CompoundOp::Except) && acceptKeyword("ALL");
            s.ops.push_back(op);
            s.cores.push_back(selectCore());
            s.cores.back().compoundAll = all;
            s.cores.back().byName = byName;
            takeGroupingCores();
        }
        --selectNest_;
        if (cur().isKeyword("ORDER") && peek().isKeyword("BY")) {
            at_ += 2;
            s.order = orderTerms();
        }
        if (kPostgresql) {
            pgLimit(s);
        } else if (acceptKeyword("LIMIT")) {
            s.limit = expr();
            if (acceptKeyword("OFFSET")) {
                s.offset = expr();
            } else if (acceptPunct(",")) {
                s.offset = std::move(s.limit);
                s.limit = expr();
            }
        }
        if (kMssql) {
            // OFFSET n ROWS [FETCH NEXT m ROWS ONLY], and TOP.
            if (cur().isKeyword("OFFSET") && !s.limit) {
                ++at_;
                s.offset = expr();
                if (!acceptKeyword("ROWS"))
                    expectKeyword("ROW");
                if (acceptKeyword("FETCH")) {
                    if (!acceptKeyword("NEXT"))
                        expectKeyword("FIRST");
                    s.limit = expr();
                    if (!acceptKeyword("ROWS"))
                        expectKeyword("ROW");
                    expectKeyword("ONLY");
                }
            }
            if (top) {
                if (s.limit)
                    failWith("TOP cannot be used with OFFSET or LIMIT");
                s.limit = std::move(top);
            }
        }
        if (cur().isKeyword("FOR") && peek().isKeyword("JSON")) {
            at_ += 2;
            s.forJson = forJson();
        }
        if (kMssql && cur().isKeyword("OPTION") && peek().isPunct("(")) {
            ++at_;
            skipParenthesized();
        }
        leave();
        return s;
    }

    /// `FOR JSON {AUTO|PATH} [, ROOT[('name')]] [, INCLUDE_NULL_VALUES]
    /// [, WITHOUT_ARRAY_WRAPPER]`, with `FOR JSON` already consumed.
    JsonOptions forJson()
    {
        JsonOptions options;
        if (acceptKeyword("AUTO"))
            options.mode(JsonMode::Auto);
        else if (acceptKeyword("PATH"))
            options.mode(JsonMode::Path);
        else
            failWith("expected AUTO or PATH after FOR JSON");

        while (acceptPunct(",")) {
            if (acceptKeyword("ROOT")) {
                std::string nm;
                if (acceptPunct("(")) {
                    if (cur().kind != Tok::String)
                        failWith("ROOT needs a quoted name");
                    nm = take().value.text();
                    expectPunct(")");
                }
                options.root(nm);
            } else if (acceptKeyword("INCLUDE_NULL_VALUES")) {
                options.includeNullValues();
            } else if (acceptKeyword("WITHOUT_ARRAY_WRAPPER")) {
                options.withoutArrayWrapper();
            } else {
                failWith("expected ROOT, INCLUDE_NULL_VALUES or WITHOUT_ARRAY_WRAPPER");
            }
        }
        if (options.hasRoot() && options.omitsArrayWrapper())
            throw Error(ErrorCode::InvalidArgument,
                        "ROOT and WITHOUT_ARRAY_WRAPPER cannot be combined");
        return options;
    }

    std::vector<OrderTerm> orderTerms()
    {
        std::vector<OrderTerm> out;
        do {
            OrderTerm term;
            if (typed_ && cur().isKeyword("ALL")) {
                term.expr = makeExpr(ExprKind::Column);
                term.expr->star = true;
                term.expr->begin = cur().offset;
                ++at_;
                term.expr->end = prevEnd();
            } else {
                term.expr = expr();
            }
            if (acceptKeyword("DESC"))
                term.desc = true;
            else
                term.ascending = acceptKeyword("ASC");
            if (acceptKeyword("NULLS")) {
                if (acceptKeyword("FIRST"))
                    term.nulls = 1;
                else if (acceptKeyword("LAST"))
                    term.nulls = 2;
                else
                    fail();
            } else if (kPostgresql && !typed_) {
                // PostgreSQL sorts NULL as larger than any value: last when ascending, first when descending.
                term.nulls = term.desc ? 1 : 2;
            }
            out.push_back(std::move(term));
        } while (acceptPunct(","));
        return out;
    }

    SelectCore selectCore(ExprPtr* top = nullptr)
    {
        SelectCore core;
        if (typed_ && cur().isPunct("(")) {
            // (query): SELECT * FROM (query).
            ++at_;
            FromItem item;
            item.kind = FromItem::Kind::Subquery;
            item.subquery = std::make_unique<SelectStmt>(selectStatement());
            expectPunct(")");
            ResultColumn star;
            star.star = true;
            core.columns.push_back(std::move(star));
            core.from.push_back(std::move(item));
            return core;
        }
        if (acceptKeyword("VALUES")) {
            do {
                expectPunct("(");
                std::vector<ExprPtr> row;
                do
                    row.push_back(expr());
                while (acceptPunct(","));
                expectPunct(")");
                if (!core.values.empty() && row.size() != core.values.front().size())
                    failWith("all VALUES must have the same number of terms");
                core.values.push_back(std::move(row));
            } while (acceptPunct(","));
            return core;
        }
        if (typed_ && isPivot(cur())) {
            // PIVOT t ON ...: SELECT * FROM t PIVOT (...).
            ResultColumn star;
            star.star = true;
            core.columns.push_back(std::move(star));
            core.from.push_back(pivotStatement());
            return core;
        }
        // PostgreSQL grouping sets: this read is for grouping set `pass` (-1: the first read, which finds them).
        const int pass = pgGroupingPass_;
        pgGroupingPass_ = -1;
        const std::size_t startToken = at_;
        const bool intoBefore = into_;
        PgGrouping grouping;
        // Typed parse: FROM t SELECT a WHERE b, and FROM t alone, which is SELECT *.
        const bool fromFirst = typed_ && acceptKeyword("FROM");
        if (fromFirst)
            core.from = fromClause();
        const bool selects = !fromFirst || cur().isKeyword("SELECT");
        if (!(kPostgresql && plpgsql_ && selectNest_ == 1 && acceptKeyword("PERFORM")) && selects)
            expectKeyword("SELECT");
        if (kPostgresql && selects && cur().isKeyword("DISTINCT") && peek().isKeyword("ON")) {
            at_ += 2;
            expectPunct("(");
            do
                core.distinctOn.push_back(expr());
            while (acceptPunct(","));
            expectPunct(")");
        } else if (selects && acceptKeyword("DISTINCT"))
            core.distinct = true;
        else if (selects)
            acceptKeyword("ALL");
        if (kMssql && cur().isKeyword("TOP")) {
            ++at_;
            ExprPtr n;
            if (acceptPunct("(")) {
                n = expr();
                expectPunct(")");
            } else {
                if (cur().kind != Tok::Number)
                    fail();
                const Token& number = take();
                n = literal(number.value, number.offset);
            }
            if (cur().isKeyword("PERCENT") || (cur().isKeyword("WITH") && peek().isKeyword("TIES")))
                throw Error(ErrorCode::Unsupported, "TOP with PERCENT or WITH TIES is not supported");
            if (!top)
                throw Error(ErrorCode::Unsupported, "TOP is supported in the first SELECT of a statement only");
            *top = std::move(n);
        }
        if (selects) {
            do
                core.columns.push_back(resultColumn());
            while (acceptPunct(",") && !(typed_ && cur().isKeyword("FROM")));
        } else {
            core.columns.emplace_back().star = true;
        }
        if (kMssql && selectNest_ == 1 && !into_ && cur().isKeyword("INTO")) {
            ++at_;
            into_ = true;
            qualifiedName(intoSchema_, intoName_);
        }
        if (kPostgresql && selectNest_ == 1 && cur().isKeyword("INTO")) {
            if (plpgsql_) {
                plIntoClause();
            } else if (!into_) {
                // SELECT ... INTO [TEMP] [TABLE] name: a new table with the rows.
                ++at_;
                into_ = true;
                if (acceptKeyword("TEMP") || acceptKeyword("TEMPORARY"))
                    intoTemp_ = true;
                else
                    acceptKeyword("UNLOGGED");
                acceptKeyword("TABLE");
                qualifiedName(intoSchema_, intoName_);
            }
        }
        if (!fromFirst && acceptKeyword("FROM"))
            core.from = fromClause();
        if (acceptKeyword("WHERE"))
            core.where = expr();
        if (cur().isKeyword("GROUP")) {
            ++at_;
            expectKeyword("BY");
            if (kPostgresql)
                pgGroupBy(core, pass, grouping);
            else {
                do
                    core.groupBy.push_back(expr());
                while (acceptPunct(","));
            }
        }
        if (acceptKeyword("HAVING"))
            core.having = expr();
        if (cur().isKeyword("WINDOW") && peek().kind == Tok::Identifier) {
            ++at_;
            do {
                NamedWindow w;
                w.name = name();
                expectKeyword("AS");
                w.spec = windowDefinition();
                core.windows.push_back(std::move(w));
            } while (acceptPunct(","));
        }
        if (typed_ && acceptKeyword("QUALIFY"))
            core.qualify = expr();
        if (typed_ && cur().isKeyword("USING") && peek().isKeyword("SAMPLE")) {
            at_ += 2;
            core.sample = sampleClause();
        }
        if constexpr (kPostgresql) {
            if (grouping.sets > 0 && pass < 0) {
                // Read the core again for each grouping set.
                const std::size_t endToken = at_;
                const bool intoAfter = into_;
                std::vector<SelectCore> cores;
                for (std::size_t k = 0; k < grouping.sets; ++k) {
                    at_ = startToken;
                    into_ = intoBefore;
                    pgGroupingPass_ = int(k);
                    cores.push_back(selectCore(top));
                }
                at_ = endToken;
                into_ = intoAfter;
                for (std::size_t k = 1; k < cores.size(); ++k)
                    pgPendingCores_.push_back(std::move(cores[k]));
                return std::move(cores[0]);
            }
            if (pass >= 0)
                pgApplyGroupingSet(core, grouping);
            if (!typed_)
                pgSetReturningColumns(core);
        }
        return core;
    }

    /// Typed parse: `10 ROWS`, `10%`, `10% (bernoulli, 42)` and `reservoir(10 ROWS) REPEATABLE (42)`.
    std::unique_ptr<SampleClause> sampleClause()
    {
        auto s = std::make_unique<SampleClause>();
        const auto size = [&] {
            s->size = primary();
            s->percent = acceptPunct("%") || acceptKeyword("PERCENT");
            if (!s->percent)
                acceptKeyword("ROWS");
        };
        if (cur().kind == Tok::Identifier) {
            s->method = toLower(take().text);
            expectPunct("(");
            size();
            expectPunct(")");
        } else {
            size();
            if (acceptPunct("(")) {
                s->method = toLower(name());
                if (acceptPunct(","))
                    s->seed = primary();
                expectPunct(")");
            }
        }
        if (acceptKeyword("REPEATABLE")) {
            expectPunct("(");
            s->seed = primary();
            expectPunct(")");
        }
        return s;
    }

    /// Typed parse: f for each item of `(a, b)`, or for one item without parentheses.
    template <class F>
    void oneOrMany(F&& f)
    {
        if (!acceptPunct("(")) {
            f();
            return;
        }
        do
            f();
        while (acceptPunct(","));
        expectPunct(")");
    }

    /// Typed parse: what can be after a star: EXCLUDE, REPLACE, RENAME, or LIKE.
    void starOptions(ResultColumn& rc)
    {
        if (!typed_)
            return;
        auto mods = [&]() -> ResultColumn::StarModifiers& {
            if (!rc.starMods)
                rc.starMods = std::make_unique<ResultColumn::StarModifiers>();
            return *rc.starMods;
        };
        if (acceptKeyword("EXCLUDE"))
            oneOrMany([&] { mods().exclude.push_back(name()); });
        if (acceptKeyword("REPLACE"))
            oneOrMany([&] {
                ExprPtr e = expr();
                expectKeyword("AS");
                mods().replace.emplace_back(name(), std::move(e));
            });
        if (acceptKeyword("RENAME"))
            oneOrMany([&] {
                std::string from = name();
                expectKeyword("AS");
                mods().rename.emplace_back(std::move(from), name());
            });
        const bool negated = cur().isKeyword("NOT") && (peek().isKeyword("LIKE") || peek().isKeyword("ILIKE"));
        if (negated)
            ++at_;
        if (cur().isKeyword("LIKE") || cur().isKeyword("ILIKE")) {
            auto& m = mods();
            m.like = makeExpr(ExprKind::Like);
            m.like->op = std::uint8_t(LikeKind::Like);
            m.like->negated = negated;
            m.like->distinct = take().isKeyword("ILIKE");
            m.like->rhs = bitwise();
        }
    }

    /// Typed parse: COLUMNS('regex'), COLUMNS(*), COLUMNS(t.* EXCLUDE a). A star has the names of EXCLUDE in `list`.
    ExprPtr columnsCall()
    {
        ExprPtr e = makeExpr(ExprKind::Function);
        e->begin = cur().offset;
        e->name = "columns";
        at_ += 2;
        if (cur().kind == Tok::Identifier && peek().isPunct(".") && peek(2).isPunct("*")) {
            e->table = take().text;
            ++at_;
        }
        if (acceptPunct("*")) {
            e->star = true;
            ResultColumn rc;
            starOptions(rc);
            if (rc.starMods) {
                if (!rc.starMods->replace.empty() || !rc.starMods->rename.empty() || rc.starMods->like)
                    throw Error(ErrorCode::Unsupported, "COLUMNS(*) takes only EXCLUDE");
                for (const std::string& x : rc.starMods->exclude) {
                    e->list.push_back(makeExpr(ExprKind::Column));
                    e->list.back()->name = x;
                }
            }
        } else {
            e->list.push_back(expr());
        }
        expectPunct(")");
        e->end = prevEnd();
        settle(*e);
        return e;
    }

    ResultColumn resultColumn()
    {
        ResultColumn rc;
        rc.begin = cur().offset;
        if (acceptPunct("*")) {
            rc.star = true;
            starOptions(rc);
            return rc;
        }
        if (kMssql && selectNest_ == 1 && cur().kind == Tok::Parameter && (peek().isPunct("=") || isCompoundAssign(peek()))) {
            // SELECT @v = value: the statement gives the variable the value of the last row.
            rc.expr = assignment(assign_);
            rc.end = prevEnd();
            return rc;
        }
        if (cur().kind == Tok::Identifier && peek().isPunct(".") && peek(2).isPunct("*")) {
            rc.star = true;
            rc.starTable = take().text;
            at_ += 2;
            starOptions(rc);
            return rc;
        }
        if (cur().kind == Tok::Identifier && peek().isPunct(".") &&
            peek(2).kind == Tok::Identifier && peek(3).isPunct(".") && peek(4).isPunct("*")) {
            // schema.table.*
            at_ += 2;
            rc.star = true;
            rc.starTable = take().text;
            at_ += 2;
            return rc;
        }
        if (typed_ && cur().kind == Tok::Identifier && peek().isPunct(":")) {
            // name: expression.
            rc.alias = take().text;
            ++at_;
            rc.expr = expr();
            rc.end = prevEnd();
            return rc;
        }
        rc.expr = expr();
        rc.end = prevEnd();
        if (acceptKeyword("AS")) {
            if (cur().kind == Tok::String || cur().kind == Tok::Identifier)
                rc.alias = alias();
            else
                fail();
        } else if (atAlias()) {
            rc.alias = alias();
        } else if (kExpressionColumnNames && !typed_ && rc.expr->kind != ExprKind::Column) {
            rc.alias = pgAlias(*rc.expr);
        }
        return rc;
    }

    std::vector<FromItem> fromClause()
    {
        std::vector<FromItem> items;
        items.push_back(fromItem());
        for (;;) {
            JoinType join = JoinType::Inner;
            bool natural = false;
            bool apply = false;
            bool asof = false;
            if (acceptPunct(",")) {
                join = JoinType::Inner;
            } else {
                const std::size_t mark = at_;
                if (acceptKeyword("NATURAL"))
                    natural = true;
                if (atAsof()) {
                    ++at_;
                    asof = true;
                }
                if (acceptKeyword("LEFT")) {
                    acceptKeyword("OUTER");
                    join = JoinType::Left;
                } else if (acceptKeyword("RIGHT")) {
                    acceptKeyword("OUTER");
                    join = JoinType::Right;
                } else if (acceptKeyword("FULL")) {
                    acceptKeyword("OUTER");
                    join = JoinType::Full;
                } else if (acceptKeyword("INNER")) {
                    join = JoinType::Inner;
                } else if (acceptKeyword("CROSS")) {
                    join = JoinType::Cross;
                } else if (atTypedJoin()) {
                    join = cur().isKeyword("SEMI") ? JoinType::Semi : cur().isKeyword("ANTI") ? JoinType::Anti : JoinType::Positional;
                    ++at_;
                }
                // CROSS APPLY f(a.x) and OUTER APPLY f(a.x): a join to a function that reads the row on the left.
                if (kMssql && at_ == mark + 1 && join == JoinType::Cross && cur().isKeyword("APPLY")) {
                    ++at_;
                    apply = true;
                } else if (kMssql && at_ == mark && cur().isKeyword("OUTER") && peek().isKeyword("APPLY")) {
                    at_ += 2;
                    join = JoinType::Left;
                    apply = true;
                } else if (!acceptKeyword("JOIN")) {
                    if (at_ != mark)
                        fail();
                    break;
                }
            }
            FromItem item = fromItem();
            item.join = join;
            item.natural = natural;
            item.asof = asof;
            if (apply) {
                if (item.kind != FromItem::Kind::Function)
                    throw Error(ErrorCode::Unsupported, "APPLY takes only a function");
                if (join == JoinType::Left)
                    item.on = literal(Value(std::int64_t(1)), cur().offset);
            }
            if (cur().isKeyword("ON") && !peek().isKeyword("CONFLICT")) {
                ++at_;
                item.on = expr();
            } else if (cur().isKeyword("USING") && !(typed_ && peek().isKeyword("SAMPLE"))) {
                ++at_;
                expectPunct("(");
                do
                    item.usingColumns.push_back(name());
                while (acceptPunct(","));
                expectPunct(")");
            }
            if (natural && (item.on || !item.usingColumns.empty()))
                failWith("a NATURAL join may not have an ON or USING clause");
            items.push_back(std::move(item));
        }
        return items;
    }

    FromItem fromItem()
    {
        FromItem item = oneFromItem();
        while (typed_ && (cur().isKeyword("PIVOT") || cur().isKeyword("UNPIVOT"))) {
            auto p = std::make_unique<PivotClause>();
            p->unpivot = cur().isKeyword("UNPIVOT");
            ++at_;
            if (p->unpivot && (cur().isKeyword("INCLUDE") || cur().isKeyword("EXCLUDE"))) {
                p->includeNulls = take().isKeyword("INCLUDE");
                expectKeyword("NULLS");
            }
            expectPunct("(");
            if (p->unpivot) {
                // value FOR name IN (column, ...)
                pivotNames(p->valueColumns);
                expectKeyword("FOR");
                p->nameColumn = name();
                expectKeyword("IN");
                expectPunct("(");
                pivotColumns(*p);
                expectPunct(")");
            } else {
                // aggregate, ... FOR expression IN (value, ...) ...
                pivotColumns(*p);
                expectKeyword("FOR");
                do
                    p->on.push_back(pivotOn());
                while (!cur().isPunct(")") && !cur().isKeyword("GROUP"));
                pivotGroups(*p);
            }
            expectPunct(")");
            item = pivotOf(std::move(item), std::move(p));
            if (acceptKeyword("AS"))
                item.alias = name();
            else if (atAlias())
                item.alias = alias();
            if (!item.alias.empty() && cur().isPunct("("))
                pivotNames(item.columnNames);
        }
        return item;
    }
    static FromItem pivotOf(FromItem source, std::unique_ptr<PivotClause> p)
    {
        FromItem item;
        item.kind = FromItem::Kind::Group;
        item.group.push_back(std::move(source));
        item.pivot = std::move(p);
        return item;
    }
    /// A name, or names in parentheses.
    void pivotNames(std::vector<std::string>& out)
    {
        const bool many = acceptPunct("(");
        do
            out.push_back(name());
        while (many && acceptPunct(","));
        if (many)
            expectPunct(")");
    }
    void pivotColumns(PivotClause& p)
    {
        do
            p.columns.push_back(resultColumn());
        while (acceptPunct(","));
    }
    void pivotGroups(PivotClause& p)
    {
        if (!cur().isKeyword("GROUP"))
            return;
        ++at_;
        expectKeyword("BY");
        p.grouped = true;
        do
            p.groupBy.push_back(name());
        while (acceptPunct(","));
    }
    /// expression [IN (value [AS name], ...)]
    PivotClause::On pivotOn()
    {
        PivotClause::On on;
        const std::size_t mark = at_;
        on.expr = concat();
        if (cur().isKeyword("IN") && peek().isPunct("(")) {
            at_ += 2;
            on.hasIn = true;
            do {
                on.in.push_back(expr());
                on.names.push_back(acceptKeyword("AS") || atAlias() ? alias() : std::string());
            } while (acceptPunct(","));
            expectPunct(")");
        } else {
            at_ = mark;
            on.expr = expr();
        }
        return on;
    }
    /// PIVOT t ON expression, ... USING aggregate, ... GROUP BY name, ...
    /// UNPIVOT t ON column, ... INTO NAME name VALUE name, ...
    FromItem pivotStatement()
    {
        enter();
        auto p = std::make_unique<PivotClause>();
        p->unpivot = cur().isKeyword("UNPIVOT") || cur().isKeyword("PIVOT_LONGER");
        ++at_;
        FromItem source;
        source.kind = FromItem::Kind::Group;
        source.group = fromClause();
        if (p->unpivot) {
            expectKeyword("ON");
            pivotColumns(*p);
            if (acceptKeyword("INTO")) {
                expectKeyword("NAME");
                p->nameColumn = name();
                expectKeyword("VALUE");
                do
                    p->valueColumns.push_back(name());
                while (acceptPunct(","));
            }
        } else {
            if (acceptKeyword("ON"))
                do
                    p->on.push_back(pivotOn());
                while (acceptPunct(","));
            if (acceptKeyword("USING"))
                pivotColumns(*p);
            pivotGroups(*p);
        }
        leave();
        return pivotOf(std::move(source), std::move(p));
    }

    FromItem oneFromItem()
    {
        FromItem item;
        const bool lateral = kPostgresql && cur().isKeyword("LATERAL") && (peek().isPunct("(") || peek().kind == Tok::Identifier);
        if (lateral)
            ++at_;
        if (acceptPunct("(")) {
            enter();
            if (atSelect()) {
                item.kind = FromItem::Kind::Subquery;
                item.subquery = std::make_unique<SelectStmt>(selectStatement());
            } else {
                item.kind = FromItem::Kind::Group;
                item.group = fromClause();
            }
            leave();
            expectPunct(")");
        } else if (kMssql && cur().kind == Tok::Parameter && memTables_.count(toLower(cur().text))) {
            item = memSource(memTables_[toLower(cur().text)]);
        } else {
            qualifiedName(item.schema, item.name);
            if (acceptPunct("(")) {
                item.kind = FromItem::Kind::Function;
                if (!cur().isPunct(")")) {
                    do {
                        if (typed_) {
                            // f(name => value), f(name := value) and f(name = value).
                            const bool named = cur().kind == Tok::Identifier && (peek().isPunct("=>") || peek().isPunct(":=") || peek().isPunct("="));
                            item.argNames.push_back(named ? toLower(take().text) : std::string());
                            if (named)
                                ++at_;
                        }
                        item.args.push_back(expr());
                    } while (acceptPunct(","));
                }
                expectPunct(")");
                if (kPostgresql && cur().isKeyword("WITH") && peek().isKeyword("ORDINALITY")) {
                    at_ += 2;
                    item.ordinality = true;
                }
                if (kMssql && item.schema.empty() && equalsNoCase(item.name, "openjson") && cur().isKeyword("WITH") &&
                    peek().isPunct("(")) {
                    // OPENJSON ... WITH (name type 'path' [AS JSON]): the columns go in the name of the function.
                    at_ += 2;
                    item.name = "openjson";
                    do {
                        std::string column = name();
                        const TsqlType type = tsqlType();
                        if (type.base.empty())
                            fail();
                        std::string path;
                        if (cur().kind == Tok::String)
                            path = take().value.toText();
                        bool json = false;
                        if (acceptKeyword("AS")) {
                            expectKeyword("JSON");
                            json = true;
                        }
                        item.name += '' + column + '' + type.text + '' + path + '' + (json ? '1' : '0');
                    } while (acceptPunct(","));
                    expectPunct(")");
                }
            }
        }
        if (acceptKeyword("AS"))
            item.alias = name();
        else if (atAlias())
            item.alias = alias();
        else if (kMssql && !body_.trigger.empty() && item.kind == FromItem::Kind::Table && item.schema == "temp" &&
                 item.name.size() > body_.trigger.size() && item.name.compare(item.name.size() - body_.trigger.size() - 1,
                                                                             std::string::npos, "#" + body_.trigger) == 0)
            item.alias = item.name.substr(0, item.name.size() - body_.trigger.size() - 1);
        if ((kMssql || kPostgresql) && item.kind == FromItem::Kind::Subquery && !typed_ && !item.alias.empty() && cur().isPunct("("))
            derivedColumns(item);
        // f(x) AS t(a, b) and t AS x(a, b): the names of the columns, in order. f(x) AS t names the one column of a
        // function of one column t.
        if (kPostgresql && (item.kind == FromItem::Kind::Function || item.kind == FromItem::Kind::Table || typed_) &&
            !item.alias.empty()) {
            if (acceptPunct("(")) {
                do
                    item.columnNames.push_back(name());
                while (acceptPunct(","));
                expectPunct(")");
            } else if (item.kind == FromItem::Kind::Function) {
                item.aliasNamesColumn = true;
            }
        }
        item.lateral = lateral;
        if (typed_ && acceptKeyword("TABLESAMPLE"))
            item.sample = sampleClause();
        if (kMssql && cur().isKeyword("WITH") && peek().isPunct("(")) {
            ++at_;
            skipParenthesized();
        }
        if (cur().isKeyword("INDEXED")) {
            ++at_;
            expectKeyword("BY");
            item.indexedBy = name();
        } else if (cur().isKeyword("NOT") && peek().isKeyword("INDEXED")) {
            at_ += 2;
            item.notIndexed = true;
        }
        return item;
    }

    WindowSpec windowDefinition()
    {
        WindowSpec w;
        expectPunct("(");
        if (cur().kind == Tok::Identifier && !cur().isKeyword("PARTITION") &&
            !cur().isKeyword("ORDER") && !cur().isKeyword("RANGE") && !cur().isKeyword("ROWS") &&
            !cur().isKeyword("GROUPS"))
            w.base = name();
        if (cur().isKeyword("PARTITION")) {
            ++at_;
            expectKeyword("BY");
            do
                w.partition.push_back(expr());
            while (acceptPunct(","));
        }
        if (cur().isKeyword("ORDER")) {
            ++at_;
            expectKeyword("BY");
            w.order = orderTerms();
        }
        if (cur().isKeyword("RANGE") || cur().isKeyword("ROWS") || cur().isKeyword("GROUPS")) {
            w.hasFrame = true;
            w.unit = acceptKeyword("RANGE") ? FrameUnit::Range
                     : acceptKeyword("ROWS") ? FrameUnit::Rows
                                             : (++at_, FrameUnit::Groups);
            if (acceptKeyword("BETWEEN")) {
                frameBound(w.startKind, w.startExpr);
                expectKeyword("AND");
                frameBound(w.endKind, w.endExpr);
            } else {
                frameBound(w.startKind, w.startExpr);
                w.endKind = FrameBound::CurrentRow;
            }
            if (acceptKeyword("EXCLUDE")) {
                if (acceptKeyword("NO")) {
                    expectKeyword("OTHERS");
                    w.exclude = FrameExclude::NoOthers;
                } else if (acceptKeyword("CURRENT")) {
                    expectKeyword("ROW");
                    w.exclude = FrameExclude::CurrentRow;
                } else if (acceptKeyword("GROUP")) {
                    w.exclude = FrameExclude::Group;
                } else {
                    expectKeyword("TIES");
                    w.exclude = FrameExclude::Ties;
                }
            }
        }
        expectPunct(")");
        return w;
    }

    void frameBound(FrameBound& kind, ExprPtr& value)
    {
        if (cur().isKeyword("UNBOUNDED")) {
            ++at_;
            if (acceptKeyword("PRECEDING"))
                kind = FrameBound::UnboundedPreceding;
            else {
                expectKeyword("FOLLOWING");
                kind = FrameBound::UnboundedFollowing;
            }
            return;
        }
        if (cur().isKeyword("CURRENT") && peek().isKeyword("ROW")) {
            at_ += 2;
            kind = FrameBound::CurrentRow;
            return;
        }
        value = expr();
        if (acceptKeyword("PRECEDING"))
            kind = FrameBound::Preceding;
        else {
            expectKeyword("FOLLOWING");
            kind = FrameBound::Following;
        }
    }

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
        if (t.isKeyword("RETURNING"))
            return false;
        if (kMssql && (atStatementStart() || t.isKeyword("OPTION") || t.isKeyword("OUTPUT") || t.isKeyword("OFFSET")))
            return false;
        if (kPostgresql && (t.isKeyword("OFFSET") || t.isKeyword("FETCH") || t.isKeyword("FOR") || t.isKeyword("LOOP") ||
                            t.isKeyword("LIMIT") || t.isKeyword("INTO") || t.isKeyword("THEN") || t.isKeyword("USING")))
            return false;
        return true;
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
            if (s.cores.size() >= kMaxCompound)
                failWith("too many terms in compound SELECT");
            s.ops.push_back(op);
            s.cores.push_back(selectCore());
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
            term.expr = expr();
            if (acceptKeyword("DESC"))
                term.desc = true;
            else
                acceptKeyword("ASC");
            if (acceptKeyword("NULLS")) {
                if (acceptKeyword("FIRST"))
                    term.nulls = 1;
                else if (acceptKeyword("LAST"))
                    term.nulls = 2;
                else
                    fail();
            } else if (kPostgresql) {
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
        if (!(kPostgresql && plpgsql_ && selectNest_ == 1 && acceptKeyword("PERFORM")))
            expectKeyword("SELECT");
        if (kPostgresql && cur().isKeyword("DISTINCT") && peek().isKeyword("ON")) {
            at_ += 2;
            expectPunct("(");
            do
                core.distinctOn.push_back(expr());
            while (acceptPunct(","));
            expectPunct(")");
        } else if (acceptKeyword("DISTINCT"))
            core.distinct = true;
        else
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
        do
            core.columns.push_back(resultColumn());
        while (acceptPunct(","));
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
        if (acceptKeyword("FROM"))
            core.from = fromClause();
        if (acceptKeyword("WHERE"))
            core.where = expr();
        if (cur().isKeyword("GROUP")) {
            ++at_;
            expectKeyword("BY");
            do
                core.groupBy.push_back(expr());
            while (acceptPunct(","));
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
        return core;
    }

    ResultColumn resultColumn()
    {
        ResultColumn rc;
        rc.begin = cur().offset;
        if (acceptPunct("*")) {
            rc.star = true;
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
        rc.expr = expr();
        rc.end = prevEnd();
        if (acceptKeyword("AS")) {
            if (cur().kind == Tok::String || cur().kind == Tok::Identifier)
                rc.alias = alias();
            else
                fail();
        } else if (atAlias()) {
            rc.alias = alias();
        } else if (kExpressionColumnNames && rc.expr->kind != ExprKind::Column) {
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
            if (acceptPunct(",")) {
                join = JoinType::Inner;
            } else {
                const std::size_t mark = at_;
                if (acceptKeyword("NATURAL"))
                    natural = true;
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
            if (apply) {
                if (item.kind != FromItem::Kind::Function)
                    throw Error(ErrorCode::Unsupported, "APPLY takes only a function");
                if (join == JoinType::Left)
                    item.on = literal(Value(std::int64_t(1)), cur().offset);
            }
            if (cur().isKeyword("ON") && !peek().isKeyword("CONFLICT")) {
                ++at_;
                item.on = expr();
            } else if (acceptKeyword("USING")) {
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
        FromItem item;
        if (acceptPunct("(")) {
            enter();
            if (cur().isKeyword("SELECT") || cur().isKeyword("VALUES") || cur().isKeyword("WITH")) {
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
                    do
                        item.args.push_back(expr());
                    while (acceptPunct(","));
                }
                expectPunct(")");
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
        if ((kMssql || kPostgresql) && item.kind == FromItem::Kind::Subquery && !item.alias.empty() && cur().isPunct("("))
            derivedColumns(item);
        // f(x) AS t(a): the one column of a function of one column takes the name; f(x) AS t names it t when f
        // returns a scalar (generate_series, unnest).
        // The column of generate_series and unnest is named as the function: (SELECT f AS a FROM f(x)) AS t.
        if (kPostgresql && item.kind == FromItem::Kind::Function && !item.alias.empty() &&
            (cur().isPunct("(") || (item.schema.empty() && (toLower(item.name) == "generate_series" ||
                                                          toLower(item.name) == "unnest")))) {
            std::string column;
            if (acceptPunct("(")) {
                column = name();
                if (acceptPunct(","))
                    throw Error(ErrorCode::Unsupported, "a column list for a function of several columns is not supported");
                expectPunct(")");
            } else {
                column = item.alias;
            }
            auto sel = std::make_unique<SelectStmt>();
            SelectCore core;
            ExprPtr c = makeExpr(ExprKind::Column);
            c->name = toLower(item.name);
            c->begin = c->end = prevEnd();
            ResultColumn rc = this->column(std::move(c));
            rc.alias = std::move(column);
            core.columns.push_back(std::move(rc));
            FromItem inner;
            inner.kind = FromItem::Kind::Function;
            inner.schema = std::move(item.schema);
            inner.name = std::move(item.name);
            inner.args = std::move(item.args);
            core.from.push_back(std::move(inner));
            sel->cores.push_back(std::move(core));
            item.kind = FromItem::Kind::Subquery;
            item.subquery = std::move(sel);
            item.schema.clear();
            item.name.clear();
            item.args.clear();
        }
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

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): expressions, with SQLite's
// operator precedence, loosest first:
//
//   OR
//   AND
//   NOT
//   = == <> != IS [NOT] IN LIKE GLOB MATCH REGEXP BETWEEN ISNULL NOTNULL
//   < <= > >=
//   & | << >>
//   + -
//   * / %
//   || -> ->>
//   COLLATE
//   unary - + ~

    static void settle(Expr& e)
    {
        unsigned h = 0;
        if (e.lhs)
            h = std::max(h, e.lhs->height);
        if (e.rhs)
            h = std::max(h, e.rhs->height);
        if (e.extra)
            h = std::max(h, e.extra->height);
        for (const ExprPtr& x : e.list)
            h = std::max(h, x->height);
        e.height = h + 1;
        if (e.height > kMaxExprHeight)
            throw Error(ErrorCode::SyntaxError, "Expression tree is too large (maximum depth " +
                                                    std::to_string(kMaxExprHeight) + ")");
    }

    ExprPtr binary(BinaryOp op, ExprPtr l, ExprPtr r)
    {
        ExprPtr e = makeExpr(ExprKind::Binary);
        e->op = std::uint8_t(op);
        e->begin = l->begin;
        e->end = r->end;
        e->lhs = std::move(l);
        e->rhs = std::move(r);
        settle(*e);
        return e;
    }

    ExprPtr expr()
    {
        enter();
        ExprPtr e = orExpr();
        leave();
        return e;
    }

    ExprPtr orExpr()
    {
        ExprPtr e = andExpr();
        while ((cur().ops & kOpOr) && acceptKeyword("OR"))
            e = binary(BinaryOp::Or, std::move(e), andExpr());
        return e;
    }

    ExprPtr andExpr()
    {
        ExprPtr e = notExpr();
        while ((cur().ops & kOpAnd) && acceptKeyword("AND"))
            e = binary(BinaryOp::And, std::move(e), notExpr());
        return e;
    }

    ExprPtr notExpr()
    {
        if (cur().isKeyword("NOT")) {
            const std::uint32_t begin = cur().offset;
            ++at_;
            enter();
            ExprPtr inner = notExpr();
            leave();
            ExprPtr e = makeExpr(ExprKind::Unary);
            e->op = std::uint8_t(UnaryOp::Not);
            e->begin = begin;
            e->end = inner->end;
            e->lhs = std::move(inner);
            settle(*e);
            return e;
        }
        return equality();
    }

    ExprPtr equality()
    {
        ExprPtr e = relational();
        for (;;) {
            if (!(cur().ops & kOpEquality))
                break;
            const std::uint32_t begin = e->begin;
            if (acceptPunct("=") || acceptPunct("==")) {
                if (kPostgresql && pgQuantifierAhead()) {
                    e = pgQuantified(std::move(e), BinaryOp::Eq);
                    continue;
                }
                e = binary(BinaryOp::Eq, std::move(e), relational());
                continue;
            }
            if (acceptPunct("<>") || acceptPunct("!=")) {
                if (kPostgresql && pgQuantifierAhead()) {
                    e = pgQuantified(std::move(e), BinaryOp::Ne);
                    continue;
                }
                e = binary(BinaryOp::Ne, std::move(e), relational());
                continue;
            }
            if (kPostgresql && pgEqualityOp(e))
                continue;
            if (acceptKeyword("IS")) {
                bool negated = acceptKeyword("NOT");
                bool distinct = false;
                if (acceptKeyword("DISTINCT")) {
                    expectKeyword("FROM");
                    negated = !negated;
                    distinct = true;
                }
                // `x IS TRUE` is a truth test of x (2 and 0.5 are true), not `x IS 1`: coalesce((x + 0) <> 0, 0).
                if (!typed_ && !distinct && (cur().isKeyword("TRUE") || cur().isKeyword("FALSE")) && !peek().isPunct(".") &&
                    !peek().isPunct("(")) {
                    const bool wantTrue = cur().isKeyword("TRUE");
                    ++at_;
                    ExprPtr numeric = binary(BinaryOp::Add, std::move(e), literal(Value(std::int64_t(0)), begin));
                    ExprPtr test = binary(wantTrue ? BinaryOp::Ne : BinaryOp::Eq, std::move(numeric),
                                          literal(Value(std::int64_t(0)), begin));
                    ExprPtr call = makeExpr(ExprKind::Function);
                    call->name = "coalesce";
                    call->begin = begin;
                    call->end = prevEnd();
                    call->list.push_back(std::move(test));
                    call->list.push_back(literal(Value(std::int64_t(0)), begin));
                    settle(*call);
                    if (negated) {
                        ExprPtr n = makeExpr(ExprKind::Unary);
                        n->op = std::uint8_t(UnaryOp::Not);
                        n->begin = begin;
                        n->end = prevEnd();
                        n->lhs = std::move(call);
                        settle(*n);
                        e = std::move(n);
                    } else {
                        e = std::move(call);
                    }
                    continue;
                }
                ExprPtr r = relational();
                ExprPtr x = makeExpr(ExprKind::Is);
                x->negated = negated;
                x->distinct = distinct;
                x->begin = begin;
                x->end = r->end;
                x->lhs = std::move(e);
                x->rhs = std::move(r);
                settle(*x);
                e = std::move(x);
                continue;
            }
            if (cur().isKeyword("ISNULL") || cur().isKeyword("NOTNULL") ||
                (cur().isKeyword("NOT") && peek().isKeyword("NULL"))) {
                const bool negated = !cur().isKeyword("ISNULL");
                at_ += cur().isKeyword("NOT") ? 2 : 1;
                ExprPtr x = makeExpr(ExprKind::Is);
                x->negated = negated;
                x->begin = begin;
                x->end = prevEnd();
                x->lhs = std::move(e);
                x->rhs = makeExpr(ExprKind::Literal);
                settle(*x);
                e = std::move(x);
                continue;
            }
            const std::size_t mark = at_;
            const bool negated = acceptKeyword("NOT");
            if (acceptKeyword("IN")) {
                e = inExpr(std::move(e), negated);
                continue;
            }
            if (acceptKeyword("BETWEEN")) {
                ExprPtr x = makeExpr(ExprKind::Between);
                x->negated = negated;
                x->begin = begin;
                x->lhs = std::move(e);
                // PostgreSQL: BETWEEN SYMMETRIC a AND b is BETWEEN least(a, b) AND greatest(a, b).
                bool symmetric = false;
                if constexpr (kPostgresql) {
                    symmetric = acceptKeyword("SYMMETRIC");
                    if (!symmetric)
                        acceptKeyword("ASYMMETRIC");
                }
                x->list.push_back(relational());
                expectKeyword("AND");
                x->list.push_back(relational());
                if (symmetric) {
                    // pg_between_symmetric(x, a, b): the bounds in either order.
                    ExprPtr call = makeExpr(ExprKind::Function);
                    call->name = "pg_between_symmetric";
                    call->begin = begin;
                    call->end = prevEnd();
                    call->list.push_back(std::move(x->lhs));
                    call->list.push_back(std::move(x->list[0]));
                    call->list.push_back(std::move(x->list[1]));
                    settle(*call);
                    pgNames_[call.get()] = "?column?";
                    if (negated) {
                        ExprPtr n = makeExpr(ExprKind::Unary);
                        n->op = std::uint8_t(UnaryOp::Not);
                        n->begin = begin;
                        n->end = prevEnd();
                        n->lhs = std::move(call);
                        settle(*n);
                        call = std::move(n);
                    }
                    e = std::move(call);
                    continue;
                }
                x->end = prevEnd();
                settle(*x);
                e = std::move(x);
                continue;
            }
            LikeKind kind;
            if (cur().isKeyword("LIKE"))
                kind = LikeKind::Like;
            else if (cur().isKeyword("GLOB"))
                kind = LikeKind::Glob;
            else if (cur().isKeyword("REGEXP"))
                kind = LikeKind::Regexp;
            else if (cur().isKeyword("MATCH"))
                kind = LikeKind::Match;
            else {
                at_ = mark;
                break;
            }
            ++at_;
            ExprPtr x = makeExpr(ExprKind::Like);
            x->op = std::uint8_t(kind);
            x->negated = negated;
            x->begin = begin;
            x->lhs = std::move(e);
            x->rhs = relational();
            if (acceptKeyword("ESCAPE"))
                x->extra = bitwise();
            x->end = prevEnd();
            settle(*x);
            e = std::move(x);
        }
        return e;
    }

    ExprPtr inExpr(ExprPtr lhs, bool negated)
    {
        const std::uint32_t begin = lhs->begin;
        if (acceptPunct("(")) {
            if (atSelect()) {
                ExprPtr x = makeExpr(ExprKind::InSelect);
                x->negated = negated;
                x->begin = begin;
                x->lhs = std::move(lhs);
                enter();
                x->select = std::make_unique<SelectStmt>(selectStatement());
                leave();
                expectPunct(")");
                x->end = prevEnd();
                settle(*x);
                return x;
            }
            ExprPtr x = makeExpr(ExprKind::InList);
            x->negated = negated;
            x->begin = begin;
            x->lhs = std::move(lhs);
            if (!cur().isPunct(")")) {
                do
                    x->list.push_back(expr());
                while (acceptPunct(","));
            }
            expectPunct(")");
            x->end = prevEnd();
            if (kPostgresql && !typed_ && x->lhs->kind == ExprKind::RowValue && !x->list.empty()) {
                // (a, b) IN ((1, 2), (3, 4)): (a, b) IN (VALUES (1, 2), (3, 4)).
                bool rows = true;
                for (const ExprPtr& item : x->list)
                    rows = rows && item->kind == ExprKind::RowValue && item->list.size() == x->lhs->list.size();
                if (rows) {
                    auto select = std::make_unique<SelectStmt>();
                    SelectCore core;
                    for (ExprPtr& item : x->list)
                        core.values.push_back(std::move(item->list));
                    select->cores.push_back(std::move(core));
                    ExprPtr in = makeExpr(ExprKind::InSelect);
                    in->negated = negated;
                    in->begin = begin;
                    in->end = x->end;
                    in->lhs = std::move(x->lhs);
                    in->select = std::move(select);
                    settle(*in);
                    return in;
                }
            }
            settle(*x);
            return x;
        }
        if (typed_) {  // x IN list: contains(list, x)
            ExprPtr list = relational();
            ExprPtr x = pgCallOf("contains", begin, std::move(list), std::move(lhs));
            return negated ? pgNot(std::move(x)) : std::move(x);
        }
        // `x IN table` or `x IN table_function(args)`: sugar for a select.
        ExprPtr x = makeExpr(ExprKind::InSelect);
        x->negated = negated;
        x->begin = begin;
        x->lhs = std::move(lhs);
        auto select = std::make_unique<SelectStmt>();
        SelectCore core;
        ResultColumn star;
        star.star = true;
        core.columns.push_back(std::move(star));
        FromItem item;
        qualifiedName(item.schema, item.name);
        if (acceptPunct("(")) {
            item.kind = FromItem::Kind::Function;
            if (!cur().isPunct(")")) {
                do
                    item.args.push_back(expr());
                while (acceptPunct(","));
            }
            expectPunct(")");
        }
        core.from.push_back(std::move(item));
        select->cores.push_back(std::move(core));
        x->select = std::move(select);
        x->end = prevEnd();
        settle(*x);
        return x;
    }

    ExprPtr relational()
    {
        ExprPtr e = bitwise();
        for (;;) {
            if (!(cur().ops & kOpRelational))
                return e;
            BinaryOp op;
            if (acceptPunct("<"))
                op = BinaryOp::Lt;
            else if (acceptPunct("<="))
                op = BinaryOp::Le;
            else if (acceptPunct(">"))
                op = BinaryOp::Gt;
            else if (acceptPunct(">="))
                op = BinaryOp::Ge;
            else
                return e;
            if (kPostgresql && pgQuantifierAhead()) {
                e = pgQuantified(std::move(e), op);
                continue;
            }
            e = binary(op, std::move(e), bitwise());
        }
    }

    ExprPtr bitwise()
    {
        ExprPtr e = additive();
        for (;;) {
            if (!(cur().ops & (typed_ ? kOpBitwise | kOpConcat : kOpBitwise)))
                return e;
            BinaryOp op;
            if (typed_ && cur().isPunct("^@")) {  // starts_with
                ++at_;
                const std::uint32_t begin = e->begin;
                e = pgCallOf("^@", begin, std::move(e), additive());
                continue;
            }
            if (typed_ && acceptPunct("||"))  // below + and -, as in PostgreSQL
                op = BinaryOp::Concat;
            else if (acceptPunct("&"))
                op = BinaryOp::BitAnd;
            else if (acceptPunct("|"))
                op = BinaryOp::BitOr;
            else if (acceptPunct("<<"))
                op = BinaryOp::ShiftLeft;
            else if (acceptPunct(">>"))
                op = BinaryOp::ShiftRight;
            else
                return e;
            e = binary(op, std::move(e), additive());
        }
    }

    ExprPtr additive()
    {
        ExprPtr e = multiplicative();
        for (;;) {
            if (!(cur().ops & kOpAdditive))
                return e;
            BinaryOp op;
            if (acceptPunct("+"))
                op = BinaryOp::Add;
            else if (acceptPunct("-"))
                op = BinaryOp::Sub;
            else
                return e;
            if (kPostgresql) {
                e = pgArith(op, std::move(e), multiplicative());
                continue;
            }
            e = binary(op, std::move(e), multiplicative());
        }
    }

    ExprPtr multiplicative()
    {
        ExprPtr e = concat();
        for (;;) {
            if (!(cur().ops & kOpMultiplicative))
                return e;
            BinaryOp op;
            if (acceptPunct("*"))
                op = BinaryOp::Mul;
            else if (typed_ && cur().isPunct("/") && peek().isPunct("/")) {
                // a // b: the integer quotient.
                at_ += 2;
                const std::uint32_t begin = e->begin;
                e = pgCallOf("//", begin, std::move(e), concat());
                continue;
            } else if (acceptPunct("/"))
                op = BinaryOp::Div;
            else if (acceptPunct("%"))
                op = BinaryOp::Mod;
            else
                return e;
            if constexpr (kPostgresql)
                e = pgScale(op, std::move(e), concat());
            else
                e = binary(op, std::move(e), concat());
        }
    }

    ExprPtr concat()
    {
        ExprPtr e = collate();
        for (;;) {
            if (typed_ && (cur().isPunct("^") || (cur().isPunct("*") && peek().isPunct("*")))) {
                // a ^ b and a ** b, from left to right.
                const bool stars = cur().isPunct("*");
                at_ += stars ? 2 : 1;
                const std::uint32_t begin = e->begin;
                ExprPtr r = collate();
                e = pgCallOf(stars ? "**" : "^", begin, std::move(e), std::move(r));
                continue;
            }
            if (!(cur().ops & kOpConcat))
                return e;
            if (typed_ && cur().isPunct("||"))
                return e;
            if (acceptPunct("||")) {
                e = binary(BinaryOp::Concat, std::move(e), collate());
                continue;
            }
            if (kPostgresql && acceptPunct("^")) {
                const std::uint32_t begin = e->begin;
                ExprPtr r = collate();
                e = pgNamed(pgCallOf("power", begin, std::move(e), std::move(r)), "?column?");
                continue;
            }
            if (kPostgresql && (cur().isPunct("#>") || cur().isPunct("#>>") || cur().isPunct("#-"))) {
                const std::string op = take().text;
                const std::uint32_t begin = e->begin;
                ExprPtr r = collate();
                e = pgNamed(pgCallOf(op == "#>" ? "pg_json_path_array" : op == "#>>" ? "pg_json_path_array_text"
                                                                               : "pg_jsonb_delete_path",
                                     begin, std::move(e), std::move(r)),
                            "?column?");
                continue;
            }
            if (cur().isPunct("->") || cur().isPunct("->>")) {
                const std::string fn = take().text;
                ExprPtr r = collate();
                ExprPtr x = makeExpr(ExprKind::Function);
                x->name = fn;
                x->begin = e->begin;
                x->end = r->end;
                x->list.push_back(std::move(e));
                x->list.push_back(std::move(r));
                settle(*x);
                e = std::move(x);
                continue;
            }
            return e;
        }
    }

    ExprPtr collate()
    {
        ExprPtr e = unary();
        while ((cur().ops & kOpCollate) && acceptKeyword("COLLATE")) {
            ExprPtr x = makeExpr(ExprKind::Collate);
            x->begin = e->begin;
            x->name = name();
            while (typed_ && acceptPunct("."))  // NOCASE.NOACCENT
                x->name += "." + name();
            x->end = prevEnd();
            x->lhs = std::move(e);
            settle(*x);
            e = std::move(x);
        }
        return e;
    }

    ExprPtr unary()
    {
        const Token& t = cur();
        UnaryOp op;
        if (t.isPunct("-"))
            op = UnaryOp::Negate;
        else if (t.isPunct("+"))
            op = UnaryOp::Plus;
        else if (t.isPunct("~"))
            op = UnaryOp::BitNot;
        else if (kPostgresql)
            return pgPostfix(primary());
        else
            return primary();
        const std::uint32_t begin = t.offset;
        ++at_;
        // -9223372036854775808 is the one integer literal that only fits
        // once negated.
        if (op == UnaryOp::Negate && cur().kind == Tok::Number && cur().minInt) {
            ExprPtr x = makeExpr(ExprKind::Literal);
            x->literal = Value(std::numeric_limits<std::int64_t>::min());
            x->begin = begin;
            ++at_;
            x->end = prevEnd();
            return x;
        }
        enter();
        ExprPtr inner = unary();
        leave();
        ExprPtr x = makeExpr(ExprKind::Unary);
        x->op = std::uint8_t(op);
        x->begin = begin;
        x->end = inner->end;
        x->lhs = std::move(inner);
        settle(*x);
        return x;
    }

    ExprPtr literal(Value v, std::uint32_t begin)
    {
        ExprPtr e = makeExpr(ExprKind::Literal);
        e->literal = std::move(v);
        e->begin = begin;
        e->end = prevEnd();
        return e;
    }

    std::size_t parameterIndex(const std::string& spelling)
    {
        std::size_t index = 0;
        if (spelling == "?") {
            index = ++maxParam_;
        } else if (spelling[0] == '?' ||
                   (kPostgresql && spelling[0] == '$' && spelling.size() > 1 &&
                    spelling.find_first_not_of("0123456789", 1) == std::string::npos)) {
            const std::string digits = spelling.substr(1);
            if (digits.size() > 6 || std::stoul(digits) < 1 || std::stoul(digits) > kMaxVariable)
                failWith("variable number must be between ?1 and ?" + std::to_string(kMaxVariable));
            index = std::stoul(digits);
            maxParam_ = std::max(maxParam_, index);
        } else {
            // The names of Transact-SQL variables ignore case.
            const std::string key = kMssql ? toLower(spelling) : spelling;
            const auto it = namedParams_.find(key);
            if (it != namedParams_.end())
                return it->second - 1;
            index = ++maxParam_;
            namedParams_[key] = index;
        }
        if (maxParam_ > kMaxVariable)
            failWith("too many SQL variables");
        if (paramNames_.size() < maxParam_)
            paramNames_.resize(maxParam_);
        if (spelling != "?")
            paramNames_[index - 1] = spelling;
        return index - 1;
    }

    ExprPtr primary()
    {
        const Token& t = cur();
        const std::uint32_t begin = t.offset;
        switch (t.kind) {
            case Tok::Number:
            case Tok::String:
            case Tok::BlobLiteral: ++at_; return literal(t.value, begin);
            case Tok::Parameter: {
                ++at_;
                ExprPtr e = makeExpr(ExprKind::Parameter);
                e->param = parameterIndex(t.text);
                e->name = t.text;
                e->begin = begin;
                e->end = prevEnd();
                return e;
            }
            case Tok::Punct:
                if (t.isPunct("("))
                    return parenthesized();
                if (typed_ && t.isPunct("["))
                    return listLiteral();
                if (typed_ && t.isPunct("{"))
                    return structLiteral();
                fail();
            case Tok::End: fail();
            case Tok::Identifier: break;
        }
        if (kPostgresql) {
            if (ExprPtr e = pgPrimary())
                return e;
        }
        if (!t.quoted) {
            if (kMssql) {
                if (ExprPtr e = tsqlPrimary())
                    return e;
            }
            if (t.isKeyword("NULL")) {
                ++at_;
                return literal(Value(), begin);
            }
            if ((t.isKeyword("TRUE") || t.isKeyword("FALSE")) && !peek().isPunct(".") &&
                !peek().isPunct("(")) {
                const bool v = t.isKeyword("TRUE");
                ++at_;
                return literal(Value(std::int64_t(v)), begin);
            }
            if (t.isKeyword("CURRENT_TIME") || t.isKeyword("CURRENT_DATE") ||
                t.isKeyword("CURRENT_TIMESTAMP")) {
                ExprPtr e = makeExpr(ExprKind::Function);
                e->name = toLower(take().text);
                e->begin = begin;
                e->end = prevEnd();
                return e;
            }
            if (t.isKeyword("CAST") && peek().isPunct("("))
                return castExpr();
            if (typed_ && t.isKeyword("TRY_CAST") && peek().isPunct("(")) {
                ExprPtr e = castExpr();
                e->distinct = true;
                return e;
            }
            if (typed_ && t.isKeyword("COLUMNS") && peek().isPunct("("))
                return columnsCall();
            if (typed_ && t.isKeyword("DEFAULT") && (peek().isPunct(",") || peek().isPunct(")") || peek().kind == Tok::End || peek().reserved || peek().isPunct(";") ||
                                                     peek().isKeyword("RETURNING") || peek().isKeyword("WHEN"))) {
                // The default of the column: INSERT ... VALUES (1, DEFAULT) and SET a = DEFAULT.
                ++at_;
                return pgCallOf(":default", begin);
            }
            if (t.isKeyword("CASE"))
                return caseExpr();
            if (t.isKeyword("EXISTS") && peek().isPunct("(")) {
                at_ += 2;
                ExprPtr e = makeExpr(ExprKind::Exists);
                e->begin = begin;
                enter();
                e->select = std::make_unique<SelectStmt>(selectStatement());
                leave();
                expectPunct(")");
                e->end = prevEnd();
                return e;
            }
            if (t.isKeyword("RAISE") && peek().isPunct("("))
                return raiseExpr();
            if (t.reserved && !(typed_ && t.isKeyword("ADD") && peek().isPunct("(")))
                fail();
        }
        ++at_;
        if (cur().isPunct("("))
            return functionCall(t.text, begin);
        ExprPtr e = makeExpr(ExprKind::Column);
        e->name = t.text;
        if (!atMethod() && acceptPunct(".")) {
            e->table = std::move(e->name);
            e->name = name();
            if (!atMethod() && acceptPunct(".")) {
                e->schema = std::move(e->table);
                e->table = std::move(e->name);
                e->name = name();
                if (kMssql && equalsNoCase(e->schema, "dbo"))
                    e->schema.clear();
            }
            // dbo.f(x): a call of a function of the database.
            if (kMssql && cur().isPunct("("))
                return functionCall(e->name, begin);
        }
        e->begin = begin;
        e->end = prevEnd();
        return e;
    }

    /// Typed parse: .f( after an expression.
    bool atMethod() const { return typed_ && cur().isPunct(".") && peek().kind == Tok::Identifier && peek(2).isPunct("("); }

    ExprPtr parenthesized()
    {
        const std::uint32_t begin = cur().offset;
        expectPunct("(");
        if (atSelect()) {
            ExprPtr e = makeExpr(ExprKind::Subquery);
            e->select = std::make_unique<SelectStmt>(selectStatement());
            expectPunct(")");
            e->begin = begin;
            e->end = prevEnd();
            return e;
        }
        ExprPtr first = expr();
        if (acceptPunct(",")) {
            ExprPtr row = makeExpr(ExprKind::RowValue);
            row->list.push_back(std::move(first));
            do
                row->list.push_back(expr());
            while (acceptPunct(","));
            expectPunct(")");
            row->begin = begin;
            row->end = prevEnd();
            settle(*row);
            return row;
        }
        expectPunct(")");
        // Keep the parentheses in the span, so a result column is named
        // "(a+b)" as written.
        first->begin = begin;
        first->end = prevEnd();
        return first;
    }

    std::string typeName()
    {
        // A type name is one or more words, optionally followed by one or two
        // signed numbers in parentheses. Words stop at anything that starts a
        // column constraint.
        if (kMssql)
            return tsqlType().text;
        if (kPostgresql)
            return pgType().text;
        std::string out;
        while (cur().kind == Tok::Identifier || cur().kind == Tok::String) {
            const Token& t = cur();
            if (!t.quoted &&
                (t.isKeyword("CONSTRAINT") || t.isKeyword("PRIMARY") || t.isKeyword("NOT") ||
                 t.isKeyword("NULL") || t.isKeyword("UNIQUE") || t.isKeyword("CHECK") ||
                 t.isKeyword("DEFAULT") || t.isKeyword("COLLATE") || t.isKeyword("REFERENCES") ||
                 t.isKeyword("GENERATED") || t.isKeyword("AS")))
                break;
            if (!out.empty())
                out += ' ';
            out += t.kind == Tok::String ? t.value.text() : t.text;
            ++at_;
        }
        if (!out.empty() && cur().isPunct("(")) {
            const std::uint32_t from = cur().offset;
            int depth = 0;
            do {
                if (cur().isPunct("("))
                    ++depth;
                else if (cur().isPunct(")"))
                    --depth;
                else if (cur().kind == Tok::End)
                    fail();
                ++at_;
            } while (depth > 0);
            out += std::string(text_.substr(from, prevEnd() - from));
        }
        return out;
    }

    ExprPtr castExpr()
    {
        const std::uint32_t begin = cur().offset;
        at_ += 2;  // CAST (
        if (kMssql) {
            ExprPtr x = expr();
            expectKeyword("AS");
            const TsqlType type = tsqlType();
            if (type.base.empty())
                fail();
            expectPunct(")");
            return tsqlConvert(std::move(x), type, begin);
        }
        if (kPostgresql) {
            ExprPtr x = expr();
            expectKeyword("AS");
            const PgType type = pgType();
            if (type.base.empty())
                fail();
            expectPunct(")");
            return pgConvert(std::move(x), type, begin);
        }
        ExprPtr e = makeExpr(ExprKind::Cast);
        e->lhs = expr();
        expectKeyword("AS");
        e->name = typeName();
        expectPunct(")");
        e->begin = begin;
        e->end = prevEnd();
        settle(*e);
        return e;
    }

    ExprPtr caseExpr()
    {
        const std::uint32_t begin = cur().offset;
        ++at_;  // CASE
        ExprPtr e = makeExpr(ExprKind::Case);
        if (!cur().isKeyword("WHEN"))
            e->lhs = expr();
        if (!cur().isKeyword("WHEN"))
            fail();
        while (acceptKeyword("WHEN")) {
            e->list.push_back(expr());
            expectKeyword("THEN");
            e->list.push_back(expr());
        }
        if (acceptKeyword("ELSE"))
            e->rhs = expr();
        expectKeyword("END");
        e->begin = begin;
        e->end = prevEnd();
        settle(*e);
        return e;
    }

    ExprPtr raiseExpr()
    {
        const std::uint32_t begin = cur().offset;
        at_ += 2;  // RAISE (
        ExprPtr e = makeExpr(ExprKind::Raise);
        if (acceptKeyword("IGNORE")) {
            e->op = std::uint8_t(RaiseKind::Ignore);
        } else {
            if (acceptKeyword("ROLLBACK"))
                e->op = std::uint8_t(RaiseKind::Rollback);
            else if (acceptKeyword("ABORT"))
                e->op = std::uint8_t(RaiseKind::Abort);
            else if (acceptKeyword("FAIL"))
                e->op = std::uint8_t(RaiseKind::Fail);
            else
                fail();
            expectPunct(",");
            if (cur().kind != Tok::String)
                fail();
            e->literal = take().value;
        }
        expectPunct(")");
        e->begin = begin;
        e->end = prevEnd();
        return e;
    }

    /// `first`: x of x.f(y), which is f(x, y).
    ExprPtr functionCall(const std::string& fname, std::uint32_t begin, ExprPtr first = nullptr)
    {
        // A Transact-SQL build also has the functions of the database, which the planner finds.
        if (!kStoredFunctions && !typed_ && !knownFunction(fname))
            throw Error(ErrorCode::Unsupported, "no such function: " + fname);
        expectPunct("(");
        // nextval() and setval() write: the statement that calls one needs a write transaction.
        if (kPostgresql && (equalsNoCase(fname, "nextval") || equalsNoCase(fname, "setval")))
            writes_ = true;
        ExprPtr e = makeExpr(ExprKind::Function);
        e->name = fname;
        if (first)
            e->list.push_back(std::move(first));
        if (!(typed_ && peek().isKeyword("COLUMNS")) && acceptPunct("*")) {
            e->star = true;
        } else if (!cur().isPunct(")")) {
            if (acceptKeyword("DISTINCT"))
                e->distinct = true;
            else
                acceptKeyword("ALL");
            // rank(ORDER BY x) has no argument.
            if (!(typed_ && cur().isKeyword("ORDER") && peek().isKeyword("BY")))
                do
                    e->list.push_back(typed_ ? typedArgument() : expr());
                while (acceptPunct(","));
            if (cur().isKeyword("ORDER") && peek().isKeyword("BY")) {
                at_ += 2;
                e->orderBy = orderTerms();
            }
        }
        // IGNORE NULLS is inside or after the parentheses.
        bool ignoreNulls = false;
        const auto nulls = [&] {
            if (typed_ && (cur().isKeyword("IGNORE") || cur().isKeyword("RESPECT")) && peek().isKeyword("NULLS")) {
                ignoreNulls = cur().isKeyword("IGNORE");
                at_ += 2;
            }
        };
        nulls();
        expectPunct(")");
        nulls();
        if (kPostgresql && cur().isKeyword("WITHIN") && peek().isKeyword("GROUP")) {
            // percentile_cont(f) WITHIN GROUP (ORDER BY x [DESC]): pg_percentile_cont(x, f, desc); mode() likewise.
            at_ += 2;
            expectPunct("(");
            expectKeyword("ORDER");
            expectKeyword("BY");
            std::vector<OrderTerm> terms = orderTerms();
            expectPunct(")");
            const std::string lname = toLower(fname);
            if (terms.size() != 1 || !(lname == "percentile_cont" || lname == "percentile_disc" || lname == "mode"))
                throw Error(ErrorCode::Unsupported, "WITHIN GROUP is supported for percentile_cont, percentile_disc and mode");
            if ((lname == "mode") != e->list.empty())
                failWith("function " + lname + " takes " + (lname == "mode" ? "no argument" : "one argument") +
                         " before WITHIN GROUP");
            std::vector<ExprPtr> args;
            args.push_back(std::move(terms[0].expr));
            for (ExprPtr& a : e->list)
                args.push_back(std::move(a));
            args.push_back(literal(Value(std::int64_t(terms[0].desc ? 1 : 0)), begin));
            e->list = std::move(args);
            e->name = "pg_" + lname;
            pgNames_[e.get()] = lname;
        }
        if (kMssql && cur().isKeyword("WITHIN") && peek().isKeyword("GROUP")) {
            at_ += 2;
            expectPunct("(");
            expectKeyword("ORDER");
            expectKeyword("BY");
            e->orderBy = orderTerms();
            expectPunct(")");
        }
        if (cur().isKeyword("FILTER") && peek().isPunct("(")) {
            at_ += 2;
            if (!typed_ || cur().isKeyword("WHERE"))
                expectKeyword("WHERE");
            e->filter = expr();
            expectPunct(")");
        }
        if (cur().isKeyword("OVER")) {
            ++at_;
            e->kind = ExprKind::Window;
            if (cur().isPunct("(")) {
                e->window = std::make_unique<WindowSpec>(windowDefinition());
            } else {
                e->window = std::make_unique<WindowSpec>();
                e->window->base = name();
                e->window->hasFrame = false;
                // A bare name: the whole definition comes from the WINDOW clause.
                e->window->partition.clear();
                e->window->unit = FrameUnit::Range;
                e->literal = Value(std::int64_t(1));  // marks "OVER name" (no parentheses)
            }
            e->window->ignoreNulls = ignoreNulls;
        } else if (ignoreNulls) {
            failWith("IGNORE NULLS needs OVER");
        }
        e->begin = begin;
        e->end = prevEnd();
        if (kPostgresql)
            pgAdjustCall(*e);
        settle(*e);
        return e;
    }

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): the PostgreSQL dialect (SQL_DIALECT=postgresql).
//
// The SQL of PostgreSQL is close to SQLite's, so most of it is the grammar of the other files, with the forms of
// this file where PostgreSQL differs: casts with ::, INTERVAL and typed literals, ILIKE and the regular expression
// operators, ANY and ALL, EXTRACT, POSITION, SUBSTRING and TRIM with words, SERIAL and IDENTITY, DELETE ... USING,
// FETCH FIRST, SET and SHOW, DO blocks, CREATE FUNCTION and CALL.
//
// PL/pgSQL (DO, LANGUAGE plpgsql) becomes the flat list of statements with steps (ScriptStep) that Transact-SQL
// batches use, and the same runner runs it. A variable is a parameter slot of the batch; a bare name that names a
// variable reads it, as PostgreSQL substitutes a variable into a query as a parameter. A record (FOR r IN query,
// SELECT * INTO r) is one slot per field the body names: r.a, r.b.

    struct PgType
    {
        std::string base;  ///< upper case, without the length and the []: INTEGER, CHARACTER VARYING, TIMESTAMPTZ
        std::string text;  ///< as written
        std::int64_t n = -1, scale = -1;
        bool array = false;
        bool rowType = false;  ///< name%ROWTYPE, RECORD
        bool anyType = false;  ///< name%TYPE: a type this parser does not know
    };

    static std::string pgUpper(std::string s)
    {
        for (char& c : s)
            c = c >= 'a' && c <= 'z' ? char(c - 32) : c;
        return s;
    }

    /// A type name: one word (or two: DOUBLE PRECISION, CHARACTER VARYING), its length or precision and scale,
    /// WITH or WITHOUT TIME ZONE, and [] for an array.
    PgType pgType()
    {
        PgType t;
        const Token& first = cur();
        if (first.kind != Tok::Identifier || (!first.quoted && first.reserved && !(typed_ && first.isKeyword("UNION") && peek().isPunct("("))))
            return t;
        const std::uint32_t from = first.offset;
        std::string word = take().text;
        // pg_catalog.int4, public.mytype, table.column%TYPE
        if (cur().isPunct(".") && peek().kind == Tok::Identifier && !(typed_ && first.isKeyword("VARIANT"))) {
            ++at_;
            word = take().text;
        }
        t.base = pgUpper(word);
        if (t.base == "DOUBLE" && acceptKeyword("PRECISION"))
            t.base = "DOUBLE PRECISION";
        else if ((t.base == "CHARACTER" || t.base == "CHAR" || t.base == "BIT") && acceptKeyword("VARYING"))
            t.base += " VARYING";
        if (typed_ && cur().isPunct("(") && pgIs(t.base, {"STRUCT", "ROW", "MAP", "TUPLE", "UNION", "ENUM"})) {
            int depth = 0;  // the text has the types inside
            do {
                if (cur().kind == Tok::End)
                    fail();
                depth += cur().isPunct("(") ? 1 : cur().isPunct(")") ? -1 : 0;
                ++at_;
            } while (depth > 0);
        } else if (cur().isPunct("(") && t.base != "RECORD") {
            ++at_;
            if (cur().kind != Tok::Number)
                fail();
            t.n = take().value.toInteger();
            if (acceptPunct(",")) {
                const bool negative = acceptPunct("-");
                if (cur().kind != Tok::Number)
                    fail();
                t.scale = take().value.toInteger() * (negative ? -1 : 1);
            }
            expectPunct(")");
        }
        if ((t.base == "TIMESTAMP" || t.base == "TIME") && (cur().isKeyword("WITH") || cur().isKeyword("WITHOUT")) &&
            peek().isKeyword("TIME") && peek(2).isKeyword("ZONE")) {
            if (cur().isKeyword("WITH"))
                t.base += "TZ";
            at_ += 3;
        }
        if (t.base == "INTERVAL") {
            // INTERVAL DAY TO SECOND and the like: the fields have no effect.
            while (cur().isKeyword("YEAR") || cur().isKeyword("MONTH") || cur().isKeyword("DAY") || cur().isKeyword("HOUR") ||
                   cur().isKeyword("MINUTE") || cur().isKeyword("SECOND") || cur().isKeyword("TO"))
                ++at_;
        }
        while (cur().isPunct("[")) {
            ++at_;
            if (cur().kind == Tok::Number)
                ++at_;
            expectPunct("]");
            t.array = true;
        }
        if (cur().isKeyword("ARRAY")) {
            ++at_;
            t.array = true;
        }
        if (cur().isPunct("%") && (peek().isKeyword("ROWTYPE") || peek().isKeyword("TYPE"))) {
            ++at_;
            if (take().isKeyword("ROWTYPE"))
                t.rowType = true;
            else
                t.anyType = true;
        }
        if (t.base == "RECORD")
            t.rowType = true;
        t.text = std::string(text_.substr(from, prevEnd() - from));
        return t;
    }

    /// The type that a stored text names (a parameter's, the return type of a function).
    static PgType pgTypeOf(const std::string& text)
    {
        if (text.empty())
            return PgType();
        Parser p(text);
        return p.pgType();
    }

    static bool pgIs(const std::string& b, std::initializer_list<const char*> names)
    {
        for (const char* n : names)
            if (b == n)
                return true;
        return false;
    }

    static int pgIntBits(const std::string& b)
    {
        if (pgIs(b, {"SMALLINT", "INT2", "SMALLSERIAL", "SERIAL2"}))
            return 16;
        if (pgIs(b, {"INT", "INTEGER", "INT4", "SERIAL", "SERIAL4"}))
            return 32;
        if (pgIs(b, {"BIGINT", "INT8", "BIGSERIAL", "SERIAL8", "OID"}))
            return 64;
        return 0;
    }

    static bool pgSerial(const std::string& b)
    {
        return pgIs(b, {"SERIAL", "SERIAL4", "BIGSERIAL", "SERIAL8", "SMALLSERIAL", "SERIAL2"});
    }

    /// The name PostgreSQL gives a column that is a cast of a constant: its type's own name.
    static std::string pgTypeName(const PgType& t)
    {
        const std::string& b = t.base;
        const int bits = pgIntBits(b);
        if (bits)
            return bits == 16 ? "int2" : bits == 32 ? "int4" : "int8";
        if (pgIs(b, {"BOOLEAN", "BOOL"}))
            return "bool";
        if (pgIs(b, {"DOUBLE PRECISION", "FLOAT8", "FLOAT"}))
            return "float8";
        if (pgIs(b, {"REAL", "FLOAT4"}))
            return "float4";
        if (pgIs(b, {"DECIMAL", "DEC"}))
            return "numeric";
        if (pgIs(b, {"CHARACTER VARYING", "CHAR VARYING"}))
            return "varchar";
        if (pgIs(b, {"CHAR", "CHARACTER"}))
            return "bpchar";
        std::string s = b;
        for (char& c : s)
            c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
        return s;
    }

    ExprPtr pgCall(const char* fn, std::uint32_t begin, std::vector<ExprPtr> args)
    {
        ExprPtr e = makeExpr(ExprKind::Function);
        e->name = fn;
        e->begin = begin;
        e->end = prevEnd();
        e->list = std::move(args);
        settle(*e);
        return e;
    }

    template <class... A>
    ExprPtr pgCallOf(const char* fn, std::uint32_t begin, A&&... a)
    {
        std::vector<ExprPtr> args;
        (args.push_back(std::forward<A>(a)), ...);
        return pgCall(fn, begin, std::move(args));
    }

    ExprPtr pgText(std::string s, std::uint32_t begin) { return literal(Value(std::move(s)), begin); }
    ExprPtr pgInt(std::int64_t n, std::uint32_t begin) { return literal(Value(n), begin); }

    /// The value of x as the type t: what CAST, :: and an assignment to a variable of that type give. The engine
    /// has four storage classes, so each type is one of them, and a function gives the form PostgreSQL gives.
    ExprPtr pgConvert(ExprPtr x, const PgType& t, std::uint32_t begin)
    {
        const std::string& b = t.base;
        if (b.empty() || t.anyType || t.rowType)
            return x;
        std::string visible = pgFigureName(*x);
        if (visible.empty() && x->kind == ExprKind::Column)
            visible = x->name;
        if (visible.empty() || visible == "?column?")
            visible = pgTypeName(t);
        ExprPtr out;
        if (typed_) {
            out = makeExpr(ExprKind::Cast);
            out->lhs = std::move(x);
            out->name = t.text;
            settle(*out);
        } else if (t.array) {
            out = pgCallOf("pg_array", begin, std::move(x));
        } else if (const int bits = pgIntBits(b)) {
            out = pgCallOf("pg_cast_int", begin, std::move(x), pgInt(bits, begin));
        } else if (pgIs(b, {"NUMERIC", "DECIMAL", "DEC"})) {
            out = t.scale >= 0 ? pgCallOf("pg_numeric", begin, std::move(x), pgInt(t.scale, begin))
                               : pgCallOf("pg_numeric", begin, std::move(x));
        } else if (pgIs(b, {"MONEY"})) {
            out = pgCallOf("pg_numeric", begin, std::move(x), pgInt(2, begin));
        } else if (pgIs(b, {"REAL", "FLOAT4", "FLOAT8", "FLOAT", "DOUBLE PRECISION"})) {
            out = pgCallOf("pg_cast_float", begin, std::move(x));
        } else if (pgIs(b, {"TEXT", "VARCHAR", "CHAR", "CHARACTER", "CHARACTER VARYING", "CHAR VARYING", "BPCHAR", "NAME",
                            "CITEXT"})) {
            out = pgCallOf("pg_text", begin, std::move(x));
            if (t.n >= 0)
                out = pgCallOf("substr", begin, std::move(out), pgInt(1, begin), pgInt(t.n, begin));
        } else if (pgIs(b, {"BOOLEAN", "BOOL"})) {
            out = pgCallOf("pg_cast_bool", begin, std::move(x));
        } else if (b == "DATE") {
            out = pgCallOf("pg_date", begin, std::move(x));
        } else if (b == "TIMESTAMP" || b == "TIMESTAMPTZ") {
            out = pgCallOf("pg_timestamp", begin, std::move(x), pgInt(b == "TIMESTAMPTZ", begin));
        } else if (b == "TIME" || b == "TIMETZ") {
            out = pgCallOf("pg_time", begin, std::move(x));
        } else if (b == "INTERVAL") {
            out = pgCallOf("pg_interval", begin, std::move(x));
        } else if (b == "UUID") {
            out = pgCallOf("pg_uuid", begin, std::move(x));
        } else if (b == "JSON" || b == "JSONB") {
            out = pgCallOf("pg_json", begin, std::move(x), pgInt(b == "JSONB", begin));
        } else if (b == "BYTEA") {
            out = pgCallOf("pg_bytea", begin, std::move(x));
        } else if (pgIs(b, {"REGCLASS", "REGTYPE", "REGPROC", "REGPROCEDURE", "UNKNOWN", "ANYELEMENT"})) {
            return x;
        } else {
            ExprPtr e = makeExpr(ExprKind::Cast);
            e->lhs = std::move(x);
            e->name = t.text;
            e->begin = begin;
            e->end = prevEnd();
            settle(*e);
            out = std::move(e);
        }
        out->begin = begin;
        out->end = prevEnd();
        pgNames_[out.get()] = visible;
        return out;
    }

    /// The name of a result column with no alias, as PostgreSQL gives it; empty for a column, which keeps its own.
    std::string pgFigureName(const Expr& e) const
    {
        const auto it = pgNames_.find(&e);
        if (it != pgNames_.end())
            return it->second;
        switch (e.kind) {
            case ExprKind::Column: return std::string();
            case ExprKind::Function:
            case ExprKind::Aggregate:
            case ExprKind::Window:
                // An operator that became a call (-> and ->>) has no name.
                return e.name.empty() || !(std::isalpha(static_cast<unsigned char>(e.name[0])) || e.name[0] == '_')
                           ? std::string("?column?")
                           : toLower(e.name);
            case ExprKind::Cast: {
                std::string inner = e.lhs ? pgFigureName(*e.lhs) : std::string();
                if (inner.empty() && e.lhs && e.lhs->kind == ExprKind::Column)
                    inner = e.lhs->name;
                return inner.empty() || inner == "?column?" ? toLower(e.name) : inner;
            }
            case ExprKind::Case: return "case";
            case ExprKind::Exists: return "exists";
            case ExprKind::RowValue: return "row";
            case ExprKind::Subquery:
                if (e.select && e.select->cores.size() == 1 && e.select->cores[0].columns.size() == 1) {
                    const ResultColumn& rc = e.select->cores[0].columns[0];
                    if (!rc.alias.empty())
                        return rc.alias;
                    if (rc.expr && rc.expr->kind == ExprKind::Column)
                        return rc.expr->name;
                    if (rc.expr)
                        return pgFigureName(*rc.expr);
                }
                return "?column?";
            case ExprKind::Literal:
                if (e.literal.type() == Type::Integer && (e.begin < e.end) &&
                    (equalsNoCase(text_.substr(e.begin, e.end - e.begin), "true") ||
                     equalsNoCase(text_.substr(e.begin, e.end - e.begin), "false")))
                    return "bool";
                return "?column?";
            default: return "?column?";
        }
    }

    /// The alias of a result column with no alias: the name PostgreSQL gives it, or empty to keep a column's name.
    std::string pgAlias(const Expr& e) const
    {
        std::string n = pgFigureName(e);
        return n;
    }

    // --------------------------------------------------- expressions ---

    static bool pgIsInterval(const Expr& e)
    {
        return e.kind == ExprKind::Function && (e.name == "pg_interval" || e.name == "pg_interval_add" ||
                                               e.name == "pg_interval_mul" || e.name == "make_interval");
    }

    /// interval * number, number * interval and interval / number scale the interval.
    ExprPtr pgScale(BinaryOp op, ExprPtr l, ExprPtr r)
    {
        const bool li = pgIsInterval(*l), ri = pgIsInterval(*r);
        if (typed_ || op == BinaryOp::Mod || li == ri || (op == BinaryOp::Div && !li))
            return binary(op, std::move(l), std::move(r));
        const std::uint32_t begin = l->begin;
        ExprPtr out = li ? pgCallOf("pg_interval_mul", begin, std::move(l), std::move(r), pgInt(op == BinaryOp::Div, begin))
                         : pgCallOf("pg_interval_mul", begin, std::move(r), std::move(l), pgInt(0, begin));
        out->end = prevEnd();
        pgNames_[out.get()] = "?column?";
        return out;
    }

    static bool pgIsDate(const Expr& e)
    {
        return e.kind == ExprKind::Function && (e.name == "pg_date" || e.name == "current_date" || e.name == "make_date" ||
                                               e.name == "to_date");
    }

    static bool pgIsTemporal(const Expr& e)
    {
        if (e.kind != ExprKind::Function)
            return false;
        static const char* const kNames[] = {"pg_date", "current_date", "make_date", "to_date", "pg_timestamp", "pg_now",
                                             "pg_localtimestamp", "date_trunc", "pg_date_add", "make_timestamp",
                                             "to_timestamp", "clock_timestamp", "statement_timestamp",
                                             "transaction_timestamp", "pg_time", "current_time", "pg_current_time"};
        for (const char* n : kNames)
            if (e.name == n)
                return true;
        return false;
    }

    /// a + b and a - b with dates, timestamps and intervals: timestamp + interval, date + integer, date - date.
    ExprPtr pgArith(BinaryOp op, ExprPtr l, ExprPtr r)
    {
        if (typed_)
            return binary(op, std::move(l), std::move(r));
        const std::uint32_t begin = l->begin;
        const bool li = pgIsInterval(*l), ri = pgIsInterval(*r);
        const auto sign = [&](std::int64_t s) { return pgInt(op == BinaryOp::Sub ? -s : s, begin); };
        ExprPtr out;
        if (ri && !li) {
            out = pgCallOf("pg_date_add", begin, std::move(l), std::move(r), sign(1));
        } else if (li && !ri && op == BinaryOp::Add) {
            out = pgCallOf("pg_date_add", begin, std::move(r), std::move(l), sign(1));
        } else if (li && ri) {
            out = pgCallOf("pg_interval_add", begin, std::move(l), std::move(r), sign(1));
        } else if (op == BinaryOp::Sub && pgIsTemporal(*l) && pgIsTemporal(*r)) {
            out = pgCallOf("pg_date_diff", begin, std::move(l), std::move(r));
        } else if (pgIsDate(*l) && !pgIsTemporal(*r)) {
            out = pgCallOf("pg_date_add", begin, std::move(l), std::move(r), sign(1));
        } else if (op == BinaryOp::Add && pgIsDate(*r) && !pgIsTemporal(*l)) {
            out = pgCallOf("pg_date_add", begin, std::move(r), std::move(l), sign(1));
        } else {
            return binary(op, std::move(l), std::move(r));
        }
        out->end = prevEnd();
        pgNames_[out.get()] = "?column?";
        return out;
    }

    /// ANY ( or SOME ( or ALL ( after a comparison operator.
    bool pgQuantifierAhead() const
    {
        return (cur().isKeyword("ANY") || cur().isKeyword("SOME") || cur().isKeyword("ALL")) && peek().isPunct("(");
    }

    /// x op ANY (subquery | array) and x op ALL (...). = ANY is IN and <> ALL is NOT IN; another operator is an
    /// EXISTS over the rows. An array is a JSON array or a PostgreSQL array text ('{1,2}'): unnest gives its elements.
    ExprPtr pgQuantified(ExprPtr lhs, BinaryOp op)
    {
        ExprPtr x = pgQuantifiedBody(std::move(lhs), op);
        pgNames_[x.get()] = "?column?";
        return x;
    }

    ExprPtr pgQuantifiedBody(ExprPtr lhs, BinaryOp op)
    {
        const std::uint32_t begin = lhs->begin;
        const bool all = cur().isKeyword("ALL");
        at_ += 2;
        if (typed_ && !atSelect()) {
            // list_any(x, list, op) and list_all(x, list, op).
            ExprPtr list = expr();
            expectPunct(")");
            return pgCallOf(all ? "list_all" : "list_any", begin, std::move(lhs), std::move(list), pgInt(std::int64_t(op), begin));
        }
        if ((op == BinaryOp::Eq && !all) || (op == BinaryOp::Ne && all)) {
            const bool negated = all;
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
            if (cur().isKeyword("ARRAY") && peek().isPunct("[")) {
                at_ += 2;
                ExprPtr x = makeExpr(ExprKind::InList);
                x->negated = negated;
                x->begin = begin;
                x->lhs = std::move(lhs);
                if (!cur().isPunct("]")) {
                    do
                        x->list.push_back(expr());
                    while (acceptPunct(","));
                }
                expectPunct("]");
                expectPunct(")");
                x->end = prevEnd();
                settle(*x);
                return x;
            }
            ExprPtr arr = expr();
            expectPunct(")");
            ExprPtr x = makeExpr(ExprKind::InSelect);
            x->negated = negated;
            x->begin = begin;
            x->lhs = std::move(lhs);
            x->select = pgUnnestSelect(std::move(arr), begin);
            x->end = prevEnd();
            settle(*x);
            return x;
        }
        // EXISTS (SELECT 1 FROM (rows) AS pg_q (v) WHERE x op v), and NOT EXISTS (... WHERE NOT (x op v)) for ALL.
        std::unique_ptr<SelectStmt> rows;
        if (atSelect()) {
            enter();
            rows = std::make_unique<SelectStmt>(selectStatement());
            leave();
        } else {
            ExprPtr arr;
            if (cur().isKeyword("ARRAY") && peek().isPunct("["))
                arr = expr();
            else
                arr = expr();
            rows = pgUnnestSelect(std::move(arr), begin);
        }
        expectPunct(")");
        FromItem item;
        if (typed_) {  // the planner knows the columns of a *
            item.columnNames.push_back("pg_v");
        } else {
            if (rows->cores.empty() || rows->cores[0].columns.size() != 1 || rows->cores[0].columns[0].star)
                throw Error(ErrorCode::Unsupported, "ANY and ALL take a subquery of one column");
            rows->cores[0].columns[0].alias = "pg_v";
        }
        item.kind = FromItem::Kind::Subquery;
        item.subquery = std::move(rows);
        item.alias = "pg_q";
        ExprPtr v = makeExpr(ExprKind::Column);
        v->table = "pg_q";
        v->name = "pg_v";
        v->begin = begin;
        v->end = prevEnd();
        ExprPtr test = binary(op, std::move(lhs), std::move(v));
        if (all) {
            ExprPtr n = makeExpr(ExprKind::Unary);
            n->op = std::uint8_t(UnaryOp::Not);
            n->begin = begin;
            n->end = prevEnd();
            n->lhs = std::move(test);
            settle(*n);
            test = std::move(n);
        }
        auto sel = std::make_unique<SelectStmt>();
        SelectCore core;
        core.columns.push_back(column(pgInt(1, begin)));
        core.from.push_back(std::move(item));
        core.where = std::move(test);
        sel->cores.push_back(std::move(core));
        ExprPtr e = makeExpr(ExprKind::Exists);
        e->negated = all;
        e->begin = begin;
        e->end = prevEnd();
        e->select = std::move(sel);
        settle(*e);
        return e;
    }

    /// SELECT unnest FROM unnest(arr): the elements of an array.
    std::unique_ptr<SelectStmt> pgUnnestSelect(ExprPtr arr, std::uint32_t begin)
    {
        auto sel = std::make_unique<SelectStmt>();
        SelectCore core;
        ExprPtr c = makeExpr(ExprKind::Column);
        c->name = "unnest";
        c->begin = begin;
        c->end = prevEnd();
        core.columns.push_back(column(std::move(c)));
        FromItem item;
        item.kind = FromItem::Kind::Function;
        item.name = "unnest";
        item.args.push_back(std::move(arr));
        core.from.push_back(std::move(item));
        sel->cores.push_back(std::move(core));
        return sel;
    }

    /// The operators of PostgreSQL at the level of =: ILIKE, SIMILAR TO, ~ ~* !~ !~*, ~~ and others. True when one was read.
    bool pgEqualityOp(ExprPtr& e)
    {
        const std::uint32_t begin = e->begin;
        const std::size_t mark = at_;
        const bool negated = acceptKeyword("NOT");
        if (acceptKeyword("ILIKE")) {
            // a ILIKE b: lower(a) LIKE lower(b).
            ExprPtr x = makeExpr(ExprKind::Like);
            x->op = std::uint8_t(LikeKind::Like);
            x->negated = negated;
            x->begin = begin;
            x->distinct = typed_;
            x->lhs = typed_ ? std::move(e) : pgCallOf("lower", begin, std::move(e));
            x->rhs = typed_ ? relational() : pgCallOf("lower", begin, relational());
            if (acceptKeyword("ESCAPE"))
                x->extra = bitwise();
            x->end = prevEnd();
            settle(*x);
            e = std::move(x);
            return true;
        }
        if (cur().isKeyword("SIMILAR") && peek().isKeyword("TO")) {
            at_ += 2;
            ExprPtr pattern = relational();
            ExprPtr x = pgCallOf("pg_similar", begin, std::move(e), std::move(pattern));
            if (acceptKeyword("ESCAPE"))
                x->list.push_back(bitwise());
            settle(*x);
            pgNames_[x.get()] = "?column?";
            e = negated ? pgNot(std::move(x)) : std::move(x);
            return true;
        }
        if (!negated && (cur().isPunct("@>") || cur().isPunct("<@") || cur().isPunct("&&"))) {
            // Arrays: a @> b contains, a <@ b is contained by, a && b overlaps.
            const std::string op = take().text;
            ExprPtr rhs = relational();
            if (typed_)
                e = pgCallOf(op.c_str(), begin, std::move(e), std::move(rhs));
            else if (op == "<@")
                e = pgCallOf("pg_array_contains", begin, std::move(rhs), std::move(e));
            else
                e = pgCallOf(op == "@>" ? "pg_array_contains" : "pg_array_overlap", begin, std::move(e), std::move(rhs));
            pgNames_[e.get()] = "?column?";
            return true;
        }
        if (!negated && ((cur().kind == Tok::Parameter && cur().text == "?") || cur().isPunct("?|") || cur().isPunct("?&"))) {
            // jsonb ? key, ?| keys (any), ?& keys (all).
            const std::string op = take().text;
            ExprPtr rhs = relational();
            e = pgCallOf(op == "?" ? "pg_jsonb_exists" : op == "?|" ? "pg_jsonb_exists_any" : "pg_jsonb_exists_all", begin,
                         std::move(e), std::move(rhs));
            pgNames_[e.get()] = "?column?";
            return true;
        }
        // a ~~ b is a LIKE b; with a star, ILIKE. Typed parse: a ~~~ b is a GLOB b.
        const std::string_view like = cur().kind == Tok::Punct ? std::string_view(cur().text) : std::string_view();
        if (!negated && typed_ && (like == "~~" || like == "!~~" || like == "~~*" || like == "!~~*" || like == "~~~")) {
            ExprPtr x = makeExpr(ExprKind::Like);
            x->op = std::uint8_t(like == "~~~" ? LikeKind::Glob : LikeKind::Like);
            x->negated = like[0] == '!';
            x->distinct = like.back() == '*';
            x->begin = begin;
            ++at_;
            x->lhs = std::move(e);
            x->rhs = relational();
            if (acceptKeyword("ESCAPE"))
                x->extra = bitwise();
            x->end = prevEnd();
            settle(*x);
            e = std::move(x);
            return true;
        }
        if (!negated && (cur().isPunct("~") || cur().isPunct("~*") || cur().isPunct("!~") || cur().isPunct("!~*"))) {
            const std::string op = take().text;
            const bool icase = op.back() == '*';
            ExprPtr x = pgCallOf("pg_regex", begin, std::move(e), relational(), pgInt(icase, begin));
            pgNames_[x.get()] = "?column?";
            e = op[0] == '!' ? pgNot(std::move(x)) : std::move(x);
            return true;
        }
        at_ = mark;
        return false;
    }

    ExprPtr pgNot(ExprPtr x)
    {
        ExprPtr n = makeExpr(ExprKind::Unary);
        n->op = std::uint8_t(UnaryOp::Not);
        n->begin = x->begin;
        n->end = prevEnd();
        n->lhs = std::move(x);
        settle(*n);
        return n;
    }

    /// x::type and x[i] after a primary expression. Typed parse: x[a:b], and x.f(y).
    ExprPtr pgPostfix(ExprPtr e)
    {
        for (;;) {
            if (acceptPunct("::")) {
                const PgType t = pgType();
                if (t.base.empty())
                    fail();
                const std::uint32_t begin = e->begin;
                e = pgConvert(std::move(e), t, begin);
            } else if (typed_ && cur().isKeyword("AT") && peek().isKeyword("TIME") && peek(2).isKeyword("ZONE")) {
                at_ += 3;
                const std::uint32_t begin = e->begin;
                ExprPtr zone = primary();
                e = pgCallOf("timezone", begin, std::move(zone), std::move(e));
            } else if (cur().isPunct("[")) {
                ++at_;
                if (typed_) {
                    const std::uint32_t begin = e->begin;
                    // x[from:to] and x[from:to:step]. A bound can be absent; before a step, `-` stands for an absent end.
                    const auto bound = [&](const char* after) { return cur().isPunct(after) ? literal(Value(), cur().offset) : expr(); };
                    ExprPtr from = bound(":");
                    if (acceptPunct(":")) {
                        if (cur().isPunct("-") && peek().isPunct(":"))
                            ++at_;
                        ExprPtr to = bound(cur().isPunct(":") ? ":" : "]");
                        if (acceptPunct(":"))
                            e = pgCallOf("array_slice", begin, std::move(e), std::move(from), std::move(to), expr());
                        else
                            e = pgCallOf("array_slice", begin, std::move(e), std::move(from), std::move(to));
                    } else {
                        e = pgCallOf("array_extract", begin, std::move(e), std::move(from));
                    }
                    expectPunct("]");
                    e->end = prevEnd();
                    continue;
                }
                ExprPtr index = expr();
                if (acceptPunct(":"))
                    throw Error(ErrorCode::Unsupported, "array slices are not supported");
                expectPunct("]");
                const std::uint32_t begin = e->begin;
                std::string visible = pgFigureName(*e);
                if (visible.empty() && e->kind == ExprKind::Column)
                    visible = e->name;
                e = pgCallOf("pg_array_get", begin, std::move(e), std::move(index));
                pgNames_[e.get()] = visible.empty() ? "?column?" : visible;
            } else if (typed_ && cur().isPunct(".") && peek().kind == Tok::Identifier && !peek(2).isPunct("(")) {
                ++at_;  // the field of a struct
                const std::uint32_t begin = e->begin;
                ExprPtr field = literal(Value(cur().text), cur().offset);
                ++at_;
                e = pgCallOf("struct_extract", begin, std::move(e), std::move(field));
            } else if (atMethod()) {
                ++at_;
                const std::string f = take().text;
                const std::uint32_t begin = e->begin;
                e = functionCall(f, begin, std::move(e));
            } else {
                return e;
            }
        }
    }

    // ---- typed parse: lists, structs and maps ----

    /// name := value and name => value: a call of := with the name and the value.
    ExprPtr typedArgument()
    {
        if (cur().isPunct("*") && peek().isKeyword("COLUMNS") && peek(2).isPunct("(")) {  // f(*COLUMNS(...)): an argument for each column
            ++at_;
            ExprPtr c = columnsCall();
            c->distinct = true;
            return c;
        }
        if (cur().kind != Tok::Identifier || !(peek().isPunct(":=") || peek().isPunct("=>")))
            return expr();
        const std::uint32_t begin = cur().offset;
        ExprPtr key = literal(Value(cur().text), begin);
        at_ += 2;
        return pgCallOf(":=", begin, std::move(key), expr());
    }

    /// [a, b]: list_value(a, b). [f(x) FOR x IN list IF condition]: list_transform(list_filter(list, ...), ...).
    ExprPtr listLiteral()
    {
        const std::uint32_t begin = cur().offset;
        expectPunct("[");
        std::vector<ExprPtr> items;
        while (!cur().isPunct("]")) {
            items.push_back(expr());
            if (items.size() == 1 && acceptKeyword("FOR")) {
                std::vector<std::string> names;
                do
                    names.push_back(name());
                while (acceptPunct(","));
                expectKeyword("IN");
                ExprPtr list = relational();
                if (acceptKeyword("IF"))
                    list = pgCallOf("list_filter", begin, std::move(list), lambdaOf(names, expr(), begin));
                expectPunct("]");
                return pgCallOf("list_transform", begin, std::move(list), lambdaOf(names, std::move(items[0]), begin));
            }
            if (!acceptPunct(","))
                break;
        }
        expectPunct("]");
        return pgCall("list_value", begin, std::move(items));
    }

    /// {'a': 1, b: 2}: struct_pack(a := 1, b := 2).
    ExprPtr structLiteral()
    {
        const std::uint32_t begin = cur().offset;
        expectPunct("{");
        std::vector<ExprPtr> fields;
        while (!cur().isPunct("}")) {
            if (cur().kind != Tok::Identifier && cur().kind != Tok::String)
                fail();
            const std::uint32_t at = cur().offset;
            const bool text = cur().kind == Tok::String;
            const Token& t = take();
            ExprPtr key = literal(text ? t.value : Value(t.text), at);
            expectPunct(":");
            fields.push_back(pgCallOf(":=", at, std::move(key), expr()));
            if (!acceptPunct(","))
                break;
        }
        expectPunct("}");
        return pgCall("struct_pack", begin, std::move(fields));
    }

    /// MAP {k: v}: map(list_value(k), list_value(v)).
    ExprPtr mapLiteral()
    {
        const std::uint32_t begin = cur().offset;
        at_ += 2;
        std::vector<ExprPtr> keys, values;
        while (!cur().isPunct("}")) {
            keys.push_back(expr());
            expectPunct(":");
            values.push_back(expr());
            if (!acceptPunct(","))
                break;
        }
        expectPunct("}");
        ExprPtr k = pgCall("list_value", begin, std::move(keys));
        return pgCallOf("map", begin, std::move(k), pgCall("list_value", begin, std::move(values)));
    }

    /// Names and a colon come after this word.
    bool atLambda() const
    {
        std::size_t i = 1;
        while (peek(i).kind == Tok::Identifier && peek(i + 1).isPunct(","))
            i += 2;
        return peek(i).kind == Tok::Identifier && peek(i + 1).isPunct(":");
    }

    /// LAMBDA x, i: body.
    ExprPtr lambda()
    {
        const std::uint32_t begin = cur().offset;
        ++at_;
        std::vector<std::string> names;
        do
            names.push_back(name());
        while (acceptPunct(","));
        expectPunct(":");
        return lambdaOf(names, expr(), begin);
    }

    /// A call of lambda with the parameters, which are columns, and the body.
    ExprPtr lambdaOf(const std::vector<std::string>& names, ExprPtr body, std::uint32_t begin)
    {
        std::vector<ExprPtr> parts;
        for (const std::string& n : names) {
            parts.push_back(makeExpr(ExprKind::Column));
            parts.back()->name = n;
        }
        parts.push_back(std::move(body));
        return pgCall("lambda", begin, std::move(parts));
    }

    ExprPtr pgNamed(ExprPtr e, std::string visible)
    {
        pgNames_[e.get()] = std::move(visible);
        return e;
    }

    /// The forms of PostgreSQL that start a primary expression, and the variables of a PL/pgSQL body; null when the
    /// token starts none of them.
    ExprPtr pgPrimary()
    {
        if (!plScopes_.empty()) {
            if (ExprPtr v = plVariable())
                return v;
        }
        const Token& t = cur();
        if (t.quoted)
            return nullptr;
        const std::uint32_t begin = t.offset;
        const bool call = peek().isPunct("(");
        if (call && peek(2).kind == Tok::Number && peek(3).isPunct(")") &&
            (t.isKeyword("CURRENT_TIMESTAMP") || t.isKeyword("LOCALTIMESTAMP") || t.isKeyword("CURRENT_TIME") ||
             t.isKeyword("LOCALTIME"))) {
            // CURRENT_TIMESTAMP(p): p digits of the seconds' fraction; 0 cuts the fraction off.
            const std::string word = toLower(t.text);
            const std::int64_t precision = peek(2).value.toInteger();
            at_ += 4;
            const char* fn = word == "current_timestamp" ? "pg_now"
                             : word == "localtimestamp"  ? "pg_localtimestamp"
                             : word == "current_time"    ? "pg_current_time"
                                                         : "pg_localtime";
            ExprPtr now = pgCall(fn, begin, {});
            if (precision == 0 && (word == "current_timestamp" || word == "localtimestamp")) {
                std::vector<ExprPtr> args;
                args.push_back(literal(Value("second"), begin));
                args.push_back(std::move(now));
                now = pgCall("date_trunc", begin, std::move(args));
            }
            return pgNamed(std::move(now), word);
        }
        if (call && t.isKeyword("ARRAY") && (peek(2).isKeyword("SELECT") || peek(2).isKeyword("WITH") ||
                                            peek(2).isKeyword("VALUES"))) {
            // ARRAY(SELECT x ...): (SELECT json_group_array(a) FROM (SELECT x AS a ...)), in the order of the rows.
            at_ += 2;
            enter();
            auto inner = std::make_unique<SelectStmt>(selectStatement());
            leave();
            expectPunct(")");
            if (inner->cores.empty() || !inner->cores[0].values.empty() || inner->cores[0].columns.size() != 1 ||
                inner->cores[0].columns[0].star)
                failWith("subquery must return only one column");
            inner->cores[0].columns[0].alias = "?a";
            auto outer = std::make_unique<SelectStmt>();
            SelectCore core;
            ExprPtr column = makeExpr(ExprKind::Column);
            column->name = "?a";
            column->begin = begin;
            column->end = prevEnd();
            std::vector<ExprPtr> args;
            args.push_back(std::move(column));
            ExprPtr list = pgCall(typed_ ? "list" : "json_group_array", begin, std::move(args));
            if (typed_)
                list = pgCallOf("coalesce", begin, std::move(list), pgCall("list_value", begin, {}));
            core.columns.push_back(this->column(std::move(list)));
            FromItem from;
            from.kind = FromItem::Kind::Subquery;
            from.subquery = std::move(inner);
            from.alias = "?arr";
            core.from.push_back(std::move(from));
            outer->cores.push_back(std::move(core));
            ExprPtr sub = makeExpr(ExprKind::Subquery);
            sub->select = std::move(outer);
            sub->begin = begin;
            sub->end = prevEnd();
            settle(*sub);
            return pgNamed(std::move(sub), "array");
        }
        if (!call && !peek().isPunct(".") && !peek().isPunct("::")) {
            static const char* const kWords[][2] = {
                {"CURRENT_TIMESTAMP", "pg_now"},   {"LOCALTIMESTAMP", "pg_localtimestamp"}, {"CURRENT_TIME", "pg_current_time"},
                {"LOCALTIME", "pg_localtime"},     {"CURRENT_USER", "pg_user"},             {"SESSION_USER", "pg_user"},
                {"USER", "pg_user"},               {"CURRENT_ROLE", "pg_user"},             {"CURRENT_CATALOG", "current_database"},
                {"CURRENT_SCHEMA", "current_schema"}};
            for (const auto& w : kWords) {
                if (t.isKeyword(w[0]) && !(t.isKeyword("USER") && peek().kind == Tok::Identifier)) {
                    ++at_;
                    return pgNamed(pgCall(w[1], begin, {}), toLower(w[0]));
                }
            }
        }
        if (typed_ && t.isKeyword("MAP") && peek().isPunct("{"))
            return mapLiteral();
        if (typed_ && t.isKeyword("LAMBDA") && atLambda())
            return lambda();
        if (typed_ && t.isKeyword("ARRAY") && peek().isPunct("[")) {
            ++at_;
            return listLiteral();
        }
        // ARRAY[a, b]: an array, which is a JSON array here.
        if (t.isKeyword("ARRAY") && peek().isPunct("[")) {
            at_ += 2;
            std::vector<ExprPtr> items;
            if (!cur().isPunct("]")) {
                do
                    items.push_back(expr());
                while (acceptPunct(","));
            }
            expectPunct("]");
            return pgNamed(pgCall("json_array", begin, std::move(items)), "array");
        }
        // Typed parse, INTERVAL 5 DAY and INTERVAL (x) DAY: to_days(x).
        if (typed_ && t.isKeyword("INTERVAL") && (peek().kind == Tok::Number || peek().isPunct("(") || peek().isPunct("-"))) {
            ++at_;
            const bool negative = acceptPunct("-");
            if (negative && cur().kind != Tok::Number)
                fail();
            ExprPtr n = primary();
            if (negative)
                n = literal(Value(-n->literal.toInteger()), begin);
            std::string unit = cur().kind == Tok::Identifier ? toLower(take().text) : std::string();
            if (!unit.empty() && unit.back() != 's')
                unit += 's';
            if (!pgIs(unit, {"years", "quarters", "months", "weeks", "days", "hours", "minutes", "seconds", "milliseconds", "microseconds"}))
                fail();
            return pgCallOf(("to_" + unit).c_str(), begin, std::move(n));
        }
        // A typed literal: DATE '2024-01-01', TIMESTAMP '...', INTERVAL '1 day', JSONB '{}'.
        if (!call && !t.reserved && pgTypedLiteralAhead()) {
            const PgType type = pgType();
            ExprPtr value = literal(take().value, begin);
            // INTERVAL '2' DAY: the field after the text.
            if (type.base == "INTERVAL" && (cur().isKeyword("YEAR") || cur().isKeyword("MONTH") || cur().isKeyword("DAY") ||
                                            cur().isKeyword("HOUR") || cur().isKeyword("MINUTE") || cur().isKeyword("SECOND"))) {
                const std::string unit = toLower(take().text);
                value = literal(Value(value->literal.toText() + " " + unit), begin);
            }
            return pgConvert(std::move(value), type, begin);
        }
        if (!call)
            return nullptr;
        if (t.isKeyword("EXTRACT")) {
            at_ += 2;
            const std::uint32_t at = cur().offset;
            std::string field;
            if (cur().kind == Tok::String)
                field = take().value.toText();
            else if (cur().kind == Tok::Identifier)
                field = take().text;
            else
                fail();
            expectKeyword("FROM");
            ExprPtr x = expr();
            expectPunct(")");
            return pgNamed(pgCallOf("pg_extract", begin, pgText(toLower(field), at), std::move(x)), "extract");
        }
        if (t.isKeyword("POSITION")) {
            at_ += 2;
            ExprPtr needle = bitwise();
            expectKeyword("IN");
            ExprPtr hay = expr();
            expectPunct(")");
            return pgNamed(pgCallOf("instr", begin, std::move(hay), std::move(needle)), "position");
        }
        if (t.isKeyword("SUBSTRING")) {
            at_ += 2;
            ExprPtr x = expr();
            ExprPtr from, count;
            if (acceptKeyword("FROM")) {
                from = expr();
                if (acceptKeyword("FOR"))
                    count = expr();
            } else if (acceptKeyword("FOR")) {
                from = pgInt(1, begin);
                count = expr();
            } else if (acceptPunct(",")) {
                from = expr();
                if (acceptPunct(","))
                    count = expr();
            } else {
                fail();
            }
            expectPunct(")");
            // substring(text FROM 'pattern'): the part that the regular expression finds.
            if (!count && from->kind == ExprKind::Literal && from->literal.type() == Type::Text)
                return pgNamed(pgCallOf("pg_regex_substr", begin, std::move(x), std::move(from)), "substring");
            if (count)
                return pgNamed(pgCallOf("pg_substr", begin, std::move(x), std::move(from), std::move(count)), "substring");
            return pgNamed(pgCallOf("pg_substr", begin, std::move(x), std::move(from)), "substring");
        }
        if (t.isKeyword("TRIM")) {
            at_ += 2;
            const char* fn = "trim";
            const char* visible = "btrim";
            if (acceptKeyword("LEADING")) {
                fn = "ltrim";
                visible = "ltrim";
            } else if (acceptKeyword("TRAILING")) {
                fn = "rtrim";
                visible = "rtrim";
            } else {
                acceptKeyword("BOTH");
            }
            ExprPtr x, chars;
            if (acceptKeyword("FROM")) {
                x = expr();
            } else {
                ExprPtr first = expr();
                if (acceptKeyword("FROM")) {
                    chars = std::move(first);
                    x = expr();
                } else if (acceptPunct(",")) {
                    x = std::move(first);
                    chars = expr();
                } else {
                    x = std::move(first);
                }
            }
            expectPunct(")");
            if (chars)
                return pgNamed(pgCallOf(fn, begin, std::move(x), std::move(chars)), visible);
            return pgNamed(pgCallOf(fn, begin, std::move(x)), visible);
        }
        if (t.isKeyword("OVERLAY")) {
            at_ += 2;
            ExprPtr x = expr();
            expectKeyword("PLACING");
            ExprPtr with = expr();
            expectKeyword("FROM");
            ExprPtr from = expr();
            ExprPtr count;
            if (acceptKeyword("FOR"))
                count = expr();
            expectPunct(")");
            if (count)
                return pgNamed(pgCallOf("pg_overlay", begin, std::move(x), std::move(with), std::move(from), std::move(count)),
                               "overlay");
            return pgNamed(pgCallOf("pg_overlay", begin, std::move(x), std::move(with), std::move(from)), "overlay");
        }
        if (t.isKeyword("ROW") && !peek(2).isPunct(")")) {
            ++at_;
            ExprPtr x = parenthesized();
            if (!typed_ || x->kind == ExprKind::RowValue)
                return x;
            ExprPtr row = makeExpr(ExprKind::RowValue);  // ROW(x) has one value
            row->begin = begin;
            row->end = x->end;
            row->list.push_back(std::move(x));
            return row;
        }
        return nullptr;
    }

    /// A type name and then a string: DATE '...', TIMESTAMP WITH TIME ZONE '...', DOUBLE PRECISION '1.5'.
    bool pgTypedLiteralAhead() const
    {
        const Token& t = cur();
        static const char* const kTypes[] = {"DATE", "TIMESTAMP", "TIMESTAMPTZ", "TIME", "TIMETZ", "INTERVAL", "JSON", "JSONB",
                                             "UUID", "BOOLEAN", "BOOL", "NUMERIC", "DECIMAL", "INTEGER", "INT", "INT4", "INT8",
                                             "INT2", "BIGINT", "SMALLINT", "REAL", "FLOAT4", "FLOAT8", "TEXT", "VARCHAR",
                                             "BYTEA", "DOUBLE", "CHAR", "CHARACTER"};
        bool known = false;
        for (const char* k : kTypes)
            known = known || t.isKeyword(k);
        if (typed_)
            for (const char* k : {"TIMESTAMP_S", "TIMESTAMP_MS", "TIMESTAMP_US", "TIMESTAMP_NS", "TIMESTAMPTZ_NS", "TIME_NS", "BIT", "GEOMETRY"})
                known = known || t.isKeyword(k);
        if (!known)
            return false;
        std::size_t k = 1;
        if (peek().isKeyword("PRECISION") || peek().isKeyword("VARYING"))
            ++k;
        if (peek(k).isPunct("(")) {
            if (peek(k + 1).kind != Tok::Number)
                return false;
            k += 2;
            if (peek(k).isPunct(",")) {
                k += 2;
            }
            if (!peek(k).isPunct(")"))
                return false;
            ++k;
        }
        if ((peek(k).isKeyword("WITH") || peek(k).isKeyword("WITHOUT")) && peek(k + 1).isKeyword("TIME") &&
            peek(k + 2).isKeyword("ZONE"))
            k += 3;
        return peek(k).kind == Tok::String;
    }

    // ------------------------------------------------------ grouping sets ---

    /// What GROUP BY ROLLUP, CUBE or GROUPING SETS read: how many grouping sets, and for the one being read, the
    /// expressions it groups and those it leaves out (by their text).
    struct PgGrouping
    {
        std::size_t sets = 0;
        std::vector<std::string> grouped, ungrouped;
    };

    std::string pgSpanKey(const Expr& e) const
    {
        std::string out;
        if (e.end <= e.begin || e.end > text_.size())
            return out;
        for (const char c : text_.substr(e.begin, e.end - e.begin)) {
            if (std::isspace(static_cast<unsigned char>(c)))
                continue;
            out += char(std::tolower(static_cast<unsigned char>(c)));
        }
        // (a) is a.
        while (out.size() >= 2 && out.front() == '(' && out.back() == ')') {
            int depth = 0;
            bool whole = true;
            for (std::size_t i = 0; i < out.size() && whole; ++i) {
                depth += out[i] == '(' ? 1 : out[i] == ')' ? -1 : 0;
                whole = depth > 0 || i + 1 == out.size();
            }
            if (!whole)
                break;
            out = out.substr(1, out.size() - 2);
        }
        return out;
    }

    using PgSets = std::vector<std::vector<std::size_t>>;  ///< grouping sets, as indexes into the expressions

    /// An item of ROLLUP or CUBE: an expression, (a, b) or ().
    std::vector<std::size_t> pgGroupingItem(std::vector<ExprPtr>& all)
    {
        std::vector<std::size_t> out;
        if (cur().isPunct("(") && peek().isPunct(")")) {
            at_ += 2;
            return out;
        }
        ExprPtr e = expr();
        if (e->kind == ExprKind::RowValue) {
            for (ExprPtr& x : e->list) {
                out.push_back(all.size());
                all.push_back(std::move(x));
            }
        } else {
            out.push_back(all.size());
            all.push_back(std::move(e));
        }
        return out;
    }

    /// An element of GROUP BY or GROUPING SETS: its grouping sets. `special` tells whether it was ROLLUP, CUBE,
    /// GROUPING SETS or ().
    PgSets pgGroupingElement(std::vector<ExprPtr>& all, bool& special)
    {
        PgSets sets;
        if ((cur().isKeyword("ROLLUP") || cur().isKeyword("CUBE")) && peek().isPunct("(")) {
            special = true;
            const bool cube = cur().isKeyword("CUBE");
            at_ += 2;
            std::vector<std::vector<std::size_t>> items;
            do
                items.push_back(pgGroupingItem(all));
            while (acceptPunct(","));
            expectPunct(")");
            if (cube) {
                if (items.size() > 12)
                    failWith("CUBE is limited to 12 elements");
                for (std::size_t mask = (std::size_t(1) << items.size()); mask-- > 0;) {
                    std::vector<std::size_t> set;
                    for (std::size_t i = 0; i < items.size(); ++i)
                        if (mask & (std::size_t(1) << (items.size() - 1 - i)))
                            set.insert(set.end(), items[i].begin(), items[i].end());
                    sets.push_back(std::move(set));
                }
            } else {
                for (std::size_t n = items.size() + 1; n-- > 0;) {
                    std::vector<std::size_t> set;
                    for (std::size_t i = 0; i < n; ++i)
                        set.insert(set.end(), items[i].begin(), items[i].end());
                    sets.push_back(std::move(set));
                }
            }
            return sets;
        }
        if (cur().isKeyword("GROUPING") && peek().isKeyword("SETS")) {
            special = true;
            at_ += 2;
            expectPunct("(");
            do {
                bool inner = false;
                for (auto& set : pgGroupingElement(all, inner))
                    sets.push_back(std::move(set));
            } while (acceptPunct(","));
            expectPunct(")");
            return sets;
        }
        if (cur().isPunct("(") && peek().isPunct(")")) {
            at_ += 2;
            special = true;
            sets.emplace_back();
            return sets;
        }
        sets.push_back(pgGroupingItem(all));
        return sets;
    }

    /// GROUP BY of PostgreSQL. Plain expressions group as ever; with ROLLUP, CUBE or GROUPING SETS the grouping sets
    /// are the product of the elements, and the read for set `pass` groups by that set.
    void pgGroupBy(SelectCore& core, int pass, PgGrouping& g)
    {
        if (typed_ && cur().isKeyword("ALL")) {
            ++at_;
            core.groupByAll = true;
            return;
        }
        std::vector<ExprPtr> all;
        PgSets sets(1);
        bool special = false;
        do {
            PgSets element = pgGroupingElement(all, special);
            PgSets product;
            for (const auto& a : sets) {
                for (const auto& b : element) {
                    std::vector<std::size_t> set = a;
                    set.insert(set.end(), b.begin(), b.end());
                    product.push_back(std::move(set));
                }
            }
            sets = std::move(product);
            if (sets.size() > 4096)
                failWith("too many grouping sets");
        } while (acceptPunct(","));
        if (!special) {
            core.groupBy = std::move(all);
            return;
        }
        if (typed_) {
            core.groupBy = std::move(all);
            core.groupingSets = std::move(sets);
            return;
        }
        g.sets = sets.size();
        if (pass < 0 || std::size_t(pass) >= sets.size())
            return;
        std::vector<bool> in(all.size(), false);
        for (const std::size_t i : sets[std::size_t(pass)])
            in[i] = true;
        for (std::size_t i = 0; i < all.size(); ++i)
            if (in[i])
                g.grouped.push_back(pgSpanKey(*all[i]));
        for (std::size_t i = 0; i < all.size(); ++i) {
            const std::string key = pgSpanKey(*all[i]);
            if (!in[i] && std::find(g.grouped.begin(), g.grouped.end(), key) == g.grouped.end())
                g.ungrouped.push_back(key);
        }
        std::vector<std::string> taken;
        for (std::size_t i = 0; i < all.size(); ++i) {
            const std::string key = pgSpanKey(*all[i]);
            if (in[i] && std::find(taken.begin(), taken.end(), key) == taken.end()) {
                taken.push_back(key);
                core.groupBy.push_back(std::move(all[i]));
            }
        }
    }

    /// The core of one grouping set: an expression it does not group is NULL outside aggregates, and GROUPING(a, b)
    /// is the bits of the arguments that it does not group.
    void pgApplyGroupingSet(SelectCore& core, const PgGrouping& g)
    {
        std::function<void(ExprPtr&)> walk = [&](ExprPtr& e) {
            if (!e)
                return;
            if (e->kind == ExprKind::Function && equalsNoCase(e->name, "grouping")) {
                std::int64_t mask = 0;
                for (const ExprPtr& a : e->list) {
                    const std::string key = pgSpanKey(*a);
                    mask = (mask << 1) | (std::find(g.grouped.begin(), g.grouped.end(), key) == g.grouped.end() ? 1 : 0);
                }
                const std::uint32_t b = e->begin, en = e->end;
                e = literal(Value(mask), b);
                e->end = en;
                return;
            }
            if (!g.ungrouped.empty() && std::find(g.ungrouped.begin(), g.ungrouped.end(), pgSpanKey(*e)) != g.ungrouped.end()) {
                const std::uint32_t b = e->begin, en = e->end;
                e = makeExpr(ExprKind::Literal);
                e->begin = b;
                e->end = en;
                return;
            }
            if (e->kind == ExprKind::Window || e->kind == ExprKind::Subquery || e->kind == ExprKind::Exists ||
                e->kind == ExprKind::InSelect || pgAggregateCall(*e))
                return;
            walk(e->lhs);
            walk(e->rhs);
            walk(e->extra);
            for (ExprPtr& x : e->list)
                walk(x);
        };
        for (ResultColumn& rc : core.columns) {
            if (rc.star || !rc.expr)
                continue;
            if (rc.alias.empty()) {
                std::string visible = pgFigureName(*rc.expr);
                if (visible.empty() && rc.expr->kind == ExprKind::Column)
                    visible = rc.expr->name;
                rc.alias = visible;
            }
            walk(rc.expr);
        }
        walk(core.having);
    }

    /// A call of an aggregate, as far as the parser can tell.
    static bool pgAggregateCall(const Expr& e)
    {
        if (e.kind != ExprKind::Function)
            return false;
        if (e.star || e.distinct || e.filter || !e.orderBy.empty())
            return true;
        static const char* const kNames[] = {"count", "sum", "avg", "total", "group_concat", "string_agg",
                                             "json_group_array", "json_group_object", "stddev_samp", "stddev_pop",
                                             "var_samp", "var_pop", "pg_percentile_cont", "pg_percentile_disc",
                                             "pg_mode"};
        for (const char* n : kNames)
            if (equalsNoCase(e.name, n))
                return true;
        return (equalsNoCase(e.name, "min") || equalsNoCase(e.name, "max")) && e.list.size() == 1;
    }

    /// SELECT generate_series(1, 3), SELECT unnest(a) FROM t: a function that returns rows, in the select list,
    /// gives a row for each of its rows. It becomes a function in FROM, after the items there (which its arguments
    /// may read), and the column reads its value.
    void pgSetReturningColumns(SelectCore& core)
    {
        static const char* const kSets[] = {"generate_series",          "unnest",
                                            "regexp_matches",           "regexp_split_to_table",
                                            "json_array_elements",      "jsonb_array_elements",
                                            "json_array_elements_text", "jsonb_array_elements_text",
                                            "json_object_keys",         "jsonb_object_keys"};
        static const char* const kAggregates[] = {"count", "sum", "avg", "min", "max", "json_group_array",
                                                  "json_group_object", "string_agg", "group_concat", "total"};
        ResultColumn* found = nullptr;
        for (ResultColumn& rc : core.columns) {
            if (rc.star || !rc.expr || rc.expr->kind != ExprKind::Function)
                continue;
            bool set = false;
            for (const char* n : kSets)
                set = set || equalsNoCase(rc.expr->name, n);
            if (!set)
                continue;
            if (found)
                throw Error(ErrorCode::Unsupported, "more than one set-returning function in a select list is not supported");
            found = &rc;
        }
        if (!found)
            return;
        // An aggregate anywhere in the select list: PostgreSQL expands the rows after it, which a join cannot do.
        std::function<bool(const Expr*)> hasAggregate = [&](const Expr* x) {
            if (!x)
                return false;
            if (x->kind == ExprKind::Window || x->kind == ExprKind::Subquery || x->kind == ExprKind::Exists)
                return x->kind == ExprKind::Window;
            if (x->kind == ExprKind::Function) {
                if (x->star || x->distinct || !x->orderBy.empty() || x->filter)
                    return true;
                for (const char* n : kAggregates) {
                    // min(a, b) and max(a, b) of several values are scalars.
                    const bool scalarForm = (equalsNoCase(n, "min") || equalsNoCase(n, "max")) && x->list.size() != 1;
                    if (equalsNoCase(x->name, n) && !scalarForm)
                        return true;
                }
            }
            if (hasAggregate(x->lhs.get()) || hasAggregate(x->rhs.get()) || hasAggregate(x->extra.get()))
                return true;
            for (const ExprPtr& a : x->list)
                if (hasAggregate(a.get()))
                    return true;
            return false;
        };
        bool aggregate = !core.groupBy.empty() || core.having || !core.windows.empty();
        for (const ResultColumn& rc : core.columns)
            aggregate = aggregate || hasAggregate(rc.expr.get());
        if (aggregate)
            throw Error(ErrorCode::Unsupported, "a set-returning function in the select list of an aggregate query is not supported");
        Expr& call = *found->expr;
        const std::string alias = "?srf" + std::to_string(call.begin);
        if (found->alias.empty())
            found->alias = pgFigureName(call);
        FromItem item;
        item.kind = FromItem::Kind::Function;
        item.name = toLower(call.name);
        item.args = std::move(call.list);
        item.alias = alias;
        item.aliasNamesColumn = true;
        item.join = JoinType::Inner;
        ExprPtr column = makeExpr(ExprKind::Column);
        column->table = alias;
        column->name = alias;
        column->begin = call.begin;
        column->end = call.end;
        found->expr = std::move(column);
        core.from.push_back(std::move(item));
    }

    /// The functions that PostgreSQL names otherwise, or that take their arguments otherwise.
    void pgAdjustCall(Expr& e)
    {
        if (typed_)
            return;
        static const char* const kSame[][2] = {
            {"array_agg", "json_group_array"},      {"json_agg", "json_group_array"},
            {"jsonb_agg", "json_group_array"},      {"json_object_agg", "json_group_object"},
            {"jsonb_object_agg", "json_group_object"}, {"json_build_object", "json_object"},
            {"jsonb_build_object", "json_object"},  {"json_build_array", "json_array"},
            {"jsonb_build_array", "json_array"},    {"jsonb_array_length", "json_array_length"},
            {"json_typeof", "pg_json_typeof"},      {"jsonb_typeof", "pg_json_typeof"},
            {"to_json", "pg_to_json"},              {"to_jsonb", "pg_to_json"},
            {"row_to_json", "pg_to_json"},
            {"jsonb_set", "pg_jsonb_set"},          {"json_extract_path", "pg_json_path"},
            {"jsonb_extract_path", "pg_json_path"}, {"json_extract_path_text", "pg_json_path_text"},
            {"jsonb_extract_path_text", "pg_json_path_text"}, {"random", "pg_random"},
            {"format", "pg_format"},                {"char_length", "length"},
            {"character_length", "length"},         {"strpos", "instr"},
            {"now", "pg_now"},                      {"substr", "pg_substr"},
            {"substring", "pg_substr"},             {"greatest", "pg_greatest"},
            {"least", "pg_least"},                  {"stddev", "stddev_samp"},
            {"variance", "var_samp"},               {"uuid_generate_v4", "gen_random_uuid"},
            {"localtimestamp", "pg_localtimestamp"}, {"date", "pg_date"},
            {"trunc", "pg_trunc"},                  {"div", "pg_div"},
            {"mod", "pg_mod"},
        };
        const std::string name = toLower(e.name);
        if (name == "enum_first" || name == "enum_last" || name == "enum_range") {
            // enum_first(NULL::mood): the type comes from the cast of an argument.
            std::string type;
            for (const ExprPtr& a : e.list)
                if (type.empty() && a && a->kind == ExprKind::Cast)
                    type = a->name;
            if (type.empty() || e.list.empty() || e.list.size() > 2)
                throw Error(ErrorCode::Runtime, "function " + name + " needs an argument of an enum type, such as NULL::mood");
            pgNames_[&e] = name;
            e.name = "pg_" + name;
            if (name != "enum_range" || e.list.size() == 1)
                e.list.clear();
            else
                for (ExprPtr& a : e.list)
                    if (a->kind == ExprKind::Cast)
                        a = std::move(a->lhs);
            e.list.insert(e.list.begin(), pgText(type, e.begin));
            return;
        }
        if (name == "bool_and" || name == "every" || name == "bool_or") {
            // bool_and(x) is min(x <> 0), bool_or(x) is max(x <> 0): NULLs do not count.
            if (e.list.size() == 1) {
                pgNames_[&e] = name;
                e.name = name == "bool_or" ? "max" : "min";
                e.list[0] = binary(BinaryOp::Ne, std::move(e.list[0]), pgInt(0, e.list[0] ? e.list[0]->begin : 0));
                settle(e);
            }
            return;
        }
        for (const auto& same : kSame) {
            if (name == same[0]) {
                pgNames_[&e] = name;
                e.name = same[1];
                return;
            }
        }
    }

    // ---------------------------------------------------- statements ---

    ParsedBatch pgAll()
    {
        ParsedBatch out;
        if (body_.pgLanguage == 1) {
            plRoutineBody(out.statements);
        } else {
            if (body_.pgLanguage == 2)
                plDeclareParams();
            for (;;) {
                while (acceptPunct(";")) {
                }
                if (cur().kind == Tok::End)
                    break;
                pgStatement(out.statements);
                if (cur().kind != Tok::End && !cur().isPunct(";"))
                    fail();
            }
            if (body_.pgLanguage == 2)
                sqlBodyEnd(out.statements);
        }
        if (out.statements.empty()) {
            if (!body_.pgLanguage)
                throw Error(ErrorCode::SyntaxError, "no statement to run");
            emitStep(out.statements, ScriptStep::Kind::Nop);
        }
        out.parameterNames = std::move(paramNames_);
        out.variables = std::move(declared_);
        out.variables.resize(out.parameterNames.size());
        return out;
    }

    /// A statement with no effect here: read to its end.
    void pgIgnore(std::vector<StatementNode>& out)
    {
        int depth = 0;
        while (cur().kind != Tok::End && !(depth == 0 && cur().isPunct(";"))) {
            if (cur().isPunct("("))
                ++depth;
            else if (cur().isPunct(")"))
                --depth;
            ++at_;
        }
        emitStep(out, ScriptStep::Kind::Nop);
    }

    StatementNode pgNode(StatementBody body, std::uint32_t begin)
    {
        StatementNode node;
        node.arena = std::make_unique<Arena>(tArenaBlock);
        node.begin = begin;
        node.body = std::move(body);
        node.end = prevEnd();
        return node;
    }

    void pgStatement(std::vector<StatementNode>& out)
    {
        enter();
        const Token& t = cur();
        const std::uint32_t begin = t.offset;
        if (t.isKeyword("DO")) {
            pgDo(out);
        } else if (t.isKeyword("CALL") && !typed_) {
            ++at_;
            pgCallStatement(out);
        } else if (typedObjectAhead() ||
                   (typed_ && (t.isKeyword("MERGE") || t.isKeyword("WITH") || t.isKeyword("COMMENT") || t.isKeyword("SHOW") || t.isKeyword("LOAD") ||
                               t.isKeyword("INSTALL") || t.isKeyword("FORCE")))) {
            out.push_back(statement());
        } else if (t.isKeyword("CREATE") && pgRoutineAhead()) {
            pgCreateRoutine(out);
        } else if (t.isKeyword("CREATE") && peek().isKeyword("OR") && peek(2).isKeyword("REPLACE") &&
                   (peek(3).isKeyword("VIEW") || ((peek(3).isKeyword("TEMP") || peek(3).isKeyword("TEMPORARY")) && !(typed_ && peek(4).isKeyword("TABLE"))))) {
            // CREATE OR REPLACE VIEW: the view of that name goes first.
            const std::size_t mark = at_;
            at_ += 3;
            acceptKeyword("TEMP") || acceptKeyword("TEMPORARY");
            expectKeyword("VIEW");
            DropStmt d;
            d.kind = DropStmt::Kind::View;
            d.ifExists = true;
            qualifiedName(d.schema, d.name);
            at_ = mark;
            out.push_back(pgNode(std::move(d), begin));
            out.push_back(statement());
        } else if (t.isKeyword("CREATE") && pgIgnoredCreate()) {
            pgIgnore(out);
        } else if (t.isKeyword("CREATE") &&
                   (peek().isKeyword("SEQUENCE") ||
                    ((peek().isKeyword("TEMP") || peek().isKeyword("TEMPORARY") || peek().isKeyword("UNLOGGED")) &&
                     peek(2).isKeyword("SEQUENCE")))) {
            ++at_;
            if (!acceptKeyword("SEQUENCE")) {
                ++at_;
                expectKeyword("SEQUENCE");
            }
            const bool ifNotExists = acceptIfNotExists();
            std::string schema, name;
            qualifiedName(schema, name);
            pgSequenceStep(out, "create", name, ifNotExists);
        } else if (t.isKeyword("CREATE") && (peek().isKeyword("TYPE") || peek().isKeyword("DOMAIN"))) {
            // CREATE TYPE name AS ENUM (...), CREATE DOMAIN name [AS] type ...: pg_type_ddl reads the rest.
            ++at_;
            const char* action = acceptKeyword("TYPE") ? "type" : (++at_, "domain");
            std::string schema, name;
            qualifiedName(schema, name);
            pgTypeStep(out, action, name, false);
        } else if (t.isKeyword("CREATE") && (peek().isKeyword("RULE") ||
                                             peek().isKeyword("POLICY") || peek().isKeyword("PUBLICATION"))) {
            throw Error(ErrorCode::Unsupported, "CREATE " + pgUpper(peek().text) + " is not supported");
        } else if (t.isKeyword("DROP")) {
            pgDrop(out);
        } else if (t.isKeyword("MERGE")) {
            lowerMerge(out);
        } else if (t.isKeyword("WITH") && pgWithHasDml()) {
            pgDmlWith(out);
        } else if (t.isKeyword("TRUNCATE")) {
            ++at_;
            acceptKeyword("TABLE");
            std::vector<std::string> tables;
            do {
                acceptKeyword("ONLY");
                DeleteStmt d;
                qualifiedName(d.schema, d.table);
                acceptPunct("*");
                tables.push_back(d.table);
                out.push_back(pgNode(std::move(d), begin));
            } while (acceptPunct(","));
            bool restart = false;
            for (;;) {
                if (acceptKeyword("RESTART")) {
                    expectKeyword("IDENTITY");
                    restart = true;
                } else if (acceptKeyword("CONTINUE")) {
                    expectKeyword("IDENTITY");
                } else if (!acceptKeyword("CASCADE") && !acceptKeyword("RESTRICT")) {
                    break;
                }
            }
            // RESTART IDENTITY: the next key of each table starts again at 1.
            for (const std::string& table : tables) {
                if (!restart)
                    break;
                std::string quoted;
                for (const char c : table)
                    quoted += c == '\'' ? std::string("''") : std::string(1, c);
                out[emitStep(out, ScriptStep::Kind::Hidden)].step->text =
                    "SELECT pg_restart_identity('" + quoted + "')";
            }
        } else if (t.isKeyword("ALTER")) {
            pgAlter(out);
        } else if (typed_ && (t.isKeyword("COPY") || t.isKeyword("SET") || t.isKeyword("DESCRIBE") || t.isKeyword("PREPARE") || t.isKeyword("EXECUTE") ||
                              t.isKeyword("DEALLOCATE") || t.isKeyword("RESET") || t.isKeyword("CHECKPOINT"))) {
            out.push_back(statement());
        } else if (t.isKeyword("SET") || t.isKeyword("RESET")) {
            pgSet(out);
        } else if (t.isKeyword("COMMENT") || t.isKeyword("GRANT") || t.isKeyword("REVOKE") || t.isKeyword("LISTEN") ||
                   t.isKeyword("UNLISTEN") || t.isKeyword("NOTIFY") || t.isKeyword("DISCARD") || t.isKeyword("LOCK") ||
                   t.isKeyword("CHECKPOINT") || t.isKeyword("DEALLOCATE") || t.isKeyword("CLUSTER") ||
                   (t.isKeyword("VACUUM") && (peek().isPunct("(") || peek().isKeyword("FULL") ||
                                              peek().isKeyword("FREEZE") || peek().isKeyword("VERBOSE") ||
                                              peek().isKeyword("ANALYZE"))) ||
                   t.isKeyword("SECURITY") ||
                   (t.isKeyword("ANALYZE") && (peek().isKeyword("VERBOSE") || peek().isPunct("("))) ||
                   (t.isKeyword("REINDEX") && (peek().isKeyword("TABLE") || peek().isKeyword("INDEX") ||
                                               peek().isKeyword("DATABASE") || peek().isKeyword("SCHEMA") ||
                                               peek().isKeyword("SYSTEM")))) {
            pgIgnore(out);
        } else if (t.isKeyword("PREPARE") || t.isKeyword("EXECUTE") || t.isKeyword("COPY") || t.isKeyword("FETCH") ||
                   t.isKeyword("MOVE") || (t.isKeyword("DECLARE") && !plpgsql_) || t.isKeyword("CLOSE")) {
            throw Error(ErrorCode::Unsupported, pgUpper(t.text) + " is not supported");
        } else {
            out.push_back(statement());
        }
        leave();
    }

    bool pgIgnoredCreate() const
    {
        std::size_t k = 1;
        if (peek(k).isKeyword("OR") && peek(k + 1).isKeyword("REPLACE"))
            k += 2;
        if (peek(k).isKeyword("TRUSTED"))
            ++k;
        return peek(k).isKeyword("EXTENSION") || peek(k).isKeyword("SCHEMA") || peek(k).isKeyword("ROLE") ||
               peek(k).isKeyword("USER") || peek(k).isKeyword("COLLATION") || peek(k).isKeyword("DATABASE") ||
               peek(k).isKeyword("LANGUAGE") || peek(k).isKeyword("TABLESPACE");
    }

    /// Typed parse: CREATE [OR REPLACE] [TEMP] {SCHEMA | TYPE | MACRO | FUNCTION}.
    bool typedObjectAhead() const
    {
        if (!typed_ || !cur().isKeyword("CREATE"))
            return false;
        std::size_t k = peek().isKeyword("OR") && peek(2).isKeyword("REPLACE") ? 3 : 1;
        k += peek(k).isKeyword("TEMP") || peek(k).isKeyword("TEMPORARY") || peek(k).isKeyword("PERSISTENT");
        return peek(k).isKeyword("SEQUENCE") || peek(k).isKeyword("SECRET") || peek(k).isKeyword("SCHEMA") || peek(k).isKeyword("TYPE") || peek(k).isKeyword("MACRO") || peek(k).isKeyword("FUNCTION");
    }
    CreateObjectStmt typedObject()
    {
        using Kind = CreateObjectStmt::Kind;
        CreateObjectStmt s;
        ++at_;
        if (acceptKeyword("OR")) {
            ++at_;
            s.replace = true;
        }
        s.temp = acceptKeyword("TEMP") || acceptKeyword("TEMPORARY");
        s.persistent = !s.temp && acceptKeyword("PERSISTENT");
        const Token& t = take();
        s.kind = t.isKeyword("SEQUENCE") ? Kind::Sequence : t.isKeyword("SECRET") ? Kind::Secret : t.isKeyword("SCHEMA") ? Kind::Schema : t.isKeyword("TYPE") ? Kind::Type : Kind::Macro;
        s.ifNotExists = acceptIfNotExists();
        if (s.kind == Kind::Secret) {
            if (!cur().isPunct("("))
                s.name = name();
            if (!cur().isPunct("("))
                fail();
            s.options = typedOptions();
            return s;
        }
        if (s.kind == Kind::Macro && cur().isKeyword("ADD"))
            s.name = take().text;
        else
            qualifiedName(s.schema, s.name);
        if (s.kind == Kind::Sequence) {
            for (;;) {
                const auto option = [&](const char* what, ExprPtr value) { s.options.emplace_back(what, std::move(value)); };
                if (acceptKeyword("INCREMENT")) {
                    acceptKeyword("BY");
                    option("increment", pragmaValue());
                } else if (acceptKeyword("START")) {
                    acceptKeyword("WITH");
                    option("start", pragmaValue());
                } else if (cur().isKeyword("MINVALUE") || cur().isKeyword("MAXVALUE")) {
                    const std::string what = toLower(take().text);
                    option(what.c_str(), pragmaValue());
                } else if (acceptKeyword("NO")) {
                    if (!cur().isKeyword("CYCLE") && !cur().isKeyword("MINVALUE") && !cur().isKeyword("MAXVALUE"))
                        fail();
                    ++at_;
                } else if (acceptKeyword("CYCLE")) {
                    option("cycle", nullptr);
                } else {
                    return s;
                }
            }
        }
        if (s.kind == Kind::Type) {
            expectKeyword("AS");
            if (cur().isKeyword("ENUM") && peek().isPunct("(")) {
                at_ += 2;
                if (atSelect()) {
                    s.type = "ENUM";
                    s.values = std::make_unique<SelectStmt>(selectStatement());
                    expectPunct(")");
                    return s;
                }
                at_ -= 2;
            }
            s.type = pgType().text;
            if (s.type.empty())
                fail();
        } else if (s.kind == Kind::Macro) {
            do {
                CreateObjectStmt::Form& f = s.forms.emplace_back();
                expectPunct("(");
                while (!cur().isPunct(")")) {
                    f.parameters.push_back(name());
                    f.types.push_back(cur().kind == Tok::Identifier ? pgType().text : std::string());
                    f.defaults.push_back(acceptPunct(":=") || acceptPunct("=>") ? expr() : nullptr);
                    if (!acceptPunct(","))
                        break;
                }
                expectPunct(")");
                expectKeyword("AS");
                if (acceptKeyword("TABLE"))
                    f.table = std::make_unique<SelectStmt>(selectStatement());
                else
                    f.expr = expr();
            } while (acceptPunct(","));
        }
        return s;
    }

    /// Typed parse: SET name = value, DESCRIBE name, SHOW TABLES, USE name, RESET name and CHECKPOINT. The first word is the
    /// schema of the PRAGMA.
    PragmaStmt settingStatement()
    {
        PragmaStmt p;
        if (cur().isKeyword("FORCE"))  // FORCE INSTALL
            ++at_;
        p.schema = toLower(take().text);
        if (p.schema == "load" || p.schema == "install") {
            p.name = cur().kind == Tok::String ? take().value.toText() : name();
            if (acceptKeyword("FROM"))
                (void)pragmaValue();
            return p;
        }
        if ((p.schema == "set" || p.schema == "reset") && cur().isKeyword("VARIABLE") && peek().kind == Tok::Identifier) {
            ++at_;
            p.schema += " variable";
            p.name = name();
            if (p.schema[0] == 's') {
                if (!acceptKeyword("TO"))
                    expectPunct("=");
                p.value = expr();
            }
            return p;
        }
        if ((p.schema == "set" || p.schema == "reset") && (cur().isKeyword("GLOBAL") || cur().isKeyword("SESSION") || cur().isKeyword("LOCAL")) &&
            peek().kind == Tok::Identifier && !peek().isKeyword("TO"))
            ++at_;
        if (p.schema == "set" && cur().isKeyword("TIME") && peek().isKeyword("ZONE")) {
            at_ += 2;
            p.name = "timezone";
            p.value = pragmaValue();
            return p;
        }
        if (p.schema == "checkpoint") {
            if (cur().kind == Tok::Identifier)
                ++at_;
            return p;
        }
        if (p.schema == "show" && cur().isKeyword("ALL") && peek().isKeyword("TABLES")) {  // SHOW ALL TABLES
            ++at_;
            p.name = "all " + toLower(name());
            return p;
        }
        if (p.schema == "show" && cur().isKeyword("TIME") && peek().isKeyword("ZONE")) {
            at_ += 2;
            p.name = "timezone";
            return p;
        }
        p.name = name();
        if (p.schema == "use" && acceptPunct("."))
            p.name += "." + name();
        if ((p.schema == "show" || p.schema == "describe") && cur().isPunct(".")) {  // the value has the schema
            p.value = makeExpr(ExprKind::Column);
            while (acceptPunct(".")) {
                p.value->table += (p.value->table.empty() ? "" : ".") + p.name;
                p.name = name();
            }
            return p;
        }
        if (p.schema == "show" && acceptKeyword("FROM")) {  // SHOW TABLES FROM s
            p.value = pragmaValue();
            return p;
        }
        if (p.schema == "set") {
            p.name = toLower(p.name);
            if (!acceptKeyword("TO"))
                expectPunct("=");
            p.value = pragmaValue();
        }
        return p;
    }

    /// Typed parse: DESCRIBE SELECT ..., SUMMARIZE SELECT ... and SUMMARIZE t. Nothing for DESCRIBE t.
    std::optional<StatementBody> describeStatement()
    {
        DescribeStmt d;
        d.summarize = cur().isKeyword("SUMMARIZE");
        ++at_;
        if (atSelect()) {
            d.select = std::make_unique<SelectStmt>(selectStatement());
        } else if (d.summarize || cur().kind == Tok::String) {
            d.select = std::make_unique<SelectStmt>();
            SelectCore core;
            core.columns.emplace_back().star = true;
            core.from.push_back(fromItem());
            d.select->cores.push_back(std::move(core));
        } else {
            --at_;
            return std::nullopt;
        }
        return d;
    }

    /// Typed parse: PREPARE name AS statement.
    PrepareStmt prepareStatement()
    {
        ++at_;
        PrepareStmt p;
        p.name = name();
        expectKeyword("AS");
        const std::size_t count = std::exchange(maxParam_, 0);
        auto named = std::exchange(namedParams_, {});
        auto names = std::exchange(paramNames_, {});
        p.statement = std::make_unique<StatementNode>(statement());
        p.parameters = std::exchange(paramNames_, std::move(names));
        namedParams_ = std::move(named);
        maxParam_ = count;
        return p;
    }

    /// Typed parse: EXECUTE name [(value, name := value)] and DEALLOCATE [PREPARE] name.
    ExecuteStmt executeStatement()
    {
        ExecuteStmt e;
        e.deallocate = take().isKeyword("DEALLOCATE");
        if (e.deallocate)
            acceptKeyword("PREPARE");
        e.name = name();
        if (!e.deallocate && acceptPunct("(") && !acceptPunct(")")) {
            do {
                const bool isNamed = cur().kind == Tok::Identifier && (peek().isPunct(":=") || peek().isPunct("=>"));
                e.argNames.push_back(isNamed ? take().text : std::string());
                if (isNamed)
                    ++at_;
                e.args.push_back(expr());
            } while (acceptPunct(","));
            expectPunct(")");
        }
        return e;
    }

    /// Typed parse: (option [value], ...), or nothing.
    std::vector<std::pair<std::string, ExprPtr>> typedOptions()
    {
        std::vector<std::pair<std::string, ExprPtr>> out;
        if (acceptPunct("(")) {
            do {
                const std::string option = toLower(name());
                ExprPtr value;
                if (acceptPunct("(")) {  // PARTITION_BY (a, b), FORCE_QUOTE (*): the names as a list of texts
                    value = makeExpr(ExprKind::Function);
                    value->name = "list_value";
                    do {
                        value->list.push_back(makeExpr(ExprKind::Literal));
                        value->list.back()->literal = Value(acceptPunct("*") ? std::string("*") : name());
                    } while (acceptPunct(","));
                    expectPunct(")");
                } else if (cur().isPunct("[") || cur().isPunct("{")) {
                    value = expr();
                } else if (acceptPunct("*")) {
                    value = makeExpr(ExprKind::Literal);
                    value->literal = Value("*");
                } else if (!cur().isPunct(",") && !cur().isPunct(")")) {
                    value = pragmaValue();
                }
                out.emplace_back(option, std::move(value));
            } while (acceptPunct(","));
            expectPunct(")");
        }
        return out;
    }

    /// Typed parse: COPY {table [(columns)] | (query)} {TO | FROM} 'file' [[WITH] (option [value], ...)].
    CopyStmt copyStatement()
    {
        ++at_;
        CopyStmt c;
        if (acceptPunct("(")) {
            enter();
            c.select = std::make_unique<SelectStmt>(selectStatement());
            leave();
            expectPunct(")");
        } else {
            qualifiedName(c.schema, c.table);
            if (acceptPunct("(")) {
                do
                    c.columns.push_back(name());
                while (acceptPunct(","));
                expectPunct(")");
            }
        }
        if (!c.select && acceptKeyword("FROM"))
            c.from = true;
        else
            expectKeyword("TO");
        if (cur().kind != Tok::String)
            fail();
        c.path = take().value.toText();
        const bool with = acceptKeyword("WITH");
        if (with && !cur().isPunct("("))
            fail();
        c.options = typedOptions();
        return c;
    }

    /// Typed parse: WITH DATA and WITH NO DATA after a query.
    bool withNoData()
    {
        if (!cur().isKeyword("WITH") || !(peek().isKeyword("DATA") || (peek().isKeyword("NO") && peek(2).isKeyword("DATA"))))
            return false;
        const bool none = peek().isKeyword("NO");
        at_ += none ? 3 : 2;
        return none;
    }

    /// Typed parse: ATTACH [OR REPLACE] [DATABASE] [IF NOT EXISTS] 'file' [AS name] [(option [value], ...)], and
    /// DETACH [DATABASE] [IF EXISTS] name.
    StatementBody attachStatement()
    {
        const auto nameText = [&] { return pgText(name(), cur().offset); };
        if (take().isKeyword("DETACH")) {
            DetachStmt d;
            acceptKeyword("DATABASE");
            d.ifExists = acceptIfExists();
            d.schema = nameText();
            return d;
        }
        AttachStmt a;
        if (acceptKeyword("OR")) {
            expectKeyword("REPLACE");
            a.replace = true;
        }
        acceptKeyword("DATABASE");
        a.ifNotExists = acceptIfNotExists();
        if (cur().kind != Tok::String)
            fail();
        a.file = pragmaValue();
        if (acceptKeyword("AS"))
            a.schema = nameText();
        a.options = typedOptions();
        return a;
    }

    /// Typed parse: MERGE INTO t [AS a] USING source {ON condition | USING (columns)} WHEN ... THEN ... [RETURNING ...].
    MergeStmt merge(std::unique_ptr<WithClause> with)
    {
        using Kind = MergeStmt::Kind;
        using When = MergeStmt::When;
        MergeStmt m;
        m.with = std::move(with);
        expectKeyword("MERGE");
        expectKeyword("INTO");
        qualifiedName(m.schema, m.table);
        if (acceptKeyword("AS") || (cur().kind == Tok::Identifier && !cur().isKeyword("USING")))
            m.alias = name();
        expectKeyword("USING");
        m.sourceBegin = cur().offset;
        m.source.push_back(oneFromItem());
        m.sourceEnd = prevEnd();
        if (acceptKeyword("USING")) {
            expectPunct("(");
            do
                m.usingColumns.push_back(name());
            while (acceptPunct(","));
            expectPunct(")");
        } else {
            expectKeyword("ON");
            m.on = expr();
        }
        while (acceptKeyword("WHEN")) {
            MergeStmt::Action& a = m.actions.emplace_back();
            if (acceptKeyword("NOT")) {
                expectKeyword("MATCHED");
                a.when = When::NotMatchedByTarget;
                if (acceptKeyword("BY")) {
                    if (acceptKeyword("SOURCE"))
                        a.when = When::NotMatchedBySource;
                    else
                        expectKeyword("TARGET");
                }
            } else {
                expectKeyword("MATCHED");
            }
            if (acceptKeyword("AND"))
                a.condition = expr();
            expectKeyword("THEN");
            if (acceptKeyword("UPDATE")) {
                a.kind = Kind::Update;
                if (acceptKeyword("BY")) {
                    a.byName = cur().isKeyword("NAME");
                    if (!acceptKeyword("NAME"))
                        expectKeyword("POSITION");
                    a.all = true;
                } else if (acceptKeyword("SET")) {
                    if (acceptPunct("*"))
                        a.all = a.byName = true;
                    else
                        a.set = setList();
                } else {
                    a.all = a.byName = true;
                }
            } else if (acceptKeyword("INSERT")) {
                a.kind = Kind::Insert;
                if (acceptPunct("*")) {
                    a.all = true;
                    continue;
                }
                if (acceptKeyword("BY")) {
                    a.byName = cur().isKeyword("NAME");
                    if (!acceptKeyword("NAME"))
                        expectKeyword("POSITION");
                    acceptPunct("*");
                    a.all = true;
                    continue;
                }
                if (acceptPunct("(")) {
                    do
                        a.columns.push_back(name());
                    while (acceptPunct(","));
                    expectPunct(")");
                }
                if (acceptKeyword("DEFAULT")) {
                    expectKeyword("VALUES");
                    a.defaultValues = true;
                } else if (acceptKeyword("VALUES")) {
                    expectPunct("(");
                    do
                        a.values.push_back(expr());
                    while (acceptPunct(","));
                    expectPunct(")");
                } else {
                    a.all = true;
                }
            } else if (acceptKeyword("DELETE")) {
                a.kind = Kind::Delete;
            } else if (acceptKeyword("ERROR")) {
                a.kind = Kind::Error;
                if (!cur().isKeyword("WHEN") && cur().kind != Tok::End && !cur().isPunct(";") && !cur().isKeyword("RETURNING"))
                    a.message = expr();
            } else {
                expectKeyword("DO");
                expectKeyword("NOTHING");
            }
        }
        if (m.actions.empty())
            fail();
        m.returning = returningClause();
        return m;
    }

    /// Typed parse: COMMENT ON kind name IS value. A column has the names of its table before it.
    CommentStmt commentStatement()
    {
        ++at_;
        expectKeyword("ON");
        CommentStmt c;
        c.kind = toLower(take().text);
        std::vector<std::string> names;
        do
            names.push_back(name());
        while (acceptPunct("."));
        if (c.kind == "column") {
            if (names.size() < 2)
                fail();
            c.column = std::move(names.back());
            names.pop_back();
        }
        c.name = std::move(names.back());
        names.pop_back();
        for (const std::string& n : names)
            c.schema += (c.schema.empty() ? "" : ".") + n;
        expectKeyword("IS");
        c.text = pgPrimaryOrNull();
        return c;
    }
    ExprPtr pgPrimaryOrNull()
    {
        if (!cur().isKeyword("NULL") && cur().kind != Tok::String)
            fail();
        return primary();
    }

    /// Typed parse: EXPORT DATABASE [a TO] 'dir' [(options)], IMPORT DATABASE 'dir' and COPY FROM DATABASE a TO b [(SCHEMA | DATA)].
    DatabaseStmt databaseStatement()
    {
        DatabaseStmt d;
        const Token& t = take();
        d.kind = t.isKeyword("EXPORT") ? DatabaseStmt::Kind::Export : t.isKeyword("IMPORT") ? DatabaseStmt::Kind::Import : DatabaseStmt::Kind::Copy;
        if (d.kind == DatabaseStmt::Kind::Copy)
            expectKeyword("FROM");
        expectKeyword("DATABASE");
        if (d.kind == DatabaseStmt::Kind::Copy || (d.kind == DatabaseStmt::Kind::Export && cur().kind == Tok::Identifier)) {
            d.from = name();
            expectKeyword("TO");
            if (d.kind == DatabaseStmt::Kind::Copy)
                d.to = name();
        }
        if (d.kind != DatabaseStmt::Kind::Copy) {
            if (cur().kind != Tok::String)
                fail();
            d.path = take().value.toText();
        }
        d.options = typedOptions();
        return d;
    }

    /// The forms of one statement that the shared grammar does not read; nothing when the token starts none.
    std::optional<StatementBody> pgStatementBody()
    {
        const Token& t = cur();
        const auto modes = [&] {
            for (;;) {
                if (acceptKeyword("ISOLATION")) {
                    expectKeyword("LEVEL");
                    if (acceptKeyword("REPEATABLE") || acceptKeyword("READ"))
                        ++at_;  // READ or COMMITTED / UNCOMMITTED
                    else
                        acceptKeyword("SERIALIZABLE");
                } else if (cur().isKeyword("READ") && (peek().isKeyword("WRITE") || peek().isKeyword("ONLY"))) {
                    at_ += 2;
                } else if (acceptKeyword("NOT")) {
                    expectKeyword("DEFERRABLE");
                } else if (!acceptKeyword("DEFERRABLE")) {
                    return;
                }
                acceptPunct(",");
            }
        };
        const auto chain = [&] {
            if (acceptKeyword("AND")) {
                if (!acceptKeyword("NO"))
                    throw Error(ErrorCode::Unsupported, "AND CHAIN is not supported");
                expectKeyword("CHAIN");
            }
        };
        if (t.isKeyword("START") && peek().isKeyword("TRANSACTION")) {
            at_ += 2;
            modes();
            return TransactionStmt{};
        }
        if (t.isKeyword("BEGIN")) {
            ++at_;
            TransactionStmt s;
            if (acceptKeyword("IMMEDIATE"))
                s.mode = 1;
            else if (acceptKeyword("EXCLUSIVE"))
                s.mode = 2;
            else
                acceptKeyword("DEFERRED");
            acceptKeyword("WORK") || acceptKeyword("TRANSACTION");
            modes();
            return s;
        }
        if (t.isKeyword("COMMIT") || t.isKeyword("END")) {
            ++at_;
            acceptKeyword("WORK") || acceptKeyword("TRANSACTION");
            chain();
            TransactionStmt s;
            s.kind = TransactionStmt::Kind::Commit;
            return s;
        }
        if (t.isKeyword("ROLLBACK") || t.isKeyword("ABORT")) {
            const bool rollback = t.isKeyword("ROLLBACK");
            ++at_;
            acceptKeyword("WORK") || acceptKeyword("TRANSACTION");
            TransactionStmt s;
            s.kind = TransactionStmt::Kind::Rollback;
            if (rollback && acceptKeyword("TO")) {
                acceptKeyword("SAVEPOINT");
                s.kind = TransactionStmt::Kind::RollbackTo;
                s.name = name();
                return s;
            }
            chain();
            return s;
        }
        if (t.isKeyword("RELEASE")) {
            ++at_;
            acceptKeyword("SAVEPOINT");
            TransactionStmt s;
            s.kind = TransactionStmt::Kind::Release;
            s.name = name();
            return s;
        }
        if (t.isKeyword("EXPLAIN") && !peek().isKeyword("QUERY")) {
            ++at_;
            ExplainStmt e;
            if (typed_) {
                for (const auto& [option, value] : typedOptions())
                    if (option == "format" && value)
                        e.format = toLower(value->literal.toText());
                    else if (option == "analyze")
                        e.analyze = true;
                    else
                        fail();
            } else if (cur().isPunct("(")) {
                skipParenthesized();
            }
            e.analyze = e.analyze || cur().isKeyword("ANALYZE");
            while (acceptKeyword("ANALYZE") || acceptKeyword("ANALYSE") || acceptKeyword("VERBOSE")) {
            }
            e.queryPlan = true;
            e.statement = std::make_unique<StatementNode>(statement());
            return e;
        }
        if (typed_ && ((t.isKeyword("COPY") && peek().isKeyword("FROM") && peek(2).isKeyword("DATABASE")) ||
                       ((t.isKeyword("EXPORT") || t.isKeyword("IMPORT")) && peek().isKeyword("DATABASE"))))
            return databaseStatement();
        if (typed_ && t.isKeyword("COPY"))
            return copyStatement();
        if (typed_ && t.isKeyword("MERGE"))
            return merge(nullptr);
        if (typed_ && t.isKeyword("COMMENT"))
            return commentStatement();
        if (typed_ && t.isKeyword("CALL")) {  // CALL f(x): SELECT * FROM f(x)
            ++at_;
            SelectStmt sel;
            SelectCore& core = sel.cores.emplace_back();
            core.columns.emplace_back().star = true;
            core.from.push_back(oneFromItem());
            if (core.from[0].kind != FromItem::Kind::Function)
                fail();
            return sel;
        }
        if (typed_ && (t.isKeyword("DESCRIBE") || t.isKeyword("SUMMARIZE")))
            if (std::optional<StatementBody> d = describeStatement())
                return d;
        if (typed_ && t.isKeyword("PREPARE"))
            return prepareStatement();
        if (typed_ && (t.isKeyword("EXECUTE") || t.isKeyword("DEALLOCATE")))
            return executeStatement();
        if (typed_ && (t.isKeyword("SET") || t.isKeyword("DESCRIBE") || t.isKeyword("RESET") || t.isKeyword("CHECKPOINT") || t.isKeyword("SHOW") ||
                       (t.isKeyword("FORCE") && (peek().isKeyword("INSTALL") || peek().isKeyword("CHECKPOINT"))) ||
                       ((t.isKeyword("USE") || t.isKeyword("LOAD") || t.isKeyword("INSTALL")) && (peek().kind == Tok::Identifier || peek().kind == Tok::String))))
            return settingStatement();
        if (t.isKeyword("SHOW")) {
            ++at_;
            std::string setting;
            if (cur().isKeyword("TIME") && peek().isKeyword("ZONE")) {
                at_ += 2;
                setting = "timezone";
            } else if (cur().isKeyword("TRANSACTION") && peek().isKeyword("ISOLATION")) {
                at_ += 3;
                setting = "transaction_isolation";
            } else if (cur().isKeyword("ALL")) {
                throw Error(ErrorCode::Unsupported, "SHOW ALL is not supported");
            } else {
                setting = toLower(name());
                while (acceptPunct("."))
                    setting += "." + toLower(name());
            }
            SelectStmt sel;
            SelectCore core;
            ResultColumn rc = column(pgCallOf("current_setting", t.offset, pgText(setting, t.offset)));
            rc.alias = setting;
            core.columns.push_back(std::move(rc));
            sel.cores.push_back(std::move(core));
            return sel;
        }
        if (t.isKeyword("TABLE") && (peek().kind == Tok::Identifier || peek().kind == Tok::String)) {
            // TABLE t: SELECT * FROM t.
            ++at_;
            SelectStmt sel;
            SelectCore core;
            ResultColumn star;
            star.star = true;
            core.columns.push_back(std::move(star));
            FromItem item;
            qualifiedName(item.schema, item.name);
            core.from.push_back(std::move(item));
            sel.cores.push_back(std::move(core));
            if (cur().isKeyword("ORDER") && peek().isKeyword("BY")) {
                at_ += 2;
                sel.order = orderTerms();
            }
            pgLimit(sel);
            return sel;
        }
        return std::nullopt;
    }

    /// LIMIT n | LIMIT ALL, OFFSET n [ROW|ROWS], FETCH {FIRST|NEXT} [n] {ROW|ROWS} ONLY, in any order; and FOR
    /// UPDATE and the other locking clauses, which have no effect here: a writer has the database to itself.
    void pgLimit(SelectStmt& s)
    {
        for (;;) {
            if (acceptKeyword("LIMIT")) {
                if (acceptKeyword("ALL")) {
                    s.limit.reset();
                    continue;
                }
                if (typed_ && cur().kind == Tok::Number && peek().isPunct("%")) {
                    s.limit = primary();
                    ++at_;
                    s.limitPercent = true;
                    continue;
                }
                s.limit = expr();
                if (typed_ && acceptKeyword("PERCENT"))
                    s.limitPercent = true;
                if (acceptPunct(",")) {
                    s.offset = std::move(s.limit);
                    s.limit = expr();
                }
            } else if (acceptKeyword("OFFSET")) {
                s.offset = expr();
                acceptKeyword("ROWS") || acceptKeyword("ROW");
            } else if (cur().isKeyword("FETCH") && (peek().isKeyword("FIRST") || peek().isKeyword("NEXT"))) {
                at_ += 2;
                if (cur().isKeyword("ROW") || cur().isKeyword("ROWS"))
                    s.limit = pgInt(1, cur().offset);
                else
                    s.limit = expr();
                if (!acceptKeyword("ROWS"))
                    expectKeyword("ROW");
                if (cur().isKeyword("WITH") && peek().isKeyword("TIES"))
                    throw Error(ErrorCode::Unsupported, "FETCH ... WITH TIES is not supported");
                expectKeyword("ONLY");
            } else if (cur().isKeyword("FOR") && (peek().isKeyword("UPDATE") || peek().isKeyword("SHARE") ||
                                                  peek().isKeyword("NO") || peek().isKeyword("KEY"))) {
                ++at_;
                while (acceptKeyword("UPDATE") || acceptKeyword("SHARE") || acceptKeyword("NO") || acceptKeyword("KEY")) {
                }
                if (acceptKeyword("OF")) {
                    do
                        (void)name();
                    while (acceptPunct(","));
                }
                if (!acceptKeyword("NOWAIT") && cur().isKeyword("SKIP") && peek().isKeyword("LOCKED"))
                    at_ += 2;
            } else {
                return;
            }
        }
    }

    /// SET [SESSION | LOCAL] name {TO | =} value, SET TIME ZONE value, RESET name: the settings that SHOW and
    /// current_setting() read. A setting that the engine has no use for is kept, with no effect.
    void pgSet(std::vector<StatementNode>& out)
    {
        const bool reset = take().isKeyword("RESET");
        if (!reset && (cur().isKeyword("TRANSACTION") || (cur().isKeyword("SESSION") && peek().isKeyword("CHARACTERISTICS")) ||
                       cur().isKeyword("ROLE") || (cur().isKeyword("SESSION") && peek().isKeyword("AUTHORIZATION")) ||
                       cur().isKeyword("CONSTRAINTS"))) {
            pgIgnore(out);
            return;
        }
        if (!reset && !acceptKeyword("SESSION"))
            acceptKeyword("LOCAL");
        std::string setting;
        if (cur().isKeyword("TIME") && peek().isKeyword("ZONE")) {
            at_ += 2;
            setting = "timezone";
        } else if (cur().isKeyword("NAMES")) {
            ++at_;
            setting = "client_encoding";
        } else if (reset && cur().isKeyword("ALL")) {
            ++at_;
            setting = "all";
        } else {
            setting = toLower(name());
            while (acceptPunct("."))
                setting += "." + toLower(name());
        }
        std::string value;
        bool isDefault = reset;
        if (!reset && !(setting == "timezone" || setting == "client_encoding")) {
            if (!acceptKeyword("TO"))
                expectPunct("=");
        }
        if (!reset) {
            if (acceptKeyword("DEFAULT") || acceptKeyword("LOCAL")) {
                isDefault = true;
            } else {
                do {
                    if (!value.empty())
                        value += ", ";
                    const Token& v = cur();
                    if (v.kind == Tok::String)
                        value += v.value.toText();
                    else if (v.kind == Tok::Number || v.kind == Tok::Identifier)
                        value += std::string(text_.substr(v.offset, v.length));
                    else if (v.isPunct("-") && peek().kind == Tok::Number)
                        value += "-" + std::string(text_.substr(peek().offset, peek().length)), ++at_;
                    else
                        fail();
                    ++at_;
                } while (acceptPunct(","));
            }
        }
        emitStep(out, ScriptStep::Kind::Nop, [&](ScriptStep&, std::vector<ResultColumn>& c) {
            const std::uint32_t at = cur().offset;
            if (isDefault)
                c.push_back(column(pgCallOf("pg_reset_setting", at, pgText(setting, at))));
            else
                c.push_back(column(pgCallOf("set_config", at, pgText(setting, at), pgText(value, at), pgInt(0, at))));
        });
    }

    /// DROP {TABLE | VIEW | INDEX | FUNCTION | PROCEDURE | ...} [IF EXISTS] name [, name] [CASCADE | RESTRICT]
    static std::string pgQuoted(std::string_view v)
    {
        std::string q = "'";
        for (const char c : v)
            q += c == '\'' ? std::string("''") : std::string(1, c);
        return q + "'";
    }

    /// CREATE, ALTER or DROP SEQUENCE: a step that calls pg_sequence_ddl(action, name, if [not] exists, options), the
    /// options being the text of the statement from here to its end.
    void pgSequenceStep(std::vector<StatementNode>& out, const char* action, const std::string& name, bool ifFlag,
                        bool options = true, const char* fn = "pg_sequence_ddl")
    {
        const std::uint32_t from = cur().offset;
        std::uint32_t to = from;
        if (options) {
            int depth = 0;
            while (cur().kind != Tok::End && (depth > 0 || !cur().isPunct(";"))) {
                depth += cur().isPunct("(") ? 1 : cur().isPunct(")") ? -1 : 0;
                ++at_;
            }
            to = at_ > 0 && toks_[at_ - 1].offset >= from ? prevEnd() : from;
        }
        const std::size_t i = emitStep(out, ScriptStep::Kind::Hidden);
        out[i].step->text = std::string("SELECT ") + fn + "('" + action + "', " + pgQuoted(name) + ", " +
                            (ifFlag ? "1" : "0") + ", " + pgQuoted(text_.substr(from, to - from)) + ")";
        out[i].writes = true;
    }


    /// A step that drops the temporary table `table` and leaves the count of rows the statement changed as it is.
    void dropTempStep(std::vector<StatementNode>& out, const std::string& table)
    {
        const std::size_t i = emitStep(out, ScriptStep::Kind::Hidden);
        out[i].step->text = "DROP TABLE IF EXISTS temp." + std::string(kMssql ? "[" : "\"") + table +
                            (kMssql ? "]" : "\"");
    }

    /// Whether the WITH here has a data-modifying statement: AS [[NOT] MATERIALIZED] (INSERT | UPDATE | DELETE.
    bool pgWithHasDml() const
    {
        int depth = 0;
        for (std::size_t k = at_; k + 1 < toks_.size() && toks_[k].kind != Tok::End; ++k) {
            const Token& t = toks_[k];
            if (t.isPunct("("))
                ++depth;
            else if (t.isPunct(")"))
                --depth;
            else if (depth == 0 && t.isPunct(";"))
                return false;
            if (t.isPunct("(") && depth == 1 && k > 0 &&
                (toks_[k - 1].isKeyword("AS") || toks_[k - 1].isKeyword("MATERIALIZED")) &&
                (toks_[k + 1].isKeyword("INSERT") || toks_[k + 1].isKeyword("UPDATE") ||
                 toks_[k + 1].isKeyword("DELETE")))
                return true;
        }
        return false;
    }

    /// A data-modifying statement in a WITH: noted for pgDmlWith, and read past. The CTE reads the temporary table
    /// that its RETURNING rows go to.
    std::unique_ptr<SelectStmt> pgDmlCte()
    {
        PgDmlCte d;
        d.bodyAt = at_;
        d.table = "pg_with_" + std::to_string(++plSeq_);
        int depth = 0;
        while (cur().kind != Tok::End && !(depth == 0 && cur().isPunct(")"))) {
            depth += cur().isPunct("(") ? 1 : cur().isPunct(")") ? -1 : 0;
            ++at_;
        }
        auto sel = std::make_unique<SelectStmt>();
        SelectCore core;
        ResultColumn star;
        star.star = true;
        core.columns.push_back(std::move(star));
        FromItem f;
        f.schema = "temp";
        f.name = d.table;
        core.from.push_back(std::move(f));
        sel->cores.push_back(std::move(core));
        pgDmlCtes_->push_back(std::move(d));
        return sel;
    }

    /// WITH name AS (INSERT | UPDATE | DELETE ... RETURNING ...) statement: each data-modifying statement runs first,
    /// in order, and its RETURNING rows go to a temporary table, which the statement reads as the CTE. All in a
    /// savepoint, so the whole is one change or none.
    void pgDmlWith(std::vector<StatementNode>& out)
    {
        std::vector<PgDmlCte> ctes;
        pgDmlCtes_ = &ctes;
        StatementNode main;
        try {
            main = statement();
        } catch (...) {
            pgDmlCtes_ = nullptr;
            throw;
        }
        pgDmlCtes_ = nullptr;
        const std::size_t endAt = at_;
        const std::uint32_t begin = main.begin, end = main.end;
        const auto emit = [&](auto&& build) {
            StatementNode node;
            node.arena = std::make_unique<Arena>(tArenaBlock);
            node.begin = begin;
            {
                const ArenaScope scope(node.arena.get());
                node.body = build();
            }
            node.end = end;
            node.writes = true;
            out.push_back(std::move(node));
        };
        const auto drop = [&](const std::string& table) {
            emit([&] {
                DropStmt d;
                d.kind = DropStmt::Kind::Table;
                d.ifExists = true;
                d.schema = "temp";
                d.name = table;
                return d;
            });
        };
        const std::size_t tryBegin = emitStep(out, ScriptStep::Kind::TryBegin);
        const std::string savepoint = "pg_with_sp_" + std::to_string(++plSeq_);
        plSavepointStep(out, ScriptStep::Kind::BlockBegin, savepoint);
        for (const PgDmlCte& d : ctes) {
            drop(d.table);
            at_ = d.bodyAt;
            StatementNode dml = statement();
            if (!cur().isPunct(")"))
                fail();
            std::string schema, table, alias;
            if (const auto* i = std::get_if<InsertStmt>(&dml.body))
                schema = i->schema, table = i->table, alias = i->alias;
            else if (const auto* u = std::get_if<UpdateStmt>(&dml.body))
                schema = u->schema, table = u->table, alias = u->alias;
            else if (const auto* x = std::get_if<DeleteStmt>(&dml.body))
                schema = x->schema, table = x->table, alias = x->alias;
            else
                fail();
            // Where RETURNING is, at the top level of the statement.
            std::size_t returningAt = 0;
            int depth = 0;
            for (std::size_t k = d.bodyAt; toks_[k].kind != Tok::End; ++k) {
                if (toks_[k].isPunct("("))
                    ++depth;
                else if (toks_[k].isPunct(")") && --depth < 0)
                    break;
                else if (depth == 0 && toks_[k].isKeyword("RETURNING"))
                    returningAt = k;
            }
            // The table takes the shape of the RETURNING list, read against the target with no row.
            emit([&] {
                CreateTableStmt c;
                c.temp = true;
                c.schema = "temp";
                c.name = d.table;
                c.asSelect = std::make_unique<SelectStmt>();
                SelectCore core;
                if (returningAt) {
                    at_ = returningAt;
                    core.columns = returningClause();
                } else {
                    ResultColumn none = column(literal(Value(), begin));
                    none.alias = "?column?";
                    core.columns.push_back(std::move(none));
                }
                FromItem f;
                f.schema = schema;
                f.name = table;
                f.alias = alias;
                core.from.push_back(std::move(f));
                core.where = literal(Value(std::int64_t(0)), begin);
                c.asSelect->cores.push_back(std::move(core));
                return c;
            });
            dml.step = std::make_unique<ScriptStep>();
            dml.step->kind = ScriptStep::Kind::OutputInto;
            dml.step->query = true;
            dml.step->text = "INSERT INTO temp.\"" + d.table + "\"";
            out.push_back(std::move(dml));
        }
        at_ = endAt;
        out.push_back(std::move(main));
        for (const PgDmlCte& d : ctes)
            dropTempStep(out, d.table);
        plSavepointStep(out, ScriptStep::Kind::BlockEnd, savepoint);
        const std::size_t tryEnd = emitStep(out, ScriptStep::Kind::TryEnd);
        out[tryBegin].step->target = out.size();
        out[tryBegin].step->end = tryEnd;
        plSavepointStep(out, ScriptStep::Kind::BlockUndo, savepoint);
        emitStep(out, ScriptStep::Kind::Throw);
        emitStep(out, ScriptStep::Kind::CatchEnd);
        out[tryEnd].step->target = out.size();
    }

    /// MERGE [INTO] target [AS t] USING source [AS s] ON condition WHEN ... THEN ... (PostgreSQL and Transact-SQL):
    /// first a temporary table holds, for each row of the source joined to the target (and each row of the target
    /// that no row of the source matches), the WHEN clause that takes it; then a statement for each clause does its
    /// action on its rows. Thus each row takes the clause its values select before any change, as both databases
    /// have it. All of it in a savepoint, so the MERGE is one change or none. The parts are read again from their
    /// tokens for each statement, so parameters keep their places.
    void lowerMerge(std::vector<StatementNode>& out)
    {
        const std::uint32_t begin = cur().offset;
        struct When
        {
            int kind = 0;    ///< 0 matched, 1 not matched by the target, 2 not matched by the source
            int action = 0;  ///< 0 UPDATE, 1 DELETE, 2 INSERT, 3 DO NOTHING
            std::size_t condAt = 0, actionAt = 0;
        };
        std::vector<When> whens;
        std::string tschema, ttable, talias, sref;
        std::size_t sourceAt = 0, onAt = 0;
        {
            Arena scratch(tArenaBlock);
            const ArenaScope scope(&scratch);
            ++at_;
            if (kMssql && cur().isKeyword("TOP"))
                throw Error(ErrorCode::Unsupported, "MERGE TOP is not supported");
            if (!acceptKeyword("INTO") && !kMssql)
                fail();
            qualifiedName(tschema, ttable);
            if (acceptKeyword("AS"))
                talias = name();
            else if (cur().kind == Tok::Identifier && !cur().isKeyword("USING") && !cur().isKeyword("WITH"))
                talias = name();
            if (kMssql && cur().isKeyword("WITH") && peek().isPunct("(")) {
                ++at_;
                skipParenthesized();
            }
            expectKeyword("USING");
            sourceAt = at_;
            const FromItem src = fromItem();
            sref = !src.alias.empty() ? src.alias : src.name;
            if (sref.empty())
                fail();
            expectKeyword("ON");
            onAt = at_;
            (void)expr();
            while (acceptKeyword("WHEN")) {
                When w;
                if (!acceptKeyword("MATCHED")) {
                    expectKeyword("NOT");
                    expectKeyword("MATCHED");
                    w.kind = 1;
                    if (acceptKeyword("BY")) {
                        if (acceptKeyword("SOURCE"))
                            w.kind = 2;
                        else
                            expectKeyword("TARGET");
                    }
                }
                if (acceptKeyword("AND")) {
                    w.condAt = at_;
                    (void)expr();
                }
                expectKeyword("THEN");
                w.actionAt = at_;
                if (kMssql && (cur().isKeyword("INSERT") ? w.kind != 1 : w.kind == 1))
                    failWith(w.kind == 1 ? "An action of type 'WHEN NOT MATCHED' must be INSERT."
                                         : "An INSERT action is allowed only in 'WHEN NOT MATCHED'.");
                if (!kMssql && cur().isKeyword("DO")) {
                    ++at_;
                    expectKeyword("NOTHING");
                    w.action = 3;
                } else if (w.kind != 1 && acceptKeyword("UPDATE")) {
                    expectKeyword("SET");
                    (void)setList();
                } else if (w.kind != 1 && acceptKeyword("DELETE")) {
                    w.action = 1;
                } else if (w.kind == 1 && acceptKeyword("INSERT")) {
                    w.action = 2;
                    if (cur().isPunct("("))
                        skipParenthesized();
                    if (cur().isKeyword("OVERRIDING"))
                        throw Error(ErrorCode::Unsupported, "MERGE ... INSERT OVERRIDING is not supported");
                    if (cur().isKeyword("DEFAULT"))
                        throw Error(ErrorCode::Unsupported, "MERGE ... INSERT DEFAULT VALUES is not supported");
                    expectKeyword("VALUES");
                    expectPunct("(");
                    do
                        (void)expr();
                    while (acceptPunct(","));
                    expectPunct(")");
                } else {
                    fail();
                }
                whens.push_back(w);
            }
            if (whens.empty())
                fail();
            if (cur().isKeyword("RETURNING"))
                throw Error(ErrorCode::Unsupported, "MERGE ... RETURNING is not supported");
            if (kMssql && cur().isKeyword("OUTPUT"))
                throw Error(ErrorCode::Unsupported, "OUTPUT in MERGE is not supported");
        }
        const std::size_t endAt = at_;
        const std::uint32_t end = prevEnd();
        const auto read = [&](std::size_t mark, auto&& fn) {
            at_ = mark;
            auto r = fn();
            at_ = endAt;
            return r;
        };
        const std::string tref = talias.empty() ? ttable : talias;
        const std::string work = "sql_merge_" + std::to_string(++plSeq_);
        const auto col = [&](const std::string& table, const char* nm) {
            ExprPtr c = makeExpr(ExprKind::Column);
            c->table = table;
            c->name = nm;
            c->begin = c->end = begin;
            return c;
        };
        const auto both = [&](ExprPtr a, ExprPtr b) {
            return !a ? std::move(b) : !b ? std::move(a) : binary(BinaryOp::And, std::move(a), std::move(b));
        };
        const auto isNull = [&](ExprPtr x, bool negated) {
            ExprPtr e = makeExpr(ExprKind::Is);
            e->lhs = std::move(x);
            e->rhs = literal(Value(), begin);
            e->negated = negated;
            e->begin = begin;
            e->end = end;
            settle(*e);
            return e;
        };
        const auto source = [&] { return read(sourceAt, [&] { return fromItem(); }); };
        const auto on = [&] { return read(onAt, [&] { return expr(); }); };
        const auto target = [&] {
            FromItem f;
            f.schema = tschema;
            f.name = ttable;
            f.alias = talias;
            return f;
        };
        const auto workItem = [&](const std::string& alias) {
            FromItem f;
            f.schema = "temp";
            f.name = work;
            f.alias = alias;
            return f;
        };
        const auto number = [&](std::size_t k) { return literal(Value(std::int64_t(k)), begin); };
        // CASE WHEN <test of clause k> THEN k ... ELSE -1 END over the clauses of the kinds wanted.
        const auto pick = [&](bool bySource) {
            ExprPtr e = makeExpr(ExprKind::Case);
            for (std::size_t k = 0; k < whens.size(); ++k) {
                if ((whens[k].kind == 2) != bySource)
                    continue;
                ExprPtr test = bySource ? nullptr : isNull(col(tref, "rowid"), whens[k].kind == 0);
                ExprPtr cond = whens[k].condAt ? read(whens[k].condAt, [&] { return expr(); }) : nullptr;
                test = both(std::move(test), std::move(cond));
                e->list.push_back(test ? std::move(test) : literal(Value(std::int64_t(1)), begin));
                e->list.push_back(number(k));
            }
            e->rhs = literal(Value(std::int64_t(-1)), begin);
            e->begin = begin;
            e->end = end;
            settle(*e);
            return e;
        };
        const auto emit = [&](auto&& build) {
            StatementNode node;
            node.arena = std::make_unique<Arena>(tArenaBlock);
            node.begin = begin;
            {
                const ArenaScope scope(node.arena.get());
                node.body = build();
            }
            node.end = end;
            node.writes = true;
            out.push_back(std::move(node));
        };
        const auto dropWork = [&] {
            emit([&] {
                DropStmt d;
                d.kind = DropStmt::Kind::Table;
                d.ifExists = true;
                d.schema = "temp";
                d.name = work;
                return d;
            });
        };
        const auto rowsOf = [&](std::size_t k) {
            // merge_k_ = k: the rows clause k takes.
            return binary(BinaryOp::Eq, col(sref, "merge_k_"), number(k));
        };

        const std::size_t tryBegin = emitStep(out, ScriptStep::Kind::TryBegin);
        const std::string savepoint = "sql_merge_sp_" + std::to_string(plSeq_);
        plSavepointStep(out, ScriptStep::Kind::BlockBegin, savepoint);
        dropWork();
        bool hasTarget = false, hasSource = false;
        for (const When& w : whens) {
            hasSource = hasSource || w.kind == 2;
            hasTarget = hasTarget || w.kind != 2;
        }
        emit([&] {
            CreateTableStmt c;
            c.temp = true;
            c.schema = "temp";
            c.name = work;
            c.asSelect = std::make_unique<SelectStmt>();
            SelectCore core;
            ResultColumn k = column(hasTarget ? pick(false) : literal(Value(std::int64_t(-1)), begin));
            k.alias = "merge_k_";
            core.columns.push_back(std::move(k));
            ResultColumn rid = column(col(tref, "rowid"));
            rid.alias = "merge_rid_";
            core.columns.push_back(std::move(rid));
            ResultColumn star;
            star.star = true;
            star.starTable = sref;
            core.columns.push_back(std::move(star));
            core.from.push_back(source());
            FromItem t = target();
            t.join = JoinType::Left;
            t.on = on();
            core.from.push_back(std::move(t));
            c.asSelect->cores.push_back(std::move(core));
            return c;
        });
        if (hasSource) {
            // The rows of the target that no row of the source matches.
            emit([&] {
                InsertStmt s;
                s.schema = "temp";
                s.table = work;
                s.columns = {"merge_k_", "merge_rid_"};
                s.select = std::make_unique<SelectStmt>();
                SelectCore core;
                core.columns.push_back(column(pick(true)));
                core.columns.push_back(column(col(tref, "rowid")));
                core.from.push_back(target());
                ExprPtr e = makeExpr(ExprKind::Exists);
                e->begin = begin;
                e->end = end;
                e->select = std::make_unique<SelectStmt>();
                SelectCore inner;
                inner.columns.push_back(column(literal(Value(std::int64_t(1)), begin)));
                inner.from.push_back(source());
                inner.where = on();
                e->select->cores.push_back(std::move(inner));
                ExprPtr no = makeExpr(ExprKind::Unary);
                no->op = std::uint8_t(UnaryOp::Not);
                no->begin = begin;
                no->end = end;
                no->lhs = std::move(e);
                settle(*no);
                core.where = std::move(no);
                s.select->cores.push_back(std::move(core));
                return s;
            });
        }
        // A row of the target that two rows of the source would change is an error.
        std::string changing;
        for (std::size_t k = 0; k < whens.size(); ++k)
            if (whens[k].kind == 0 && whens[k].action <= 1)
                changing += (changing.empty() ? "" : ", ") + std::to_string(k);
        if (!changing.empty()) {
            const std::size_t i = emitStep(out, ScriptStep::Kind::Hidden);
            out[i].step->text = "SELECT sql_merge_twice() FROM temp." + std::string(kMssql ? "[" : "\"") + work +
                                (kMssql ? "]" : "\"") + " WHERE merge_k_ IN (" + changing +
                                ") GROUP BY merge_rid_ HAVING count(*) > 1";
        }
        for (std::size_t k = 0; k < whens.size(); ++k) {
            const When& w = whens[k];
            if (w.action == 0) {
                emit([&] {
                    UpdateStmt s;
                    s.schema = tschema;
                    s.table = ttable;
                    s.alias = talias;
                    s.set = read(w.actionAt, [&] {
                        at_ += 2;
                        return setList();
                    });
                    s.from.push_back(workItem(sref));
                    s.where = both(binary(BinaryOp::Eq, col(tref, "rowid"), col(sref, "merge_rid_")), rowsOf(k));
                    return s;
                });
            } else if (w.action == 1) {
                emit([&] {
                    DeleteStmt s;
                    s.schema = tschema;
                    s.table = ttable;
                    s.alias = talias;
                    ExprPtr in = makeExpr(ExprKind::InSelect);
                    in->lhs = col(tref, "rowid");
                    in->begin = begin;
                    in->end = end;
                    in->select = std::make_unique<SelectStmt>();
                    SelectCore core;
                    core.columns.push_back(column(col(sref, "merge_rid_")));
                    core.from.push_back(workItem(sref));
                    core.where = rowsOf(k);
                    in->select->cores.push_back(std::move(core));
                    settle(*in);
                    s.where = std::move(in);
                    return s;
                });
            } else if (w.action == 2) {
                emit([&] {
                    InsertStmt s;
                    s.schema = tschema;
                    s.table = ttable;
                    s.select = std::make_unique<SelectStmt>();
                    SelectCore core;
                    read(w.actionAt, [&] {
                        ++at_;
                        if (acceptPunct("(")) {
                            do
                                s.columns.push_back(name());
                            while (acceptPunct(","));
                            expectPunct(")");
                        }
                        expectKeyword("VALUES");
                        expectPunct("(");
                        do
                            core.columns.push_back(column(expr()));
                        while (acceptPunct(","));
                        return 0;
                    });
                    core.from.push_back(workItem(sref));
                    core.where = rowsOf(k);
                    s.select->cores.push_back(std::move(core));
                    return s;
                });
            }
        }
        // The count of the MERGE: the rows that its clauses changed.
        std::string acting;
        for (std::size_t k = 0; k < whens.size(); ++k)
            if (whens[k].action <= 2)
                acting += (acting.empty() ? "" : ", ") + std::to_string(k);
        const std::size_t counted = emitStep(out, ScriptStep::Kind::Changes);
        out[counted].step->text = "SELECT count(*) FROM temp." + std::string(kMssql ? "[" : "\"") + work +
                                  (kMssql ? "]" : "\"") + " WHERE merge_k_ IN (" + (acting.empty() ? "-2" : acting) + ")";
        dropTempStep(out, work);
        plSavepointStep(out, ScriptStep::Kind::BlockEnd, savepoint);
        const std::size_t tryEnd = emitStep(out, ScriptStep::Kind::TryEnd);
        out[tryBegin].step->target = out.size();
        out[tryBegin].step->end = tryEnd;
        plSavepointStep(out, ScriptStep::Kind::BlockUndo, savepoint);
        emitStep(out, ScriptStep::Kind::Throw);
        emitStep(out, ScriptStep::Kind::CatchEnd);
        out[tryEnd].step->target = out.size();
    }

    /// CREATE, ALTER and DROP of an enum type or a domain: a step that runs the text pg_type_ddl(action, name, if
    /// exists, the rest of the statement) gives back, which checks the rows of the tables a new rule is for.
    void pgTypeStep(std::vector<StatementNode>& out, const char* action, const std::string& name, bool ifFlag)
    {
        const std::uint32_t from = cur().offset;
        int depth = 0;
        while (cur().kind != Tok::End && (depth > 0 || !cur().isPunct(";"))) {
            depth += cur().isPunct("(") ? 1 : cur().isPunct(")") ? -1 : 0;
            ++at_;
        }
        const std::uint32_t to = at_ > 0 && toks_[at_ - 1].offset >= from ? prevEnd() : from;
        const std::size_t i = emitStep(out, ScriptStep::Kind::ExecSql, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            c.push_back(column(pgCallOf("pg_type_ddl", from, pgText(action, from), pgText(name, from),
                                        pgInt(ifFlag ? 1 : 0, from),
                                        pgText(std::string(text_.substr(from, to - from)), from))));
            st.names.emplace_back();
            st.slots.push_back(ScriptStep::kNoSlot);
        });
        out[i].writes = true;
    }

    void pgDrop(std::vector<StatementNode>& out)
    {
        const std::uint32_t begin = cur().offset;
        ++at_;
        if (typed_ && (cur().isKeyword("TEMP") || cur().isKeyword("TEMPORARY") || cur().isKeyword("PERSISTENT")) && peek().isKeyword("SECRET"))
            ++at_;
        if (typed_ && (cur().isKeyword("SEQUENCE") || cur().isKeyword("SECRET") || cur().isKeyword("SCHEMA") || cur().isKeyword("TYPE") || cur().isKeyword("MACRO") || cur().isKeyword("FUNCTION"))) {
            const Token& t = take();
            const DropStmt::Kind kind = t.isKeyword("SEQUENCE") ? DropStmt::Kind::Sequence : t.isKeyword("SECRET") ? DropStmt::Kind::Secret : t.isKeyword("SCHEMA") ? DropStmt::Kind::Schema : t.isKeyword("TYPE") ? DropStmt::Kind::Type : DropStmt::Kind::Macro;
            if (kind == DropStmt::Kind::Macro)
                acceptKeyword("TABLE");
            const bool ifExists = acceptIfExists();
            std::vector<DropStmt> all;
            do {
                DropStmt& s = all.emplace_back();
                s.kind = kind;
                s.ifExists = ifExists;
                if (kind == DropStmt::Kind::Macro && cur().isKeyword("ADD"))
                    s.name = take().text;
                else
                    qualifiedName(s.schema, s.name);
            } while (acceptPunct(","));
            const bool cascade = acceptKeyword("CASCADE") || (acceptKeyword("RESTRICT") && false);
            for (DropStmt& s : all) {
                s.cascade = cascade;
                out.push_back(pgNode(std::move(s), begin));
            }
            return;
        }
        if (cur().isKeyword("TYPE") || cur().isKeyword("DOMAIN")) {
            const bool domain = cur().isKeyword("DOMAIN");
            ++at_;
            const bool ifExists = acceptIfExists();
            std::string names;
            do {
                std::string schema, name;
                qualifiedName(schema, name);
                names += names.empty() ? name : "\n" + name;
            } while (acceptPunct(","));
            pgTypeStep(out, domain ? "drop domain" : "drop type", names, ifExists);
            return;
        }
        if (acceptKeyword("SEQUENCE")) {
            // One step for the list: PostgreSQL drops none when one is missing.
            const bool ifExists = acceptIfExists();
            std::string names;
            do {
                std::string schema, name;
                qualifiedName(schema, name);
                names += names.empty() ? name : "\n" + name;
            } while (acceptPunct(","));
            acceptKeyword("CASCADE") || acceptKeyword("RESTRICT");
            pgSequenceStep(out, "drop", names, ifExists, false);
            return;
        }
        DropStmt::Kind kind;
        if (acceptKeyword("TABLE") || (cur().isKeyword("MATERIALIZED") && peek().isKeyword("VIEW") && (at_ += 2))) {
            kind = DropStmt::Kind::Table;
        } else if (acceptKeyword("VIEW")) {
            kind = DropStmt::Kind::View;
        } else if (acceptKeyword("INDEX")) {
            kind = DropStmt::Kind::Index;
            acceptKeyword("CONCURRENTLY");
        } else if (acceptKeyword("FUNCTION")) {
            kind = DropStmt::Kind::Function;
        } else if (acceptKeyword("PROCEDURE") || acceptKeyword("ROUTINE")) {
            kind = DropStmt::Kind::Procedure;
        } else if (acceptKeyword("TRIGGER")) {
            kind = DropStmt::Kind::Trigger;
        } else if (cur().isKeyword("EXTENSION") || cur().isKeyword("SCHEMA") || cur().isKeyword("ROLE") ||
                   cur().isKeyword("USER") || cur().isKeyword("OWNED") || cur().isKeyword("DATABASE")) {
            pgIgnore(out);
            return;
        } else {
            throw Error(ErrorCode::Unsupported, "DROP " + pgUpper(cur().text) + " is not supported");
        }
        const bool ifExists = acceptIfExists();
        do {
            DropStmt s;
            s.kind = kind;
            s.ifExists = ifExists;
            qualifiedName(s.schema, s.name);
            if ((kind == DropStmt::Kind::Function || kind == DropStmt::Kind::Procedure) && cur().isPunct("("))
                skipParenthesized();
            if (kind == DropStmt::Kind::Trigger && acceptKeyword("ON")) {
                std::string schema, table;
                qualifiedName(schema, table);
            }
            out.push_back(pgNode(std::move(s), begin));
        } while (acceptPunct(","));
        acceptKeyword("CASCADE") || acceptKeyword("RESTRICT");
    }

    /// ALTER [COLUMN] c (after ALTER TABLE t ALTER): [SET DATA] TYPE type [COLLATE c] [USING expr], SET DEFAULT expr,
    /// DROP DEFAULT, SET NOT NULL, DROP NOT NULL. False for a change of no effect here (SET STATISTICS, SET STORAGE,
    /// SET/RESET (options)); the caller skips it.
    bool pgAlterColumn(AlterTableStmt& s)
    {
        acceptKeyword("COLUMN");
        s.action = AlterTableStmt::Action::AlterColumn;
        s.column = name();
        if (cur().isKeyword("SET") && peek().isKeyword("DATA") && peek(2).isKeyword("TYPE"))
            at_ += 2;
        if (acceptKeyword("TYPE")) {
            s.change = AlterTableStmt::ColumnChange::Type;
            s.typeBegin = cur().offset;
            const PgType t = pgType();
            if (t.base.empty())
                fail();
            if (acceptKeyword("COLLATE"))
                (void)name();
            s.typeEnd = prevEnd();
            if (acceptKeyword("USING")) {
                s.usingBegin = cur().offset;
                (void)expr();
                s.usingEnd = prevEnd();
            }
            return true;
        }
        if (acceptKeyword("SET")) {
            if (acceptKeyword("DEFAULT")) {
                s.change = AlterTableStmt::ColumnChange::SetDefault;
                s.exprBegin = cur().offset;
                (void)expr();
                s.exprEnd = prevEnd();
                return true;
            }
            if (cur().isKeyword("NOT") && peek().isKeyword("NULL")) {
                at_ += 2;
                s.change = AlterTableStmt::ColumnChange::SetNotNull;
                return true;
            }
            if (cur().isKeyword("STATISTICS") || cur().isKeyword("STORAGE") || cur().isKeyword("COMPRESSION") ||
                cur().isPunct("("))
                return false;
            throw Error(ErrorCode::Unsupported, "ALTER TABLE ... ALTER COLUMN ... SET " + pgUpper(cur().text) +
                                                    " is not supported");
        }
        if (acceptKeyword("DROP")) {
            if (acceptKeyword("DEFAULT")) {
                s.change = AlterTableStmt::ColumnChange::DropDefault;
                return true;
            }
            if (cur().isKeyword("NOT") && peek().isKeyword("NULL")) {
                at_ += 2;
                s.change = AlterTableStmt::ColumnChange::DropNotNull;
                return true;
            }
            throw Error(ErrorCode::Unsupported, "ALTER TABLE ... ALTER COLUMN ... DROP " + pgUpper(cur().text) +
                                                    " is not supported");
        }
        if (cur().isKeyword("RESET") && peek().isPunct("("))
            return false;
        throw Error(ErrorCode::Unsupported, "ALTER TABLE ... ALTER COLUMN ... " + pgUpper(cur().text) + " is not supported");
    }

    /// ALTER TABLE [IF EXISTS] [ONLY] name action [, action]: ADD [COLUMN] [IF NOT EXISTS], DROP [COLUMN] [IF EXISTS],
    /// RENAME [COLUMN] a TO b, RENAME TO, ALTER [COLUMN]. OWNER TO and the other ALTERs of no effect here are read.
    void pgAlter(std::vector<StatementNode>& out)
    {
        const std::uint32_t begin = cur().offset;
        if (peek().isKeyword("SEQUENCE")) {
            at_ += 2;
            const bool ifExists = acceptIfExists();
            std::string schema, name;
            qualifiedName(schema, name);
            pgSequenceStep(out, "alter", name, ifExists);
            return;
        }
        if (peek().isKeyword("TYPE") || peek().isKeyword("DOMAIN")) {
            std::size_t k = 2;
            while (peek(k).kind != Tok::End && !peek(k).isPunct(";") && !peek(k).isKeyword("OWNER") &&
                   !peek(k).isKeyword("SCHEMA"))
                ++k;
            if (!peek(k).isKeyword("OWNER") && !peek(k).isKeyword("SCHEMA")) {
                const bool domain = peek().isKeyword("DOMAIN");
                at_ += 2;
                std::string schema, name;
                qualifiedName(schema, name);
                pgTypeStep(out, domain ? "alter domain" : "alter type", name, false);
                return;
            }
        }
        if (typed_ && peek().isKeyword("VIEW")) {
            at_ += 2;
            AlterTableStmt s;
            s.view = true;
            s.tableIfExists = acceptIfExists();
            qualifiedName(s.schema, s.table);
            expectKeyword("RENAME");
            expectKeyword("TO");
            s.newName = name();
            out.push_back(pgNode(std::move(s), begin));
            return;
        }
        if (!peek().isKeyword("TABLE")) {
            std::size_t k = 1;
            while (peek(k).kind != Tok::End && !peek(k).isPunct(";") && !peek(k).isKeyword("OWNER"))
                ++k;
            if (peek(k).isKeyword("OWNER")) {
                pgIgnore(out);
                return;
            }
            throw Error(ErrorCode::Unsupported, "ALTER " + pgUpper(peek().text) + " is not supported");
        }
        at_ += 2;
        const bool tableIfExists = acceptIfExists();
        acceptKeyword("ONLY");
        std::string schema, table;
        qualifiedName(schema, table);
        acceptPunct("*");
        do {
            AlterTableStmt s;
            s.schema = schema;
            s.table = table;
            s.tableIfExists = tableIfExists;
            // Typed parse: s.a.b is a field of the column s.
            const auto path = [&] {
                while (typed_ && acceptPunct("."))
                    s.path.push_back(name());
            };
            if (acceptKeyword("RENAME")) {
                if (acceptKeyword("TO")) {
                    s.action = AlterTableStmt::Action::RenameTable;
                    s.newName = name();
                } else {
                    if (acceptKeyword("CONSTRAINT")) {
                        s.action = AlterTableStmt::Action::RenameConstraint;
                        s.column = name();
                        expectKeyword("TO");
                        s.newName = name();
                        out.push_back(pgNode(std::move(s), begin));
                        continue;
                    }
                    acceptKeyword("COLUMN");
                    s.action = AlterTableStmt::Action::RenameColumn;
                    s.column = name();
                    path();
                    expectKeyword("TO");
                    s.newName = name();
                }
            } else if (acceptKeyword("ADD")) {
                if (cur().isKeyword("CONSTRAINT") || cur().isKeyword("PRIMARY") || cur().isKeyword("UNIQUE") ||
                    cur().isKeyword("CHECK") || cur().isKeyword("FOREIGN") || cur().isKeyword("EXCLUDE")) {
                    {
                        std::size_t k = cur().isKeyword("CONSTRAINT") ? 2 : 0;
                        if (peek(k).isKeyword("EXCLUDE"))
                            throw Error(ErrorCode::Unsupported, "EXCLUDE constraints are not supported");
                        if ((peek(k).isKeyword("UNIQUE") && peek(k + 1).isKeyword("USING")) ||
                            (peek(k).isKeyword("PRIMARY") && peek(k + 2).isKeyword("USING")))
                            throw Error(ErrorCode::Unsupported, "ADD CONSTRAINT ... USING INDEX is not supported");
                    }
                    s.action = AlterTableStmt::Action::AddConstraint;
                    s.defBegin = cur().offset;
                    s.constraint = std::make_unique<TableConstraint>(tableConstraint());
                    s.defEnd = prevEnd();
                    // What only changes how PostgreSQL checks it; NOT VALID leaves the rows there unchecked.
                    for (;;) {
                        if (cur().isKeyword("NOT") && peek().isKeyword("VALID")) {
                            at_ += 2;
                            s.notValid = true;
                        } else if (cur().isKeyword("NO") && peek().isKeyword("INHERIT")) {
                            at_ += 2;
                        } else if (cur().isKeyword("NOT") && peek().isKeyword("DEFERRABLE")) {
                            at_ += 2;
                        } else if (acceptKeyword("DEFERRABLE")) {
                        } else if (acceptKeyword("INITIALLY")) {
                            acceptKeyword("DEFERRED") || acceptKeyword("IMMEDIATE");
                        } else {
                            break;
                        }
                    }
                    if (s.notValid && s.constraint->kind != TableConstraint::Kind::Check &&
                        s.constraint->kind != TableConstraint::Kind::ForeignKey)
                        throw Error(ErrorCode::Unsupported, "only CHECK and FOREIGN KEY constraints can be NOT VALID");
                    out.push_back(pgNode(std::move(s), begin));
                    continue;
                }
                acceptKeyword("COLUMN");
                s.ifExists = acceptIfNotExists();
                s.action = AlterTableStmt::Action::AddColumn;
                if (typed_ && peek().isPunct(".")) {
                    s.column = name();
                    ++at_;
                    while (peek().isPunct(".")) {
                        s.path.push_back(name());
                        ++at_;
                    }
                }
                s.defBegin = cur().offset;
                s.def = std::make_unique<ColumnDef>(columnDef());
                s.defEnd = prevEnd();
            } else if (acceptKeyword("DROP")) {
                if (acceptKeyword("CONSTRAINT")) {
                    s.action = AlterTableStmt::Action::DropConstraint;
                    s.ifExists = acceptIfExists();
                    s.column = name();
                    acceptKeyword("CASCADE") || acceptKeyword("RESTRICT");
                    out.push_back(pgNode(std::move(s), begin));
                    continue;
                }
                acceptKeyword("COLUMN");
                s.ifExists = acceptIfExists();
                s.action = AlterTableStmt::Action::DropColumn;
                s.column = name();
                path();
                acceptKeyword("CASCADE") || acceptKeyword("RESTRICT");
            } else if (acceptKeyword("VALIDATE")) {
                expectKeyword("CONSTRAINT");
                s.action = AlterTableStmt::Action::ValidateConstraint;
                s.column = name();
            } else if (acceptKeyword("ALTER")) {
                if (cur().isKeyword("CONSTRAINT")) {
                    // ALTER CONSTRAINT name [NOT] DEFERRABLE ...: every check here is immediate.
                    while (cur().kind != Tok::End && !cur().isPunct(";") && !cur().isPunct(","))
                        ++at_;
                    emitStep(out, ScriptStep::Kind::Nop);
                    continue;
                }
                if (!pgAlterColumn(s)) {
                    // SET STATISTICS, SET STORAGE, SET (options), RESET (options): how PostgreSQL stores the column.
                    while (cur().kind != Tok::End && !cur().isPunct(";") && !cur().isPunct(","))
                        ++at_;
                    emitStep(out, ScriptStep::Kind::Nop);
                    continue;
                }
            } else if (cur().isKeyword("OWNER") || cur().isKeyword("SET") || cur().isKeyword("ENABLE") ||
                       cur().isKeyword("DISABLE") || cur().isKeyword("REPLICA") || cur().isKeyword("CLUSTER")) {
                if (cur().isKeyword("SET") && (peek().isKeyword("DATA") || peek().isKeyword("NOT") || peek().isKeyword("DEFAULT")))
                    throw Error(ErrorCode::Unsupported, "ALTER TABLE ... SET " + pgUpper(peek().text) + " is not supported");
                while (cur().kind != Tok::End && !cur().isPunct(";") && !cur().isPunct(","))
                    ++at_;
                emitStep(out, ScriptStep::Kind::Nop);
                continue;
            } else {
                throw Error(ErrorCode::Unsupported, "ALTER TABLE ... " + pgUpper(cur().text) + " is not supported");
            }
            out.push_back(pgNode(std::move(s), begin));
        } while (acceptPunct(","));
    }

    /// DO [LANGUAGE plpgsql] $$ block $$: the tokens of the block go in place of the string, so that the
    /// statements of the block are statements of this batch, with their spans in its text.
    void pgDo(std::vector<StatementNode>& out)
    {
        ++at_;  // DO
        if (acceptKeyword("LANGUAGE"))
            pgLanguage(name());
        if (cur().kind != Tok::String)
            fail();
        const Token s = cur();
        if (text_[s.offset] != '$') {
            // DO '...': the value runs as a batch of its own.
            std::string tag = "$pg$";
            while (s.value.toText().find(tag) != std::string::npos)
                tag.insert(tag.size() - 1, "x");
            emitStep(out, ScriptStep::Kind::ExecSql, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                ++at_;
                c.push_back(column(pgText("DO " + tag + s.value.toText() + tag, s.offset)));
                st.names.emplace_back();
                st.slots.push_back(ScriptStep::kNoSlot);
            });
            if (acceptKeyword("LANGUAGE"))
                pgLanguage(name());
            return;
        }
        const std::size_t tagLength = text_.find('$', s.offset + 1) - s.offset + 1;
        const std::uint32_t contentBegin = s.offset + std::uint32_t(tagLength);
        const std::uint32_t contentLength = s.length - std::uint32_t(2 * tagLength);
        std::vector<Token> inner;
        tokenizeInto(text_.substr(contentBegin, contentLength), inner);
        inner.pop_back();
        for (Token& k : inner)
            k.offset += contentBegin;
        const std::size_t at = at_;
        toks_.erase(toks_.begin() + std::ptrdiff_t(at));
        toks_.insert(toks_.begin() + std::ptrdiff_t(at), std::make_move_iterator(inner.begin()),
                     std::make_move_iterator(inner.end()));
        if (toks_.size() > kMaxTokens)
            throw Error(ErrorCode::SyntaxError, "statement has too many tokens");
        const std::size_t end = at + inner.size();  // the first token after the block
        const bool outer = !plpgsql_;
        plpgsql_ = true;
        const std::size_t first = out.size();
        plScopes_.push_back(PlScope{});
        plTopBlock(out, end);
        plScopes_.pop_back();
        plPatchRecords(out, first);
        plpgsql_ = !outer;
        if (acceptKeyword("LANGUAGE"))
            pgLanguage(name());
    }

    static std::uint8_t pgLanguage(const std::string& lang)
    {
        if (equalsNoCase(lang, "plpgsql"))
            return 1;
        if (equalsNoCase(lang, "sql"))
            return 2;
        throw Error(ErrorCode::Unsupported, "language \"" + lang + "\" is not supported");
    }

    /// The block of a DO or of a PL/pgSQL function, up to the token `end`.
    void plTopBlock(std::vector<StatementNode>& out, std::size_t end)
    {
        std::string label = plLabel();
        if (!cur().isKeyword("DECLARE") && !cur().isKeyword("BEGIN"))
            fail();
        plBlock(out, std::move(label));
        // END's ';' is optional: the one after the closing $$ belongs to the statement.
        if (at_ < end)
            acceptPunct(";");
        if (at_ != end)
            fail();
    }

    // ------------------------------------------------------- routines ---

    bool pgRoutineAhead() const
    {
        std::size_t k = 1;
        if (peek(k).isKeyword("OR") && peek(k + 1).isKeyword("REPLACE"))
            k += 2;
        return peek(k).isKeyword("FUNCTION") || peek(k).isKeyword("PROCEDURE");
    }

    /// CREATE [OR REPLACE] {FUNCTION | PROCEDURE} name (params) [RETURNS ...] options: up to the end of the
    /// statement. The body is the string after AS ($$...$$ or '...'), or RETURN expression, or BEGIN ATOMIC ... END.
    void pgRoutineHead(RoutineDef& d)
    {
        d.pg = true;
        expectKeyword("CREATE");
        if (acceptKeyword("OR")) {
            expectKeyword("REPLACE");
            d.orAlter = true;
        }
        if (acceptKeyword("FUNCTION")) {
            d.function = d.body.function = true;
        } else {
            expectKeyword("PROCEDURE");
            d.body.pgProcedure = true;
        }
        qualifiedName(d.schema, d.name);
        expectPunct("(");
        std::vector<std::pair<std::string, std::string>> outs;
        if (!cur().isPunct(")")) {
            do {
                bool isOut = false;
                if (acceptKeyword("IN")) {
                } else if (acceptKeyword("OUT")) {
                    isOut = true;
                } else if (acceptKeyword("INOUT") || acceptKeyword("VARIADIC")) {
                    throw Error(ErrorCode::Unsupported, "INOUT and VARIADIC parameters are not supported");
                }
                RoutineParam p;
                const Token& a = cur();
                const Token& b = peek();
                const bool twoWordType = (a.isKeyword("DOUBLE") && b.isKeyword("PRECISION")) ||
                                         ((a.isKeyword("CHARACTER") || a.isKeyword("CHAR") || a.isKeyword("BIT")) &&
                                          b.isKeyword("VARYING")) ||
                                         ((a.isKeyword("TIMESTAMP") || a.isKeyword("TIME")) &&
                                          (b.isKeyword("WITH") || b.isKeyword("WITHOUT")));
                if (a.kind == Tok::Identifier && b.kind == Tok::Identifier && !twoWordType && !b.isKeyword("DEFAULT"))
                    p.name = toLower(take().text);
                const PgType type = pgType();
                if (type.base.empty())
                    fail();
                p.type = type.text;
                if (acceptKeyword("DEFAULT") || acceptPunct("=")) {
                    const std::uint32_t from = cur().offset;
                    (void)expr();
                    p.defaultSql = std::string(text_.substr(from, prevEnd() - from));
                    p.hasDefault = true;
                }
                if (isOut) {
                    if (p.name.empty())
                        throw Error(ErrorCode::Unsupported, "an OUT parameter needs a name");
                    outs.emplace_back(p.name, p.type);
                    continue;
                }
                if (p.name.empty())
                    p.name = "$" + std::to_string(d.params.size() + 1);
                d.body.pgParams.push_back(p.name);
                d.body.pgParamTypes.push_back(p.type);
                d.params.push_back(std::move(p));
            } while (acceptPunct(","));
        }
        expectPunct(")");
        bool setof = false;
        std::string setofType;
        if (acceptKeyword("RETURNS")) {
            if (!d.function)
                fail();
            if (acceptKeyword("TABLE")) {
                d.table = true;
                expectPunct("(");
                do {
                    std::string column = toLower(name());
                    const PgType type = pgType();
                    if (type.base.empty())
                        fail();
                    d.body.returnColumns.push_back(std::move(column));
                    d.body.returnTypes.push_back(type.text);
                } while (acceptPunct(","));
                expectPunct(")");
            } else {
                setof = acceptKeyword("SETOF");
                const PgType type = pgType();
                if (type.base.empty())
                    fail();
                if (setof) {
                    d.table = true;
                    setofType = type.text;
                } else if (type.base != "VOID") {
                    d.returnType = type.text;
                    d.body.pgReturnType = type.text;
                }
            }
        }
        if (!outs.empty()) {
            if (d.table || !d.returnType.empty() || !d.function)
                throw Error(ErrorCode::Unsupported, "OUT parameters are supported only in place of RETURNS");
            if (outs.size() == 1) {
                d.returnType = d.body.pgReturnType = outs[0].second;
                d.body.returnColumns.push_back(outs[0].first);  // the variable that RETURN gives
                d.body.returnTypes.push_back(outs[0].second);
            } else {
                // Several OUT parameters: a function that gives one row.
                d.table = true;
                for (auto& o : outs) {
                    d.body.returnColumns.push_back(o.first);
                    d.body.returnTypes.push_back(o.second);
                }
            }
        }
        std::uint8_t language = 0;
        bool haveBody = false;
        for (;;) {
            if (acceptKeyword("LANGUAGE")) {
                const Token& l = cur();
                language = pgLanguage(l.kind == Tok::String ? l.value.toText() : l.text);
                ++at_;
            } else if (acceptKeyword("AS")) {
                if (cur().kind != Tok::String)
                    fail();
                const Token& s = take();
                d.bodyText = s.value.toText();
                d.bodyBegin = s.offset;
                d.bodyEnd = s.offset + s.length;
                haveBody = true;
                if (acceptPunct(","))
                    throw Error(ErrorCode::Unsupported, "a function in an object file is not supported");
            } else if (cur().isKeyword("RETURN")) {
                // RETURN expression: an SQL function of one SELECT.
                ++at_;
                const std::uint32_t from = cur().offset;
                (void)expr();
                d.bodyText = "SELECT " + std::string(text_.substr(from, prevEnd() - from));
                d.bodyBegin = from;
                d.bodyEnd = prevEnd();
                haveBody = true;
                if (!language)
                    language = 2;
            } else if (cur().isKeyword("BEGIN") && peek().isKeyword("ATOMIC")) {
                at_ += 2;
                const std::uint32_t from = cur().offset;
                int depth = 0;
                while (cur().kind != Tok::End) {
                    if (cur().isKeyword("CASE") || (cur().isKeyword("BEGIN")))
                        ++depth;
                    else if (cur().isKeyword("END")) {
                        if (depth == 0)
                            break;
                        --depth;
                    }
                    ++at_;
                }
                const std::uint32_t to = cur().offset;
                expectKeyword("END");
                d.bodyText = std::string(text_.substr(from, to - from));
                d.bodyBegin = from;
                d.bodyEnd = to;
                haveBody = true;
                if (!language)
                    language = 2;
            } else if (acceptKeyword("IMMUTABLE") || acceptKeyword("STABLE") || acceptKeyword("VOLATILE") ||
                       acceptKeyword("STRICT") || acceptKeyword("LEAKPROOF") || acceptKeyword("WINDOW")) {
            } else if (acceptKeyword("NOT")) {
                expectKeyword("LEAKPROOF");
            } else if (acceptKeyword("CALLED") || (cur().isKeyword("RETURNS") && peek().isKeyword("NULL") && (++at_, true))) {
                // CALLED ON NULL INPUT, RETURNS NULL ON NULL INPUT
                acceptKeyword("NULL");
                expectKeyword("ON");
                expectKeyword("NULL");
                expectKeyword("INPUT");
            } else if (acceptKeyword("EXTERNAL") || acceptKeyword("SECURITY")) {
                acceptKeyword("SECURITY");
                if (!acceptKeyword("INVOKER"))
                    expectKeyword("DEFINER");
            } else if (acceptKeyword("PARALLEL")) {
                ++at_;
            } else if (acceptKeyword("COST") || acceptKeyword("ROWS")) {
                if (cur().kind != Tok::Number)
                    fail();
                ++at_;
            } else if (acceptKeyword("SUPPORT")) {
                std::string schema, fn;
                qualifiedName(schema, fn);
            } else if (acceptKeyword("SET")) {
                (void)name();
                while (acceptPunct("."))
                    (void)name();
                if (acceptKeyword("FROM")) {
                    expectKeyword("CURRENT");
                } else {
                    if (!acceptKeyword("TO"))
                        expectPunct("=");
                    do
                        ++at_;
                    while (acceptPunct(","));
                }
            } else {
                break;
            }
        }
        if (!haveBody)
            fail();
        if (!language)
            throw Error(ErrorCode::SyntaxError, "no language specified");
        d.body.pgLanguage = language;
        if (setof) {
            if (language == 2) {
                d.body.inlineTable = true;
            } else {
                const PgType t = pgTypeOf(setofType);
                if (t.rowType || !(pgIntBits(t.base) || pgIs(t.base, {"TEXT", "VARCHAR", "NUMERIC", "BOOLEAN", "BOOL", "DATE",
                                                                       "TIMESTAMP", "TIMESTAMPTZ", "UUID", "JSON", "JSONB",
                                                                       "REAL", "FLOAT8", "DOUBLE PRECISION", "BYTEA",
                                                                       "CHARACTER VARYING", "INTERVAL", "TIME"})))
                    throw Error(ErrorCode::Unsupported, "a PL/pgSQL function that RETURNS SETOF a row type is not supported; "
                                                        "use RETURNS TABLE (...)");
                d.body.returnColumns.push_back(toLower(d.name));
                d.body.returnTypes.push_back(setofType);
            }
        } else if (d.table && language == 2) {
            d.body.inlineTable = true;
        }
        if (d.body.pgReturnType == "trigger" || equalsNoCase(d.body.pgReturnType, "trigger"))
            d.body.pgReturnType = "TRIGGER";
    }

    RoutineDef pgRoutine()
    {
        RoutineDef d;
        pgRoutineHead(d);
        if (cur().kind != Tok::End && !cur().isPunct(";"))
            fail();
        return d;
    }

    void pgCreateRoutine(std::vector<StatementNode>& out)
    {
        const std::uint32_t begin = cur().offset;
        RoutineDef d;
        pgRoutineHead(d);
        if (cur().kind != Tok::End && !cur().isPunct(";"))
            fail();
        if (d.body.pgReturnType != "TRIGGER") {
            // The errors of the body show now, not at the first call.
            Parser body(d.bodyText);
            body.bodyKind(d.body);
            body.body_.function = d.function;
            (void)body.pgAll();
        }
        CreateRoutineStmt s;
        s.function = d.function;
        s.orAlter = d.orAlter;
        s.schema = std::move(d.schema);
        s.name = std::move(d.name);
        out.push_back(pgNode(std::move(s), begin));
    }

    /// CALL name(args), with arguments by position or by name (name => value).
    void pgCallStatement(std::vector<StatementNode>& out)
    {
        emitStep(out, ScriptStep::Kind::Exec, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            std::string schema;
            qualifiedName(schema, st.name);
            expectPunct("(");
            if (!cur().isPunct(")")) {
                do {
                    std::string param;
                    if (cur().kind == Tok::Identifier && (peek().isPunct("=>") || peek().isPunct(":="))) {
                        param = toLower(take().text);
                        ++at_;
                    }
                    c.push_back(column(expr()));
                    st.names.push_back(std::move(param));
                    st.slots.push_back(ScriptStep::kNoSlot);
                } while (acceptPunct(","));
            }
            expectPunct(")");
        });
    }

    /// The body of an SQL function: a scalar function returns the first column of the first row of its last
    /// statement.
    void sqlBodyEnd(std::vector<StatementNode>& out)
    {
        if (out.empty() || body_.inlineTable || !body_.function || body_.pgReturnType.empty() ||
            body_.pgReturnType == "TRIGGER")
            return;
        StatementNode& last = out.back();
        auto* sel = std::get_if<SelectStmt>(&last.body);
        const bool returning = (std::holds_alternative<InsertStmt>(last.body) && !std::get<InsertStmt>(last.body).returning.empty()) ||
                               (std::holds_alternative<UpdateStmt>(last.body) && !std::get<UpdateStmt>(last.body).returning.empty()) ||
                               (std::holds_alternative<DeleteStmt>(last.body) && !std::get<DeleteStmt>(last.body).returning.empty());
        if ((!sel && !returning) || last.step)
            throw Error(ErrorCode::SyntaxError, "return type mismatch in function declared to return " + body_.pgReturnType +
                                                    ": the final statement must be a SELECT or INSERT/UPDATE/DELETE RETURNING");
        if (sel && sel->cores.size() == 1 && sel->cores[0].values.empty() && sel->cores[0].columns.size() == 1 &&
            sel->cores[0].columns[0].expr) {
            const ArenaScope scope(last.arena.get());
            ResultColumn& rc = sel->cores[0].columns[0];
            const std::uint32_t begin = rc.expr->begin;
            rc.expr = pgConvert(std::move(rc.expr), pgTypeOf(body_.pgReturnType), begin);
        }
        last.step = std::make_unique<ScriptStep>();
        last.step->kind = ScriptStep::Kind::Return;
        last.step->query = true;
    }

    // ------------------------------------------------------- PL/pgSQL ---

    struct PlVar
    {
        std::string name;  ///< lower case
        std::size_t slot = 0;
        PgType type;
        bool record = false;
        bool constant = false;
    };
    struct PlScope
    {
        std::string label;
        std::vector<PlVar> vars;
    };
    struct PlLoop
    {
        std::string label;
        std::vector<std::size_t> exits, continues;
        std::size_t exceptions = 0;  ///< the EXCEPTION blocks around the loop
    };

    /// A new variable slot. The spelling is the name of a parameter, or a name that no query can spell.
    std::size_t plNewSlot(const std::string& spelling)
    {
        const std::size_t slot = parameterIndex(spelling);
        if (declared_.size() <= slot)
            declared_.resize(slot + 1);
        declared_[slot] = 1;
        return slot;
    }

    PlVar& plDeclare(const std::string& name, const PgType& type, bool record = false)
    {
        PlScope& scope = plScopes_.back();
        // The first variable of a name is its name; one that hides another gets a name of its own.
        const bool shadows = plFind(name) != nullptr;
        PlVar v;
        v.name = toLower(name);
        v.type = type;
        v.record = record;
        v.slot = plNewSlot(shadows || record || name.empty() || name[0] == '$' ? "#" + v.name + "#" + std::to_string(++plSeq_)
                                                                               : v.name);
        scope.vars.push_back(std::move(v));
        return scope.vars.back();
    }

    const PlVar* plFind(std::string_view name, const std::string* label = nullptr) const
    {
        for (auto s = plScopes_.rbegin(); s != plScopes_.rend(); ++s) {
            if (label && !equalsNoCase(s->label, *label))
                continue;
            for (auto v = s->vars.rbegin(); v != s->vars.rend(); ++v)
                if (equalsNoCase(v->name, name))
                    return &*v;
        }
        return nullptr;
    }

    ExprPtr plParam(std::size_t slot, const std::string& visible, std::uint32_t begin)
    {
        ExprPtr e = makeExpr(ExprKind::Parameter);
        e->param = slot;
        e->name = paramNames_[slot];
        e->begin = begin;
        e->end = prevEnd();
        pgNames_[e.get()] = visible;
        return e;
    }

    /// The slot of rec.field: made at the first use. The steps that fill the record learn its fields at the end.
    std::size_t plField(const PlVar& rec, const std::string& field)
    {
        auto& fields = plRecords_[rec.slot];
        const std::string f = toLower(field);
        for (const auto& known : fields)
            if (known.first == f)
                return known.second;
        const std::size_t slot = plNewSlot("#" + rec.name + "." + f + "#" + std::to_string(rec.slot));
        fields.emplace_back(f, slot);
        return slot;
    }

    /// A variable, rec.field, label.variable, or FOUND, SQLERRM and SQLSTATE; null for any other name.
    ExprPtr plVariable()
    {
        const Token& t = cur();
        if (t.kind != Tok::Identifier || (!t.quoted && t.reserved) || peek().isPunct("("))
            return nullptr;
        const std::uint32_t begin = t.offset;
        const std::string nm = t.text;
        if (peek().isPunct(".") && peek(2).kind == Tok::Identifier) {
            const std::string second = peek(2).text;
            if (peek(3).isPunct("(") || peek(3).isPunct("."))
                return nullptr;
            if (const PlVar* v = plFind(nm); v && v->record) {
                at_ += 3;
                return plParam(plField(*v, second), toLower(second), begin);
            }
            if (const PlVar* v = plFind(second, &nm); v && !v->record) {
                at_ += 3;
                return plParam(v->slot, v->name, begin);
            }
            return nullptr;
        }
        if (peek().isPunct("."))
            return nullptr;
        if (const PlVar* v = plFind(nm)) {
            if (v->record)
                failWith("the record variable \"" + nm + "\" is read as " + nm + ".field");
            ++at_;
            return plParam(v->slot, v->name, begin);
        }
        if (!t.quoted && plpgsql_) {
            if (t.isKeyword("FOUND")) {
                ++at_;
                return pgNamed(pgCall("pg_found", begin, {}), "found");
            }
            if (t.isKeyword("SQLERRM")) {
                ++at_;
                return pgNamed(pgCall("pg_sqlerrm", begin, {}), "sqlerrm");
            }
            if (t.isKeyword("SQLSTATE")) {
                ++at_;
                return pgNamed(pgCall("pg_sqlstate", begin, {}), "sqlstate");
            }
        }
        return nullptr;
    }

    /// The parameters of the routine, and the columns of RETURNS TABLE, are variables of the outermost scope. The
    /// parameters take the first slots in order, so $n is slot n - 1.
    void plDeclareParams()
    {
        plScopes_.push_back(PlScope{});
        for (std::size_t i = 0; i < body_.pgParams.size(); ++i) {
            const std::string& p = body_.pgParams[i];
            PlVar v;
            v.name = p;
            v.type = pgTypeOf(i < body_.pgParamTypes.size() ? body_.pgParamTypes[i] : std::string());
            v.slot = parameterIndex(p);
            if (v.slot != i)
                failWith("parameter name \"" + p + "\" used more than once");
            if (declared_.size() <= v.slot)
                declared_.resize(v.slot + 1);
            plScopes_.back().vars.push_back(std::move(v));
        }
        for (std::size_t i = 0; i < body_.returnColumns.size(); ++i)
            plDeclare(body_.returnColumns[i], pgTypeOf(i < body_.returnTypes.size() ? body_.returnTypes[i] : std::string()));
    }

    void plRoutineBody(std::vector<StatementNode>& out)
    {
        plpgsql_ = true;
        plDeclareParams();
        std::string label = plLabel();
        if (!cur().isKeyword("DECLARE") && !cur().isKeyword("BEGIN"))
            fail();
        plBlock(out, std::move(label));
        acceptPunct(";");
        if (cur().kind != Tok::End)
            fail();
        // A function that gives a value and ends with no RETURN is an error.
        if (body_.function && !body_.pgReturnType.empty() && body_.pgReturnType != "TRIGGER" &&
            (body_.returnColumns.size() != 1)) {
            emitStep(out, ScriptStep::Kind::Throw, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                c.push_back(column(pgInt(50000, at)));
                c.push_back(column(pgText("control reached end of function without RETURN", at)));
                c.push_back(column(pgInt(1, at)));
                c.push_back(column(pgText("2F005", at)));
            });
        } else if (body_.function && body_.returnColumns.size() == 1 && !body_.pgReturnType.empty()) {
            // One OUT parameter: its value.
            plReturnOut(out);
        }
        plPatchRecords(out, 0);
        plScopes_.pop_back();
        plpgsql_ = false;
    }

    /// The fields of each record that the body names go to the steps that fill it, by name.
    void plPatchRecords(std::vector<StatementNode>& out, std::size_t from)
    {
        for (const auto& fill : plRecordFills_) {
            if (fill.first < from)
                continue;
            ScriptStep& st = *out[fill.first].step;
            st.names.clear();
            st.slots.clear();
            for (const auto& f : plRecords_[fill.second]) {
                st.names.push_back(f.first);
                st.slots.push_back(std::uint32_t(f.second));
            }
            if (st.slots.empty()) {
                // No field is read: the row goes nowhere (an empty list would make FETCH give the row as a result).
                st.names.push_back("\x01");
                st.slots.push_back(std::uint32_t(plNewSlot("#none#" + std::to_string(++plSeq_))));
            }
        }
    }

    /// <<label>> before a block or a loop.
    std::string plLabel()
    {
        if (cur().isPunct("<<") && peek().kind == Tok::Identifier && peek(2).isPunct(">>")) {
            std::string l = toLower(peek().text);
            at_ += 3;
            return l;
        }
        return std::string();
    }

    /// The statements up to a word that ends them (END, ELSE, ELSIF, WHEN, EXCEPTION); each ends with ';'.
    template <class Stop>
    void plStatements(std::vector<StatementNode>& out, Stop&& stop)
    {
        for (;;) {
            while (acceptPunct(";")) {
            }
            if (stop(cur()))
                return;
            if (cur().kind == Tok::End)
                fail();
            plStatement(out);
            if (!cur().isPunct(";"))
                fail();
            ++at_;
        }
    }

    /// True when the block that starts here (after BEGIN) has an EXCEPTION part.
    bool plHasHandler() const
    {
        int depth = 0;
        for (std::size_t k = at_; k < toks_.size() && toks_[k].kind != Tok::End; ++k) {
            const Token& t = toks_[k];
            if (t.isKeyword("BEGIN") || t.isKeyword("CASE")) {
                ++depth;
            } else if (t.isKeyword("END")) {
                const Token& n = toks_[std::min(k + 1, toks_.size() - 1)];
                if (n.isKeyword("IF") || n.isKeyword("LOOP")) {
                    ++k;
                    continue;
                }
                if (n.isKeyword("CASE"))
                    ++k;
                if (depth == 0)
                    return false;
                --depth;
            } else if (depth == 0 && t.isKeyword("EXCEPTION") && k > 0 &&
                       (toks_[k - 1].isPunct(";") || toks_[k - 1].isKeyword("BEGIN"))) {
                return true;
            }
        }
        return false;
    }

    void plSavepointStep(std::vector<StatementNode>& out, ScriptStep::Kind kind, const std::string& name)
    {
        out[emitStep(out, kind)].step->name = name;
    }

    /// [DECLARE declarations] BEGIN statements [EXCEPTION WHEN ... THEN statements] END [label]. With EXCEPTION,
    /// the block is a savepoint: an error that a handler takes undoes what the block did.
    void plBlock(std::vector<StatementNode>& out, std::string label)
    {
        plScopes_.push_back(PlScope{label, {}});
        if (acceptKeyword("DECLARE")) {
            for (;;) {
                while (acceptPunct(";")) {
                }
                if (cur().isKeyword("BEGIN"))
                    break;
                if (cur().kind == Tok::End)
                    fail();
                plDeclaration(out);
                expectPunct(";");
            }
        }
        expectKeyword("BEGIN");
        const bool handled = plHasHandler();
        std::size_t tryBegin = 0;
        std::string savepoint;
        if (handled) {
            tryBegin = emitStep(out, ScriptStep::Kind::TryBegin);
            savepoint = "pg_block_" + std::to_string(++plSeq_);
            plSavepointStep(out, ScriptStep::Kind::BlockBegin, savepoint);
            plExceptions_.push_back(savepoint);
        }
        plStatements(out, [](const Token& t) { return t.isKeyword("END") || t.isKeyword("EXCEPTION"); });
        if (handled) {
            plExceptions_.pop_back();
            plSavepointStep(out, ScriptStep::Kind::BlockEnd, savepoint);
            const std::size_t tryEnd = emitStep(out, ScriptStep::Kind::TryEnd);
            out[tryBegin].step->target = out.size();
            out[tryBegin].step->end = tryEnd;
            plSavepointStep(out, ScriptStep::Kind::BlockUndo, savepoint);
            expectKeyword("EXCEPTION");
            std::vector<std::size_t> done;
            while (acceptKeyword("WHEN")) {
                std::string conditions;
                do {
                    if (!conditions.empty())
                        conditions += ',';
                    if (acceptKeyword("SQLSTATE")) {
                        if (cur().kind != Tok::String)
                            fail();
                        conditions += "sqlstate:" + take().value.toText();
                    } else {
                        conditions += toLower(name());
                    }
                } while (acceptKeyword("OR"));
                expectKeyword("THEN");
                const std::size_t branch = emitStep(out, ScriptStep::Kind::Branch, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                    const std::uint32_t at = cur().offset;
                    c.push_back(column(pgCallOf("pg_exception_matches", at, pgText(conditions, at))));
                });
                plStatements(out, [](const Token& t) { return t.isKeyword("WHEN") || t.isKeyword("END"); });
                done.push_back(emitStep(out, ScriptStep::Kind::Jump));
                out[branch].step->target = out.size();
            }
            // No handler takes the error: it goes on.
            emitStep(out, ScriptStep::Kind::Throw);
            const std::size_t catchEnd = emitStep(out, ScriptStep::Kind::CatchEnd);
            for (std::size_t j : done)
                out[j].step->target = catchEnd;
            out[tryEnd].step->target = out.size();
        }
        expectKeyword("END");
        if (cur().kind == Tok::Identifier && !cur().isPunct(";") && equalsNoCase(cur().text, label) && !label.empty())
            ++at_;
        plScopes_.pop_back();
    }

    /// name [CONSTANT] type [COLLATE c] [NOT NULL] [{DEFAULT | := | =} value]; name ALIAS FOR $n;
    /// name [NO SCROLL | SCROLL] CURSOR FOR query.
    void plDeclaration(std::vector<StatementNode>& out)
    {
        const Token& n = cur();
        if (n.kind != Tok::Identifier)
            fail();
        const std::string nm = toLower(take().text);
        if (acceptKeyword("ALIAS")) {
            expectKeyword("FOR");
            if (cur().kind != Tok::Parameter && cur().kind != Tok::Identifier)
                fail();
            const Token& target = take();
            const PlVar* v = target.kind == Tok::Identifier ? plFind(target.text) : nullptr;
            PlVar alias;
            alias.name = nm;
            if (v) {
                alias = *v;
                alias.name = nm;
            } else {
                alias.slot = parameterIndex(target.text);
            }
            plScopes_.back().vars.push_back(std::move(alias));
            return;
        }
        acceptKeyword("NO");
        acceptKeyword("SCROLL");
        if (acceptKeyword("CURSOR")) {
            if (cur().isPunct("("))
                throw Error(ErrorCode::Unsupported, "a cursor with arguments is not supported");
            if (!acceptKeyword("FOR"))
                expectKeyword("IS");
            plCursors_[nm] = plCursorStatement(out);
            return;
        }
        const bool constant = acceptKeyword("CONSTANT");
        const PgType type = pgType();
        if (type.base.empty())
            fail();
        if (equalsNoCase(type.base, "REFCURSOR")) {
            plCursors_[nm] = std::size_t(-1);
            return;
        }
        if (acceptKeyword("COLLATE"))
            (void)name();
        const bool notNull = cur().isKeyword("NOT") && peek().isKeyword("NULL");
        if (notNull)
            at_ += 2;
        if (type.rowType) {
            plDeclare(nm, type, true);
            return;
        }
        // The value is given at each entry to the block, as PostgreSQL does in a loop.
        const bool hasValue = acceptKeyword("DEFAULT") || acceptPunct(":=") || acceptPunct("=");
        if (notNull && !hasValue)
            failWith("variable \"" + nm + "\" must have a default value, since it's declared NOT NULL");
        emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            const std::uint32_t at = cur().offset;
            ExprPtr value = hasValue ? pgConvert(expr(), type, at) : literal(Value(), at);
            PlVar& v = plDeclare(nm, type);
            v.constant = constant;
            st.slots.push_back(std::uint32_t(v.slot));
            c.push_back(column(std::move(value)));
        });
    }

    /// The SELECT of a cursor: a statement that OPEN runs.
    std::size_t plCursorStatement(std::vector<StatementNode>& out)
    {
        StatementNode node = statement();
        if (!std::holds_alternative<SelectStmt>(node.body))
            fail();
        node.step = std::make_unique<ScriptStep>();
        node.step->kind = ScriptStep::Kind::CursorDeclare;
        out.push_back(std::move(node));
        return out.size() - 1;
    }

    /// The INTO of SELECT, of RETURNING and of FETCH: variables, or one record.
    void plIntoClause()
    {
        ++at_;  // INTO
        plInto_.clear();
        plIntoRecord_ = std::size_t(-1);
        plIntoStrict_ = acceptKeyword("STRICT");
        do {
            const Token& t = cur();
            if (t.kind != Tok::Identifier)
                fail();
            const PlVar* v = plFind(t.text);
            if (v && v->record && !peek().isPunct(".")) {
                ++at_;
                if (!plInto_.empty())
                    failWith("a record must be the only target of INTO");
                plIntoRecord_ = v->slot;
                break;
            }
            ExprPtr target = plVariable();
            if (!target)
                failWith("\"" + t.text + "\" is not a known variable");
            if (v && v->constant)
                failWith("variable \"" + v->name + "\" is declared CONSTANT");
            plInto_.push_back(std::uint32_t(target->param));
        } while (acceptPunct(","));
        plIntoSet_ = true;
    }

    /// The step of a statement that has an INTO: the row goes to the variables, or to the fields of the record.
    void plIntoStep(std::vector<StatementNode>& out, StatementNode& node, ScriptStep::Kind kind)
    {
        node.step = std::make_unique<ScriptStep>();
        node.step->kind = kind;
        node.step->query = kind == ScriptStep::Kind::Assign;
        node.step->end = plIntoStrict_ ? 2 : 1;
        if (plIntoRecord_ != std::size_t(-1))
            plRecordFills_.emplace_back(out.size(), plIntoRecord_);
        else
            node.step->slots = plInto_;
        plIntoSet_ = false;
    }

    /// A statement of a PL/pgSQL body.
    void plStatement(std::vector<StatementNode>& out)
    {
        enter();
        std::string label = plLabel();
        const Token& t = cur();
        if (t.isKeyword("DECLARE") || t.isKeyword("BEGIN")) {
            plBlock(out, std::move(label));
        } else if (t.isKeyword("IF")) {
            plIf(out);
        } else if (t.isKeyword("CASE")) {
            plCase(out);
        } else if (t.isKeyword("LOOP") || t.isKeyword("WHILE") || t.isKeyword("FOR") || t.isKeyword("FOREACH")) {
            plLoop(out, std::move(label));
        } else if (t.isKeyword("EXIT") || t.isKeyword("CONTINUE")) {
            plExit(out);
        } else if (t.isKeyword("RETURN")) {
            plReturn(out);
        } else if (t.isKeyword("RAISE")) {
            plRaise(out);
        } else if (t.isKeyword("ASSERT")) {
            ++at_;
            const std::size_t branch = emitStep(out, ScriptStep::Kind::Branch,
                                                [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
            const std::size_t over = emitStep(out, ScriptStep::Kind::Jump);
            out[branch].step->target = out.size();
            emitStep(out, ScriptStep::Kind::Throw, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                c.push_back(column(pgInt(50000, at)));
                c.push_back(column(acceptPunct(",") ? expr() : pgText("assertion failed", at)));
                c.push_back(column(pgInt(1, at)));
                c.push_back(column(pgText("P0004", at)));
            });
            out[over].step->target = out.size();
        } else if (t.isKeyword("PERFORM")) {
            StatementNode node;
            node.arena = std::make_unique<Arena>(tArenaBlock);
            {
                const ArenaScope scope(node.arena.get());
                node.begin = cur().offset;
                node.body = selectStatement();
                node.end = prevEnd();
            }
            node.step = std::make_unique<ScriptStep>();
            node.step->kind = ScriptStep::Kind::Nop;
            node.step->query = true;
            out.push_back(std::move(node));
        } else if (t.isKeyword("EXECUTE")) {
            plExecute(out);
        } else if (t.isKeyword("GET")) {
            plDiagnostics(out);
        } else if (t.isKeyword("NULL")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::Nop);
        } else if (t.isKeyword("OPEN") || t.isKeyword("FETCH") || t.isKeyword("CLOSE") || t.isKeyword("MOVE")) {
            plCursor(out);
        } else if (t.isKeyword("CALL")) {
            ++at_;
            pgCallStatement(out);
        } else if (t.isKeyword("SET") || t.isKeyword("RESET")) {
            pgSet(out);
        } else if (plAssignmentAhead()) {
            plAssign(out);
        } else {
            plSql(out);
        }
        leave();
    }

    bool plAssignmentAhead() const
    {
        const Token& t = cur();
        if (t.kind != Tok::Identifier)
            return false;
        std::size_t k = 1;
        if (peek().isPunct(".") && peek(2).kind == Tok::Identifier)
            k = 3;
        return (peek(k).isPunct(":=") || peek(k).isPunct("=")) && plFind(t.text);
    }

    void plAssign(std::vector<StatementNode>& out)
    {
        const PlVar* v = plFind(cur().text);
        if (v->constant)
            failWith("variable \"" + v->name + "\" is declared CONSTANT");
        const PgType type = v->record ? PgType() : v->type;
        emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            const std::uint32_t at = cur().offset;
            ExprPtr target = plVariable();
            if (!target)
                fail();
            st.slots.push_back(std::uint32_t(target->param));
            if (!acceptPunct(":="))
                expectPunct("=");
            c.push_back(column(pgConvert(expr(), type, at)));
        });
    }

    /// An SQL statement in a body. A SELECT needs INTO: its rows have nowhere else to go.
    void plSql(std::vector<StatementNode>& out)
    {
        plIntoSet_ = false;
        StatementNode node = statement();
        const bool select = std::holds_alternative<SelectStmt>(node.body);
        if (plIntoSet_) {
            plIntoStep(out, node, ScriptStep::Kind::Assign);
        } else if (select) {
            throw Error(ErrorCode::SyntaxError,
                        "query has no destination for result data (use PERFORM to discard the rows of a SELECT)");
        } else if (!node.step && !controlsTransaction(node)) {
            // INSERT ... RETURNING with no INTO: the rows go nowhere.
            const bool returning = (std::holds_alternative<InsertStmt>(node.body) && !std::get<InsertStmt>(node.body).returning.empty()) ||
                                   (std::holds_alternative<UpdateStmt>(node.body) && !std::get<UpdateStmt>(node.body).returning.empty()) ||
                                   (std::holds_alternative<DeleteStmt>(node.body) && !std::get<DeleteStmt>(node.body).returning.empty());
            if (returning) {
                node.step = std::make_unique<ScriptStep>();
                node.step->kind = ScriptStep::Kind::Nop;
                node.step->query = true;
            }
        }
        out.push_back(std::move(node));
    }

    /// IF c THEN ... [ELSIF c THEN ...] [ELSE ...] END IF
    void plIf(std::vector<StatementNode>& out)
    {
        ++at_;
        std::vector<std::size_t> done;
        std::size_t branch = emitStep(out, ScriptStep::Kind::Branch,
                                      [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
        expectKeyword("THEN");
        const auto stop = [](const Token& t) {
            return t.isKeyword("ELSIF") || t.isKeyword("ELSEIF") || t.isKeyword("ELSE") || t.isKeyword("END");
        };
        plStatements(out, stop);
        while (cur().isKeyword("ELSIF") || cur().isKeyword("ELSEIF")) {
            ++at_;
            done.push_back(emitStep(out, ScriptStep::Kind::Jump));
            out[branch].step->target = out.size();
            branch = emitStep(out, ScriptStep::Kind::Branch,
                              [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
            expectKeyword("THEN");
            plStatements(out, stop);
        }
        if (acceptKeyword("ELSE")) {
            done.push_back(emitStep(out, ScriptStep::Kind::Jump));
            out[branch].step->target = out.size();
            branch = std::size_t(-1);
            plStatements(out, [](const Token& t) { return t.isKeyword("END"); });
        }
        expectKeyword("END");
        expectKeyword("IF");
        if (branch != std::size_t(-1))
            out[branch].step->target = out.size();
        for (std::size_t j : done)
            out[j].step->target = out.size();
    }

    /// CASE [x] WHEN a [, b] THEN ... [ELSE ...] END CASE. With no ELSE, a value that no WHEN takes is an error.
    void plCase(std::vector<StatementNode>& out)
    {
        ++at_;
        std::size_t subject = std::size_t(-1);
        if (!cur().isKeyword("WHEN")) {
            subject = at_;
            (void)expr();
        }
        std::vector<std::size_t> done;
        while (acceptKeyword("WHEN")) {
            const std::size_t branch = emitStep(out, ScriptStep::Kind::Branch, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                if (subject == std::size_t(-1)) {
                    c.push_back(column(expr()));
                    return;
                }
                ExprPtr test;
                do {
                    const std::size_t here = at_;
                    at_ = subject;
                    ExprPtr x = expr();
                    at_ = here;
                    ExprPtr eq = binary(BinaryOp::Eq, std::move(x), expr());
                    test = test ? binary(BinaryOp::Or, std::move(test), std::move(eq)) : std::move(eq);
                } while (acceptPunct(","));
                c.push_back(column(std::move(test)));
            });
            expectKeyword("THEN");
            plStatements(out, [](const Token& t) { return t.isKeyword("WHEN") || t.isKeyword("ELSE") || t.isKeyword("END"); });
            done.push_back(emitStep(out, ScriptStep::Kind::Jump));
            out[branch].step->target = out.size();
        }
        if (acceptKeyword("ELSE")) {
            plStatements(out, [](const Token& t) { return t.isKeyword("END"); });
        } else {
            emitStep(out, ScriptStep::Kind::Throw, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                c.push_back(column(pgInt(50000, at)));
                c.push_back(column(pgText("case not found", at)));
                c.push_back(column(pgInt(1, at)));
                c.push_back(column(pgText("20000", at)));
            });
        }
        expectKeyword("END");
        expectKeyword("CASE");
        for (std::size_t j : done)
            out[j].step->target = out.size();
    }

    void plEndLoop(const std::string& label)
    {
        expectKeyword("END");
        expectKeyword("LOOP");
        if (!label.empty() && cur().kind == Tok::Identifier && equalsNoCase(cur().text, label))
            ++at_;
    }

    /// LOOP, WHILE c LOOP, FOR i IN [REVERSE] a .. b [BY s] LOOP, FOR target IN query LOOP,
    /// FOREACH x IN ARRAY a LOOP: jumps, with EXIT and CONTINUE to the end and to the next turn.
    void plLoop(std::vector<StatementNode>& out, std::string label)
    {
        const auto body = [&] {
            plStatements(out, [](const Token& t) { return t.isKeyword("END"); });
            plEndLoop(label);
        };
        const auto finish = [&](std::size_t continueAt) {
            for (std::size_t j : plLoops_.back().exits)
                out[j].step->target = out.size();
            for (std::size_t j : plLoops_.back().continues)
                out[j].step->target = continueAt;
            plLoops_.pop_back();
        };
        if (acceptKeyword("LOOP")) {
            const std::size_t top = out.size();
            plLoops_.push_back(PlLoop{label, {}, {}, plExceptions_.size()});
            body();
            out[emitStep(out, ScriptStep::Kind::Jump)].step->target = top;
            finish(top);
            return;
        }
        if (acceptKeyword("WHILE")) {
            const std::size_t top = emitStep(out, ScriptStep::Kind::Branch,
                                             [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
            expectKeyword("LOOP");
            plLoops_.push_back(PlLoop{label, {}, {}, plExceptions_.size()});
            body();
            out[emitStep(out, ScriptStep::Kind::Jump)].step->target = top;
            out[top].step->target = out.size();
            finish(top);
            return;
        }
        const bool foreach = cur().isKeyword("FOREACH");
        ++at_;
        // The targets: one name (a new integer, a record or a variable), or several variables.
        std::vector<std::string> targets;
        do {
            if (cur().kind != Tok::Identifier)
                fail();
            targets.push_back(toLower(take().text));
        } while (acceptPunct(","));
        if (foreach && acceptKeyword("SLICE"))
            throw Error(ErrorCode::Unsupported, "FOREACH ... SLICE is not supported");
        expectKeyword("IN");
        plScopes_.push_back(PlScope{label, {}});
        const bool query = foreach || atSelect() || cur().isKeyword("EXECUTE") ||
                           (cur().isPunct("(") && isSelect(peek())) ||
                           (cur().kind == Tok::Identifier && plCursors_.count(toLower(cur().text)) &&
                            peek().isKeyword("LOOP"));
        if (!query) {
            // FOR i IN [REVERSE] a .. b [BY s]: i is a new integer of the loop.
            if (targets.size() != 1)
                fail();
            const bool reverse = acceptKeyword("REVERSE");
            PgType integer;
            integer.base = "INTEGER";
            const std::size_t seq = ++plSeq_;
            const std::size_t last = plNewSlot("#for" + std::to_string(seq) + ".end");
            const std::size_t step = plNewSlot("#for" + std::to_string(seq) + ".step");
            std::size_t var = 0;
            emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                ExprPtr from = expr();
                expectPunct("..");
                ExprPtr to = expr();
                ExprPtr by = acceptKeyword("BY") ? expr() : pgInt(1, at);
                var = plDeclare(targets[0], integer).slot;
                st.slots = {std::uint32_t(var), std::uint32_t(last), std::uint32_t(step)};
                c.push_back(column(pgConvert(std::move(from), integer, at)));
                c.push_back(column(pgConvert(std::move(to), integer, at)));
                c.push_back(column(pgConvert(std::move(by), integer, at)));
            });
            expectKeyword("LOOP");
            const auto slotRef = [&](std::size_t s, std::uint32_t at) { return plParam(s, paramNames_[s], at); };
            const std::size_t top = emitStep(out, ScriptStep::Kind::Branch, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                c.push_back(column(binary(reverse ? BinaryOp::Ge : BinaryOp::Le, slotRef(var, at), slotRef(last, at))));
            });
            plLoops_.push_back(PlLoop{label, {}, {}, plExceptions_.size()});
            body();
            const std::size_t next = emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                const std::uint32_t at = cur().offset;
                st.slots.push_back(std::uint32_t(var));
                c.push_back(column(binary(reverse ? BinaryOp::Sub : BinaryOp::Add, slotRef(var, at), slotRef(step, at))));
            });
            out[emitStep(out, ScriptStep::Kind::Jump)].step->target = top;
            out[top].step->target = out.size();
            finish(next);
            plScopes_.pop_back();
            return;
        }
        // FOR target IN query: a cursor of the loop, one row per turn.
        std::size_t cursor;
        if (foreach) {
            expectKeyword("ARRAY");
            StatementNode node;
            node.arena = std::make_unique<Arena>(tArenaBlock);
            {
                const ArenaScope scope(node.arena.get());
                node.begin = cur().offset;
                const std::uint32_t at = cur().offset;
                SelectStmt sel = std::move(*pgUnnestSelect(expr(), at));
                node.body = std::move(sel);
                node.end = prevEnd();
            }
            node.step = std::make_unique<ScriptStep>();
            node.step->kind = ScriptStep::Kind::CursorDeclare;
            out.push_back(std::move(node));
            cursor = out.size() - 1;
        } else if (cur().isKeyword("EXECUTE")) {
            throw Error(ErrorCode::Unsupported, "FOR ... IN EXECUTE is not supported");
        } else if (cur().kind == Tok::Identifier && plCursors_.count(toLower(cur().text))) {
            cursor = plCursors_[toLower(take().text)];
            if (cursor == std::size_t(-1))
                throw Error(ErrorCode::Unsupported, "FOR over an unbound refcursor is not supported");
        } else {
            cursor = plCursorStatement(out);
        }
        expectKeyword("LOOP");
        out[emitStep(out, ScriptStep::Kind::CursorDeallocate)].step->target = cursor;
        out[emitStep(out, ScriptStep::Kind::CursorOpen)].step->target = cursor;
        const std::size_t fetch = emitStep(out, ScriptStep::Kind::CursorFetch);
        out[fetch].step->target = cursor;
        if (targets.size() == 1 && !plFind(targets[0])) {
            // A name that is not declared is a record of the loop.
            PgType record;
            record.base = "RECORD";
            record.rowType = true;
            plDeclare(targets[0], record, true);
        }
        const PlVar* single = targets.size() == 1 ? plFind(targets[0]) : nullptr;
        if (single && single->record) {
            plRecordFills_.emplace_back(fetch, single->slot);
        } else {
            for (const std::string& name : targets) {
                const PlVar* v = plFind(name);
                if (!v || v->record)
                    failWith("loop variable \"" + name + "\" is not a scalar variable");
                out[fetch].step->slots.push_back(std::uint32_t(v->slot));
            }
        }
        const std::size_t test = emitStep(out, ScriptStep::Kind::Branch, [&](ScriptStep&, std::vector<ResultColumn>& c) {
            c.push_back(column(pgCall("pg_fetch_ok", cur().offset, {})));
        });
        plLoops_.push_back(PlLoop{label, {}, {}, plExceptions_.size()});
        body();
        out[emitStep(out, ScriptStep::Kind::Jump)].step->target = fetch;
        out[test].step->target = out.size();
        finish(fetch);
        // EXIT goes to the close too.
        out[emitStep(out, ScriptStep::Kind::CursorDeallocate)].step->target = cursor;
        plScopes_.pop_back();
    }

    /// EXIT [label] [WHEN c] and CONTINUE [label] [WHEN c].
    void plExit(std::vector<StatementNode>& out)
    {
        const bool isExit = take().isKeyword("EXIT");
        std::string label;
        if (cur().kind == Tok::Identifier && !cur().isKeyword("WHEN"))
            label = toLower(take().text);
        if (plLoops_.empty())
            failWith(std::string(isExit ? "EXIT" : "CONTINUE") + " cannot be used outside a loop");
        std::size_t k = plLoops_.size() - 1;
        if (!label.empty()) {
            while (k > 0 && plLoops_[k].label != label)
                --k;
            if (plLoops_[k].label != label)
                failWith("there is no label \"" + label + "\" attached to any loop that encloses this statement");
        }
        std::size_t branch = std::size_t(-1);
        if (acceptKeyword("WHEN"))
            branch = emitStep(out, ScriptStep::Kind::Branch,
                              [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
        for (std::size_t e = plExceptions_.size(); e > plLoops_[k].exceptions; --e)
            plSavepointStep(out, ScriptStep::Kind::BlockEnd, plExceptions_[e - 1]);
        const std::size_t j = emitStep(out, ScriptStep::Kind::Jump);
        (isExit ? plLoops_[k].exits : plLoops_[k].continues).push_back(j);
        if (branch != std::size_t(-1))
            out[branch].step->target = out.size();
    }

    bool plSetReturning() const { return body_.function && !body_.returnColumns.empty() && body_.pgReturnType.empty(); }

    /// The value of a function with one OUT parameter: the variable.
    void plReturnOut(std::vector<StatementNode>& out)
    {
        const PlVar* v = plFind(body_.returnColumns[0]);
        emitStep(out, ScriptStep::Kind::Return, [&](ScriptStep&, std::vector<ResultColumn>& c) {
            c.push_back(column(plParam(v->slot, v->name, cur().offset)));
        });
    }

    /// RETURN [value], RETURN NEXT [value], RETURN QUERY query.
    void plReturn(std::vector<StatementNode>& out)
    {
        ++at_;
        if (acceptKeyword("NEXT")) {
            if (!plSetReturning())
                failWith("RETURN NEXT can only be used in a function that returns a set");
            emitStep(out, ScriptStep::Kind::Collect, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                st.end = body_.returnColumns.size();
                st.names = body_.returnTypes;
                if (!cur().isPunct(";")) {
                    c.push_back(column(expr()));
                    return;
                }
                for (const std::string& col : body_.returnColumns) {
                    const PlVar* v = plFind(col);
                    c.push_back(column(plParam(v->slot, v->name, cur().offset)));
                }
            });
            return;
        }
        if (acceptKeyword("QUERY")) {
            if (!plSetReturning())
                failWith("RETURN QUERY can only be used in a function that returns a set");
            if (cur().isKeyword("EXECUTE"))
                throw Error(ErrorCode::Unsupported, "RETURN QUERY EXECUTE is not supported");
            StatementNode node = statement();
            if (!std::holds_alternative<SelectStmt>(node.body))
                fail();
            node.step = std::make_unique<ScriptStep>();
            node.step->kind = ScriptStep::Kind::Collect;
            node.step->query = true;
            node.step->end = body_.returnColumns.size();
            node.step->names = body_.returnTypes;
            out.push_back(std::move(node));
            return;
        }
        for (std::size_t e = plExceptions_.size(); e > 0; --e)
            plSavepointStep(out, ScriptStep::Kind::BlockEnd, plExceptions_[e - 1]);
        const bool scalar = body_.function && !body_.pgReturnType.empty() && body_.pgReturnType != "TRIGGER" &&
                            body_.returnColumns.size() != 1;
        if (body_.function && body_.returnColumns.size() == 1 && !body_.pgReturnType.empty()) {
            if (!cur().isPunct(";"))
                failWith("RETURN cannot have a parameter in a function with OUT parameters");
            plReturnOut(out);
            return;
        }
        emitStep(out, ScriptStep::Kind::Return, [&](ScriptStep&, std::vector<ResultColumn>& c) {
            if (cur().isPunct(";")) {
                if (scalar)
                    failWith("missing expression at or near \";\"");
                return;
            }
            if (!scalar)
                failWith(body_.function ? "RETURN cannot have a parameter in a function returning a set or void"
                                        : "RETURN cannot have a parameter in a procedure");
            const std::uint32_t at = cur().offset;
            c.push_back(column(pgConvert(expr(), pgTypeOf(body_.pgReturnType), at)));
        });
    }

    /// RAISE [level] 'format' [, value ...] [USING option = value, ...]; RAISE [level] condition [USING ...];
    /// RAISE; again in a handler. EXCEPTION (the level when none is given) is an error; NOTICE, INFO and WARNING are
    /// messages; DEBUG and LOG go nowhere.
    void plRaise(std::vector<StatementNode>& out)
    {
        ++at_;
        if (cur().isPunct(";")) {
            emitStep(out, ScriptStep::Kind::Throw);
            return;
        }
        enum { Error_, Message, Quiet } level = Error_;
        if (acceptKeyword("EXCEPTION")) {
        } else if (acceptKeyword("NOTICE") || acceptKeyword("INFO") || acceptKeyword("WARNING")) {
            level = Message;
        } else if (acceptKeyword("DEBUG") || acceptKeyword("LOG")) {
            level = Quiet;
        }
        const std::uint32_t at = cur().offset;
        StatementNode scratch;
        scratch.arena = std::make_unique<Arena>(tArenaBlock);
        const auto parts = [&](std::vector<ResultColumn>& c) {
            ExprPtr message, code;
            if (cur().kind == Tok::String) {
                std::vector<ExprPtr> args;
                args.push_back(literal(take().value, at));
                while (acceptPunct(","))
                    args.push_back(expr());
                message = pgCall("pg_raise_format", at, std::move(args));
            } else if (acceptKeyword("SQLSTATE")) {
                if (cur().kind != Tok::String)
                    fail();
                const std::string state = take().value.toText();
                code = pgText(state, at);
                message = pgText(state, at);
            } else if (cur().kind == Tok::Identifier && !cur().isKeyword("USING")) {
                const std::string condition = toLower(take().text);
                code = pgCallOf("pg_errcode", at, pgText(condition, at));
                message = pgText(condition, at);
            }
            if (acceptKeyword("USING")) {
                do {
                    const std::string option = toLower(name());
                    if (!acceptPunct("="))
                        expectPunct(":=");
                    ExprPtr value = expr();
                    if (option == "message")
                        message = std::move(value);
                    else if (option == "errcode")
                        code = pgCallOf("pg_errcode", at, std::move(value));
                } while (acceptPunct(","));
            }
            if (!message)
                message = code ? pgCallOf("pg_errcode_text", at, pgCallOf("pg_text", at, std::move(code))) : pgText("", at);
            if (level == Error_) {
                c.push_back(column(pgInt(50000, at)));
                c.push_back(column(std::move(message)));
                c.push_back(column(pgInt(1, at)));
                c.push_back(column(code ? std::move(code) : pgText("P0001", at)));
            } else {
                c.push_back(column(std::move(message)));
            }
        };
        if (level == Quiet) {
            // Read, with no effect.
            const ArenaScope scope(scratch.arena.get());
            std::vector<ResultColumn> discard;
            parts(discard);
            emitStep(out, ScriptStep::Kind::Nop);
            return;
        }
        emitStep(out, level == Error_ ? ScriptStep::Kind::Throw : ScriptStep::Kind::Print,
                 [&](ScriptStep&, std::vector<ResultColumn>& c) { parts(c); });
    }

    /// EXECUTE text [INTO [STRICT] targets] [USING values]: the text runs as a statement of its own, with $1, $2
    /// for the values.
    void plExecute(std::vector<StatementNode>& out)
    {
        ++at_;
        plIntoSet_ = false;
        emitStep(out, ScriptStep::Kind::ExecSql, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            const std::uint32_t at = cur().offset;
            c.push_back(column(expr()));
            c.push_back(column(literal(Value(), at)));
            st.names = {std::string(), std::string()};
            st.slots = {ScriptStep::kNoSlot, ScriptStep::kNoSlot};
            for (int pass = 0; pass < 2; ++pass) {
                if (cur().isKeyword("INTO")) {
                    plIntoClause();
                    if (plIntoRecord_ != std::size_t(-1))
                        throw Error(ErrorCode::Unsupported, "EXECUTE ... INTO a record is not supported");
                    st.into = plInto_;
                    plIntoSet_ = false;
                } else if (acceptKeyword("USING")) {
                    do {
                        c.push_back(column(expr()));
                        st.names.push_back("$" + std::to_string(st.names.size() - 1));
                        st.slots.push_back(ScriptStep::kNoSlot);
                    } while (acceptPunct(","));
                }
            }
            st.end = plIntoStrict_ && !st.into.empty() ? 2 : 1;
        });
    }

    /// GET [CURRENT] DIAGNOSTICS v = ROW_COUNT; GET STACKED DIAGNOSTICS v = MESSAGE_TEXT | RETURNED_SQLSTATE ...
    void plDiagnostics(std::vector<StatementNode>& out)
    {
        ++at_;
        acceptKeyword("CURRENT") || acceptKeyword("STACKED");
        expectKeyword("DIAGNOSTICS");
        emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            do {
                ExprPtr target = plVariable();
                if (!target)
                    fail();
                st.slots.push_back(std::uint32_t(target->param));
                if (!acceptPunct("="))
                    expectPunct(":=");
                const std::uint32_t at = cur().offset;
                const std::string item = toLower(name());
                if (item == "row_count")
                    c.push_back(column(pgCall("pg_row_count", at, {})));
                else if (item == "message_text")
                    c.push_back(column(pgCall("pg_sqlerrm", at, {})));
                else if (item == "returned_sqlstate")
                    c.push_back(column(pgCall("pg_sqlstate", at, {})));
                else if (item == "pg_exception_detail" || item == "pg_exception_hint" || item == "pg_exception_context" ||
                         item == "pg_context" || item == "column_name" || item == "constraint_name" ||
                         item == "pg_datatype_name" || item == "table_name" || item == "schema_name")
                    c.push_back(column(pgText("", at)));
                else
                    failWith("unrecognized GET DIAGNOSTICS item \"" + item + "\"");
            } while (acceptPunct(","));
        });
    }

    /// OPEN c [FOR query], FETCH [direction] [FROM] c INTO targets, CLOSE c.
    void plCursor(std::vector<StatementNode>& out)
    {
        const Token& t = take();
        if (t.isKeyword("MOVE"))
            throw Error(ErrorCode::Unsupported, "MOVE is not supported");
        if (t.isKeyword("OPEN")) {
            const std::string nm = toLower(name());
            if (!plCursors_.count(nm))
                failWith("cursor \"" + nm + "\" is not declared");
            acceptKeyword("NO");
            acceptKeyword("SCROLL");
            if (acceptKeyword("FOR")) {
                if (cur().isKeyword("EXECUTE"))
                    throw Error(ErrorCode::Unsupported, "OPEN ... FOR EXECUTE is not supported");
                plCursors_[nm] = plCursorStatement(out);
            }
            const std::size_t cursor = plCursors_[nm];
            if (cursor == std::size_t(-1))
                failWith("cursor \"" + nm + "\" has no query");
            out[emitStep(out, ScriptStep::Kind::CursorOpen)].step->target = cursor;
            return;
        }
        if (t.isKeyword("CLOSE")) {
            const std::string nm = toLower(name());
            const auto it = plCursors_.find(nm);
            if (it == plCursors_.end() || it->second == std::size_t(-1))
                failWith("cursor \"" + nm + "\" is not declared");
            out[emitStep(out, ScriptStep::Kind::CursorClose)].step->target = it->second;
            return;
        }
        // FETCH
        const std::size_t fetch = emitStep(out, ScriptStep::Kind::CursorFetch, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            if (acceptKeyword("PRIOR") || acceptKeyword("BACKWARD")) {
                st.end = 1;
            } else if (acceptKeyword("FIRST")) {
                st.end = 2;
            } else if (acceptKeyword("LAST")) {
                st.end = 3;
            } else if (cur().isKeyword("ABSOLUTE") || cur().isKeyword("RELATIVE")) {
                st.end = take().isKeyword("ABSOLUTE") ? 4 : 5;
                c.push_back(column(expr()));
            } else {
                acceptKeyword("NEXT") || acceptKeyword("FORWARD");
            }
            acceptKeyword("FROM") || acceptKeyword("IN");
            const std::string nm = toLower(name());
            const auto it = plCursors_.find(nm);
            if (it == plCursors_.end() || it->second == std::size_t(-1))
                failWith("cursor \"" + nm + "\" is not declared");
            st.target = it->second;
            if (!cur().isKeyword("INTO"))
                fail();
            plIntoClause();
            st.slots = plInto_;
        });
        if (plIntoRecord_ != std::size_t(-1))
            plRecordFills_.emplace_back(fetch, plIntoRecord_);
        plIntoSet_ = false;
    }

    // PostgreSQL.
    bool plpgsql_ = false;               ///< the statements being read are PL/pgSQL
    std::vector<PlScope> plScopes_;      ///< the blocks around the statement being read, innermost last
    std::vector<PlLoop> plLoops_;
    std::vector<std::string> plExceptions_;  ///< the savepoints of the EXCEPTION blocks around, innermost last
    /// The fields that the body names, by the slot of the record: (name, slot).
    std::unordered_map<std::size_t, std::vector<std::pair<std::string, std::size_t>>> plRecords_;
    std::vector<std::pair<std::size_t, std::size_t>> plRecordFills_;  ///< (statement, record slot)
    std::unordered_map<std::string, std::size_t> plCursors_;           ///< name: the statement of its query
    std::vector<std::uint32_t> plInto_;  ///< the targets of the INTO just read
    std::size_t plIntoRecord_ = std::size_t(-1);
    bool plIntoSet_ = false;
    bool plIntoStrict_ = false;
    std::size_t plSeq_ = 0;
    /// The data-modifying statements of the WITH being read, when pgDmlWith reads one.
    struct PgDmlCte
    {
        std::size_t bodyAt = 0;
        std::string table;
    };
    std::vector<PgDmlCte>* pgDmlCtes_ = nullptr;
    /// The name PostgreSQL gives a result column, for the nodes whose kind does not tell it (a renamed function).
    std::unordered_map<const Expr*, std::string> pgNames_;
    int pgGroupingPass_ = -1;                 ///< the grouping set the core being read is for, or -1
    std::vector<SelectCore> pgPendingCores_;  ///< the cores of the other grouping sets, for selectAfterWith

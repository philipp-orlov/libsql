// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): the Transact-SQL dialect (SQL_DIALECT=mssql).
//
// A batch becomes a flat list of statements. The control statements (IF, WHILE, TRY, RETURN, ...) become steps
// with jumps between them (ScriptStep); a step that needs a value is a hidden SELECT of that value. A variable is
// a parameter slot of the batch, so that every statement reads the variables as it reads bound parameters.

    struct TsqlType
    {
        std::string base;  ///< uppercase, without the length; empty for no type
        std::string text;  ///< as written
        std::int64_t n = -1, scale = -1;
    };

    /// A type name: one word (or DOUBLE PRECISION), then a length or a precision and a scale.
    TsqlType tsqlType()
    {
        TsqlType t;
        const Token& first = cur();
        if (first.kind != Tok::Identifier)
            return t;
        if (!first.quoted &&
            (first.reserved || first.isKeyword("GENERATED") || first.isKeyword("IDENTITY") || first.isKeyword("COLLATE")))
            return t;
        t.base = take().text;
        if (cur().isPunct(".") && peek().kind == Tok::Identifier) {
            ++at_;
            t.base = take().text;
        }
        if (equalsNoCase(t.base, "DOUBLE") && cur().isKeyword("PRECISION")) {
            ++at_;
            t.base += " PRECISION";
        }
        if (cur().isKeyword("VARYING")) {
            ++at_;
            t.base += " VARYING";
        }
        t.text = t.base;
        if (cur().isPunct("(")) {
            const std::uint32_t from = cur().offset;
            ++at_;
            if (!acceptKeyword("MAX")) {
                if (cur().kind != Tok::Number)
                    fail();
                t.n = take().value.toInteger();
                if (acceptPunct(",")) {
                    if (cur().kind != Tok::Number)
                        fail();
                    t.scale = take().value.toInteger();
                }
            }
            expectPunct(")");
            t.text += std::string(text_.substr(from, prevEnd() - from));
        }
        for (char& c : t.base)
            c = c >= 'a' && c <= 'z' ? char(c - 32) : c;
        return t;
    }

    ExprPtr call(const char* fn, std::uint32_t begin, ExprPtr a, ExprPtr b = nullptr, ExprPtr c = nullptr)
    {
        ExprPtr e = makeExpr(ExprKind::Function);
        e->name = fn;
        e->begin = begin;
        e->end = prevEnd();
        e->list.push_back(std::move(a));
        if (b)
            e->list.push_back(std::move(b));
        if (c)
            e->list.push_back(std::move(c));
        settle(*e);
        return e;
    }

    /// The value of x as the type t: what CAST, CONVERT and an assignment to a variable of that type give.
    /// The engine has four storage classes, so each type maps to one of them and to the function that gives its form.
    ExprPtr tsqlConvert(ExprPtr x, const TsqlType& t, std::uint32_t begin)
    {
        const std::string& b = t.base;
        if (b.empty())
            return x;
        const auto is = [&](std::initializer_list<const char*> names) {
            for (const char* n : names)
                if (b == n)
                    return true;
            return false;
        };
        const auto cast = [&](ExprPtr v, const std::string& type) {
            ExprPtr e = makeExpr(ExprKind::Cast);
            e->lhs = std::move(v);
            e->name = type;
            e->begin = begin;
            e->end = prevEnd();
            settle(*e);
            return e;
        };
        const auto number = [&](std::int64_t n) { return literal(Value(n), begin); };
        if (is({"INT", "INTEGER", "BIGINT", "SMALLINT", "TINYINT"}))
            return cast(std::move(x), "INTEGER");
        if (is({"BIT"})) {
            ExprPtr e = binary(BinaryOp::Ne, cast(std::move(x), "INTEGER"), number(0));
            e->begin = begin;
            e->end = prevEnd();
            return e;
        }
        if (is({"DECIMAL", "NUMERIC", "DEC"})) {
            if (t.scale <= 0)
                return cast(call("round", begin, cast(std::move(x), "REAL")), "INTEGER");
            return call("round", begin, cast(std::move(x), "REAL"), number(t.scale));
        }
        if (is({"MONEY", "SMALLMONEY"}))
            return call("round", begin, cast(std::move(x), "REAL"), number(4));
        if (is({"FLOAT", "REAL", "DOUBLE PRECISION"}))
            return cast(std::move(x), "REAL");
        if (is({"CHAR", "VARCHAR", "NCHAR", "NVARCHAR", "TEXT", "NTEXT", "SYSNAME", "CHARACTER", "CHAR VARYING",
                "CHARACTER VARYING"})) {
            ExprPtr c = cast(std::move(x), "TEXT");
            if (t.n >= 0)
                return call("substr", begin, std::move(c), number(1), number(t.n));
            return c;
        }
        // tsql_date: the date texts of SQL Server that are not ISO (20240704, 07/04/2024).
        if (is({"DATE"}))
            return call("date", begin, call("tsql_date", begin, std::move(x)));
        if (is({"TIME"}))
            return call("time", begin, call("tsql_date", begin, std::move(x)));
        if (is({"DATETIME", "DATETIME2", "SMALLDATETIME", "DATETIMEOFFSET"}))
            return call("strftime", begin, literal(Value(std::string("%Y-%m-%d %H:%M:%f")), begin),
                        call("tsql_date", begin, std::move(x)));
        if (is({"UNIQUEIDENTIFIER"}))
            return cast(std::move(x), "TEXT");
        if (is({"BINARY", "VARBINARY", "IMAGE", "BINARY VARYING"}))
            return cast(std::move(x), "BLOB");
        return cast(std::move(x), t.text);
    }

    /// The Transact-SQL forms of a primary expression; null when the token starts none of them.
    ExprPtr tsqlPrimary()
    {
        const Token& t = cur();
        const std::uint32_t begin = t.offset;
        if (t.text.size() > 2 && t.text[0] == '@' && t.text[1] == '@') {
            ++at_;
            ExprPtr e = makeExpr(ExprKind::Function);
            e->name = toLower(t.text);
            e->begin = begin;
            e->end = prevEnd();
            return e;
        }
        // UPDATE(column) in a trigger: the statement set the column.
        if (!body_.trigger.empty() && t.isKeyword("UPDATE") && peek().isPunct("(")) {
            at_ += 2;
            std::string column = toLower(name());
            expectPunct(")");
            return call("tsql_updated", begin, literal(Value(std::move(column)), begin));
        }
        if (!t.quoted && !peek().isPunct("(") && !peek().isPunct(".") &&
            (t.isKeyword("CURRENT_USER") || t.isKeyword("SYSTEM_USER") || t.isKeyword("SESSION_USER"))) {
            ++at_;
            ExprPtr e = makeExpr(ExprKind::Function);
            e->name = "user_name";
            e->begin = begin;
            e->end = prevEnd();
            return e;
        }
        if (!peek().isPunct("("))
            return nullptr;
        // The same function with another name.
        static const char* const kSame[][2] = {{"LOG", "ln"},
                                               {"FORMAT", "tsql_format"},
                                               {"ATN2", "atan2"},
                                               {"JSON_VALUE", "json_extract"},
                                               {"JSON_QUERY", "json_extract"},
                                               {"ISJSON", "json_valid"},
                                               {"SYSDATETIMEOFFSET", "sysdatetime"},
                                               {"CURRENT_TIMEZONE", "host_name"}};
        for (const auto& same : kSame) {
            if (t.isKeyword(same[0]) && !t.quoted) {
                ++at_;
                ExprPtr e = functionCall(same[1], begin);
                // LOG(x, base) is log(base, x).
                if (e->kind == ExprKind::Function && e->name == "ln" && e->list.size() == 2) {
                    e->name = "log";
                    std::swap(e->list[0], e->list[1]);
                    settle(*e);
                }
                return e;
            }
        }
        if (t.isKeyword("ISNULL")) {
            ++at_;
            return functionCall("ifnull", begin);
        }
        if (t.isKeyword("COUNT_BIG")) {
            ++at_;
            return functionCall("count", begin);
        }
        if (t.isKeyword("NCHAR")) {
            ++at_;
            return functionCall("char", begin);
        }
        if (t.isKeyword("CONVERT") || t.isKeyword("TRY_CONVERT")) {
            at_ += 2;
            const TsqlType type = tsqlType();
            if (type.base.empty())
                fail();
            expectPunct(",");
            ExprPtr x = expr();
            if (acceptPunct(",")) {
                // The style: how a date shows as text, and how a text reads as a date.
                ExprPtr style = expr();
                const bool toText = type.base.find("CHAR") != std::string::npos || type.base == "TEXT" || type.base == "NTEXT";
                x = call(toText ? "tsql_style" : "tsql_date", begin, std::move(x), std::move(style));
            }
            expectPunct(")");
            return tsqlConvert(std::move(x), type, begin);
        }
        if (t.isKeyword("TRY_CAST")) {
            at_ += 2;
            ExprPtr x = expr();
            expectKeyword("AS");
            const TsqlType type = tsqlType();
            if (type.base.empty())
                fail();
            expectPunct(")");
            return tsqlConvert(std::move(x), type, begin);
        }
        if (t.isKeyword("DATEADD") || t.isKeyword("DATEDIFF") || t.isKeyword("DATEPART") || t.isKeyword("DATENAME") ||
            t.isKeyword("DATEDIFF_BIG")) {
            ExprPtr e = makeExpr(ExprKind::Function);
            e->name = t.isKeyword("DATEDIFF_BIG") ? "datediff" : toLower(t.text);
            at_ += 2;
            // The date part is a word, not a column.
            if (cur().kind != Tok::Identifier)
                fail();
            const std::uint32_t at = cur().offset;
            e->list.push_back(literal(Value(toLower(take().text)), at));
            while (acceptPunct(","))
                e->list.push_back(expr());
            expectPunct(")");
            e->begin = begin;
            e->end = prevEnd();
            settle(*e);
            return e;
        }
        return nullptr;
    }

    /// True at a word that starts a statement or ends a block: where a statement before it ends with no ';'.
    bool atStatementStart() const
    {
        const Token& t = cur();
        if (t.kind != Tok::Identifier || t.quoted)
            return false;
        static const char* const kWords[] = {
            "SELECT", "INSERT", "UPDATE", "DELETE", "MERGE", "CREATE", "ALTER", "DROP", "TRUNCATE", "DECLARE", "SET",
            "IF", "ELSE", "WHILE", "BEGIN", "END", "BREAK", "CONTINUE", "RETURN", "PRINT", "EXEC", "EXECUTE", "THROW",
            "RAISERROR", "COMMIT", "ROLLBACK", "SAVE", "GO", "USE", "WITH", "GOTO", "WAITFOR", "OPEN", "CLOSE", "FETCH",
            "DEALLOCATE"};
        for (const char* w : kWords)
            if (t.isKeyword(std::string_view(w)))
                return true;
        return false;
    }
    bool atStatementEnd() const { return cur().kind == Tok::End || cur().isPunct(";") || atStatementStart(); }

    /// GO alone on its line: the end of a batch in a script.
    bool goAt(std::size_t i) const
    {
        const Token& t = toks_[i];
        if (!t.isKeyword("GO"))
            return false;
        for (std::size_t k = t.offset; k-- > 0;) {
            const char c = text_[k];
            if (c == '\n')
                break;
            if (c != ' ' && c != '\t' && c != '\r')
                return false;
        }
        for (std::size_t k = t.offset + t.length; k < text_.size(); ++k) {
            const char c = text_[k];
            if (c == '\n')
                break;
            if (c != ' ' && c != '\t' && c != '\r' && c != ';')
                return false;
        }
        return true;
    }

    static bool isCompoundAssign(const Token& t)
    {
        return t.kind == Tok::Punct && t.text.size() == 2 && t.text[1] == '=' &&
               (t.text[0] == '+' || t.text[0] == '-' || t.text[0] == '*' || t.text[0] == '/' || t.text[0] == '%');
    }
    static BinaryOp compoundOp(char c)
    {
        switch (c) {
            case '+': return BinaryOp::Add;
            case '-': return BinaryOp::Sub;
            case '*': return BinaryOp::Mul;
            case '/': return BinaryOp::Div;
            default: return BinaryOp::Mod;
        }
    }

    /// @v = value or @v += value: the value to give, as the type of the variable. The slot goes to slots.
    ExprPtr assignment(std::vector<std::uint32_t>& slots)
    {
        const Token& v = take();
        const std::uint32_t begin = v.offset;
        const std::size_t slot = parameterIndex(v.text);
        const Token& op = take();
        if (!op.isPunct("=") && !isCompoundAssign(op)) {
            --at_;
            fail();
        }
        ExprPtr value = expr();
        if (!op.isPunct("=")) {
            ExprPtr now = makeExpr(ExprKind::Parameter);
            now->param = slot;
            now->name = v.text;
            now->begin = begin;
            now->end = begin + v.length;
            value = binary(compoundOp(op.text[0]), std::move(now), std::move(value));
        }
        slots.push_back(std::uint32_t(slot));
        return slot < varTypes_.size() ? tsqlConvert(std::move(value), varTypes_[slot], begin) : std::move(value);
    }

    static ResultColumn column(ExprPtr e)
    {
        ResultColumn rc;
        rc.begin = e->begin;
        rc.end = e->end;
        rc.expr = std::move(e);
        return rc;
    }

    /// Adds a step. fill(step, columns) parses what the step reads; with columns, the statement is the hidden
    /// SELECT of them.
    template <class F>
    std::size_t emitStep(std::vector<StatementNode>& out, ScriptStep::Kind kind, F&& fill)
    {
        StatementNode node;
        node.arena = std::make_unique<Arena>(tArenaBlock);
        node.begin = cur().offset;
        node.step = std::make_unique<ScriptStep>();
        node.step->kind = kind;
        const bool outerWrites = writes_;
        writes_ = false;
        {
            const ArenaScope scope(node.arena.get());
            SelectStmt sel;
            SelectCore core;
            fill(*node.step, core.columns);
            if (!core.columns.empty()) {
                node.step->query = true;
                sel.cores.push_back(std::move(core));
            }
            node.body = std::move(sel);
        }
        node.writes = writes_;
        writes_ = writes_ || outerWrites;
        node.end = prevEnd();
        out.push_back(std::move(node));
        return out.size() - 1;
    }
    std::size_t emitStep(std::vector<StatementNode>& out, ScriptStep::Kind kind)
    {
        return emitStep(out, kind, [](ScriptStep&, std::vector<ResultColumn>&) {});
    }

    ParsedBatch tsqlAll()
    {
        ParsedBatch out;
        for (;;) {
            while (cur().isPunct(";") || goAt(at_))
                ++at_;
            if (cur().kind == Tok::End)
                break;
            tsqlStatement(out.statements);
        }
        for (const auto& go : gotos_) {
            const auto it = labels_.find(go.second);
            if (it == labels_.end())
                throw Error(ErrorCode::SyntaxError,
                            "A GOTO statement references the label '" + go.second + "' but the label has not been declared.");
            out.statements[go.first].step->target = it->second;
        }
        if (out.statements.empty())
            throw Error(ErrorCode::SyntaxError, "no statement to run");
        out.parameterNames = std::move(paramNames_);
        out.variables = std::move(declared_);
        out.variables.resize(out.parameterNames.size());
        return out;
    }

    void tsqlStatement(std::vector<StatementNode>& out)
    {
        enter();
        const Token& t = cur();
        if (t.isKeyword("BEGIN") && peek().isKeyword("TRY")) {
            tryCatch(out);
        } else if (t.isKeyword("BEGIN") && !peek().isKeyword("TRAN") && !peek().isKeyword("TRANSACTION") &&
                   !peek().isKeyword("DISTRIBUTED") && !bareBegin()) {
            ++at_;
            for (;;) {
                while (acceptPunct(";")) {
                }
                if (acceptKeyword("END"))
                    break;
                if (cur().kind == Tok::End)
                    fail();
                tsqlStatement(out);
            }
        } else if (t.isKeyword("IF")) {
            ++at_;
            const std::size_t branch = emitStep(out, ScriptStep::Kind::Branch,
                                                [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
            tsqlStatement(out);
            if (cur().isPunct(";") && peek().isKeyword("ELSE"))
                ++at_;
            if (acceptKeyword("ELSE")) {
                const std::size_t over = emitStep(out, ScriptStep::Kind::Jump);
                out[branch].step->target = out.size();
                tsqlStatement(out);
                out[over].step->target = out.size();
            } else {
                out[branch].step->target = out.size();
            }
        } else if (t.isKeyword("WHILE")) {
            ++at_;
            const std::size_t top = emitStep(out, ScriptStep::Kind::Branch,
                                             [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
            loops_.push_back(Loop{top, {}});
            tsqlStatement(out);
            out[emitStep(out, ScriptStep::Kind::Jump)].step->target = top;
            out[top].step->target = out.size();
            for (std::size_t b : loops_.back().breaks)
                out[b].step->target = out.size();
            loops_.pop_back();
        } else if (t.isKeyword("BREAK") || t.isKeyword("CONTINUE")) {
            if (loops_.empty())
                failWith("Cannot use a BREAK or a CONTINUE statement outside the scope of a WHILE statement.");
            const bool isBreak = t.isKeyword("BREAK");
            ++at_;
            const std::size_t j = emitStep(out, ScriptStep::Kind::Jump);
            if (isBreak)
                loops_.back().breaks.push_back(j);
            else
                out[j].step->target = loops_.back().top;
        } else if (t.isKeyword("DECLARE")) {
            declare(out);
        } else if (t.isKeyword("SET")) {
            ++at_;
            if (cur().kind == Tok::Parameter) {
                emitStep(out, ScriptStep::Kind::Assign,
                         [&](ScriptStep& st, std::vector<ResultColumn>& c) { c.push_back(column(assignment(st.slots))); });
            } else {
                // A session option (SET NOCOUNT ON, SET XACT_ABORT ON, ...): read, with no effect.
                while ((cur().kind == Tok::Identifier || cur().kind == Tok::Number || cur().kind == Tok::String ||
                        cur().isPunct(".")) &&
                       !atStatementStart())
                    ++at_;
            }
        } else if (t.isKeyword("RETURN") && body_.inlineTable) {
            // RETURN (select): the rows of the function.
            ++at_;
            const bool paren = cur().isPunct("(") && (peek().isKeyword("SELECT") || peek().isKeyword("WITH"));
            if (paren)
                ++at_;
            assign_.clear();
            into_ = false;
            out.push_back(statement());
            if (!std::holds_alternative<SelectStmt>(out.back().body) || !assign_.empty())
                fail();
            if (paren)
                expectPunct(")");
        } else if (t.isKeyword("INSERT") && memTableAhead()) {
            // INSERT INTO a table in memory (a table variable of a function, or the table that it returns).
            ++at_;
            acceptKeyword("INTO");
            const MemTable target = memTables_[toLower(take().text)];
            std::vector<std::uint32_t> slots;
            if (cur().isPunct("(") && !peek().isKeyword("SELECT") && !peek().isKeyword("WITH") && !peek().isKeyword("VALUES")) {
                ++at_;
                do {
                    const std::string column = name();
                    std::size_t at = 0;
                    while (at < target.columns.size() && !equalsNoCase(target.columns[at], column))
                        ++at;
                    if (at == target.columns.size())
                        failWith("Invalid column name '" + column + "'.");
                    slots.push_back(std::uint32_t(at));
                } while (acceptPunct(","));
                expectPunct(")");
            }
            assign_.clear();
            into_ = false;
            out.push_back(statement());
            if (!std::holds_alternative<SelectStmt>(out.back().body) || !assign_.empty())
                fail();
            StatementNode& node = out.back();
            node.step = std::make_unique<ScriptStep>();
            node.step->kind = ScriptStep::Kind::Collect;
            node.step->query = true;
            node.step->slots = std::move(slots);
            node.step->end = target.columns.size();
            node.step->target = target.index;
            node.step->names = target.types;
        } else if (t.isKeyword("RETURN")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::Return, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                if (!atStatementEnd())
                    c.push_back(column(expr()));
            });
        } else if (t.isKeyword("PRINT")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::Print,
                     [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
        } else if (t.isKeyword("THROW")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::Throw, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                if (atStatementEnd())
                    return;
                c.push_back(column(expr()));
                expectPunct(",");
                c.push_back(column(expr()));
                expectPunct(",");
                c.push_back(column(expr()));
            });
        } else if (t.isKeyword("RAISERROR")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::Raiserror, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                expectPunct("(");
                do
                    c.push_back(column(expr()));
                while (acceptPunct(","));
                expectPunct(")");
                if (cur().isKeyword("WITH") && peek().kind == Tok::Identifier && !peek().reserved) {
                    ++at_;
                    do
                        ++at_;
                    while (acceptPunct(","));
                }
            });
        } else if (t.isKeyword("EXEC") || t.isKeyword("EXECUTE")) {
            exec(out);
        } else if (t.isKeyword("USE")) {
            ++at_;
            (void)name();
        } else if ((t.isKeyword("CREATE") || t.isKeyword("ALTER")) && routineAhead()) {
            createRoutine(out);
        } else if (t.isKeyword("ALTER") && peek().isKeyword("TRIGGER")) {
            StatementNode node;
            node.arena = std::make_unique<Arena>(tArenaBlock);
            node.begin = cur().offset;
            at_ += 2;
            CreateTriggerStmt s;
            s.mustExist = true;
            qualifiedName(s.schema, s.name, &s.nameBegin);
            if (!cur().isKeyword("ON"))
                fail();
            node.body = scriptTrigger(std::move(s));
            node.end = prevEnd();
            out.push_back(std::move(node));
        } else if (t.isKeyword("OPEN") || t.isKeyword("CLOSE") || t.isKeyword("DEALLOCATE")) {
            const ScriptStep::Kind kind = t.isKeyword("OPEN")    ? ScriptStep::Kind::CursorOpen
                                          : t.isKeyword("CLOSE") ? ScriptStep::Kind::CursorClose
                                                                 : ScriptStep::Kind::CursorDeallocate;
            ++at_;
            const std::size_t cursor = cursorRef();
            out[emitStep(out, kind)].step->target = cursor;
        } else if (t.isKeyword("FETCH")) {
            ++at_;
            emitStep(out, ScriptStep::Kind::CursorFetch, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                if (acceptKeyword("PRIOR")) {
                    st.end = 1;
                } else if (acceptKeyword("FIRST")) {
                    st.end = 2;
                } else if (acceptKeyword("LAST")) {
                    st.end = 3;
                } else if (cur().isKeyword("ABSOLUTE") || cur().isKeyword("RELATIVE")) {
                    st.end = take().isKeyword("ABSOLUTE") ? 4 : 5;
                    c.push_back(column(expr()));
                } else {
                    acceptKeyword("NEXT");
                }
                acceptKeyword("FROM");
                st.target = cursorRef();
                // With no INTO, the row is a result set.
                if (!acceptKeyword("INTO"))
                    return;
                do {
                    if (cur().kind != Tok::Parameter)
                        fail();
                    st.slots.push_back(std::uint32_t(parameterIndex(take().text)));
                } while (acceptPunct(","));
            });
        } else if (t.isKeyword("INSERT") && insertExecAhead()) {
            // INSERT ... EXEC: the rows that the procedure gives go to the table.
            ++at_;
            acceptKeyword("INTO");
            std::string head = insertHead();
            exec(out);
            out.back().step->text = std::move(head);
        } else if (t.isKeyword("MERGE")) {
            merge(out);
        } else if (t.isKeyword("GOTO")) {
            ++at_;
            std::string label = toLower(name());
            gotos_.emplace_back(emitStep(out, ScriptStep::Kind::Jump), std::move(label));
        } else if (t.isKeyword("WAITFOR")) {
            ++at_;
            if (!acceptKeyword("DELAY"))
                throw Error(ErrorCode::Unsupported, "WAITFOR takes only DELAY");
            emitStep(out, ScriptStep::Kind::Wait, [&](ScriptStep&, std::vector<ResultColumn>& c) { c.push_back(column(expr())); });
        } else if (t.kind == Tok::Identifier && !t.quoted && peek().isPunct(":") && !atStatementStart()) {
            // A label: the place that GOTO goes to.
            if (!labels_.emplace(toLower(t.text), out.size()).second)
                failWith("The label '" + t.text + "' has already been declared. Label names must be unique within a query batch or stored procedure.");
            at_ += 2;
            emitStep(out, ScriptStep::Kind::Nop);
        } else {
            assign_.clear();
            into_ = false;
            outputInto_.clear();
            out.push_back(statement());
            if (!outputInto_.empty()) {
                StatementNode& node = out.back();
                node.step = std::make_unique<ScriptStep>();
                node.step->kind = ScriptStep::Kind::OutputInto;
                node.step->query = true;
                node.step->text = std::move(outputInto_);
                outputInto_.clear();
            } else if (const auto* ct = std::get_if<CreateTableStmt>(&out.back().body);
                       ct && (ct->temp || equalsNoCase(ct->schema, "temp"))) {
                StatementNode& node = out.back();
                node.step = std::make_unique<ScriptStep>();
                node.step->kind = ScriptStep::Kind::TempTable;
                node.step->name = ct->name;
            }
            if (!assign_.empty()) {
                StatementNode& node = out.back();
                const auto* sel = std::get_if<SelectStmt>(&node.body);
                if (!sel || sel->cores.size() != 1 || sel->cores[0].columns.size() != assign_.size())
                    failWith("A SELECT statement that assigns a value to a variable must not be combined with "
                             "data-retrieval operations.");
                node.step = std::make_unique<ScriptStep>();
                node.step->kind = ScriptStep::Kind::Assign;
                node.step->query = true;
                node.step->slots = std::move(assign_);
                assign_.clear();
            }
        }
        leave();
    }

    /// BEGIN with nothing after it, or with a mode of SQLite's: a transaction starts, as a program written for
    /// SQLite expects. A block always has a statement.
    bool bareBegin() const
    {
        const Token& n = peek();
        return n.kind == Tok::End || n.isPunct(";") || n.isKeyword("DEFERRED") || n.isKeyword("IMMEDIATE") ||
               n.isKeyword("EXCLUSIVE");
    }

    /// The name of a cursor that the batch declared: the statement of its SELECT.
    std::size_t cursorRef()
    {
        if (cur().kind != Tok::Identifier)
            fail();
        const Token& t = take();
        const auto it = cursors_.find(toLower(t.text));
        if (it == cursors_.end())
            failWith("A cursor with the name '" + t.text + "' does not exist.");
        return it->second;
    }

    /// DECLARE name CURSOR ... FOR select. The rows are read at OPEN (a static cursor).
    void declareCursor(std::vector<StatementNode>& out)
    {
        if (cur().kind != Tok::Identifier)
            fail();
        const std::string cname = toLower(take().text);
        while (cur().isKeyword("INSENSITIVE") || cur().isKeyword("SCROLL"))
            ++at_;
        expectKeyword("CURSOR");
        // LOCAL, GLOBAL, FORWARD_ONLY, SCROLL, STATIC, FAST_FORWARD, READ_ONLY, ...: read, with no effect.
        while (cur().kind == Tok::Identifier && !cur().isKeyword("FOR"))
            ++at_;
        expectKeyword("FOR");
        assign_.clear();
        into_ = false;
        out.push_back(statement());
        if (!std::holds_alternative<SelectStmt>(out.back().body) || !assign_.empty())
            fail();
        out.back().step = std::make_unique<ScriptStep>();
        out.back().step->kind = ScriptStep::Kind::CursorDeclare;
        cursors_[cname] = out.size() - 1;
    }

    /// The temporary table of the table variable `name`. The text of the batch is in the name: two routines that
    /// declare the same name get two tables.
    std::string tableVarName(std::string_view name) const
    {
        std::uint32_t h = 2166136261u;
        for (const char ch : text_)
            h = (h ^ static_cast<unsigned char>(ch)) * 16777619u;
        static const char* digits = "0123456789abcdef";
        std::string out(name);
        out += '#';
        for (int i = 28; i >= 0; i -= 4)
            out += digits[(h >> i) & 15];
        return out;
    }

    /// DECLARE @t TABLE (columns): a temporary table that is made at the first use and emptied at each declaration.
    void tableVariable(std::vector<StatementNode>& out, const Token& v)
    {
        ++at_;
        if (!cur().isPunct("("))
            fail();
        const std::uint32_t from = cur().offset;
        skipParenthesized();
        if (body_.function) {
            // A function cannot write: the rows stay in memory.
            const std::string create = "CREATE TABLE r " + std::string(text_.substr(from, prevEnd() - from));
            Parser columns(create);
            const ParsedBatch parsed = columns.all();
            MemTable m;
            m.index = 1;
            for (const auto& other : memTables_)
                m.index = std::max(m.index, other.second.index + 1);
            for (const ColumnDef& c : std::get<CreateTableStmt>(parsed.statements.at(0).body).columns) {
                m.columns.push_back(c.name);
                m.types.push_back(c.type);
            }
            if (m.columns.size() > 64)
                throw Error(ErrorCode::Unsupported, "a table variable of a function has 64 columns at most");
            const std::size_t index = m.index;
            memTables_[toLower(v.text)] = std::move(m);
            out[emitStep(out, ScriptStep::Kind::MemTable)].step->target = index;
            return;
        }
        std::string table = tableVarName(v.text);
        const std::string target = "temp.[" + table + "]";
        std::string sql = "CREATE TABLE IF NOT EXISTS " + target + " " + std::string(text_.substr(from, prevEnd() - from)) +
                          "; DELETE FROM " + target;
        {
            Parser columns(sql);
            (void)columns.all();
        }
        tableVars_[toLower(v.text)] = table;
        emitStep(out, ScriptStep::Kind::TableVar, [&](ScriptStep& st, std::vector<ResultColumn>&) {
            st.name = std::move(table);
            st.text = std::move(sql);
        });
    }

    /// After INSERT [INTO]: "INSERT INTO table (columns)" for the rows that a procedure or an OUTPUT clause gives.
    std::string insertHead()
    {
        std::string schema, table;
        qualifiedName(schema, table);
        std::string head = "INSERT INTO " + (schema.empty() ? std::string() : "[" + schema + "].") + "[" + table + "]";
        if (cur().isPunct("(")) {
            const std::uint32_t from = cur().offset;
            skipParenthesized();
            head += " " + std::string(text_.substr(from, prevEnd() - from));
        }
        return head;
    }

    bool memTableAhead() const
    {
        const Token& target = peek(1).isKeyword("INTO") ? peek(2) : peek(1);
        return target.kind == Tok::Parameter && memTables_.count(toLower(target.text)) != 0;
    }

    /// FROM @t in a function: the rows that the frame has in memory, with the names of the columns.
    FromItem memSource(const MemTable& m)
    {
        const std::uint32_t begin = cur().offset;
        ++at_;
        FromItem item;
        item.kind = FromItem::Kind::Subquery;
        auto sel = std::make_unique<SelectStmt>();
        SelectCore core;
        for (std::size_t i = 0; i < m.columns.size(); ++i) {
            ExprPtr c = makeExpr(ExprKind::Column);
            c->name = "c" + std::to_string(i);
            c->begin = begin;
            c->end = prevEnd();
            ResultColumn rc = column(std::move(c));
            rc.alias = m.columns[i];
            core.columns.push_back(std::move(rc));
        }
        FromItem rows;
        rows.kind = FromItem::Kind::Function;
        rows.name = "tsql_rows";
        rows.args.push_back(literal(Value(std::int64_t(m.index)), begin));
        core.from.push_back(std::move(rows));
        sel->cores.push_back(std::move(core));
        item.subquery = std::move(sel);
        return item;
    }

    bool insertExecAhead() const
    {
        std::size_t k = 1;
        if (peek(k).isKeyword("INTO"))
            ++k;
        if (peek(k).kind != Tok::Identifier && peek(k).kind != Tok::Parameter)
            return false;
        ++k;
        while (peek(k).isPunct("."))
            k += 2;
        if (peek(k).isPunct("(")) {
            int depth = 0;
            do {
                if (peek(k).isPunct("("))
                    ++depth;
                else if (peek(k).isPunct(")"))
                    --depth;
                else if (peek(k).kind == Tok::End)
                    return false;
                ++k;
            } while (depth > 0);
        }
        return peek(k).isKeyword("EXEC") || peek(k).isKeyword("EXECUTE");
    }

    bool routineAhead() const
    {
        std::size_t k = 1;
        if (peek(k).isKeyword("OR") && peek(k + 1).isKeyword("ALTER"))
            k += 2;
        return peek(k).isKeyword("PROC") || peek(k).isKeyword("PROCEDURE") || peek(k).isKeyword("FUNCTION");
    }

    void declare(std::vector<StatementNode>& out)
    {
        ++at_;
        if (cur().kind != Tok::Parameter) {
            declareCursor(out);
            return;
        }
        do {
            if (cur().kind != Tok::Parameter)
                fail();
            const Token& v = take();
            acceptKeyword("AS");
            if (cur().isKeyword("TABLE")) {
                tableVariable(out, v);
                continue;
            }
            const std::size_t slot = parameterIndex(v.text);
            const TsqlType type = tsqlType();
            if (type.base.empty())
                fail();
            if (varTypes_.size() <= slot) {
                varTypes_.resize(slot + 1);
                declared_.resize(slot + 1);
            }
            varTypes_[slot] = type;
            declared_[slot] = 1;
            if (cur().isPunct("=")) {
                emitStep(out, ScriptStep::Kind::Assign, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
                    ++at_;
                    st.slots.push_back(std::uint32_t(slot));
                    c.push_back(column(tsqlConvert(expr(), type, v.offset)));
                });
            }
        } while (acceptPunct(","));
    }

    void exec(std::vector<StatementNode>& out)
    {
        ++at_;
        if (cur().isPunct("(")) {
            emitStep(out, ScriptStep::Kind::ExecSql, [&](ScriptStep&, std::vector<ResultColumn>& c) {
                ++at_;
                c.push_back(column(expr()));
                expectPunct(")");
            });
            return;
        }
        emitStep(out, ScriptStep::Kind::Exec, [&](ScriptStep& st, std::vector<ResultColumn>& c) {
            if (cur().kind == Tok::Parameter && peek().isPunct("=")) {
                st.resultSlot = std::uint32_t(parameterIndex(take().text));
                ++at_;
            }
            if (cur().kind != Tok::Identifier)
                fail();
            std::string schema;
            qualifiedName(schema, st.name);
            if (equalsNoCase(st.name, "sp_executesql"))
                st.kind = ScriptStep::Kind::ExecSql;
            if (atStatementEnd())
                return;
            do {
                std::string param;
                if (cur().kind == Tok::Parameter && peek().isPunct("=")) {
                    param = take().text;
                    ++at_;
                }
                if (cur().isKeyword("DEFAULT")) {
                    if (param.empty())
                        throw Error(ErrorCode::Unsupported, "DEFAULT for an argument by position is not supported");
                    ++at_;
                    continue;
                }
                ExprPtr e = expr();
                std::uint32_t slot = ScriptStep::kNoSlot;
                if (acceptKeyword("OUTPUT") || acceptKeyword("OUT")) {
                    if (e->kind != ExprKind::Parameter)
                        failWith("an OUTPUT argument must be a variable");
                    slot = std::uint32_t(e->param);
                }
                st.names.push_back(std::move(param));
                st.slots.push_back(slot);
                c.push_back(column(std::move(e)));
            } while (acceptPunct(","));
        });
    }

    void tryCatch(std::vector<StatementNode>& out)
    {
        at_ += 2;  // BEGIN TRY
        const std::size_t begin = emitStep(out, ScriptStep::Kind::TryBegin);
        const auto block = [&](const char* word) {
            for (;;) {
                while (acceptPunct(";")) {
                }
                if (cur().isKeyword("END") && peek().isKeyword(std::string_view(word))) {
                    at_ += 2;
                    return;
                }
                if (cur().kind == Tok::End)
                    fail();
                tsqlStatement(out);
            }
        };
        block("TRY");
        const std::size_t end = emitStep(out, ScriptStep::Kind::TryEnd);
        out[begin].step->target = out.size();
        out[begin].step->end = end;
        while (acceptPunct(";")) {
        }
        expectKeyword("BEGIN");
        expectKeyword("CATCH");
        block("CATCH");
        emitStep(out, ScriptStep::Kind::CatchEnd);
        out[end].step->target = out.size();
    }

    TransactionStmt tsqlTransaction()
    {
        TransactionStmt s;
        const auto tran = [&] { return acceptKeyword("TRAN") || acceptKeyword("TRANSACTION"); };
        const auto named = [&] {
            const Token& n = cur();
            if (n.kind != Tok::Identifier || (!n.quoted && (n.reserved || atStatementStart())))
                return std::string();
            ++at_;
            return n.text;
        };
        if (acceptKeyword("BEGIN")) {
            acceptKeyword("DISTRIBUTED");
            s.kind = TransactionStmt::Kind::Begin;
            if (tran()) {
                (void)named();
                return s;
            }
            if (acceptKeyword("IMMEDIATE"))
                s.mode = 1;
            else if (acceptKeyword("EXCLUSIVE"))
                s.mode = 2;
            else
                acceptKeyword("DEFERRED");
            (void)tran();
            return s;
        }
        if (acceptKeyword("COMMIT")) {
            s.kind = TransactionStmt::Kind::Commit;
            if (tran())
                (void)named();
            else
                acceptKeyword("WORK");
            return s;
        }
        if (acceptKeyword("ROLLBACK")) {
            s.kind = TransactionStmt::Kind::Rollback;
            if (tran()) {
                // With a name: back to the savepoint of that name, when there is one.
                s.name = named();
                if (!s.name.empty())
                    s.kind = TransactionStmt::Kind::RollbackTo;
            } else {
                acceptKeyword("WORK");
            }
            if (acceptKeyword("TO")) {
                acceptKeyword("SAVEPOINT");
                s.kind = TransactionStmt::Kind::RollbackTo;
                s.name = name();
            }
            return s;
        }
        expectKeyword("SAVE");
        if (!tran())
            fail();
        s.kind = TransactionStmt::Kind::Savepoint;
        s.name = name();
        return s;
    }

    void routineHead(RoutineDef& d)
    {
        if (acceptKeyword("ALTER")) {
            d.mustExist = true;
        } else {
            expectKeyword("CREATE");
            if (acceptKeyword("OR")) {
                expectKeyword("ALTER");
                d.orAlter = true;
            }
        }
        if (acceptKeyword("FUNCTION"))
            d.function = d.body.function = true;
        else if (!acceptKeyword("PROC"))
            expectKeyword("PROCEDURE");
        qualifiedName(d.schema, d.name);
        const bool paren = acceptPunct("(");
        if (d.function && !paren)
            fail();
        while (cur().kind == Tok::Parameter) {
            RoutineParam p;
            p.name = take().text;
            acceptKeyword("AS");
            const TsqlType type = tsqlType();
            if (type.base.empty())
                fail();
            p.type = type.text;
            if (acceptPunct("=")) {
                const std::uint32_t from = cur().offset;
                (void)unary();
                p.defaultSql = std::string(text_.substr(from, prevEnd() - from));
                p.hasDefault = true;
            }
            if (acceptKeyword("OUTPUT") || acceptKeyword("OUT"))
                p.output = true;
            acceptKeyword("READONLY");
            d.params.push_back(std::move(p));
            if (!acceptPunct(","))
                break;
        }
        if (paren)
            expectPunct(")");
        if (d.function) {
            expectKeyword("RETURNS");
            if (acceptKeyword("TABLE")) {
                d.table = true;
                d.body.inlineTable = true;
            } else if (cur().kind == Tok::Parameter) {
                // RETURNS @name TABLE (columns): the body fills the table.
                d.table = true;
                d.body.returnTable = toLower(take().text);
                expectKeyword("TABLE");
                if (!cur().isPunct("("))
                    fail();
                const std::uint32_t from = cur().offset;
                skipParenthesized();
                const std::string table = "CREATE TABLE r " + std::string(text_.substr(from, prevEnd() - from));
                Parser columns(table);
                const ParsedBatch parsed = columns.all();
                for (const ColumnDef& c : std::get<CreateTableStmt>(parsed.statements.at(0).body).columns)
                    d.body.returnColumns.push_back(c.name);
            } else {
                const TsqlType type = tsqlType();
                if (type.base.empty())
                    fail();
                d.returnType = type.text;
            }
        }
        if (cur().isKeyword("WITH")) {
            ++at_;
            do {
                if (acceptKeyword("EXECUTE") || acceptKeyword("EXEC")) {
                    expectKeyword("AS");
                    ++at_;
                    continue;
                }
                while (cur().kind == Tok::Identifier && !cur().isKeyword("AS") && !cur().isKeyword("BEGIN"))
                    ++at_;
            } while (acceptPunct(","));
        }
        if (cur().isKeyword("FOR") && peek().isKeyword("REPLICATION"))
            at_ += 2;
        if (d.function)
            acceptKeyword("AS");
        else
            expectKeyword("AS");
        d.bodyBegin = cur().offset;
    }

    /// CREATE PROCEDURE and CREATE FUNCTION take the text to the end of the batch (to a GO line, in a script).
    void createRoutine(std::vector<StatementNode>& out)
    {
        StatementNode node;
        node.arena = std::make_unique<Arena>(tArenaBlock);
        node.begin = cur().offset;
        RoutineDef d;
        routineHead(d);
        std::size_t end = at_;
        while (toks_[end].kind != Tok::End && !goAt(end))
            ++end;
        const std::uint32_t bodyEnd = toks_[end].kind == Tok::End ? std::uint32_t(text_.size()) : toks_[end].offset;
        {
            // The errors of the body show now, not at the first call.
            Parser body(text_.substr(d.bodyBegin, bodyEnd - d.bodyBegin));
            body.bodyKind(d.body);
            (void)body.tsqlAll();
        }
        at_ = end;
        CreateRoutineStmt s;
        s.function = d.function;
        s.orAlter = d.orAlter;
        s.mustExist = d.mustExist;
        s.schema = std::move(d.schema);
        s.name = std::move(d.name);
        node.body = std::move(s);
        node.end = prevEnd();
        out.push_back(std::move(node));
    }

    /// CREATE TRIGGER name ON table AFTER events AS batch: the text goes to the end of the batch.
    CreateTriggerStmt scriptTrigger(CreateTriggerStmt s)
    {
        ++at_;
        std::string schema;
        qualifiedName(schema, s.table);
        if (cur().isKeyword("INSTEAD"))
            throw Error(ErrorCode::Unsupported, "INSTEAD OF triggers in the Transact-SQL form are not supported");
        if (!acceptKeyword("AFTER"))
            expectKeyword("FOR");
        do {
            if (acceptKeyword("INSERT")) {
                s.events |= std::uint8_t(1u << unsigned(TriggerEvent::Insert));
            } else if (acceptKeyword("UPDATE")) {
                s.events |= std::uint8_t(1u << unsigned(TriggerEvent::Update));
            } else {
                expectKeyword("DELETE");
                s.events |= std::uint8_t(1u << unsigned(TriggerEvent::Delete));
            }
        } while (acceptPunct(","));
        if (acceptKeyword("NOT")) {
            expectKeyword("FOR");
            expectKeyword("REPLICATION");
        }
        expectKeyword("AS");
        s.script = true;
        s.time = TriggerTime::After;
        s.bodyBegin = cur().offset;
        std::size_t end = at_;
        while (toks_[end].kind != Tok::End && !goAt(end))
            ++end;
        const std::uint32_t bodyEnd = toks_[end].kind == Tok::End ? std::uint32_t(text_.size()) : toks_[end].offset;
        if (end == at_)
            fail();
        {
            // The errors of the body show now, not when the trigger first runs.
            Parser body(text_.substr(s.bodyBegin, bodyEnd - s.bodyBegin));
            BodyKind kind;
            kind.trigger = toLower(s.name);
            body.bodyKind(kind);
            (void)body.tsqlAll();
        }
        at_ = end;
        return s;
    }

    RoutineDef routine()
    {
        RoutineDef d;
        routineHead(d);
        d.bodyEnd = std::uint32_t(text_.size());
        return d;
    }

    /// `both`: an UPDATE, where deleted stays a name for the row before the change.
    static void stripPseudo(Expr& e, bool inserted, bool deleted, bool both)
    {
        if (e.kind == ExprKind::Column && e.schema.empty()) {
            const bool ins = equalsNoCase(e.table, "inserted"), del = equalsNoCase(e.table, "deleted");
            if ((ins && !inserted) || (del && !deleted))
                throw Error(ErrorCode::Unsupported, "OUTPUT " + toLower(e.table) + " is not supported in this statement");
            if (ins || (del && !both))
                e.table.clear();
        }
        if (e.lhs)
            stripPseudo(*e.lhs, inserted, deleted, both);
        if (e.rhs)
            stripPseudo(*e.rhs, inserted, deleted, both);
        if (e.extra)
            stripPseudo(*e.extra, inserted, deleted, both);
        for (ExprPtr& x : e.list)
            stripPseudo(*x, inserted, deleted, both);
    }

    /// (subquery) AS s (a, b): the names of the columns of a derived table.
    void derivedColumns(FromItem& item)
    {
        const std::uint32_t begin = cur().offset;
        ++at_;
        std::vector<std::string> names;
        do
            names.push_back(name());
        while (acceptPunct(","));
        expectPunct(")");
        SelectStmt& sub = *item.subquery;
        if (sub.cores.empty())
            fail();
        SelectCore& first = sub.cores[0];
        if (first.values.empty()) {
            bool star = first.columns.size() != names.size();
            for (const ResultColumn& rc : first.columns)
                star = star || rc.star || !rc.expr;
            if (star)
                throw Error(ErrorCode::Unsupported, "column names on a derived table need a SELECT list with as many columns");
            for (std::size_t i = 0; i < names.size(); ++i)
                first.columns[i].alias = names[i];
            return;
        }
        // VALUES: a SELECT of its columns by position (column1, column2, ...) goes around it.
        if (first.values[0].size() != names.size())
            failWith("The derived table has " + std::to_string(first.values[0].size()) + " columns and " +
                     std::to_string(names.size()) + " names.");
        auto outer = std::make_unique<SelectStmt>();
        SelectCore core;
        for (std::size_t i = 0; i < names.size(); ++i) {
            ExprPtr c = makeExpr(ExprKind::Column);
            c->name = "column" + std::to_string(i + 1);
            c->begin = begin;
            c->end = prevEnd();
            ResultColumn rc = column(std::move(c));
            rc.alias = names[i];
            core.columns.push_back(std::move(rc));
        }
        FromItem inner;
        inner.kind = FromItem::Kind::Subquery;
        inner.subquery = std::move(item.subquery);
        core.from.push_back(std::move(inner));
        outer->cores.push_back(std::move(core));
        item.subquery = std::move(outer);
    }

    /// MERGE target USING source ON condition WHEN ... THEN ...: the UPDATE, DELETE and INSERT statements that the
    /// WHEN clauses stand for. The parts of the MERGE are read again from their tokens for each statement.
    void merge(std::vector<StatementNode>& out)
    {
        const std::uint32_t begin = cur().offset;
        struct When
        {
            int kind = 0;    ///< 0 matched, 1 not matched by the target, 2 not matched by the source
            int action = 0;  ///< 0 UPDATE, 1 DELETE, 2 INSERT
            std::size_t condAt = 0, actionAt = 0;
        };
        std::vector<When> whens;
        std::string tschema, ttable, talias;
        std::size_t sourceAt = 0, onAt = 0, values = 0;
        {
            // The first reading finds where the parts are; its trees go with this arena.
            Arena scratch(tArenaBlock);
            const ArenaScope scope(&scratch);
            ++at_;
            if (cur().isKeyword("TOP"))
                throw Error(ErrorCode::Unsupported, "MERGE TOP is not supported");
            acceptKeyword("INTO");
            qualifiedName(tschema, ttable);
            if (acceptKeyword("AS"))
                talias = name();
            else if (cur().kind == Tok::Identifier && !cur().isKeyword("USING") && !cur().isKeyword("WITH"))
                talias = name();
            if (cur().isKeyword("WITH") && peek().isPunct("(")) {
                ++at_;
                skipParenthesized();
            }
            expectKeyword("USING");
            sourceAt = at_;
            (void)fromItem();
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
                if (acceptKeyword("UPDATE")) {
                    expectKeyword("SET");
                    (void)setList();
                } else if (acceptKeyword("DELETE")) {
                    w.action = 1;
                } else {
                    expectKeyword("INSERT");
                    w.action = 2;
                    if (cur().isPunct("("))
                        skipParenthesized();
                    expectKeyword("VALUES");
                    expectPunct("(");
                    values = 0;
                    do {
                        (void)expr();
                        ++values;
                    } while (acceptPunct(","));
                    expectPunct(")");
                }
                if ((w.kind == 1) != (w.action == 2))
                    failWith(w.kind == 1 ? "An action of type 'WHEN NOT MATCHED' must be INSERT."
                                         : "An INSERT action is allowed only in 'WHEN NOT MATCHED'.");
                whens.push_back(w);
            }
            if (whens.empty())
                fail();
            if (cur().isKeyword("OUTPUT"))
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
        const auto source = [&] { return read(sourceAt, [&] { return fromItem(); }); };
        const auto on = [&] { return read(onAt, [&] { return expr(); }); };
        const auto both = [&](ExprPtr a, ExprPtr b) {
            return !a ? std::move(b) : !b ? std::move(a) : binary(BinaryOp::And, std::move(a), std::move(b));
        };
        const auto exists = [&](FromItem from, ExprPtr where, bool negate) {
            ExprPtr e = makeExpr(ExprKind::Exists);
            e->begin = begin;
            e->end = end;
            auto sel = std::make_unique<SelectStmt>();
            SelectCore core;
            core.columns.push_back(column(literal(Value(std::int64_t(1)), begin)));
            core.from.push_back(std::move(from));
            core.where = std::move(where);
            sel->cores.push_back(std::move(core));
            e->select = std::move(sel);
            if (!negate)
                return e;
            ExprPtr no = makeExpr(ExprKind::Unary);
            no->op = std::uint8_t(UnaryOp::Not);
            no->begin = begin;
            no->end = end;
            no->lhs = std::move(e);
            settle(*no);
            return no;
        };
        const auto target = [&] {
            FromItem f;
            f.schema = tschema;
            f.name = ttable;
            f.alias = talias;
            return f;
        };
        // The condition of clause k, and not the condition of a clause of its kind before it.
        const auto condition = [&](std::size_t k) {
            ExprPtr c = whens[k].condAt ? read(whens[k].condAt, [&] { return expr(); }) : nullptr;
            for (std::size_t j = 0; j < k; ++j) {
                if (whens[j].kind != whens[k].kind)
                    continue;
                ExprPtr before = whens[j].condAt ? read(whens[j].condAt, [&] { return expr(); })
                                                 : literal(Value(std::int64_t(1)), begin);
                ExprPtr no = makeExpr(ExprKind::Unary);
                no->op = std::uint8_t(UnaryOp::Not);
                no->begin = begin;
                no->end = end;
                no->lhs = call("ifnull", begin, std::move(before), literal(Value(std::int64_t(0)), begin));
                settle(*no);
                c = both(std::move(c), std::move(no));
            }
            return c;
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
            out.push_back(std::move(node));
        };
        // The rows to insert are the rows of the source that match no row of the target.
        const auto missing = [&](std::size_t k) {
            auto sel = std::make_unique<SelectStmt>();
            SelectCore core;
            read(whens[k].actionAt, [&] {
                ++at_;
                if (cur().isPunct("("))
                    skipParenthesized();
                at_ += 2;
                do
                    core.columns.push_back(column(expr()));
                while (acceptPunct(","));
                return 0;
            });
            core.from.push_back(source());
            core.where = both(exists(target(), on(), true), condition(k));
            sel->cores.push_back(std::move(core));
            return sel;
        };
        const auto insertColumns = [&](std::size_t k) {
            std::vector<std::string> names;
            read(whens[k].actionAt, [&] {
                ++at_;
                if (acceptPunct("(")) {
                    do
                        names.push_back(name());
                    while (acceptPunct(","));
                }
                return 0;
            });
            return names;
        };
        std::size_t inserts = 0, insertAt = 0;
        bool deletes = false;
        for (std::size_t k = 0; k < whens.size(); ++k) {
            if (whens[k].action == 2) {
                ++inserts;
                insertAt = k;
            }
            deletes = deletes || (whens[k].kind == 0 && whens[k].action == 1);
        }
        // A matched row that the MERGE deletes must not come back as a row to insert: with a DELETE, the rows to
        // insert are found first and kept in a temporary table.
        const bool keep = inserts > 0 && deletes;
        if (keep && inserts > 1)
            throw Error(ErrorCode::Unsupported, "MERGE with a DELETE and more than one INSERT clause is not supported");
        std::string kept;
        if (keep) {
            kept = tableVarName("merge") + "#" + std::to_string(out.size());
            std::string sql = "CREATE TABLE IF NOT EXISTS temp.[" + kept + "] (";
            for (std::size_t i = 0; i < values; ++i)
                sql += (i ? ", c" : "c") + std::to_string(i);
            sql += "); DELETE FROM temp.[" + kept + "]";
            emitStep(out, ScriptStep::Kind::Hidden, [&](ScriptStep& st, std::vector<ResultColumn>&) { st.text = std::move(sql); });
            emit([&] {
                InsertStmt s;
                s.schema = "temp";
                s.table = kept;
                s.select = missing(insertAt);
                return s;
            });
        }
        for (const int kind : {2, 0}) {
            for (std::size_t k = 0; k < whens.size(); ++k) {
                const When& w = whens[k];
                if (w.kind != kind)
                    continue;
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
                        if (kind == 0) {
                            s.from.push_back(source());
                            s.where = both(on(), condition(k));
                        } else {
                            s.where = both(exists(source(), on(), true), condition(k));
                        }
                        return s;
                    });
                } else {
                    emit([&] {
                        DeleteStmt s;
                        s.schema = tschema;
                        s.table = ttable;
                        s.alias = talias;
                        s.where = kind == 0 ? exists(source(), both(on(), condition(k)), false)
                                            : both(exists(source(), on(), true), condition(k));
                        return s;
                    });
                }
            }
        }
        for (std::size_t k = 0; k < whens.size(); ++k) {
            if (whens[k].action != 2)
                continue;
            emit([&] {
                InsertStmt s;
                s.schema = tschema;
                s.table = ttable;
                s.columns = insertColumns(k);
                if (!keep) {
                    s.select = missing(k);
                    return s;
                }
                auto sel = std::make_unique<SelectStmt>();
                SelectCore core;
                ResultColumn all;
                all.star = true;
                core.columns.push_back(std::move(all));
                FromItem from;
                from.schema = "temp";
                from.name = kept;
                core.from.push_back(std::move(from));
                sel->cores.push_back(std::move(core));
                s.select = std::move(sel);
                return s;
            });
        }
        at_ = endAt;
    }

    /// UPDATE TOP (n) and DELETE TOP (n): a limit.
    ExprPtr dmlTop()
    {
        if (!kMssql || !cur().isKeyword("TOP") || !peek().isPunct("("))
            return nullptr;
        at_ += 2;
        ExprPtr n = expr();
        expectPunct(")");
        return n;
    }

    /// Transact-SQL names the target of UPDATE and DELETE again in FROM: UPDATE a SET ... FROM t AS a JOIN u ON ....
    /// Takes the target out of the list; the conditions that joined it go to `where`.
    void takeTarget(std::vector<FromItem>& from, std::string& schema, std::string& table, std::string& alias, ExprPtr& where)
    {
        std::size_t at = from.size();
        for (std::size_t i = 0; i < from.size() && at == from.size(); ++i) {
            const FromItem& f = from[i];
            if (f.kind == FromItem::Kind::Table && equalsNoCase(f.alias.empty() ? f.name : f.alias, table))
                at = i;
        }
        if (at == from.size())
            return;
        FromItem target = std::move(from[at]);
        from.erase(from.begin() + std::ptrdiff_t(at));
        // The item whose join condition tied the target to the list.
        FromItem* joined = at > 0 ? &target : from.empty() ? nullptr : &from[0];
        if (joined) {
            if ((joined->join != JoinType::Inner && joined->join != JoinType::Cross) || joined->natural ||
                !joined->usingColumns.empty())
                throw Error(ErrorCode::Unsupported, "an outer join to the target of UPDATE or DELETE is not supported");
            if (joined->on)
                where = where ? binary(BinaryOp::And, std::move(joined->on), std::move(where)) : std::move(joined->on);
            joined->join = JoinType::Inner;
        }
        schema = std::move(target.schema);
        table = std::move(target.name);
        alias = std::move(target.alias);
    }

    /// OUTPUT inserted.a, deleted.b: the rows the statement wrote, as RETURNING gives them.
    std::vector<ResultColumn> outputClause(bool inserted, bool deleted)
    {
        std::vector<ResultColumn> out;
        if (!kMssql || !cur().isKeyword("OUTPUT"))
            return out;
        ++at_;
        do {
            ResultColumn rc;
            rc.begin = cur().offset;
            const bool ins = cur().isKeyword("INSERTED"), del = cur().isKeyword("DELETED");
            if ((ins || del) && peek().isPunct(".") && peek(2).isPunct("*")) {
                if ((ins && !inserted) || (del && !deleted))
                    throw Error(ErrorCode::Unsupported, "OUTPUT " + toLower(cur().text) + " is not supported in this statement");
                at_ += 3;
                rc.star = true;
                if (del && inserted)
                    rc.starTable = "deleted";
            } else {
                rc.expr = expr();
                rc.end = prevEnd();
                stripPseudo(*rc.expr, inserted, deleted, inserted && deleted);
                if (acceptKeyword("AS"))
                    rc.alias = alias();
                else if (atAlias())
                    rc.alias = alias();
            }
            out.push_back(std::move(rc));
        } while (acceptPunct(","));
        if (acceptKeyword("INTO"))
            outputInto_ = insertHead();
        return out;
    }

    /// WITH (NOLOCK) and the other table hints, and OPTION (...): read, with no effect.
    void skipParenthesized()
    {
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
    }

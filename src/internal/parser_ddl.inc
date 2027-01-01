// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included inside class Parser (parser.cpp): CREATE, DROP, ALTER.

    StatementBody create()
    {
        expectKeyword("CREATE");
        bool temp = false;
        if (typed_ && cur().isKeyword("OR") && peek().isKeyword("REPLACE") &&
            (peek(2).isKeyword("TABLE") || ((peek(2).isKeyword("TEMP") || peek(2).isKeyword("TEMPORARY")) && peek(3).isKeyword("TABLE")))) {
            at_ += 2;
            temp = acceptKeyword("TEMP") || acceptKeyword("TEMPORARY");
            ++at_;
            CreateTableStmt s = createTable(temp);
            s.replace = true;
            return s;
        }
        if (kPostgresql) {
            // CREATE OR REPLACE VIEW: the batch drops the view first (pgStatement).
            if (cur().isKeyword("OR") && peek().isKeyword("REPLACE") &&
                (peek(2).isKeyword("VIEW") || peek(2).isKeyword("TEMP") || peek(2).isKeyword("TEMPORARY")))
                at_ += 2;
            if (acceptKeyword("LOCAL") || acceptKeyword("GLOBAL")) {
                if (!cur().isKeyword("TEMP") && !cur().isKeyword("TEMPORARY"))
                    fail();
            }
            acceptKeyword("UNLOGGED");
            if (cur().isKeyword("MATERIALIZED") && peek().isKeyword("VIEW"))
                throw Error(ErrorCode::Unsupported, "CREATE MATERIALIZED VIEW is not supported");
        }
        if (acceptKeyword("TEMP") || acceptKeyword("TEMPORARY"))
            temp = true;
        if (acceptKeyword("TABLE"))
            return createTable(temp);
        if (acceptKeyword("VIEW"))
            return createView(temp);
        if (acceptKeyword("TRIGGER"))
            return createTrigger(temp);
        if (temp)
            fail();
        if (kMssql && cur().isKeyword("OR") && peek().isKeyword("ALTER") && peek(2).isKeyword("TRIGGER")) {
            at_ += 3;
            CreateTriggerStmt s = createTrigger(false);
            if (!s.script)
                fail();
            s.orAlter = true;
            return s;
        }
        if (cur().isKeyword("VIRTUAL")) {
            ++at_;
            expectKeyword("TABLE");
            acceptIfNotExists();
            std::string schema, nm;
            qualifiedName(schema, nm);
            expectKeyword("USING");
            const std::string module = name();
            throw Error(ErrorCode::Unsupported, "no such module: " + module);
        }
        bool unique = acceptKeyword("UNIQUE");
        if (kMssql && !acceptKeyword("CLUSTERED"))
            acceptKeyword("NONCLUSTERED");
        expectKeyword("INDEX");
        CreateIndexStmt s;
        s.unique = unique;
        if (kPostgresql)
            acceptKeyword("CONCURRENTLY");
        s.ifNotExists = acceptIfNotExists();
        const bool named = !(kPostgresql && cur().isKeyword("ON"));
        if (named)
            qualifiedName(s.schema, s.name, &s.nameBegin);
        else
            s.nameBegin = cur().offset;
        expectKeyword("ON");
        if (kPostgresql) {
            acceptKeyword("ONLY");
            std::string schema;
            qualifiedName(schema, s.table);
            if (acceptKeyword("USING")) {
                const std::string method = toLower(name());
                if (method != "btree" && method != "hash" && !(typed_ && method == "art"))
                    throw Error(ErrorCode::Unsupported, "index method \"" + method + "\" is not supported");
            }
        } else {
            s.table = name();
        }
        s.columns = indexedColumns();
        if (kPostgresql) {
            if (!named) {
                // The name PostgreSQL makes: table_column_idx, or table_column_key for a unique index.
                s.name = s.table;
                for (const IndexedColumn& c : s.columns)
                    s.name += "_" + (c.expr && c.expr->kind == ExprKind::Column ? c.expr->name : std::string("expr"));
                s.name += unique ? "_key" : "_idx";
            }
            if (cur().isKeyword("INCLUDE") && peek().isPunct("(")) {
                ++at_;
                skipParenthesized();
            }
            if (acceptKeyword("NULLS")) {
                acceptKeyword("NOT");
                expectKeyword("DISTINCT");
            }
            if (cur().isKeyword("WITH") && peek().isPunct("(")) {
                ++at_;
                skipParenthesized();
            }
            if (acceptKeyword("TABLESPACE"))
                (void)name();
        }
        if (kMssql && cur().isKeyword("INCLUDE") && peek().isPunct("(")) {
            ++at_;
            skipParenthesized();
        }
        if (acceptKeyword("WHERE"))
            s.where = expr();
        if (kMssql && cur().isKeyword("WITH") && peek().isPunct("(")) {
            ++at_;
            skipParenthesized();
        }
        return s;
    }

    void foreignKeyClause(ForeignKeyDef& fk)
    {
        expectKeyword("REFERENCES");
        if (kPostgresql) {
            std::string schema;
            qualifiedName(schema, fk.table);
        } else {
            fk.table = name();
        }
        if (acceptPunct("(")) {
            do
                fk.parentColumns.push_back(name());
            while (acceptPunct(","));
            expectPunct(")");
        }
        for (;;) {
            if (cur().isKeyword("ON") && (peek().isKeyword("DELETE") || peek().isKeyword("UPDATE"))) {
                ++at_;
                const bool del = acceptKeyword("DELETE");
                if (!del)
                    expectKeyword("UPDATE");
                FkAction a;
                if (acceptKeyword("SET")) {
                    if (acceptKeyword("NULL"))
                        a = FkAction::SetNull;
                    else {
                        expectKeyword("DEFAULT");
                        a = FkAction::SetDefault;
                    }
                } else if (acceptKeyword("CASCADE")) {
                    a = FkAction::Cascade;
                } else if (acceptKeyword("RESTRICT")) {
                    a = FkAction::Restrict;
                } else {
                    expectKeyword("NO");
                    expectKeyword("ACTION");
                    a = FkAction::NoAction;
                }
                (del ? fk.onDelete : fk.onUpdate) = a;
                continue;
            }
            if (acceptKeyword("MATCH")) {
                (void)name();
                continue;
            }
            break;
        }
        const std::size_t mark = at_;
        bool notDeferrable = false;
        if (acceptKeyword("NOT")) {
            if (!cur().isKeyword("DEFERRABLE")) {
                at_ = mark;
                return;
            }
            notDeferrable = true;
        }
        if (acceptKeyword("DEFERRABLE")) {
            bool deferred = false;
            if (acceptKeyword("INITIALLY")) {
                if (acceptKeyword("DEFERRED"))
                    deferred = true;
                else
                    expectKeyword("IMMEDIATE");
            }
            fk.deferred = deferred && !notDeferrable;
        }
    }

    Conflict onConflict()
    {
        if (cur().isKeyword("ON") && peek().isKeyword("CONFLICT")) {
            at_ += 2;
            return conflictAction();
        }
        return Conflict::Default;
    }

    ExprPtr defaultValue()
    {
        const std::uint32_t begin = cur().offset;
        // Typed parse: an operator needs no parentheses. The words after it, as in DEFAULT 1 NOT NULL, are not a part of it.
        if (typed_)
            return bitwise();
        if (cur().isPunct("(")) {
            ++at_;
            ExprPtr e = expr();
            expectPunct(")");
            e->begin = begin;
            e->end = prevEnd();
            return e;
        }
        // DEFAULT GETDATE(): a call needs no parentheses around it.
        if ((kMssql || kPostgresql) && cur().kind == Tok::Identifier && !cur().quoted && peek().isPunct("("))
            return kPostgresql ? unary() : primary();
        if (cur().isPunct("-") || cur().isPunct("+")) {
            const bool neg = cur().isPunct("-");
            ++at_;
            if (cur().kind != Tok::Number)
                fail();
            if (neg && cur().minInt) {
                ++at_;
                return literal(Value(std::numeric_limits<std::int64_t>::min()), begin);
            }
            Value v = take().value;
            if (neg)
                v = v.type() == Type::Integer ? Value(-v.integer()) : Value(-v.real());
            return literal(std::move(v), begin);
        }
        const Token& t = cur();
        if (t.kind == Tok::Number || t.kind == Tok::String || t.kind == Tok::BlobLiteral) {
            ++at_;
            return literal(t.value, begin);
        }
        if (t.kind == Tok::Identifier) {
            if (!t.quoted) {
                if (t.isKeyword("NULL")) {
                    ++at_;
                    return literal(Value(), begin);
                }
                if (t.isKeyword("TRUE") || t.isKeyword("FALSE")) {
                    ++at_;
                    return literal(Value(std::int64_t(t.isKeyword("TRUE"))), begin);
                }
                if (t.isKeyword("CURRENT_TIME") || t.isKeyword("CURRENT_DATE") ||
                    t.isKeyword("CURRENT_TIMESTAMP"))
                    return primary();
            }
            // A bare identifier default is taken as a string, as SQLite does.
            ++at_;
            return literal(Value(t.text), begin);
        }
        fail();
    }

    ColumnDef columnDef()
    {
        ColumnDef c;
        c.name = name();
        c.typeBegin = prevEnd();
        const std::size_t typeAt = at_;
        c.type = typeName();
        if (at_ != typeAt)
            c.typeBegin = toks_[typeAt].offset;
        c.typeEnd = at_ != typeAt ? prevEnd() : c.typeBegin;
        if (kPostgresql && pgSerial(pgUpper(c.type)))
            c.identity = true;
        for (;;) {
            std::string cname;
            const std::uint32_t itemBegin = cur().offset;  // with its CONSTRAINT name
            if (acceptKeyword("CONSTRAINT"))
                cname = name();
            const auto clause = [&](char kind) { c.clauses.push_back(ColumnDef::Clause{kind, cname, itemBegin, prevEnd()}); };
            if (cur().isKeyword("PRIMARY")) {
                ++at_;
                expectKeyword("KEY");
                c.primaryKey = true;
                if (kMssql && !acceptKeyword("CLUSTERED"))
                    acceptKeyword("NONCLUSTERED");
                if (acceptKeyword("DESC"))
                    c.pkDesc = true;
                else
                    acceptKeyword("ASC");
                c.pkConflict = onConflict();
                if (acceptKeyword("AUTOINCREMENT"))
                    c.autoincrement = true;
                clause('p');
            } else if (cur().isKeyword("NOT") && peek().isKeyword("NULL")) {
                at_ += 2;
                c.notNull = true;
                c.notNullConflict = onConflict();
                c.nullSpans.emplace_back(itemBegin, prevEnd());
            } else if (cur().isKeyword("NULL")) {
                ++at_;
                (void)onConflict();
                c.nullSpans.emplace_back(itemBegin, prevEnd());
            } else if (kMssql && cur().isKeyword("IDENTITY")) {
                ++at_;
                if (cur().isPunct("("))
                    skipParenthesized();
                c.identity = true;
            } else if (acceptKeyword("UNIQUE")) {
                c.unique = true;
                if (kMssql && !acceptKeyword("CLUSTERED"))
                    acceptKeyword("NONCLUSTERED");
                c.uniqueConflict = onConflict();
                clause('u');
            } else if (acceptKeyword("CHECK")) {
                expectPunct("(");
                CheckDef ck;
                ck.name = cname;
                ck.expr = expr();
                expectPunct(")");
                c.checks.push_back(std::move(ck));
                clause('c');
            } else if (cur().isKeyword("DEFAULT")) {
                c.defaultBegin = itemBegin;
                ++at_;
                c.defaultExpr = defaultValue();
                c.defaultEnd = prevEnd();
            } else if (acceptKeyword("COLLATE")) {
                c.collation = name();
                while (typed_ && acceptPunct("."))
                    c.collation += "." + name();
            } else if (cur().isKeyword("REFERENCES")) {
                ForeignKeyDef fk;
                fk.columns.push_back(c.name);
                foreignKeyClause(fk);
                c.references.push_back(std::move(fk));
                clause('f');
            } else if (kPostgresql && cur().isKeyword("GENERATED") &&
                       ((peek().isKeyword("ALWAYS") && peek(2).isKeyword("AS") && peek(3).isKeyword("IDENTITY")) ||
                        (peek().isKeyword("BY") && peek(2).isKeyword("DEFAULT")))) {
                // GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY [(options)]
                ++at_;
                if (!acceptKeyword("ALWAYS")) {
                    expectKeyword("BY");
                    expectKeyword("DEFAULT");
                }
                expectKeyword("AS");
                expectKeyword("IDENTITY");
                if (cur().isPunct("("))
                    skipParenthesized();
                c.identity = true;
            } else if (cur().isKeyword("GENERATED") || cur().isKeyword("AS")) {
                if (acceptKeyword("GENERATED"))
                    expectKeyword("ALWAYS");
                expectKeyword("AS");
                expectPunct("(");
                c.generated = expr();
                expectPunct(")");
                if (acceptKeyword("STORED"))
                    c.stored = true;
                else
                    acceptKeyword("VIRTUAL");
            } else {
                if (!cname.empty())
                    fail();
                break;
            }
        }
        c.end = prevEnd();
        return c;
    }

    /// A table constraint of CREATE TABLE, or of ALTER TABLE ... ADD (PostgreSQL), with its span.
    TableConstraint tableConstraint()
    {
        const std::uint32_t begin = cur().offset;
        TableConstraint tc;
        if (acceptKeyword("CONSTRAINT"))
            tc.name = name();
        if (cur().isKeyword("PRIMARY")) {
            ++at_;
            expectKeyword("KEY");
            tc.kind = TableConstraint::Kind::PrimaryKey;
            if (kMssql && !acceptKeyword("CLUSTERED"))
                acceptKeyword("NONCLUSTERED");
            tc.columns = indexedColumns();
            if (acceptKeyword("AUTOINCREMENT"))
                tc.autoincrement = true;
            tc.conflict = onConflict();
        } else if (acceptKeyword("UNIQUE")) {
            tc.kind = TableConstraint::Kind::Unique;
            if (kMssql && !acceptKeyword("CLUSTERED"))
                acceptKeyword("NONCLUSTERED");
            tc.columns = indexedColumns();
            tc.conflict = onConflict();
        } else if (acceptKeyword("CHECK")) {
            tc.kind = TableConstraint::Kind::Check;
            expectPunct("(");
            tc.check = expr();
            expectPunct(")");
            (void)onConflict();
        } else if (acceptKeyword("FOREIGN")) {
            expectKeyword("KEY");
            tc.kind = TableConstraint::Kind::ForeignKey;
            expectPunct("(");
            do
                tc.fk.columns.push_back(name());
            while (acceptPunct(","));
            expectPunct(")");
            foreignKeyClause(tc.fk);
        } else {
            fail();
        }
        tc.begin = begin;
        tc.end = prevEnd();
        return tc;
    }

    CreateTableStmt createTable(bool temp)
    {
        CreateTableStmt s;
        s.temp = temp;
        s.ifNotExists = acceptIfNotExists();
        qualifiedName(s.schema, s.name, &s.nameBegin);
        if (kMssql && s.name[0] == '#')
            s.temp = true;
        if (acceptKeyword("AS")) {
            s.asSelect = std::make_unique<SelectStmt>(selectStatement());
            if (typed_)
                s.noData = withNoData();
            return s;
        }
        expectPunct("(");
        bool constraints = false;
        for (;;) {
            if (kPostgresql && (cur().isKeyword("LIKE") || cur().isKeyword("EXCLUDE")))
                throw Error(ErrorCode::Unsupported, pgUpper(cur().text) + " in CREATE TABLE is not supported");
            if (!constraints && (cur().isKeyword("CONSTRAINT") || cur().isKeyword("PRIMARY") ||
                                 cur().isKeyword("UNIQUE") || cur().isKeyword("CHECK") ||
                                 cur().isKeyword("FOREIGN")))
                constraints = true;
            // PostgreSQL takes a column after a table constraint; ALTER TABLE ... ADD COLUMN puts one there.
            if (!constraints || (kPostgresql && !(cur().isKeyword("CONSTRAINT") || cur().isKeyword("PRIMARY") ||
                                                  cur().isKeyword("UNIQUE") || cur().isKeyword("CHECK") ||
                                                  cur().isKeyword("FOREIGN")))) {
                s.columns.push_back(columnDef());
            } else {
                s.constraints.push_back(tableConstraint());
            }
            if (acceptPunct(","))
                continue;
            if (acceptPunct(")"))
                break;
            // SQLite tolerates table constraints without separating commas.
            if (constraints && (cur().isKeyword("CONSTRAINT") || cur().isKeyword("PRIMARY") ||
                                cur().isKeyword("UNIQUE") || cur().isKeyword("CHECK") ||
                                cur().isKeyword("FOREIGN")))
                continue;
            fail();
        }
        for (;;) {
            if (acceptKeyword("WITHOUT")) {
                if (!cur().isKeyword("ROWID"))
                    failWith("unknown table option: " + cur().text);
                ++at_;
                s.withoutRowid = true;
            } else if (acceptKeyword("STRICT")) {
                s.strict = true;
            } else {
                break;
            }
            if (!acceptPunct(","))
                break;
        }
        if (typed_ && acceptKeyword("AS")) {  // CREATE TABLE t(a, b) AS query
            s.asSelect = std::make_unique<SelectStmt>(selectStatement());
            s.noData = withNoData();
            return s;
        }
        if (kPostgresql) {
            // WITH (options), TABLESPACE t, ON COMMIT ...: how PostgreSQL stores the table. The text that the catalog
            // keeps ends before them, so ALTER TABLE can add a column at its closing parenthesis.
            const std::uint32_t closed = prevEnd();
            for (;;) {
                if (cur().isKeyword("WITH") && peek().isPunct("(")) {
                    ++at_;
                    skipParenthesized();
                } else if (acceptKeyword("TABLESPACE")) {
                    (void)name();
                } else if (cur().isKeyword("ON") && peek().isKeyword("COMMIT")) {
                    at_ += 2;
                    if (acceptKeyword("DELETE") || acceptKeyword("PRESERVE"))
                        expectKeyword("ROWS");
                    else
                        expectKeyword("DROP");
                } else if (cur().isKeyword("INHERITS") || cur().isKeyword("PARTITION")) {
                    throw Error(ErrorCode::Unsupported, pgUpper(cur().text) + " is not supported");
                } else {
                    break;
                }
            }
            if (prevEnd() != closed)
                pgStoredEnd_ = closed;
        }
        if (kMssql || kPostgresql) {
            // An IDENTITY column is the integer key of its row: the engine gives the next number.
            for (ColumnDef& c : s.columns) {
                if (!c.identity)
                    continue;
                c.type = "INTEGER";
                if (c.primaryKey) {
                    c.autoincrement = true;
                    continue;
                }
                bool keyed = false;
                for (TableConstraint& tc : s.constraints) {
                    if (tc.kind == TableConstraint::Kind::PrimaryKey && tc.columns.size() == 1 && tc.columns[0].expr &&
                        tc.columns[0].expr->kind == ExprKind::Column && equalsNoCase(tc.columns[0].expr->name, c.name)) {
                        tc.autoincrement = true;
                        keyed = true;
                    }
                }
                if (!keyed)
                    throw Error(ErrorCode::Unsupported, kPostgresql ? "a SERIAL or IDENTITY column must be the primary key of its table"
                                                                    : "an IDENTITY column must be the primary key of its table");
            }
            // ON [PRIMARY], WITH (...): where and how SQL Server stores the table.
            for (; kMssql;) {
                if (cur().isKeyword("ON") && peek().kind == Tok::Identifier) {
                    at_ += 2;
                } else if (cur().isKeyword("WITH") && peek().isPunct("(")) {
                    ++at_;
                    skipParenthesized();
                } else {
                    break;
                }
            }
        }
        return s;
    }

    CreateViewStmt createView(bool temp)
    {
        CreateViewStmt s;
        s.temp = temp;
        s.ifNotExists = acceptIfNotExists();
        qualifiedName(s.schema, s.name, &s.nameBegin);
        if (acceptPunct("(")) {
            do
                s.columns.push_back(name());
            while (acceptPunct(","));
            expectPunct(")");
        }
        expectKeyword("AS");
        s.select = std::make_unique<SelectStmt>(selectStatement());
        return s;
    }

    CreateTriggerStmt createTrigger(bool temp)
    {
        CreateTriggerStmt s;
        s.temp = temp;
        s.ifNotExists = acceptIfNotExists();
        qualifiedName(s.schema, s.name, &s.nameBegin);
        if (kMssql && cur().isKeyword("ON"))
            return scriptTrigger(std::move(s));
        if (acceptKeyword("BEFORE")) {
            s.time = TriggerTime::Before;
        } else if (acceptKeyword("AFTER")) {
            s.time = TriggerTime::After;
        } else if (acceptKeyword("INSTEAD")) {
            expectKeyword("OF");
            s.time = TriggerTime::InsteadOf;
        }
        if (acceptKeyword("DELETE")) {
            s.event = TriggerEvent::Delete;
        } else if (acceptKeyword("INSERT")) {
            s.event = TriggerEvent::Insert;
        } else {
            expectKeyword("UPDATE");
            s.event = TriggerEvent::Update;
            if (acceptKeyword("OF")) {
                do
                    s.updateOf.push_back(name());
                while (acceptPunct(","));
            }
        }
        expectKeyword("ON");
        std::string schema;
        qualifiedName(schema, s.table);
        if (acceptKeyword("FOR")) {
            expectKeyword("EACH");
            expectKeyword("ROW");
        }
        if (acceptKeyword("WHEN"))
            s.when = expr();
        expectKeyword("BEGIN");
        do {
            auto node = std::make_unique<StatementNode>();
            node->begin = cur().offset;
            if (cur().isKeyword("WITH")) {
                auto with = withClause();
                if (cur().isKeyword("INSERT") || cur().isKeyword("REPLACE"))
                    node->body = insert(std::move(with));
                else if (cur().isKeyword("UPDATE"))
                    node->body = update(std::move(with));
                else if (cur().isKeyword("DELETE"))
                    node->body = remove(std::move(with));
                else
                    node->body = selectAfterWith(std::move(with));
            } else if (cur().isKeyword("INSERT") || cur().isKeyword("REPLACE")) {
                node->body = insert(nullptr);
            } else if (cur().isKeyword("UPDATE")) {
                node->body = update(nullptr);
            } else if (cur().isKeyword("DELETE")) {
                node->body = remove(nullptr);
            } else if (cur().isKeyword("SELECT") || cur().isKeyword("VALUES")) {
                node->body = selectStatement();
            } else {
                fail();
            }
            node->end = prevEnd();
            s.body.push_back(std::move(node));
            expectPunct(";");
        } while (!cur().isKeyword("END"));
        expectKeyword("END");
        return s;
    }

    DropStmt drop()
    {
        expectKeyword("DROP");
        DropStmt s;
        if (acceptKeyword("TABLE"))
            s.kind = DropStmt::Kind::Table;
        else if (acceptKeyword("INDEX"))
            s.kind = DropStmt::Kind::Index;
        else if (acceptKeyword("VIEW"))
            s.kind = DropStmt::Kind::View;
        else if (kMssql && (acceptKeyword("PROCEDURE") || acceptKeyword("PROC")))
            s.kind = DropStmt::Kind::Procedure;
        else if ((kMssql || kPostgresql) && acceptKeyword("FUNCTION"))
            s.kind = DropStmt::Kind::Function;
        else if (kPostgresql && acceptKeyword("PROCEDURE"))
            s.kind = DropStmt::Kind::Procedure;
        else {
            expectKeyword("TRIGGER");
            s.kind = DropStmt::Kind::Trigger;
        }
        s.ifExists = acceptIfExists();
        qualifiedName(s.schema, s.name);
        return s;
    }

    AlterTableStmt alter()
    {
        expectKeyword("ALTER");
        expectKeyword("TABLE");
        AlterTableStmt s;
        qualifiedName(s.schema, s.table);
        if (acceptKeyword("RENAME")) {
            if (acceptKeyword("TO")) {
                s.action = AlterTableStmt::Action::RenameTable;
                s.newName = name();
                return s;
            }
            acceptKeyword("COLUMN");
            s.action = AlterTableStmt::Action::RenameColumn;
            s.column = name();
            expectKeyword("TO");
            s.newName = name();
            return s;
        }
        if (acceptKeyword("ADD")) {
            acceptKeyword("COLUMN");
            s.action = AlterTableStmt::Action::AddColumn;
            s.defBegin = cur().offset;
            s.def = std::make_unique<ColumnDef>(columnDef());
            s.defEnd = prevEnd();
            return s;
        }
        expectKeyword("DROP");
        acceptKeyword("COLUMN");
        s.action = AlterTableStmt::Action::DropColumn;
        s.column = name();
        return s;
    }

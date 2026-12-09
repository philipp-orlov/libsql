// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Included in database.cpp: how a Transact-SQL batch runs (SQL_DIALECT=mssql).
//
// The parser gives a batch as a flat list of statements, some with a step (ScriptStep): a jump, an assignment,
// a call. The variables of the batch are its parameter slots. A stored procedure or a function is a batch of its
// own, made from the text in the catalog, with slots of its own.

struct ScriptEnv
{
    std::shared_ptr<DatabaseImpl> dbp;
    /// A transaction that the batch cannot end: a Transaction of the caller's, or the transaction of the statement
    /// that calls a function.
    TxnImpl* fixed = nullptr;
    bool function = false;
    /// The batch can write (Batch::mayWrite): a transaction that starts in it starts as a writer.
    bool mayWrite = false;
    /// The transaction of the statements that run outside BEGIN TRANSACTION. It commits at the end of the batch.
    Parked implicit;
    const RowVisitor* each = nullptr;
    Result rows;     ///< the last result set
    bool anyRows = false;
    Result written;  ///< the result of the last statement that gave no result set
    /// INSERT ... EXEC: the result sets go here, not to the caller.
    std::vector<Result>* collect = nullptr;
    int depth = 0;
};

/// What one run of a batch or a routine owns.
struct ScriptFrame
{
    struct Cursor
    {
        Result rows;
        std::int64_t at = -1;  ///< the row of the last FETCH; -1 before the first row, the count after the last
        bool open = false;
    };
    std::unordered_map<std::size_t, Cursor> cursors;  ///< by the statement of DECLARE CURSOR
    std::vector<std::size_t> tableVars;               ///< the DECLARE @t TABLE steps that ran
    std::vector<std::string> temps;                   ///< the temporary tables a routine made: dropped at its end
    std::vector<std::vector<std::vector<Value>>> mem; ///< the table variables of a function
};

struct ScriptReturn
{
    bool returned = false;
    Value value;
    std::vector<std::vector<Value>> rows;  ///< the table of a table-valued function
};

void runScript(ScriptEnv& env, Batch& b, std::vector<Value>& vars, ScriptReturn& ret);

TxnImpl& scriptTxn(ScriptEnv& env)
{
    DatabaseImpl& db = *env.dbp;
    if (env.fixed)
        return *env.fixed;
    TxnImpl* t = db.sqlTxn.get();
    if (!t) {
        if (!env.implicit.t)
            env.implicit.t = newTxn(env.dbp, db.readOnly);
        t = env.implicit.t.get();
    }
    if (env.mayWrite)
        startAsWriter(*t);
    return *t;
}

void scriptTransaction(ScriptEnv& env, const TransactionStmt& st)
{
    DatabaseImpl& db = *env.dbp;
    ConnectionState::Tsql& ts = db.conn.tsql;
    bool done = false;
    if (!ts.triggers.empty() && (st.kind == TransactionStmt::Kind::Rollback || st.kind == TransactionStmt::Kind::RollbackTo)) {
        // The statement of the trigger is still running: the transaction ends when the error gets out.
        static_cast<TxnImpl*>(ts.txn)->doomed = true;
        ts.thrown = {3609, 16, 1, "The transaction ended in the trigger. The batch has been aborted.", {}};
        ts.thrownSet = true;
        throw Error(ErrorCode::Runtime, ts.thrown.message);
    }
    if (env.fixed) {
        if (env.function)
            throw Error(ErrorCode::Runtime, "a function cannot control a transaction");
        if (st.kind == TransactionStmt::Kind::Begin || st.kind == TransactionStmt::Kind::Commit ||
            st.kind == TransactionStmt::Kind::Rollback)
            throw Error(ErrorCode::BadTransaction, "use Transaction::commit() or rollback()");
        savepointControl(*env.fixed, st, done);
        return;
    }
    const auto end = [&] {
        park(std::move(db.sqlTxn));
        ts.tranCount = 0;
    };
    if (kPostgresql) {
        // BEGIN in a transaction, and COMMIT or ROLLBACK with none, only warn in PostgreSQL; transactions do not nest.
        if (st.kind == TransactionStmt::Kind::Begin && db.sqlTxn)
            return;
        if ((st.kind == TransactionStmt::Kind::Commit || st.kind == TransactionStmt::Kind::Rollback) && !db.sqlTxn)
            return;
        if (st.kind == TransactionStmt::Kind::RollbackTo && !db.sqlTxn)
            throw Error(ErrorCode::Runtime, "ROLLBACK TO SAVEPOINT can only be used in transaction blocks");
        ts.tranCount = db.sqlTxn ? 1 : 0;
    }
    switch (st.kind) {
        case TransactionStmt::Kind::Begin: {
            if (db.sqlTxn) {
                ++ts.tranCount;
                return;
            }
            if (env.implicit.t) {
                commit(*env.implicit.t);
                park(std::move(env.implicit.t));
            }
            auto t = newTxn(env.dbp, db.readOnly);
            t->sql = true;
            if (st.mode != 0) {
                if (db.readOnly)
                    throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
                start(*t, true);
            }
            adoptSqlTxn(db, std::move(t));
            ts.tranCount = 1;
            return;
        }
        case TransactionStmt::Kind::Commit:
            if (!db.sqlTxn)
                throw Error(ErrorCode::Runtime, "The COMMIT TRANSACTION request has no corresponding BEGIN TRANSACTION.");
            if (ts.tranCount > 1) {
                --ts.tranCount;
                return;
            }
            if (db.running)
                throw Error(ErrorCode::Busy, "cannot commit transaction - SQL statements in progress");
            commit(*db.sqlTxn);
            end();
            return;
        case TransactionStmt::Kind::Rollback:
            if (!db.sqlTxn)
                throw Error(ErrorCode::Runtime, "The ROLLBACK TRANSACTION request has no corresponding BEGIN TRANSACTION.");
            if (db.running)
                throw Error(ErrorCode::Busy, "cannot rollback transaction - SQL statements in progress");
            end();
            return;
        case TransactionStmt::Kind::RollbackTo:
            if (!db.sqlTxn)
                throw Error(ErrorCode::Runtime, "The ROLLBACK TRANSACTION request has no corresponding BEGIN TRANSACTION.");
            try {
                savepointControl(*db.sqlTxn, st, done);
            } catch (const Error&) {
                // No savepoint has the name: it is the name of the transaction.
                end();
                return;
            }
            if (done)
                end();
            return;
        case TransactionStmt::Kind::Savepoint:
            // With no transaction, the savepoint starts one, as in SQLite.
            if (!db.sqlTxn) {
                if (env.implicit.t) {
                    commit(*env.implicit.t);
                    park(std::move(env.implicit.t));
                }
                auto t = newTxn(env.dbp, db.readOnly);
                t->sql = true;
                t->bySavepoint = true;
                adoptSqlTxn(db, std::move(t));
                ts.tranCount = 1;
            }
            savepointControl(*db.sqlTxn, st, done);
            return;
        default:
            if (!db.sqlTxn)
                throw Error(ErrorCode::Runtime, "no such savepoint: " + st.name);
            if (db.running)
                throw Error(ErrorCode::Busy, "cannot release savepoint - SQL statements in progress");
            savepointControl(*db.sqlTxn, st, done);
            if (done)
                end();
            return;
    }
}

/// Runs statement k. The rows of a step's hidden SELECT do not go to the caller's row function.
Result scriptStatement(ScriptEnv& env, Batch& b, std::size_t k, const std::vector<Value>& vars, bool visible)
{
    DatabaseImpl& db = *env.dbp;
    const StatementMeta& m = b.meta[k];
    if (m.control) {
        scriptTransaction(env, *b.controls[k]);
        return Result();
    }
    if (m.connection)
        throw Error(ErrorCode::Unsupported, "ATTACH, DETACH and VACUUM run only as a batch of their own");
    const RowVisitor* each = visible ? env.each : nullptr;
    if (env.fixed) {
        if (env.function && (m.mutating || m.writesPragma))
            throw Error(ErrorCode::Runtime, "a function cannot change the database");
        return runOne(b, k, *env.fixed, vars, !env.function, each);
    }
    TxnImpl& t = scriptTxn(env);
    try {
        return runOne(b, k, t, vars, true, each);
    } catch (...) {
        if (t.doomed) {
            if (&t == db.sqlTxn.get()) {
                park(std::move(db.sqlTxn));
                db.conn.tsql.tranCount = 0;
            } else {
                park(std::move(env.implicit.t));
            }
        }
        throw;
    }
}

/// The session of the transaction that the batch runs in now, for a look at the catalog.
Session& scriptSession(ScriptEnv& env)
{
    TxnImpl& t = scriptTxn(env);
    ensureStarted(t, false);
    refreshSession(t);
    return t.session;
}

std::shared_ptr<CompiledRoutine> compiledRoutine(ScriptEnv& env, Session& s, std::string_view name, bool function)
{
    DatabaseImpl& db = *env.dbp;
    const Routine* r = s.stores.empty() || !s.stores[0].catalog ? nullptr : s.catalog(0).findRoutine(name);
    if (!r || r->function != function)
        return nullptr;
    const std::string key = toLower(name);
    std::shared_ptr<CompiledRoutine>& slot = db.routines[key];
    if (slot && slot->id == r->id)
        return slot;
    auto c = std::make_shared<CompiledRoutine>();
    c->id = r->id;
    c->name = r->name;
    c->def = parseRoutine(r->sql);
    c->body = c->def.pg ? c->def.bodyText : r->sql.substr(c->def.bodyBegin, c->def.bodyEnd - c->def.bodyBegin);
    auto first = std::make_unique<Batch>(c->body, db.options.arenaBlock, &c->def.body);
    c->mayWrite = first->mayWrite || first->calls;
    for (const RoutineParam& p : c->def.params) {
        int at = -1;
        for (std::size_t i = 0; i < first->parameterNames.size(); ++i)
            if (equalsNoCase(first->parameterNames[i], p.name))
                at = int(i);
        c->slots.push_back(at);
        Value v;
        if (p.hasDefault) {
            ExprPtr e = parseExpression(p.defaultSql);
            v = evalConstant(db, *e, {});
        }
        c->defaults.push_back(std::move(v));
    }
    c->idle.push_back(std::move(first));
    slot = c;
    return c;
}

constexpr int kMaxRoutineDepth = 32;

/// A body of the routine for one call; it goes back when the call ends.
struct BodyLease
{
    std::shared_ptr<CompiledRoutine> routine;
    std::unique_ptr<Batch> body;
    BodyLease(std::shared_ptr<CompiledRoutine> r, std::size_t arenaBlock) : routine(std::move(r))
    {
        if (routine->idle.empty()) {
            body = std::make_unique<Batch>(routine->body, arenaBlock, &routine->def.body);
        } else {
            body = std::move(routine->idle.back());
            routine->idle.pop_back();
        }
    }
    ~BodyLease()
    {
        if (routine->idle.size() < std::size_t(kMaxRoutineDepth))
            routine->idle.push_back(std::move(body));
    }
};

struct Nested
{
    ScriptEnv& env;
    ConnectionState::Tsql& ts;
    Nested(ScriptEnv& e, ConnectionState::Tsql& t) : env(e), ts(t)
    {
        if (env.depth >= kMaxRoutineDepth)
            throw Error(ErrorCode::Runtime, "Maximum stored procedure, function, trigger, or view nesting level exceeded "
                                            "(limit " + std::to_string(kMaxRoutineDepth) + ").");
        ++env.depth;
        ++ts.nestLevel;
    }
    ~Nested()
    {
        --env.depth;
        --ts.nestLevel;
    }
};

/// A value given to a parameter of the type: a text that is a number becomes the number, as a column does it.
void bindAs(Value& v, const std::string& type)
{
    if (!v.isNull())
        applyAffinity(v, affinityOfTypeName(type));
}

void execProcedure(ScriptEnv& env, const ScriptStep& step, const Row* args, std::vector<Value>& vars)
{
    DatabaseImpl& db = *env.dbp;
    std::shared_ptr<CompiledRoutine> r = compiledRoutine(env, scriptSession(env), step.name, false);
    if (!r)
        throw Error(ErrorCode::Runtime, kPostgresql ? "procedure " + step.name + " does not exist"
                                                    : "Could not find stored procedure '" + step.name + "'.");
    const std::vector<RoutineParam>& params = r->def.params;
    std::vector<int> argOf(params.size(), -1), paramOf(step.names.size(), -1);
    std::size_t positional = 0;
    for (std::size_t i = 0; i < step.names.size(); ++i) {
        std::size_t p = params.size();
        if (step.names[i].empty()) {
            p = positional++;
        } else {
            for (std::size_t k = 0; k < params.size(); ++k)
                if (equalsNoCase(params[k].name, step.names[i]))
                    p = k;
        }
        if (p >= params.size())
            throw Error(ErrorCode::Runtime, step.names[i].empty()
                                                ? "Procedure or function " + r->name + " has too many arguments specified."
                                                : step.names[i] + " is not a parameter for procedure " + r->name + ".");
        if (step.slots[i] != ScriptStep::kNoSlot && !params[p].output)
            throw Error(ErrorCode::Runtime, "The formal parameter \"" + params[p].name +
                                                "\" was not declared as an OUTPUT parameter, but the actual parameter "
                                                "passed in requested output.");
        argOf[p] = int(i);
        paramOf[i] = int(p);
    }
    BodyLease lease(r, db.options.arenaBlock);
    std::vector<Value> local(lease.body->parameters);
    for (std::size_t p = 0; p < params.size(); ++p) {
        Value v;
        if (argOf[p] >= 0)
            v = args->at(std::size_t(argOf[p]));
        else if (params[p].hasDefault)
            v = r->defaults[p];
        else if (kPostgresql)
            throw Error(ErrorCode::Runtime, "procedure " + r->name + " is called with too few arguments");
        else
            throw Error(ErrorCode::Runtime, "Procedure or function '" + r->name + "' expects parameter '" + params[p].name +
                                                "', which was not supplied.");
        bindAs(v, params[p].type);
        if (r->slots[p] >= 0)
            local[std::size_t(r->slots[p])] = std::move(v);
    }
    ScriptReturn ret;
    {
        const Nested nested(env, db.conn.tsql);
        runScript(env, *lease.body, local, ret);
    }
    for (std::size_t i = 0; i < step.slots.size(); ++i) {
        if (step.slots[i] == ScriptStep::kNoSlot)
            continue;
        const int slot = r->slots[std::size_t(paramOf[i])];
        if (slot >= 0)
            vars[step.slots[i]] = local[std::size_t(slot)];
    }
    if (step.resultSlot != ScriptStep::kNoSlot)
        vars[step.resultSlot] = ret.returned && !ret.value.isNull() ? ret.value : Value(std::int64_t(0));
}

/// EXEC (text), and sp_executesql text, declarations, arguments: the text runs as a batch with variables of its own.
void execText(ScriptEnv& env, const ScriptStep& step, const Row* args, std::vector<Value>& vars)
{
    DatabaseImpl& db = *env.dbp;
    if (!args || args->at(0).isNull())
        return;
    const std::string text = args->at(0).toText();
    const auto batch = std::make_shared<Batch>(text, db.options.arenaBlock);
    std::vector<Value> local(batch->parameters);
    // The names of sp_executesql's declarations, in order, for the arguments given by position.
    std::vector<std::string> declared;
    if (step.names.size() > 1 && !args->at(1).isNull()) {
        const std::string decl = args->at(1).toText();
        for (std::size_t i = 0; i < decl.size(); ++i) {
            if (decl[i] != '@')
                continue;
            std::size_t end = i + 1;
            while (end < decl.size() && (std::isalnum(static_cast<unsigned char>(decl[end])) || decl[end] == '_'))
                ++end;
            declared.push_back(decl.substr(i, end - i));
            i = decl.find(',', end);
            if (i == std::string::npos)
                break;
        }
    }
    std::vector<int> slotOf(step.names.size(), -1);
    for (std::size_t i = 2; i < step.names.size(); ++i) {
        const std::string& name = !step.names[i].empty() ? step.names[i]
                                  : i - 2 < declared.size() ? declared[i - 2]
                                                            : step.names[i];
        for (std::size_t k = 0; k < batch->parameterNames.size(); ++k)
            if (equalsNoCase(batch->parameterNames[k], name))
                slotOf[i] = int(k);
        if (slotOf[i] >= 0)
            local[std::size_t(slotOf[i])] = args->at(i);
    }
    ScriptReturn ret;
    {
        const Nested nested(env, db.conn.tsql);
        runScript(env, *batch, local, ret);
    }
    for (std::size_t i = 2; i < step.slots.size(); ++i)
        if (step.slots[i] != ScriptStep::kNoSlot && slotOf[i] >= 0)
            vars[step.slots[i]] = local[std::size_t(slotOf[i])];
}

/// The Transact-SQL number, severity and state of an error.
ConnectionState::TsqlError scriptError(ConnectionState::Tsql& ts, const Error& e)
{
    ConnectionState::TsqlError info;
    if (ts.thrownSet && ts.thrown.message == e.what()) {
        info = ts.thrown;
        ts.thrownSet = false;
        return info;
    }
    ts.thrownSet = false;
    info.message = e.what();
    info.severity = 16;
    info.state = 1;
    switch (e.code()) {
        case ErrorCode::ConstraintViolation:
            info.number = e.constraint() == Constraint::NotNull ? 515
                          : e.constraint() == Constraint::PrimaryKey || e.constraint() == Constraint::Unique ? 2627
                                                                                                           : 547;
            break;
        case ErrorCode::NoSuchTable: info.number = 208; break;
        case ErrorCode::NoSuchColumn: info.number = 207; break;
        case ErrorCode::SyntaxError: info.number = 102; break;
        case ErrorCode::TypeMismatch: info.number = 245; break;
        default: info.number = info.message.rfind("Divide by zero", 0) == 0 ? 8134 : 50000; break;
    }
    if (kPostgresql)
        info.sqlstate = pgSqlState(e);
    return info;
}

[[noreturn]] void scriptThrow(ConnectionState::Tsql& ts, ConnectionState::TsqlError info)
{
    ts.thrown = std::move(info);
    ts.thrownSet = true;
    throw Error(ErrorCode::Runtime, ts.thrown.message);
}

/// RAISERROR's message: %d, %i, %s and %% of printf, with the arguments from column 3 on.
std::string raiserrorText(const Row& row, std::size_t columns)
{
    const std::string format = row.at(0).isNull() ? std::string() : row.at(0).toText();
    std::string out;
    std::size_t arg = 3;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%' || i + 1 >= format.size()) {
            out += format[i];
            continue;
        }
        const char c = format[++i];
        if (c == '%')
            out += '%';
        else if ((c == 'd' || c == 'i' || c == 's' || c == 'u') && arg < columns)
            out += row.at(arg).isNull() ? std::string("(null)") : row.at(arg).toText(), ++arg;
        else
            out += '%', out += c;
    }
    return out;
}

/// Runs statements that the runner wrote. The cache of the connection keeps them.
Result runHidden(ScriptEnv& env, const std::string& sql, const std::vector<Value>& params = {})
{
    const auto batch = env.dbp->cache.get(sql);
    std::vector<Value> vars(params);
    vars.resize(batch->parameters);
    Result r;
    for (std::size_t k = 0; k < batch->meta.size(); ++k)
        r = scriptStatement(env, *batch, k, vars, false);
    return r;
}

/// Puts the rows into the table of `head` ("INSERT INTO table (columns)").
void insertRows(ScriptEnv& env, const std::string& head, const Result& rows)
{
    const std::size_t n = rows.columns().size();
    if (n == 0 || rows.empty())
        return;
    std::string sql = head + " VALUES (";
    for (std::size_t i = 0; i < n; ++i)
        sql += i ? ", ?" : "?";
    sql += ")";
    const auto batch = env.dbp->cache.get(sql);
    std::vector<Value> vars(batch->parameters);
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (std::size_t i = 0; i < n && i < vars.size(); ++i)
            vars[i] = rows.at(r).at(i);
        scriptStatement(env, *batch, 0, vars, false);
    }
}

void runFrame(ScriptEnv& env, Batch& b, std::vector<Value>& vars, ScriptReturn& ret, ScriptFrame& frame);
void runScript(ScriptEnv& env, Batch& b, std::vector<Value>& vars, ScriptReturn& ret);

[[noreturn]] void pgRaise(ConnectionState::Tsql& ts, std::string message, const char* sqlstate)
{
    ConnectionState::TsqlError info;
    info.number = 50000;
    info.severity = 16;
    info.state = 1;
    info.message = std::move(message);
    info.sqlstate = sqlstate;
    scriptThrow(ts, std::move(info));
}

/// PostgreSQL: row `k` of `rows` goes to the targets of the step: by name (a record), or by position.
void pgTake(const ScriptStep& step, const Result& rows, std::size_t k, std::vector<Value>& vars)
{
    const Row& row = rows.at(k);
    const std::size_t columns = rows.columns().size();
    if (!step.names.empty()) {
        for (std::size_t i = 0; i < step.names.size() && i < step.slots.size(); ++i) {
            if (step.names[i] == "\x01")
                continue;
            std::size_t c = 0;
            while (c < columns && !equalsNoCase(rows.columns()[c], step.names[i]))
                ++c;
            if (c == columns)
                throw Error(ErrorCode::Runtime, "record has no field \"" + step.names[i] + "\"");
            vars[step.slots[i]] = row.at(c);
            vars[step.slots[i]].own();
        }
        return;
    }
    for (std::size_t i = 0; i < step.slots.size(); ++i) {
        vars[step.slots[i]] = i < columns ? row.at(i) : Value();
        vars[step.slots[i]].own();
    }
}

/// PostgreSQL's assignment: `end` 0 is `:=` (the value of the one row); 1 is SELECT INTO (the first row, or NULL
/// with none); 2 is SELECT INTO STRICT (exactly one row).
void pgAssign(ConnectionState::Tsql& ts, const ScriptStep& step, const Result& r, std::vector<Value>& vars)
{
    if (step.end == 0) {
        if (r.size() > 1)
            pgRaise(ts, "query returned more than one row", "21000");
        if (r.empty()) {
            for (const std::uint32_t slot : step.slots)
                vars[slot] = Value();
            return;
        }
        pgTake(step, r, 0, vars);
        return;
    }
    if (step.end == 2 && r.empty())
        pgRaise(ts, "query returned no rows", "P0002");
    if (step.end == 2 && r.size() > 1)
        pgRaise(ts, "query returned more than one row", "P0003");
    ts.rowCount = std::int64_t(r.columns().empty() ? r.changes() : r.size());
    if (r.empty()) {
        for (const std::uint32_t slot : step.slots)
            vars[slot] = Value();
        return;
    }
    pgTake(step, r, 0, vars);
}

/// EXECUTE text [INTO targets] [USING values]: the result sets are not the batch's; the first row of the last one
/// goes to the targets.
void pgExecute(ScriptEnv& env, const ScriptStep& step, const Row* args, std::vector<Value>& vars)
{
    ConnectionState::Tsql& ts = env.dbp->conn.tsql;
    if (!args || args->at(0).isNull())
        throw Error(ErrorCode::Runtime, "query string argument of EXECUTE is null");
    std::vector<Result> sets;
    {
        struct Capture
        {
            ScriptEnv& env;
            std::vector<Result>* collect;
            Result written;
            ~Capture()
            {
                env.collect = collect;
                env.written = std::move(written);
            }
        } capture{env, env.collect, std::move(env.written)};
        env.collect = &sets;
        env.written = Result();
        execText(env, step, args, vars);
        ts.rowCount = sets.empty() ? std::int64_t(env.written.changes()) : std::int64_t(sets.back().size());
    }
    if (step.into.empty())
        return;
    ScriptStep take;
    take.slots = step.into;
    static const Result kNone;
    const Result& last = sets.empty() ? kNone : sets.back();
    if (step.end == 2 && last.size() != 1)
        pgRaise(ts, last.empty() ? "query returned no rows" : "query returned more than one row",
                last.empty() ? "P0002" : "P0003");
    if (last.empty()) {
        for (const std::uint32_t slot : step.into)
            vars[slot] = Value();
        return;
    }
    pgTake(take, last, 0, vars);
}

/// Runs the Transact-SQL triggers of the tables that the statement changed. The rows are in the temporary tables
/// inserted#name and deleted#name of each trigger.
void fireScriptTriggers(DatabaseImpl& db, TxnImpl& t)
{
    ConnectionState::Tsql& ts = db.conn.tsql;
    std::vector<ConnectionState::Tsql::Changed> all = std::move(ts.changed);
    ts.changed.clear();
    // The body runs in the transaction of the statement, as the body of a function does.
    ScriptEnv env;
    env.dbp = std::shared_ptr<DatabaseImpl>(std::shared_ptr<DatabaseImpl>(), &db);
    env.fixed = &t;
    env.depth = ts.nestLevel;
    const std::int64_t rowCount = ts.rowCount;
    for (const auto& ch : all) {
        const std::string key = toLower(ch.trigger);
        // A trigger does not start again while it runs.
        if (std::find(ts.triggers.begin(), ts.triggers.end(), key) != ts.triggers.end())
            continue;
        if (ch.store >= t.session.stores.size() || !t.session.stores[ch.store].catalog)
            continue;
        const Trigger* tr = t.session.catalog(ch.store).findTrigger(ch.trigger);
        const Table* table = tr ? t.session.catalog(ch.store).findTable(tr->table) : nullptr;
        if (!tr || !tr->script || !table || table->columns.size() != ch.width)
            continue;
        std::shared_ptr<CompiledRoutine>& slot = db.routines["trigger " + key];
        if (!slot || slot->id != tr->id) {
            auto c = std::make_shared<CompiledRoutine>();
            c->id = tr->id;
            c->name = tr->name;
            c->def.body.trigger = key;
            c->body = tr->sql.substr(tr->bodyBegin);
            slot = c;
        }
        const std::shared_ptr<CompiledRoutine> compiled = slot;
        std::string columns, marks;
        for (const Column& col : table->columns) {
            columns += (columns.empty() ? "[" : ", [") + col.name + "] " + col.declType;
            marks += marks.empty() ? "?" : ", ?";
        }
        const std::string inserted = "temp.[inserted#" + key + "]", deleted = "temp.[deleted#" + key + "]";
        std::string& made = db.triggerTables[key];
        if (made != columns) {
            runHidden(env, "DROP TABLE IF EXISTS " + inserted + "; DROP TABLE IF EXISTS " + deleted);
            made = columns;
        }
        runHidden(env, "CREATE TABLE IF NOT EXISTS " + inserted + " (" + columns + "); DELETE FROM " + inserted +
                           "; CREATE TABLE IF NOT EXISTS " + deleted + " (" + columns + "); DELETE FROM " + deleted);
        const auto fill = [&](const std::string& target, const std::vector<Value>& values) {
            if (values.empty())
                return;
            const auto batch = db.cache.get("INSERT INTO " + target + " VALUES (" + marks + ")");
            std::vector<Value> vars(batch->parameters);
            for (std::size_t at = 0; at + ch.width <= values.size(); at += ch.width) {
                for (std::size_t i = 0; i < ch.width && i < vars.size(); ++i)
                    vars[i] = values[at + i];
                scriptStatement(env, *batch, 0, vars, false);
            }
        };
        fill(inserted, ch.inserted);
        fill(deleted, ch.deleted);
        ts.triggers.push_back(key);
        ts.updated.emplace_back();
        struct Done
        {
            ConnectionState::Tsql& ts;
            ~Done()
            {
                ts.triggers.pop_back();
                ts.updated.pop_back();
            }
        } done{ts};
        for (std::size_t i = 0; i < table->columns.size(); ++i)
            if (ch.allColumns || std::find(ch.columns.begin(), ch.columns.end(), int(i)) != ch.columns.end())
                ts.updated.back().push_back(toLower(table->columns[i].name));
        BodyLease lease(compiled, db.options.arenaBlock);
        std::vector<Value> local(lease.body->parameters);
        ScriptReturn ret;
        const Nested nested(env, ts);
        ts.rowCount = rowCount;
        const auto raised = [&] {
            // An error that RAISERROR left for the end of the batch ends the trigger and its statement.
            if (!ts.pendingSet || ts.tryDepth > 0)
                return;
            ts.pendingSet = false;
            scriptThrow(ts, std::move(ts.pending));
        };
        try {
            runScript(env, *lease.body, local, ret);
        } catch (const Error&) {
            raised();
            throw;
        }
        raised();
    }
    ts.rowCount = rowCount;
}

void runScript(ScriptEnv& env, Batch& b, std::vector<Value>& vars, ScriptReturn& ret)
{
    ConnectionState::Tsql& ts = env.dbp->conn.tsql;
    ScriptFrame frame;
    struct Live
    {
        ConnectionState::Tsql& ts;
        std::size_t base;
        ~Live() { ts.liveTables.resize(base); }
    } live{ts, ts.liveTables.size()};
    ts.memFrames.push_back({&ret.rows, &frame.mem});
    struct Mem
    {
        ConnectionState::Tsql& ts;
        ~Mem() { ts.memFrames.pop_back(); }
    } mem{ts};
    // A temporary table that a routine made goes at the end of the routine.
    const auto dropTemps = [&] {
        for (const std::string& name : frame.temps)
            runHidden(env, "DROP TABLE IF EXISTS temp.[" + name + "]");
    };
    try {
        runFrame(env, b, vars, ret, frame);
    } catch (...) {
        try {
            dropTemps();
        } catch (const Error&) {
            // The first error is the one to report.
        }
        throw;
    }
    dropTemps();
}

void runFrame(ScriptEnv& env, Batch& b, std::vector<Value>& vars, ScriptReturn& ret, ScriptFrame& frame)
{
    DatabaseImpl& db = *env.dbp;
    ConnectionState::Tsql& ts = db.conn.tsql;
    struct Try
    {
        std::size_t begin, end, handler;
    };
    std::vector<Try> tries;
    // The CATCH blocks of this batch that an error or a RETURN leaves give their errors back.
    struct Handling
    {
        ConnectionState::Tsql& ts;
        std::size_t base;
        ~Handling() { ts.handling.resize(base); }
    } handling{ts, ts.handling.size()};
    struct Tries
    {
        ConnectionState::Tsql& ts;
        int base;
        ~Tries() { ts.tryDepth = base; }
    } outerTries{ts, ts.tryDepth};
    const std::size_t n = b.meta.size();
    for (std::size_t pc = 0; pc < n;) {
        ts.tryDepth = outerTries.base + int(tries.size());
        const ScriptStep* step = b.steps[pc].get();
        std::size_t next = pc + 1;
        try {
            if (!step || step->kind == ScriptStep::Kind::TempTable) {
                Result r = scriptStatement(env, b, pc, vars, !env.collect);
                if (step && env.depth > 0)
                    frame.temps.push_back(step->name);
                if (!b.meta[pc].control) {
                    if (!r.columns().empty()) {
                        ts.rowCount = std::int64_t(r.size());
                        if (env.collect) {
                            env.collect->push_back(std::move(r));
                        } else {
                            env.rows = std::move(r);
                            env.anyRows = true;
                        }
                    } else {
                        ts.rowCount = std::int64_t(r.changes());
                        env.written = std::move(r);
                    }
                }
                ts.lastError = 0;
                pc = next;
                continue;
            }
            Result r;
            if (step->query)
                r = scriptStatement(env, b, pc, vars, false);
            const Row* row = r.empty() ? nullptr : &r.at(r.size() - 1);
            const std::size_t columns = r.columns().size();
            switch (step->kind) {
                case ScriptStep::Kind::Nop:
                    if (kPostgresql && step->query)
                        ts.rowCount = std::int64_t(r.columns().empty() ? r.changes() : r.size());
                    break;
                case ScriptStep::Kind::Assign:
                    if (kPostgresql) {
                        pgAssign(ts, *step, r, vars);
                        break;
                    }
                    // With no row, the variables keep their values.
                    if (row)
                        for (std::size_t i = 0; i < step->slots.size(); ++i)
                            vars[step->slots[i]] = row->at(i);
                    ts.rowCount = std::int64_t(r.size());
                    break;
                case ScriptStep::Kind::Branch:
                    if (!row || !row->at(0).truthy())
                        next = step->target;
                    break;
                case ScriptStep::Kind::Jump: next = step->target; break;
                case ScriptStep::Kind::Return:
                    ret.returned = true;
                    if (row)
                        ret.value = row->at(0);
                    return;
                case ScriptStep::Kind::Print:
                    if (ts.onMessage)
                        ts.onMessage(row && !row->at(0).isNull() ? row->at(0).toText() : std::string());
                    break;
                case ScriptStep::Kind::Throw: {
                    if (!step->query) {
                        if (ts.handling.size() <= handling.base)
                            throw Error(ErrorCode::Runtime, "A THROW statement with no parameters must be inside a CATCH block.");
                        scriptThrow(ts, ts.handling.back());
                    }
                    ConnectionState::TsqlError info;
                    info.number = int(row->at(0).isNull() ? 50000 : row->at(0).toInteger());
                    info.message = row->at(1).isNull() ? std::string() : row->at(1).toText();
                    info.state = int(row->at(2).isNull() ? 1 : row->at(2).toInteger());
                    info.severity = 16;
                    if (columns > 3 && !row->at(3).isNull())
                        info.sqlstate = row->at(3).toText();
                    scriptThrow(ts, std::move(info));
                }
                case ScriptStep::Kind::Raiserror: {
                    ConnectionState::TsqlError info;
                    info.message = raiserrorText(*row, columns);
                    info.severity = columns > 1 && !row->at(1).isNull() ? int(row->at(1).toInteger()) : 16;
                    info.state = columns > 2 && !row->at(2).isNull() ? int(row->at(2).toInteger()) : 1;
                    info.number = 50000;
                    if (info.severity > 10) {
                        if (ts.tryDepth > 0)
                            scriptThrow(ts, std::move(info));
                        // With no TRY block, the batch goes on. The error goes out when the batch ends.
                        ts.lastError = info.number;
                        if (!ts.pendingSet) {
                            ts.pending = std::move(info);
                            ts.pendingSet = true;
                        }
                        break;
                    }
                    if (ts.onMessage)
                        ts.onMessage(info.message);
                    break;
                }
                case ScriptStep::Kind::Exec:
                case ScriptStep::Kind::ExecSql: {
                    const bool text = step->kind == ScriptStep::Kind::ExecSql;
                    if (kPostgresql && text && step->end) {
                        pgExecute(env, *step, row, vars);
                        break;
                    }
                    if (step->text.empty()) {
                        text ? execText(env, *step, row, vars) : execProcedure(env, *step, row, vars);
                        break;
                    }
                    // INSERT ... EXEC: the result sets of the procedure are rows of the table.
                    std::vector<Result> sets;
                    {
                        struct Capture
                        {
                            ScriptEnv& env;
                            std::vector<Result>* collect;
                            ~Capture() { env.collect = collect; }
                        } capture{env, env.collect};
                        env.collect = &sets;
                        text ? execText(env, *step, row, vars) : execProcedure(env, *step, row, vars);
                    }
                    std::int64_t count = 0;
                    for (const Result& set : sets) {
                        insertRows(env, step->text, set);
                        count += std::int64_t(set.size());
                    }
                    ts.rowCount = count;
                    break;
                }
                case ScriptStep::Kind::TempTable: break;  // handled above
                case ScriptStep::Kind::TableVar:
                    // In a loop, the declaration runs one time.
                    if (std::find(frame.tableVars.begin(), frame.tableVars.end(), pc) != frame.tableVars.end())
                        break;
                    if (std::find(ts.liveTables.begin(), ts.liveTables.end(), step->name) != ts.liveTables.end())
                        throw Error(ErrorCode::Unsupported, "a table variable in a routine that calls itself is not supported");
                    runHidden(env, step->text);
                    frame.tableVars.push_back(pc);
                    ts.liveTables.push_back(step->name);
                    break;
                case ScriptStep::Kind::OutputInto:
                    insertRows(env, step->text, r);
                    ts.rowCount = std::int64_t(r.size());
                    break;
                case ScriptStep::Kind::CursorDeclare: frame.cursors.try_emplace(pc); break;
                case ScriptStep::Kind::CursorOpen: {
                    ScriptFrame::Cursor& c = frame.cursors[step->target];
                    if (c.open)
                        throw Error(ErrorCode::Runtime, "The cursor is already open.");
                    c.rows = scriptStatement(env, b, step->target, vars, false);
                    c.at = -1;
                    c.open = true;
                    break;
                }
                case ScriptStep::Kind::CursorFetch: {
                    const auto it = frame.cursors.find(step->target);
                    if (it == frame.cursors.end() || !it->second.open)
                        throw Error(ErrorCode::Runtime, "The cursor is not open.");
                    ScriptFrame::Cursor& c = it->second;
                    const std::int64_t count = std::int64_t(c.rows.size());
                    const std::int64_t k = row && !row->at(0).isNull() ? row->at(0).toInteger() : 0;
                    std::int64_t to = c.at + 1;
                    switch (step->end) {
                        case 1: to = c.at - 1; break;
                        case 2: to = 0; break;
                        case 3: to = count - 1; break;
                        case 4: to = k > 0 ? k - 1 : k < 0 ? count + k : -1; break;
                        case 5: to = c.at + k; break;
                        default: break;
                    }
                    if (to < 0 || to >= count) {
                        c.at = to < 0 ? -1 : count;
                        ts.fetchStatus = -1;
                        if (kPostgresql) {
                            // No row: the targets are NULL, and FOUND is false.
                            for (const std::uint32_t slot : step->slots)
                                vars[slot] = Value();
                            ts.rowCount = 0;
                        }
                        break;
                    }
                    if (kPostgresql && !step->slots.empty()) {
                        c.at = to;
                        pgTake(*step, c.rows, std::size_t(to), vars);
                        ts.fetchStatus = 0;
                        ts.rowCount = 1;
                        break;
                    }
                    if (step->slots.empty()) {
                        c.at = to;
                        ts.fetchStatus = 0;
                        Result one;
                        {
                            ResultBuilder rb(one);
                            rb.each = env.collect ? nullptr : env.each;
                            rb.columns(c.rows.columns(), c.rows.qualifiedColumns());
                            std::vector<Value> values;
                            for (std::size_t i = 0; i < c.rows.columns().size(); ++i)
                                values.push_back(c.rows.at(std::size_t(to)).at(i));
                            rb.row(std::move(values));
                        }
                        ts.rowCount = 1;
                        if (env.collect) {
                            env.collect->push_back(std::move(one));
                        } else {
                            env.rows = std::move(one);
                            env.anyRows = true;
                        }
                        break;
                    }
                    if (step->slots.size() != c.rows.columns().size())
                        throw Error(ErrorCode::Runtime, "Cursorfetch: The number of variables declared in the INTO list "
                                                        "must match that of selected columns.");
                    c.at = to;
                    const Row& current = c.rows.at(std::size_t(to));
                    for (std::size_t i = 0; i < step->slots.size(); ++i)
                        vars[step->slots[i]] = current.at(i);
                    ts.fetchStatus = 0;
                    break;
                }
                case ScriptStep::Kind::CursorClose: {
                    const auto it = frame.cursors.find(step->target);
                    if (it == frame.cursors.end() || !it->second.open)
                        throw Error(ErrorCode::Runtime, "The cursor is not open.");
                    it->second.rows = Result();
                    it->second.open = false;
                    break;
                }
                case ScriptStep::Kind::CursorDeallocate: frame.cursors.erase(step->target); break;
                case ScriptStep::Kind::Hidden: {
                    // Work of the engine's own: the count of the last statement stays.
                    const std::int64_t kept = ts.rowCount;
                    runHidden(env, step->text);
                    ts.rowCount = kept;
                    break;
                }
                case ScriptStep::Kind::Changes: {
                    const Result counted = runHidden(env, step->text);
                    const std::int64_t count = counted.empty() ? 0 : counted.at(0).at(0).toInteger();
                    ResultBuilder rb;
                    rb.changed(std::uint64_t(count));
                    env.written = std::move(rb.own);
                    ts.rowCount = count;
                    break;
                }
                case ScriptStep::Kind::Wait: {
                    // 'hh:mm:ss.fff': the batch waits, and an interrupt ends the wait.
                    const std::string text = row && !row->at(0).isNull() ? row->at(0).toText() : std::string();
                    int h = 0, m = 0;
                    double s = 0;
                    if (std::sscanf(text.c_str(), "%d:%d:%lf", &h, &m, &s) != 3)
                        throw Error(ErrorCode::Runtime, "An invalid value '" + text + "' was specified for the WAITFOR DELAY.");
                    const auto until = std::chrono::steady_clock::now() +
                                       std::chrono::milliseconds(std::int64_t((h * 3600 + m * 60 + s) * 1000));
                    while (std::chrono::steady_clock::now() < until) {
                        if (db.interrupted.load(std::memory_order_relaxed))
                            throw Error(ErrorCode::Interrupted, "interrupted");
                        std::this_thread::sleep_for(
                            std::min<std::chrono::steady_clock::duration>(until - std::chrono::steady_clock::now(),
                                                                          std::chrono::milliseconds(20)));
                    }
                    break;
                }
                case ScriptStep::Kind::MemTable:
                    if (frame.mem.size() < step->target)
                        frame.mem.resize(step->target);
                    frame.mem[step->target - 1].clear();
                    break;
                case ScriptStep::Kind::Collect: {
                    if (frame.mem.size() < step->target)
                        frame.mem.resize(step->target);
                    std::vector<std::vector<Value>>& table = step->target ? frame.mem[step->target - 1] : ret.rows;
                    for (std::size_t k = 0; k < r.size(); ++k) {
                        std::vector<Value> made(step->end);
                        for (std::size_t i = 0; i < columns; ++i) {
                            const std::size_t to = step->slots.empty() ? i : i < step->slots.size() ? step->slots[i] : made.size();
                            if (to >= made.size())
                                throw Error(ErrorCode::Runtime, "Column name or number of supplied values does not match "
                                                                "table definition.");
                            made[to] = r.at(k).at(i);
                            made[to].own();
                            if (to < step->names.size())
                                bindAs(made[to], step->names[to]);
                        }
                        table.push_back(std::move(made));
                    }
                    ts.rowCount = std::int64_t(r.size());
                    break;
                }
                case ScriptStep::Kind::TryBegin: tries.push_back(Try{pc, step->end, step->target}); break;
                case ScriptStep::Kind::TryEnd:
                    if (!tries.empty() && tries.back().end == pc)
                        tries.pop_back();
                    next = step->target;
                    break;
                case ScriptStep::Kind::CatchEnd:
                    if (ts.handling.size() > handling.base)
                        ts.handling.pop_back();
                    break;
                case ScriptStep::Kind::BlockBegin:
                case ScriptStep::Kind::BlockEnd:
                case ScriptStep::Kind::BlockUndo: {
                    // The savepoint of a PL/pgSQL block with EXCEPTION. A function runs in the statement that calls it,
                    // and changes nothing, so it has none.
                    if (env.function)
                        break;
                    TransactionStmt st;
                    st.name = step->name;
                    st.kind = step->kind == ScriptStep::Kind::BlockBegin ? TransactionStmt::Kind::Savepoint
                              : step->kind == ScriptStep::Kind::BlockEnd ? TransactionStmt::Kind::Release
                                                                          : TransactionStmt::Kind::RollbackTo;
                    scriptTransaction(env, st);
                    if (step->kind == ScriptStep::Kind::BlockUndo) {
                        st.kind = TransactionStmt::Kind::Release;
                        scriptTransaction(env, st);
                    }
                    break;
                }
            }
        } catch (const Error& e) {
            // The TRY blocks that a jump left are over.
            while (!tries.empty() && !(tries.back().begin < pc && pc <= tries.back().end))
                tries.pop_back();
            if (tries.empty() || e.code() == ErrorCode::Interrupted)
                throw;
            ts.handling.push_back(scriptError(ts, e));
            ts.lastError = ts.handling.back().number;
            next = tries.back().handler;
            tries.pop_back();
        }
        pc = next;
    }
}

/// Gives `consumer` a result the way the statement that made it would have: its columns and rows when it has
/// columns, then the end.
void replay(ResultConsumer& consumer, const Result& r)
{
    if (!r.columns().empty()) {
        Result scratch;
        ResultBuilder rows(scratch);
        rows.consumer = &consumer;
        rows.declTypes = &r.declaredTypes();
        rows.columns(r.columns(), r.qualifiedColumns());
        const std::size_t width = r.columns().size();
        for (const Row& row : r) {
            std::vector<Value> values;
            values.reserve(width);
            for (std::size_t i = 0; i < width; ++i)
                values.push_back(row.at(i));
            rows.row(std::move(values));
        }
    }
    finish(&consumer, r);
}

/// Runs a batch the way Database::exec does: the result is the last result set, or, with none, the result of the
/// last statement. In \`fixed\`, the batch runs in that transaction.
/// Whether a procedure that the batch calls can write. A procedure not compiled yet can.
bool callsMayWrite(DatabaseImpl& db, const Batch& b)
{
    for (const auto& step : b.steps) {
        if (!step || step->kind != ScriptStep::Kind::Exec)
            continue;
        const auto it = db.routines.find(toLower(step->name));
        if (it == db.routines.end() || !it->second || it->second->mayWrite)
            return true;
    }
    return false;
}

Result execScript(const std::shared_ptr<DatabaseImpl>& dbp, TxnImpl* fixed, Batch& b, const std::vector<Value>& params,
                  const RowVisitor* each, ResultConsumer* consumer, std::vector<Result>* all = nullptr)
{
    ScriptEnv env;
    env.dbp = dbp;
    env.fixed = fixed;
    env.mayWrite = b.mayWrite || (b.calls && callsMayWrite(*dbp, b));
    env.each = each;
    env.collect = all;
    std::vector<Value> vars(params);
    vars.resize(b.parameters);
    ScriptReturn ret;
    ConnectionState::Tsql& ts = dbp->conn.tsql;
    ts.pendingSet = false;
    const auto raised = [&] {
        if (!ts.pendingSet)
            return;
        ts.pendingSet = false;
        scriptThrow(ts, std::move(ts.pending));
    };
    try {
        runScript(env, b, vars, ret);
    } catch (const Error&) {
        raised();
        throw;
    }
    if (env.implicit.t)
        commit(*env.implicit.t);
    raised();
    Result out = env.anyRows ? std::move(env.rows) : std::move(env.written);
    if (consumer)
        replay(*consumer, out);
    return out;
}

/// A function of the database, called from a statement: its body runs in the transaction of that statement.
/// Runs a function of the database for the statement that calls it. `table`: the rows of a table-valued function.
void callRoutineFunction(DatabaseImpl& db, const std::string& name, Args argv, int argc, Value& out,
                         std::vector<std::vector<Value>>* table = nullptr)
{
    ConnectionState::Tsql& ts = db.conn.tsql;
    TxnImpl* t = static_cast<TxnImpl*>(ts.txn);
    if (!t)
        throw Error(ErrorCode::Runtime, "the function " + name + " runs only in a statement");
    ScriptEnv env;
    env.dbp = std::shared_ptr<DatabaseImpl>(std::shared_ptr<DatabaseImpl>(), &db);
    env.fixed = t;
    env.function = true;
    env.depth = ts.nestLevel;
    std::shared_ptr<CompiledRoutine> r = compiledRoutine(env, t->session, name, true);
    if (!r)
        throw Error(ErrorCode::Unsupported, "no such function: " + name);
    const std::vector<RoutineParam>& params = r->def.params;
    if (std::size_t(argc) != params.size() &&
        !(kPostgresql && std::size_t(argc) < params.size() && params[std::size_t(argc)].hasDefault))
        throw Error(ErrorCode::Runtime, kPostgresql ? "function " + r->name + " is called with the wrong number of arguments"
                                                    : "wrong number of arguments to function " + r->name + "()");
    BodyLease lease(r, db.options.arenaBlock);
    std::vector<Value> local(lease.body->parameters);
    for (std::size_t p = 0; p < params.size(); ++p) {
        if (r->slots[p] < 0)
            continue;
        // PostgreSQL: a parameter after the arguments takes its default.
        Value v = p < std::size_t(argc) ? *argv[p] : r->defaults[p];
        v.own();
        bindAs(v, params[p].type);
        local[std::size_t(r->slots[p])] = std::move(v);
    }
    ScriptReturn ret;
    {
        // The statement that calls the function goes on after it: its state comes back.
        struct Restore
        {
            ConnectionState::Tsql& ts;
            Session* session;
            void* txn;
            std::int64_t rowCount;
            ~Restore()
            {
                ts.session = session;
                ts.txn = txn;
                ts.rowCount = rowCount;
            }
        } restore{ts, ts.session, ts.txn, ts.rowCount};
        const Nested nested(env, ts);
        runScript(env, *lease.body, local, ret);
    }
    if (!table) {
        out = std::move(ret.value);
        bindAs(out, r->def.returnType);
    } else if (r->def.body.inlineTable) {
        const std::size_t columns = env.rows.columns().size();
        for (std::size_t k = 0; k < env.rows.size(); ++k) {
            std::vector<Value> made(columns);
            for (std::size_t i = 0; i < columns; ++i) {
                made[i] = env.rows.at(k).at(i);
                made[i].own();
            }
            table->push_back(std::move(made));
        }
    } else {
        *table = std::move(ret.rows);
    }
}

/// One scan of a table-valued function of the database: the function runs at the open.
class RoutineCursor final : public TableFunctionCursor
{
public:
    RoutineCursor(DatabaseImpl& db, std::string name) : db_(db), name_(std::move(name)) {}
    void open(FuncContext&, int argc, Args argv) override
    {
        rows_.clear();
        at_ = 0;
        Value none;
        callRoutineFunction(db_, name_, argv, argc, none, &rows_);
    }
    bool eof() const override { return at_ >= rows_.size(); }
    void next(FuncContext&) override { ++at_; }
    void column(FuncContext&, int i, Value& out) override
    {
        if (std::size_t(i) < rows_[at_].size())
            out = rows_[at_][std::size_t(i)];
        else
            out.setNull();
    }
    std::int64_t rowid() const override { return std::int64_t(at_) + 1; }

private:
    DatabaseImpl& db_;
    std::string name_;
    std::vector<std::vector<Value>> rows_;
    std::size_t at_ = 0;
};

/// The planner's lookup for a function in FROM.
const TableFunctionDef* routineTableFunction(Session& s, std::string_view name)
{
    ConnectionState& conn = *s.conn;
    DatabaseImpl* db = static_cast<DatabaseImpl*>(conn.tsql.owner);
    if (db && name.rfind("openjson\x1e", 0) == 0) {
        // OPENJSON ... WITH: the parser put the columns in the name.
        auto& made = db->tableRoutines[std::string(name)];
        if (made.second)
            return made.second;
        std::vector<OpenJsonColumn> columns;
        auto def = std::make_unique<TableFunctionDef>();
        def->name = "openjson";
        std::size_t at = 9;
        while (at <= name.size()) {
            const std::size_t end = std::min(name.find('\x1e', at), name.size());
            const std::string_view one = name.substr(at, end - at);
            const std::size_t a = one.find('\x1f'), b = one.find('\x1f', a + 1), c = one.find('\x1f', b + 1);
            columns.push_back({std::string(one.substr(0, a)), std::string(one.substr(a + 1, b - a - 1)),
                               std::string(one.substr(b + 1, c - b - 1)), one.substr(c + 1) == "1"});
            def->columns.push_back(columns.back().name);
            at = end + 1;
        }
        def->hiddenStart = int(def->columns.size());
        def->columns.push_back("json");
        def->columns.push_back("path");
        def->minArgs = 1;
        def->maxArgs = 2;
        def->makeFn = [columns] { return makeOpenJson(columns); };
        made = {0, def.get()};
        db->tableDefs.push_back(std::move(def));
        return made.second;
    }
    const Routine* r = !db || s.stores.empty() || !s.stores[0].catalog ? nullptr : s.catalog(0).findRoutine(name);
    if (!r || !r->function)
        return nullptr;
    const std::string key = toLower(name);
    auto& slot = db->tableRoutines[key];
    if (slot.second && slot.first == r->id)
        return slot.second;
    ScriptEnv env;
    env.dbp = std::shared_ptr<DatabaseImpl>(std::shared_ptr<DatabaseImpl>(), db);
    const std::shared_ptr<CompiledRoutine> c = compiledRoutine(env, s, name, true);
    if (!c || !c->def.table)
        return nullptr;
    auto def = std::make_unique<TableFunctionDef>();
    def->name = key;
    if (c->def.body.inlineTable) {
        // The names of the columns are the names that the SELECT gives.
        BodyLease lease(c, db->options.arenaBlock);
        Batch& body = *lease.body;
        if (body.meta.empty())
            throw Error(ErrorCode::Runtime, "the function " + c->name + " has no SELECT");
        const std::size_t k = body.meta.size() - 1;
        ensurePlanned(body, k, s);
        if (!body.programs[k]->select)
            throw Error(ErrorCode::Runtime, "the function " + c->name + " has no SELECT");
        def->columns = body.programs[k]->select->names;
    } else {
        def->columns = c->def.body.returnColumns;
    }
    def->hiddenStart = int(def->columns.size());
    def->minArgs = def->maxArgs = int(c->def.params.size());
    while (kPostgresql && def->minArgs > 0 && c->def.params[std::size_t(def->minArgs - 1)].hasDefault)
        --def->minArgs;
    def->makeFn = [db, key] { return std::unique_ptr<TableFunctionCursor>(new RoutineCursor(*db, key)); };
    slot = {r->id, def.get()};
    db->tableDefs.push_back(std::move(def));
    return slot.second;
}

/// The planner's lookup: a function of the database becomes a function of the connection at its first use.
const FunctionDef* routineFunction(Session& s, std::string_view name, int argc)
{
    ConnectionState& conn = *s.conn;
    DatabaseImpl* db = static_cast<DatabaseImpl*>(conn.tsql.owner);
    const Routine* r = !db || s.stores.empty() || !s.stores[0].catalog ? nullptr : s.catalog(0).findRoutine(name);
    if (!r || !r->function)
        return nullptr;
    const RoutineDef def = parseRoutine(r->sql);
    if (def.table)
        throw Error(ErrorCode::Runtime, "the table-valued function " + r->name + " is used as a scalar function");
    if (int(def.params.size()) != argc &&
        !(kPostgresql && argc < int(def.params.size()) && def.params[std::size_t(argc)].hasDefault))
        throw Error(ErrorCode::Runtime, kPostgresql ? "function " + r->name + " is called with the wrong number of arguments"
                                                    : "wrong number of arguments to function " + r->name + "()");
    auto fn = std::make_shared<UserFunction>();
    fn->scalar = [db, key = toLower(name)](Args argv, int count, Value& out) { callRoutineFunction(*db, key, argv, count, out); };
    addUserFunction(conn, name, argc, std::move(fn), 0);
    return findFunction(&conn, name, argc);
}

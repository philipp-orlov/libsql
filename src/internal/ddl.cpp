// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Schema changes. Every object is stored as the CREATE statement that makes
// it (SQLite's sqlite_schema.sql), so ALTER TABLE works by rewriting that
// text and decoding it again.

#include <algorithm>
#include <cctype>
#include <functional>

#include "internal/dml.hpp"
#include "internal/encoding.hpp"
#include "internal/lexer.hpp"
#include "internal/parser.hpp"
#include "internal/stmt.hpp"
#include "internal/util.hpp"

namespace sql::internal {

namespace {

/// Problems found while planning: the statement cannot run as written.
[[noreturn]] void error(const std::string& what)
{
    throw Error(ErrorCode::InvalidArgument, what);
}

bool reservedName(std::string_view name)
{
    return name.size() >= 7 && equalsNoCase(name.substr(0, 7), "sqlite_");
}

/// The store a DDL statement addresses.
std::size_t storeFor(Session& s, const std::string& schema, bool temp)
{
    if (temp) {
        if (!schema.empty() && !equalsNoCase(schema, "temp"))
            error("temporary table name must be unqualified");
        if (!s.stores[1].catalog)
            s.openTemp(s);
        return 1;
    }
    if (schema.empty())
        return 0;
    const int i = s.storeIndex(schema);
    if (i < 0)
        error("unknown database " + schema);
    if (i == 1 && !s.stores[1].catalog)
        s.openTemp(s);
    return std::size_t(i);
}

/// Any table, index or view of that name in the store (they share a namespace).
std::string objectKind(Catalog& cat, std::string_view name)
{
    if (cat.findTable(name))
        return "table";
    if (cat.findIndex(name))
        return "index";
    if (cat.findView(name))
        return "view";
    return {};
}

std::string quoteIdentifier(std::string_view name)
{
    bool plain = !name.empty() && !(name[0] >= '0' && name[0] <= '9');
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_'))
            plain = false;
    }
    if (plain) {
        // Keywords that would not read back as names.
        static const char* kWords[] = {"SELECT", "FROM", "WHERE", "TABLE", "INDEX", "ORDER", "GROUP",
                                       "NULL",   "NOT",  "AND",   "OR",    "ON",    "IN",    "IS"};
        for (const char* w : kWords) {
            if (equalsNoCase(name, w))
                plain = false;
        }
    }
    if (plain)
        return std::string(name);
    std::string out = "\"";
    for (const char c : name) {
        out += c;
        if (c == '"')
            out += '"';
    }
    return out + "\"";
}

/// A fresh Program + Writer for running row work inside DDL.
struct Scratch
{
    Program prog;
    std::unique_ptr<Planner> planner;
    std::unique_ptr<Writer> writer;
    Ctx ctx;
    Scratch(Session& s, Ctx& outer)
    {
        planner = std::make_unique<Planner>(prog, s);
        writer = std::make_unique<Writer>(*planner, prog);
        ctx = outer;
    }
    void ready()
    {
        prog.frame.resize(prog.frameSize);
        ctx.slots = prog.frame.data();
    }
};

/// Runs `sql` as a statement in the current transaction (implicit DELETE for
/// DROP TABLE with foreign keys, CREATE TABLE ... AS SELECT's inserts).
std::int64_t runSql(Session& s, Ctx& c, const std::string& sql, const std::vector<Value>* params = nullptr)
{
    Program p;
    p.text = sql;
    p.node = std::make_unique<StatementNode>(parseOne(sql));
    planStatement(p, s, nullptr);
    p.frame.resize(p.frameSize);
    Ctx inner = c;
    inner.slots = p.frame.data();
    static const std::vector<Value> kNone;
    inner.params = params ? params : &kNone;
    inner.run = nextRun();
    if (p.select) {
        class Null final : public RowSink
        {
        public:
            bool row(Ctx&, const Value*, std::size_t) override { return true; }
        } sink;
        runSelect(*p.select, inner, sink);
        return 0;
    }
    return p.exec->run(inner, nullptr);
}

/// Whether `sql`, a SELECT, returns a row.
bool anyRow(Session& s, Ctx& c, const std::string& sql)
{
    Program probe;
    probe.text = sql;
    probe.node = std::make_unique<StatementNode>(parseOne(sql));
    planStatement(probe, s, nullptr);
    probe.frame.resize(probe.frameSize);
    Ctx pc = c;
    pc.slots = probe.frame.data();
    pc.run = nextRun();
    class Any final : public RowSink
    {
    public:
        bool hit = false;
        bool row(Ctx&, const Value*, std::size_t) override
        {
            hit = true;
            return false;
        }
    } sink;
    runSelect(*probe.select, pc, sink);
    return sink.hit;
}

/// PostgreSQL's kinds of types, for the casts ALTER COLUMN ... TYPE may make without USING.
enum class PgKind : std::uint8_t
{
    Integer,
    Number,
    Text,
    Boolean,
    Date,
    Timestamp,
    Time,
    Interval,
    Json,
    Bytes,
    Uuid,
    Array,
    Other,
};

PgKind pgKindOf(std::string_view type)
{
    std::string t;
    for (const char ch : type) {
        if (ch == '(')
            break;
        t += char(std::tolower(static_cast<unsigned char>(ch)));
    }
    while (!t.empty() && t.back() == ' ')
        t.pop_back();
    if (type.find('[') != std::string_view::npos || (t.size() > 2 && t.compare(t.size() - 2, 2, "[]") == 0))
        return PgKind::Array;
    static const std::pair<const char*, PgKind> kNames[] = {
        {"smallint", PgKind::Integer}, {"int2", PgKind::Integer}, {"integer", PgKind::Integer},
        {"int", PgKind::Integer}, {"int4", PgKind::Integer}, {"bigint", PgKind::Integer},
        {"int8", PgKind::Integer}, {"smallserial", PgKind::Integer}, {"serial", PgKind::Integer},
        {"serial2", PgKind::Integer}, {"serial4", PgKind::Integer}, {"bigserial", PgKind::Integer},
        {"serial8", PgKind::Integer}, {"numeric", PgKind::Number}, {"decimal", PgKind::Number},
        {"real", PgKind::Number}, {"float4", PgKind::Number}, {"float8", PgKind::Number},
        {"float", PgKind::Number}, {"double precision", PgKind::Number}, {"money", PgKind::Number},
        {"text", PgKind::Text}, {"varchar", PgKind::Text}, {"character varying", PgKind::Text},
        {"char", PgKind::Text}, {"character", PgKind::Text}, {"bpchar", PgKind::Text},
        {"name", PgKind::Text}, {"citext", PgKind::Text}, {"boolean", PgKind::Boolean},
        {"bool", PgKind::Boolean}, {"date", PgKind::Date}, {"timestamp", PgKind::Timestamp},
        {"timestamptz", PgKind::Timestamp}, {"timestamp with time zone", PgKind::Timestamp},
        {"timestamp without time zone", PgKind::Timestamp}, {"time", PgKind::Time},
        {"timetz", PgKind::Time}, {"time with time zone", PgKind::Time},
        {"time without time zone", PgKind::Time}, {"interval", PgKind::Interval}, {"json", PgKind::Json},
        {"jsonb", PgKind::Json}, {"bytea", PgKind::Bytes}, {"uuid", PgKind::Uuid},
    };
    for (const auto& [n, k] : kNames)
        if (t == n)
            return k;
    return PgKind::Other;
}

/// Whether PostgreSQL converts a value of type `from` to type `to` on assignment: within a kind, between numbers,
/// to text, and between dates and times; not text to number, nor number to boolean.
bool pgAssignable(std::string_view from, std::string_view to)
{
    const PgKind f = pgKindOf(from), t = pgKindOf(to);
    if (f == t || t == PgKind::Text || f == PgKind::Other || t == PgKind::Other)
        return true;
    const auto numeric = [](PgKind k) { return k == PgKind::Integer || k == PgKind::Number; };
    if (numeric(f) && numeric(t))
        return true;
    if ((f == PgKind::Date || f == PgKind::Timestamp) && (t == PgKind::Date || t == PgKind::Timestamp))
        return true;
    if ((f == PgKind::Timestamp && t == PgKind::Time) || (f == PgKind::Time && t == PgKind::Interval) ||
        (f == PgKind::Interval && t == PgKind::Time))
        return true;
    return false;
}

/// The n of varchar(n), character varying(n), char(n), character(n); 0 for another type.
std::size_t pgTextLimit(std::string_view type)
{
    const PgKind k = pgKindOf(type);
    const std::size_t open = type.find('(');
    if (k != PgKind::Text || open == std::string_view::npos)
        return 0;
    std::size_t n = 0;
    for (std::size_t i = open + 1; i < type.size() && std::isdigit(static_cast<unsigned char>(type[i])); ++i)
        n = n * 10 + std::size_t(type[i] - '0');
    return n;
}

// ------------------------------------------------------- text rewriting --

/// Replaces tokens of `sql` chosen by `pick` with `replacement`.
std::string rewrite(const std::string& sql, const std::function<bool(const std::vector<Token>&, std::size_t)>& pick,
                    const std::string& replacement)
{
    const std::vector<Token> toks = tokenize(sql);
    std::string out;
    std::size_t at = 0;
    for (std::size_t i = 0; i + 1 < toks.size(); ++i) {
        if (!pick(toks, i))
            continue;
        out.append(sql, at, toks[i].offset - at);
        out += replacement;
        at = toks[i].offset + toks[i].length;
    }
    out.append(sql, at, std::string::npos);
    return out;
}

bool isName(const Token& t, std::string_view name)
{
    return (t.kind == Tok::Identifier || t.kind == Tok::String) &&
           equalsNoCase(t.kind == Tok::String ? t.value.text() : t.text, name);
}

/// Table-name positions: after FROM, JOIN, INTO, UPDATE, ON, TABLE,
/// REFERENCES, a comma inside a FROM list, or as a qualifier before '.'.
std::string renameTableIn(const std::string& sql, std::string_view from, const std::string& to)
{
    return rewrite(
        sql,
        [&](const std::vector<Token>& t, std::size_t i) {
            if (!isName(t[i], from))
                return false;
            if (i + 1 < t.size() && t[i + 1].isPunct("."))
                return true;
            if (i == 0)
                return false;
            const Token& prev = t[i - 1];
            if (prev.isPunct(".")) {
                // schema.table
                return i + 1 >= t.size() || !t[i + 1].isPunct(".");
            }
            static const char* kBefore[] = {"FROM", "JOIN", "INTO", "UPDATE", "ON", "TABLE", "REFERENCES",
                                            "VIEW", "TRIGGER", "EXISTS"};
            for (const char* w : kBefore) {
                if (prev.isKeyword(w))
                    return true;
            }
            return false;
        },
        "\"" + [&] {
            std::string q;
            for (const char ch : to) {
                q += ch;
                if (ch == '"')
                    q += '"';
            }
            return q;
        }() + "\"");
}

}  // namespace

// ---------------------------------------------------------------- plans --

namespace {

struct CreateTablePlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<CreateTableStmt>(p->node->body);
        const std::size_t store = storeFor(s, st.schema, st.temp);
        Catalog& cat = s.catalog(store);
        const std::string kind = objectKind(cat, st.name);
        if (!kind.empty()) {
            if (st.ifNotExists)
                return 0;
            throw Error(kind == "table" ? ErrorCode::TableExists : ErrorCode::Runtime,
                        kind + " " + st.name + " already exists");
        }
        if (reservedName(st.name) && !equalsNoCase(st.name, "sqlite_stat1"))
            error("object name reserved for internal use: " + st.name);
        std::string sql;
        std::unique_ptr<Program> source;
        if (st.asSelect) {
            source = std::make_unique<Program>();
            source->text = p->text;
            Planner pl(*source, s);
            source->select = pl.planSelect(*st.asSelect, nullptr, p->text, nullptr);
            source->frame.resize(source->frameSize);
            sql = "CREATE TABLE " + quoteIdentifier(st.name) + "(";
            const SelectPlan& sp = *source->select;
            std::vector<std::string> names;
            for (std::size_t i = 0; i < sp.columns; ++i) {
                std::string n = sp.subNames[i];
                // Duplicate names get :1, :2... as in a sub-query.
                for (int k = 1; std::find_if(names.begin(), names.end(), [&](const std::string& x) {
                                    return equalsNoCase(x, n);
                                }) != names.end();
                     ++k)
                    n = sp.subNames[i] + ":" + std::to_string(k);
                names.push_back(n);
                if (i)
                    sql += ",";
                sql += quoteIdentifier(n);
                if (!sp.declTypes[i].empty())
                    sql += " " + sp.declTypes[i];
            }
            sql += ")";
        } else {
            sql = normalizedCreateSql(p->text, *p->node, st.nameBegin, "CREATE TABLE ");
        }
        // Run the select before the new table enters the catalog: adding it replaces the schema
        // the plan's table pointers belong to.
        RowStore rows;
        if (source) {
            Ctx inner = c;
            inner.slots = source->frame.data();
            rows.reset(source->select->columns);
            class Collect final : public RowSink
            {
            public:
                RowStore* r;
                bool row(Ctx&, const Value* v, std::size_t) override
                {
                    r->appendRow(v);
                    return true;
                }
            } sink;
            sink.r = &rows;
            runSelect(*source->select, inner, sink);
        }
        const StatementNode node = parseOne(sql);
        const auto& def = std::get<CreateTableStmt>(node.body);
        Table t = buildTable(def, sql);
        std::vector<Index> implicit = implicitIndexes(t, def);
        t.id = cat.newId();
        const std::string name = t.name;
        cat.addTable(std::move(t));
        for (Index& ix : implicit) {
            ix.id = cat.newId();
            cat.addIndex(std::move(ix));
        }
        // Validate CHECK, DEFAULT and generated expressions now, as SQLite does.
        {
            Scratch sc(s, c);
            sc.writer->plan(*cat.findTable(name), store);
        }
        if (source) {
            const std::string insert = "INSERT INTO " + std::string(store == 1 ? "temp." : "") +
                                       quoteIdentifier(name) + " VALUES(";
            std::string text = insert;
            for (std::size_t i = 0; i < rows.width(); ++i)
                text += i ? ",?" : "?";
            text += ")";
            Program ins;
            ins.text = text;
            ins.node = std::make_unique<StatementNode>(parseOne(text));
            planStatement(ins, s, nullptr);
            ins.frame.resize(ins.frameSize);
            std::vector<Value> params(rows.width());
            for (std::size_t r = 0; r < rows.size(); ++r) {
                for (std::size_t i = 0; i < rows.width(); ++i)
                    params[i] = rows.row(r)[i];
                Ctx ic = c;
                ic.slots = ins.frame.data();
                ic.params = &params;
                ins.exec->run(ic, nullptr);
            }
        }
        return 0;
    }
};

struct CreateIndexPlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<CreateIndexStmt>(p->node->body);
        const std::size_t store = storeFor(s, st.schema, false);
        Catalog& cat = s.catalog(store);
        const Table* t = cat.findTable(st.table);
        if (!t) {
            if (cat.findView(st.table))
                error("views may not be indexed");
            throw Error(ErrorCode::NoSuchTable, "no such table: " + std::string(s.stores[store].name) + "." + st.table);
        }
        if (reservedName(t->name) && !equalsNoCase(t->name, "sqlite_stat1"))
            error("table " + t->name + " may not be indexed");
        const std::string kind = objectKind(cat, st.name);
        if (!kind.empty()) {
            if (st.ifNotExists)
                return 0;
            throw Error(kind == "index" ? ErrorCode::IndexExists : ErrorCode::Runtime,
                        kind == "index" ? "index " + st.name + " already exists"
                                        : "there is already a " + kind + " named " + st.name);
        }
        if (reservedName(st.name))
            error("object name reserved for internal use: " + st.name);
        const std::string sql = normalizedCreateSql(
            p->text, *p->node, st.nameBegin, st.unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ");
        const StatementNode node = parseOne(sql);
        Index ix = buildIndex(std::get<CreateIndexStmt>(node.body), *t, sql);
        ix.id = cat.newId();
        const std::string name = ix.name;
        const std::string table = t->name;
        cat.addIndex(std::move(ix));
        Scratch sc(s, c);
        const Table* nt = cat.findTable(table);
        TablePlan& tp = sc.writer->plan(*nt, store);
        sc.ready();
        sc.writer->backfill(tp, sc.ctx, *cat.findIndex(name));
        return 0;
    }
};

struct CreateViewPlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<CreateViewStmt>(p->node->body);
        const std::size_t store = storeFor(s, st.schema, st.temp);
        Catalog& cat = s.catalog(store);
        const std::string kind = objectKind(cat, st.name);
        if (!kind.empty()) {
            if (st.ifNotExists)
                return 0;
            error(kind + " " + st.name + " already exists");
        }
        if (reservedName(st.name))
            error("object name reserved for internal use: " + st.name);
        const std::string sql = normalizedCreateSql(p->text, *p->node, st.nameBegin, "CREATE VIEW ");
        View v;
        v.name = st.name;
        v.sql = sql;
        v.id = cat.newId();
        // The view must plan now.
        {
            Program probe;
            probe.text = sql;
            probe.node = std::make_unique<StatementNode>(parseOne(sql));
            auto& def = std::get<CreateViewStmt>(probe.node->body);
            Planner pl(probe, s);
            auto sp = pl.planSelect(*def.select, nullptr, probe.text, nullptr);
            if (!def.columns.empty() && def.columns.size() != sp->columns)
                error("expected " + std::to_string(def.columns.size()) + " columns for '" + st.name +
                      "' but got " + std::to_string(sp->columns));
        }
        cat.addView(std::move(v));
        return 0;
    }
};

struct CreateTriggerPlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<CreateTriggerStmt>(p->node->body);
        std::size_t store = storeFor(s, st.schema, st.temp);
        Catalog* cat = &s.catalog(store);
        if (st.script) {
            const Trigger* old = nullptr;
            for (std::size_t i = 0; i < s.stores.size() && !old; ++i) {
                if (s.stores[i].catalog && (old = s.catalog(i).findTrigger(st.name)))
                    cat = &s.catalog(i);
            }
            if (st.mustExist && !old)
                error("Invalid object name '" + st.name + "'.");
            if (old && !st.orAlter && !st.mustExist)
                error("There is already an object named '" + st.name + "' in the database.");
            if (old)
                cat->dropTrigger(st.name);
            cat = &s.catalog(store);
        }
        if (cat->findTrigger(st.name)) {
            if (st.ifNotExists)
                return 0;
            error("trigger " + st.name + " already exists");
        }
        if (reservedName(st.name))
            error("object name reserved for internal use: " + st.name);
        const Table* t = nullptr;
        const View* v = nullptr;
        for (std::size_t i = 0; i < s.stores.size() && !t && !v; ++i) {
            if (!s.stores[i].catalog)
                continue;
            t = s.catalog(i).findTable(st.table);
            v = t ? nullptr : s.catalog(i).findView(st.table);
            if ((t || v) && !st.temp && st.schema.empty() && i != store) {
                store = i;
                cat = &s.catalog(i);
            }
        }
        if (!t && !v)
            throw Error(ErrorCode::NoSuchTable, "no such table: main." + st.table);
        if (t && reservedName(t->name))
            error("cannot create trigger on system table");
        if (v && st.time != TriggerTime::InsteadOf)
            error(std::string("cannot create ") + (st.time == TriggerTime::Before ? "BEFORE" : "AFTER") +
                  " trigger on view: " + st.table);
        if (t && st.time == TriggerTime::InsteadOf)
            error("cannot create INSTEAD OF trigger on table: " + st.table);
        if (v && st.script)
            error("cannot create a Transact-SQL trigger on view: " + st.table);
        Trigger tr;
        tr.name = st.name;
        tr.table = t ? t->name : v->name;
        tr.sql = normalizedCreateSql(p->text, *p->node, st.nameBegin, "CREATE TRIGGER ");
        tr.time = st.time;
        tr.event = st.event;
        tr.updateOf = st.updateOf;
        if (st.script) {
            tr.script = true;
            tr.events = st.events;
            const StatementNode stored = parseOne(tr.sql);
            tr.bodyBegin = std::get<CreateTriggerStmt>(stored.body).bodyBegin;
        }
        tr.id = cat->newId();
        cat->addTrigger(std::move(tr));
        return 0;
    }
};

/// CREATE or ALTER of a stored procedure or a function: the catalog keeps the text.
struct CreateRoutinePlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<CreateRoutineStmt>(p->node->body);
        Catalog& cat = s.catalog(0);
        const Routine* old = cat.findRoutine(st.name);
        if (st.mustExist && !old)
            error("Invalid object name '" + st.name + "'.");
        if ((old && !st.orAlter && !st.mustExist) || (old && old->function != st.function) || cat.findTable(st.name) ||
            cat.findView(st.name))
            error("There is already an object named '" + st.name + "' in the database.");
        if (old)
            cat.dropRoutine(st.name);
        Routine r;
        r.name = st.name;
        r.function = st.function;
        r.sql = p->text.substr(p->node->begin, p->node->end - p->node->begin);
        r.id = cat.newId();
        cat.addRoutine(std::move(r));
        return 0;
    }
};

struct DropPlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<DropStmt>(p->node->body);
        // Unqualified names search temp first, then main and attached stores.
        auto find = [&](auto lookup) -> int {
            if (!st.schema.empty()) {
                const int i = s.storeIndex(st.schema);
                if (i < 0)
                    error("unknown database " + st.schema);
                if (!s.stores[std::size_t(i)].catalog)
                    return -1;
                return lookup(s.catalog(std::size_t(i))) ? i : -1;
            }
            const std::size_t order[] = {1, 0};
            for (const std::size_t i : order) {
                if (i < s.stores.size() && s.stores[i].catalog && lookup(s.catalog(i)))
                    return int(i);
            }
            for (std::size_t i = 2; i < s.stores.size(); ++i) {
                if (s.stores[i].catalog && lookup(s.catalog(i)))
                    return int(i);
            }
            return -1;
        };
        switch (st.kind) {
            case DropStmt::Kind::Table: {
                const int i = find([&](Catalog& cat) { return cat.findTable(st.name) != nullptr; });
                if (i < 0) {
                    if (find([&](Catalog& cat) { return cat.findView(st.name) != nullptr; }) >= 0)
                        error("use DROP VIEW to delete view " + st.name);
                    if (st.ifExists)
                        return 0;
                    throw Error(ErrorCode::NoSuchTable, "no such table: " + st.name);
                }
                Catalog& cat = s.catalog(std::size_t(i));
                const Table* t = cat.findTable(st.name);
                if (reservedName(t->name) && !equalsNoCase(t->name, "sqlite_stat1"))
                    error("table " + t->name + " may not be dropped");
                // With foreign keys on, dropping a parent deletes its rows
                // first so that the children's actions run.
                if (s.conn->foreignKeys) {
                    bool parent = false;
                    for (std::size_t k = 0; k < s.stores.size(); ++k) {
                        if (s.stores[k].catalog && !s.catalog(k).schema().childrenOf(t->name).empty())
                            parent = true;
                    }
                    if (parent) {
                        runSql(s, c, "DELETE FROM " + std::string(s.stores[std::size_t(i)].name) + "." + quoteIdentifier(t->name));
                        if (s.immediateFkViolations > 0) {
                            s.immediateFkViolations = 0;
                            throw Error(ErrorCode::ConstraintViolation, Constraint::ForeignKey,
                                        "FOREIGN KEY constraint failed");
                        }
                    }
                }
                cat.dropTable(st.name);
                return 0;
            }
            case DropStmt::Kind::Index: {
                const int i = find([&](Catalog& cat) { return cat.findIndex(st.name) != nullptr; });
                if (i < 0) {
                    if (st.ifExists)
                        return 0;
                    throw Error(ErrorCode::NoSuchIndex, "no such index: " + st.name);
                }
                Catalog& cat = s.catalog(std::size_t(i));
                if (cat.findIndex(st.name)->origin != 0)
                    error("index associated with UNIQUE or PRIMARY KEY constraint cannot be dropped");
                cat.dropIndex(st.name);
                return 0;
            }
            case DropStmt::Kind::View: {
                const int i = find([&](Catalog& cat) { return cat.findView(st.name) != nullptr; });
                if (i < 0) {
                    if (find([&](Catalog& cat) { return cat.findTable(st.name) != nullptr; }) >= 0)
                        error("use DROP TABLE to delete table " + st.name);
                    if (st.ifExists)
                        return 0;
                    error("no such view: " + st.name);
                }
                Catalog& cat = s.catalog(std::size_t(i));
                // Triggers on the view go with it.
                std::vector<std::string> doomed;
                for (const auto& tr : cat.schema().triggers) {
                    if (equalsNoCase(tr->table, st.name))
                        doomed.push_back(tr->name);
                }
                for (const std::string& n : doomed)
                    cat.dropTrigger(n);
                cat.dropView(st.name);
                return 0;
            }
            case DropStmt::Kind::Procedure:
            case DropStmt::Kind::Function: {
                const bool function = st.kind == DropStmt::Kind::Function;
                const int i = find([&](Catalog& cat) {
                    const Routine* r = cat.findRoutine(st.name);
                    return r && r->function == function;
                });
                if (i < 0) {
                    if (st.ifExists)
                        return 0;
                    error("Cannot drop the " + std::string(function ? "function" : "procedure") + " '" + st.name +
                          "', because it does not exist.");
                }
                s.catalog(std::size_t(i)).dropRoutine(st.name);
                return 0;
            }
            case DropStmt::Kind::Trigger: {
                const int i = find([&](Catalog& cat) { return cat.findTrigger(st.name) != nullptr; });
                if (i < 0) {
                    if (st.ifExists)
                        return 0;
                    error("no such trigger: " + st.name);
                }
                s.catalog(std::size_t(i)).dropTrigger(st.name);
                return 0;
            }
        }
        return 0;
    }
};

/// The span of the column list's closing parenthesis in a CREATE TABLE text.
std::size_t closingParen(const std::string& sql)
{
    const std::vector<Token> toks = tokenize(sql);
    int depth = 0;
    for (const Token& t : toks) {
        if (t.isPunct("(")) {
            ++depth;
        } else if (t.isPunct(")")) {
            if (--depth == 0)
                return t.offset;
        }
    }
    error("malformed table definition");
}

struct AlterPlan final : ExecPlan
{
    Program* p = nullptr;

    /// Every view must still plan after a change.
    static void checkViews(Session& s)
    {
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog)
                continue;
            for (const auto& v : s.catalog(i).schema().views) {
                Program probe;
                probe.text = v->sql;
                probe.node = std::make_unique<StatementNode>(parseOne(v->sql));
                auto& def = std::get<CreateViewStmt>(probe.node->body);
                Planner pl(probe, s);
                try {
                    pl.planSelect(*def.select, nullptr, probe.text, nullptr);
                } catch (const Error& e) {
                    error(std::string("error in view ") + v->name + ": " + e.what());
                }
            }
        }
    }

    /// Rows written before ALTER TABLE ... ADD COLUMN gave the table column `col` lack it, and read its DEFAULT in
    /// its place. Before the DEFAULT changes they get the value they show now, so that they keep it.
    static void materialize(Catalog& cat, const Table& t, int col)
    {
        // In place, through the cursor (it re-anchors after a write in its transaction): one row in memory.
        nosql::Cursor cur = cat.rows(t).cursor();
        std::vector<Value> vals(t.columns.size());
        std::string key, out;
        for (bool ok = cur.first(); ok; ok = cur.next()) {
            std::string_view payload = viewOf(cur.value());
            out.clear();
            if (t.payloadRowid())
                putVarint(out, getVarint(payload));
            const std::size_t have = decodeRowInto(payload, vals.data(), vals.size());
            if (have > std::size_t(col))
                continue;
            for (std::size_t i = have; i < vals.size(); ++i) {
                const Column& cc = t.columns[i];
                vals[i] = cc.hasDefault && cc.defaultConstant ? cc.defaultValue : Value();
            }
            encodeRowInto(out, vals.data(), vals.size());
            key.assign(viewOf(cur.key()));
            cur.put(sliceOf(key), sliceOf(out));
        }
    }

    /// Removes [b, e) from `sql` with the space before it.
    static void erase(std::string& sql, std::size_t b, std::size_t e)
    {
        if (b > 0 && sql[b - 1] == ' ')
            --b;
        sql.erase(b, e - b);
    }

    /// ALTER TABLE t ALTER [COLUMN] c ... (PostgreSQL). The stored definition changes; TYPE also converts every
    /// row, through the write path, so that indexes and constraints follow.
    std::int64_t alterColumn(Ctx& c, Session& s, Catalog& cat, int store, const Table& t, const AlterTableStmt& st)
    {
        using Change = AlterTableStmt::ColumnChange;
        const std::string tableName = t.name;
        const int col = t.find(st.column);
        if (col < 0 || col >= int(t.columns.size()))
            throw Error(ErrorCode::NoSuchColumn,
                        "column \"" + st.column + "\" of relation \"" + tableName + "\" does not exist");
        // `t` goes away when the new definition is installed: what is needed of it is copied.
        const Column column = t.columns[std::size_t(col)];
        const std::string& cn = column.name;
        const bool identity = col == t.rowidAlias && t.autoincrement;
        const int rowidAlias = t.rowidAlias;
        const std::vector<int> primaryKey = t.primaryKey;
        const std::string qualified = quoteIdentifier(s.stores[std::size_t(store)].name) + "." + quoteIdentifier(tableName);
        const std::string where = "column \"" + cn + "\" of relation \"" + tableName + "\"";

        const StatementNode node = parseOne(t.sql);
        const ColumnDef* def = nullptr;
        for (const ColumnDef& d : std::get<CreateTableStmt>(node.body).columns)
            if (equalsNoCase(d.name, cn))
                def = &d;
        if (!def)
            error("malformed table definition");
        std::string sql = t.sql;

        const auto install = [&](const std::string& text) { installTable(c, s, cat, store, tableName, text); };

        switch (st.change) {
            case Change::Type: {
                std::string type = p->text.substr(st.typeBegin, st.typeEnd - st.typeBegin);
                // The type without its COLLATE clause, for the conversion.
                std::string castType = type;
                for (const Token& tk : tokenize(type)) {
                    if (tk.isKeyword("COLLATE")) {
                        castType = type.substr(0, tk.offset);
                        break;
                    }
                }
                while (!castType.empty() && castType.back() == ' ')
                    castType.pop_back();
                if (column.generated)
                    throw Error(ErrorCode::Unsupported, "ALTER COLUMN ... TYPE of a generated column is not supported");
                if (col == rowidAlias) {
                    // The integer key: every integer is 64 bits here, so int, bigint and smallint are one type.
                    if (pgKindOf(castType) == PgKind::Integer)
                        return 0;
                    throw Error(ErrorCode::Unsupported, "ALTER COLUMN ... TYPE of the integer key of a table is not supported");
                }
                // As in PostgreSQL: a view that reads the column keeps its type. A view that names both the table and
                // the column is taken to read it.
                for (const auto& v : cat.schema().views) {
                    bool table = false, named = false;
                    for (const Token& tk : tokenize(v->sql)) {
                        table = table || isName(tk, tableName);
                        named = named || isName(tk, cn);
                    }
                    if (table && named)
                        throw Error(ErrorCode::Unsupported, "cannot alter type of a column used by a view or rule");
                }
                const bool hasUsing = st.usingEnd > st.usingBegin;
                if (!hasUsing && !pgAssignable(column.declType, castType))
                    throw Error(ErrorCode::TypeMismatch,
                                "column \"" + cn + "\" cannot be cast automatically to type " + castType);
                if (const std::size_t n = hasUsing ? 0 : pgTextLimit(castType)) {
                    if (anyRow(s, c, "SELECT 1 FROM " + qualified + " WHERE length(CAST(" + quoteIdentifier(cn) +
                                         " AS text)) > " + std::to_string(n) + " LIMIT 1")) {
                        const bool varying = toLower(castType).find("var") != std::string::npos;
                        error("value too long for type " + std::string(varying ? "character varying" : "character") +
                              "(" + std::to_string(n) + ")");
                    }
                }
                // INTEGER makes a lone key column the rowid; int is the same type and keeps the rows as they are.
                if (equalsNoCase(castType, "integer") && column.primaryKey && primaryKey.size() == 1)
                    type.replace(0, castType.size(), "int"), castType = "int";
                if (def->typeEnd > def->typeBegin)
                    sql.replace(def->typeBegin, def->typeEnd - def->typeBegin, type);
                else
                    sql.insert(def->typeBegin, " " + type);
                install(sql);
                // Every row through UPDATE: the new type's affinity applies, indexes follow, constraints hold.
                const std::string from = hasUsing ? p->text.substr(st.usingBegin, st.usingEnd - st.usingBegin)
                                                  : quoteIdentifier(cn);
                Ctx quiet = c;
                quiet.noTriggers = true;
                runSql(s, quiet, "UPDATE " + qualified + " SET " + quoteIdentifier(cn) + " = CAST((" + from + ") AS " +
                                     castType + ")");
                checkViews(s);
                return 0;
            }
            case Change::SetDefault:
            case Change::DropDefault: {
                if (column.generated)
                    error(where + " is a generated column");
                if (identity)
                    error(where + " is an identity column");
                if (st.change == Change::DropDefault && def->defaultEnd <= def->defaultBegin)
                    return 0;
                materialize(cat, t, col);
                if (st.change == Change::DropDefault) {
                    erase(sql, def->defaultBegin, def->defaultEnd);
                } else {
                    std::string e = p->text.substr(st.exprBegin, st.exprEnd - st.exprBegin);
                    // A literal stays as written; anything else goes in parentheses, as a column DEFAULT takes it.
                    const std::vector<Token> tk = tokenize(e);
                    const std::size_t n = tk.size() - 1;  // without the end token
                    const bool literal =
                        (n == 1 && (tk[0].kind == Tok::String || tk[0].kind == Tok::Number || tk[0].isKeyword("NULL") ||
                                    tk[0].isKeyword("TRUE") || tk[0].isKeyword("FALSE"))) ||
                        (n == 2 && tk[0].isPunct("-") && tk[1].kind == Tok::Number);
                    if (!literal)
                        e = "(" + e + ")";
                    if (def->defaultEnd > def->defaultBegin)
                        sql.replace(def->defaultBegin, def->defaultEnd - def->defaultBegin, "DEFAULT " + e);
                    else
                        sql.insert(def->end, " DEFAULT " + e);
                }
                install(sql);
                return 0;
            }
            case Change::SetNotNull: {
                if (column.notNull)
                    return 0;
                if (anyRow(s, c, "SELECT 1 FROM " + qualified + " WHERE " + quoteIdentifier(cn) + " IS NULL LIMIT 1"))
                    throw Error(ErrorCode::ConstraintViolation, Constraint::NotNull, where + " contains null values");
                sql.insert(def->end, " NOT NULL");
                for (auto it = def->nullSpans.rbegin(); it != def->nullSpans.rend(); ++it)
                    erase(sql, it->first, it->second);
                install(sql);
                return 0;
            }
            case Change::DropNotNull: {
                if (column.primaryKey)
                    error("column \"" + cn + "\" is in a primary key");
                if (!column.declaredNotNull)
                    return 0;
                for (auto it = def->nullSpans.rbegin(); it != def->nullSpans.rend(); ++it)
                    erase(sql, it->first, it->second);
                install(sql);
                return 0;
            }
        }
        return 0;
    }

    /// A name as SQL text: bare when it can be, else quoted.
    static std::string sqlName(const std::string& name)
    {
        bool bare = !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0]));
        for (const char ch : name)
            bare = bare && (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_');
        if (bare) {
            // A reserved word must be quoted: the name must read as a name where one goes.
            try {
                (void)parseOne("SELECT 1 FROM " + name + " WHERE 0");
            } catch (const Error&) {
                bare = false;
            }
        }
        return bare ? name : quoteIdentifier(name);
    }

    /// The table as the SQL of a statement names it: with its database when that is not main.
    static std::string tableRef(Session& s, int store, const std::string& name)
    {
        return store == 0 ? sqlName(name) : quoteIdentifier(s.stores[std::size_t(store)].name) + "." + sqlName(name);
    }

    /// Installs `text` as the definition of `tableName`, keyed as before.
    static void installTable(Ctx& c, Session& s, Catalog& cat, int store, const std::string& tableName,
                             const std::string& text)
    {
        const Table& old = *cat.findTable(tableName);
        const int rowidAlias = old.rowidAlias;
        const std::vector<int> primaryKey = old.primaryKey;
        const bool hasRowid = old.hasRowid();
        const StatementNode n = parseOne(text);
        Table nt = buildTable(std::get<CreateTableStmt>(n.body), text);
        nt.name = tableName;
        if (nt.rowidAlias != rowidAlias || nt.primaryKey != primaryKey || nt.hasRowid() != hasRowid)
            throw Error(ErrorCode::Unsupported, "ALTER TABLE would change how the rows of the table are keyed");
        cat.replaceTable(tableName, std::move(nt));
        // As CREATE TABLE does: what does not resolve (a DEFAULT, a CHECK) would leave the table unusable.
        Scratch sc(s, c);
        sc.writer->plan(*cat.findTable(tableName), std::size_t(store));
    }

    /// A constraint of a table's definition, by the name PostgreSQL gives it.
    struct NamedConstraint
    {
        char kind = 0;  ///< 'p', 'u', 'c', 'f'
        std::string name;
        bool named = false;  ///< written with CONSTRAINT name
        bool tableLevel = false;
        std::uint32_t begin = 0, end = 0;
        std::vector<std::string> columns;
    };

    /// The text inside the first parentheses of `text`: a CHECK's expression, a UNIQUE's columns.
    static std::string inParens(const std::string& text)
    {
        int depth = 0;
        std::size_t from = 0;
        for (const Token& tk : tokenize(text)) {
            if (tk.isPunct("(")) {
                if (depth++ == 0)
                    from = tk.offset + 1;
            } else if (tk.isPunct(")") && --depth == 0) {
                return text.substr(from, tk.offset - from);
            }
        }
        error("malformed constraint");
    }

    /// The constraints of `sql`, named as PostgreSQL names those without a name: t_pkey, t_a_key, t_a_check,
    /// t_a_fkey, with a number after a name taken.
    static std::vector<NamedConstraint> constraintsOf(const std::string& sql, const std::string& table)
    {
        const StatementNode node = parseOne(sql);
        const auto& ct = std::get<CreateTableStmt>(node.body);
        std::vector<NamedConstraint> out;
        for (const ColumnDef& col : ct.columns) {
            for (const ColumnDef::Clause& cl : col.clauses)
                out.push_back(NamedConstraint{cl.kind, cl.name, !cl.name.empty(), false, cl.begin, cl.end, {col.name}});
        }
        for (const TableConstraint& tc : ct.constraints) {
            NamedConstraint nc;
            nc.name = tc.name;
            nc.named = !tc.name.empty();
            nc.tableLevel = true;
            nc.begin = tc.begin;
            nc.end = tc.end;
            switch (tc.kind) {
                case TableConstraint::Kind::PrimaryKey: nc.kind = 'p'; break;
                case TableConstraint::Kind::Unique: nc.kind = 'u'; break;
                case TableConstraint::Kind::Check: nc.kind = 'c'; break;
                case TableConstraint::Kind::ForeignKey: nc.kind = 'f'; break;
            }
            if (nc.kind == 'f') {
                nc.columns = tc.fk.columns;
            } else if (nc.kind == 'c') {
                // The first column the expression names.
                for (const Token& tk : tokenize(sql.substr(tc.begin, tc.end - tc.begin))) {
                    if (tk.kind != Tok::Identifier)
                        continue;
                    for (const ColumnDef& col : ct.columns) {
                        if (equalsNoCase(col.name, tk.text) && nc.columns.empty())
                            nc.columns.push_back(col.name);
                    }
                }
            } else {
                for (const IndexedColumn& ic : tc.columns) {
                    if (ic.expr && ic.expr->kind == ExprKind::Column)
                        nc.columns.push_back(ic.expr->name);
                }
            }
            out.push_back(std::move(nc));
        }
        std::vector<std::string> taken;
        for (const NamedConstraint& nc : out) {
            if (nc.named)
                taken.push_back(toLower(nc.name));
        }
        for (NamedConstraint& nc : out) {
            if (nc.named)
                continue;
            std::string base = table;
            if (nc.kind == 'p') {
                base += "_pkey";
            } else {
                for (const std::string& col : nc.columns)
                    base += "_" + col;
                base += nc.kind == 'u' ? "_key" : nc.kind == 'c' ? "_check" : "_fkey";
            }
            std::string name = base;
            for (int k = 1; std::find(taken.begin(), taken.end(), toLower(name)) != taken.end(); ++k)
                name = base + std::to_string(k);
            taken.push_back(toLower(name));
            nc.name = std::move(name);
        }
        return out;
    }

    /// Removes a constraint's text from a definition: a column's clause, or a table constraint with its comma.
    static std::string withoutConstraint(std::string sql, const NamedConstraint& nc)
    {
        std::size_t b = nc.begin, e = nc.end;
        if (nc.tableLevel) {
            std::size_t k = b;
            while (k > 0 && std::isspace(static_cast<unsigned char>(sql[k - 1])))
                --k;
            if (k > 0 && sql[k - 1] == ',') {
                b = k - 1;
            } else {
                // The first item after the columns cannot be first: the comma after it goes.
                std::size_t j = e;
                while (j < sql.size() && std::isspace(static_cast<unsigned char>(sql[j])))
                    ++j;
                if (j < sql.size() && sql[j] == ',')
                    e = j + 1;
            }
            sql.erase(b, e - b);
        } else {
            erase(sql, b, e);
        }
        return sql;
    }

    /// The table and the key columns a FOREIGN KEY constraint of `sql` references. An error when that key is not
    /// unique, as PostgreSQL's; false when the constraint is not there.
    static bool parentKey(Catalog& cat, const std::string& sql, const NamedConstraint& nc, const Table*& parent,
                          std::vector<std::string>& keys)
    {
        // The REFERENCES clause, as the parser reads it.
        const StatementNode node = parseOne(sql);
        const ForeignKeyDef* fk = nullptr;
        for (const ColumnDef& col : std::get<CreateTableStmt>(node.body).columns) {
            for (const ForeignKeyDef& r : col.references) {
                for (const ColumnDef::Clause& cl : col.clauses)
                    if (cl.kind == 'f' && cl.begin == nc.begin)
                        fk = &r;
            }
        }
        for (const TableConstraint& tc : std::get<CreateTableStmt>(node.body).constraints) {
            if (tc.kind == TableConstraint::Kind::ForeignKey && tc.begin == nc.begin)
                fk = &tc.fk;
        }
        if (!fk)
            return false;
        parent = cat.findTable(fk->table);
        if (!parent)
            throw Error(ErrorCode::NoSuchTable, "relation \"" + fk->table + "\" does not exist");
        keys = fk->parentColumns;
        if (keys.empty()) {
            for (const int k : parent->primaryKey)
                keys.push_back(parent->columns[std::size_t(k)].name);
        }
        if (keys.size() != nc.columns.size())
            error("there is no unique constraint matching given keys for referenced table \"" + parent->name + "\"");
        // The parent's key must be unique: its primary key, or a unique index on just those columns.
        const auto sameColumns = [&](const std::vector<int>& cols) {
            if (cols.size() != keys.size())
                return false;
            for (const std::string& k : keys) {
                const int at = parent->find(k);
                if (std::find(cols.begin(), cols.end(), at) == cols.end())
                    return false;
            }
            return true;
        };
        bool unique = sameColumns(parent->primaryKey);
        for (const Index* ix : parent->indexes) {
            if (unique || !ix->unique || !ix->whereSql.empty())
                continue;
            std::vector<int> cols;
            for (const IndexPart& part : ix->parts)
                cols.push_back(part.column);
            unique = sameColumns(cols);
        }
        if (!unique)
            error("there is no unique constraint matching given keys for referenced table \"" + parent->name + "\"");
        return true;
    }

    /// The rows of a table that a CHECK or FOREIGN KEY constraint does not admit: an error at the first.
    static void validate(Ctx& c, Session& s, Catalog& cat, const std::string& qualified, const std::string& tableName,
                         const std::string& sql, const NamedConstraint& nc)
    {
        const std::string text = sql.substr(nc.begin, nc.end - nc.begin);
        if (nc.kind == 'c') {
            if (anyRow(s, c, "SELECT 1 FROM " + qualified + " WHERE NOT (" + inParens(text) + ") LIMIT 1"))
                throw Error(ErrorCode::ConstraintViolation, Constraint::Check,
                            "check constraint \"" + nc.name + "\" of relation \"" + tableName +
                                "\" is violated by some row");
            return;
        }
        if (nc.kind != 'f')
            return;
        const Table* parent = nullptr;
        std::vector<std::string> keys;
        if (!parentKey(cat, sql, nc, parent, keys))
            return;
        std::string q = "SELECT 1 FROM " + qualified + " AS c WHERE ";
        for (const std::string& col : nc.columns)
            q += "c." + quoteIdentifier(col) + " IS NOT NULL AND ";
        q += "NOT EXISTS (SELECT 1 FROM " + quoteIdentifier(parent->name) + " AS p WHERE ";
        for (std::size_t i = 0; i < keys.size(); ++i)
            q += (i ? " AND p." : "p.") + quoteIdentifier(keys[i]) + " = c." + quoteIdentifier(nc.columns[i]);
        q += ") LIMIT 1";
        if (anyRow(s, c, q))
            throw Error(ErrorCode::ConstraintViolation, Constraint::ForeignKey,
                        "insert or update on table \"" + tableName + "\" violates foreign key constraint \"" + nc.name +
                            "\"");
    }

    /// A new definition that keys the rows another way (a primary key added or dropped): a new table takes the
    /// rows, then the name, the indexes, the triggers and the sequences of the old one.
    static void rebuild(Ctx& c, Session& s, Catalog& cat, int store, const std::string& tableName,
                        const std::string& newSql)
    {
        const Table& t = *cat.findTable(tableName);
        const std::string db = quoteIdentifier(s.stores[std::size_t(store)].name) + ".";
        std::vector<std::string> indexes, triggers, columns;
        for (const Index* ix : t.indexes) {
            if (!ix->sql.empty())
                indexes.push_back(ix->sql);
        }
        for (const Trigger* tr : cat.schema().triggersOn(tableName))
            triggers.push_back(tr->sql);
        for (const Column& col : t.columns) {
            if (!col.generated)
                columns.push_back(quoteIdentifier(col.name));
        }
        std::vector<std::pair<Sequence, std::pair<std::int64_t, bool>>> owned;
        for (const auto& q : cat.schema().sequences) {
            if (equalsNoCase(q->ownerTable, tableName))
                owned.emplace_back(*q, cat.sequenceValue(*q));
        }
        const std::int64_t mark = t.autoincrement ? cat.sequence(t) : 0;
        std::string tmp = "pg_rebuild_" + tableName;
        while (!objectKind(cat, tmp).empty())
            tmp += "_";
        runSql(s, c, renameTableIn(newSql, tableName, tmp));
        std::string list;
        for (const std::string& col : columns)
            list += (list.empty() ? "" : ", ") + col;
        Ctx quiet = c;
        quiet.noTriggers = true;
        runSql(s, quiet, "INSERT INTO " + db + quoteIdentifier(tmp) + " (" + list + ") SELECT " + list + " FROM " + db +
                             quoteIdentifier(tableName));
        // The old table goes without the foreign key actions of DROP TABLE: its rows live on under the new one.
        cat.dropTable(tableName);
        runSql(s, c, "ALTER TABLE " + db + quoteIdentifier(tmp) + " RENAME TO " + sqlName(tableName));
        installTable(c, s, cat, store, tableName, newSql);  // the text as written, not as the rename spells it
        for (const std::string& sql : indexes)
            runSql(s, c, sql);
        for (const std::string& sql : triggers)
            runSql(s, c, sql);
        const Table& nt = *cat.findTable(tableName);
        if (nt.autoincrement && mark > cat.sequence(nt))
            cat.setSequence(nt, mark);
        for (auto& [q, value] : owned) {
            const std::string name = q.name;
            cat.addSequence(std::move(q));
            cat.setSequenceValue(*cat.findSequence(name), value.first, value.second);
        }
        checkViews(s);
    }

    /// ALTER TABLE t ADD / DROP / VALIDATE / RENAME CONSTRAINT (PostgreSQL).
    std::int64_t constraintAction(Ctx& c, Session& s, Catalog& cat, int store, const Table& t,
                                  const AlterTableStmt& st)
    {
        using A = AlterTableStmt::Action;
        const std::string tableName = t.name;
        const std::string sql = t.sql;
        const std::string qualified = quoteIdentifier(s.stores[std::size_t(store)].name) + "." + quoteIdentifier(tableName);
        const std::vector<NamedConstraint> have = constraintsOf(sql, tableName);
        const auto find = [&](const std::string& name) -> const NamedConstraint* {
            for (const NamedConstraint& nc : have)
                if (equalsNoCase(nc.name, name))
                    return &nc;
            return nullptr;
        };
        // A UNIQUE constraint added by ALTER TABLE is a unique index of its name.
        const auto uniqueIndex = [&](const std::string& name) -> const Index* {
            const Index* ix = cat.findIndex(name);
            return ix && ix->unique && !ix->sql.empty() && equalsNoCase(ix->table, tableName) ? ix : nullptr;
        };
        const auto missing = [&](const std::string& name) {
            throw Error(ErrorCode::NoSuchIndex,
                        "constraint \"" + name + "\" of relation \"" + tableName + "\" does not exist");
        };
        // Tables whose foreign keys need the key `cols` of this table.
        const auto dependents = [&](const NamedConstraint& nc) {
            for (const auto& other : cat.schema().tables) {
                for (const ForeignKey& fk : other->foreignKeys) {
                    if (!equalsNoCase(fk.parentTable, tableName))
                        continue;
                    bool same = fk.parentColumns.empty() ? nc.kind == 'p' : fk.parentColumns.size() == nc.columns.size();
                    for (std::size_t i = 0; same && i < fk.parentColumns.size(); ++i) {
                        bool found = false;
                        for (const std::string& col : nc.columns)
                            found = found || equalsNoCase(col, fk.parentColumns[i]);
                        same = found;
                    }
                    if (same)
                        error("cannot drop constraint " + nc.name + " on table " + tableName +
                              " because other objects depend on it");
                }
            }
        };

        switch (st.action) {
            case A::AddConstraint: {
                const TableConstraint& tc = st.constraint;
                std::string text = p->text.substr(st.defBegin, st.defEnd - st.defBegin);
                if (!tc.name.empty() && (find(tc.name) || cat.findIndex(tc.name)))
                    error("constraint \"" + tc.name + "\" for relation \"" + tableName + "\" already exists");
                if (tc.kind == TableConstraint::Kind::Unique) {
                    // A unique index, named as PostgreSQL names the constraint.
                    std::string name = tc.name;
                    if (name.empty()) {
                        std::string base = tableName;
                        for (const IndexedColumn& ic : tc.columns)
                            if (ic.expr && ic.expr->kind == ExprKind::Column)
                                base += "_" + ic.expr->name;
                        base += "_key";
                        name = base;
                        for (int k = 1; find(name) || !objectKind(cat, name).empty(); ++k)
                            name = base + std::to_string(k);
                    } else if (!objectKind(cat, name).empty()) {
                        throw Error(ErrorCode::TableExists, "relation \"" + name + "\" already exists");
                    }
                    runSql(s, c, "CREATE UNIQUE INDEX " + sqlName(name) + " ON " + tableRef(s, store, tableName) +
                                     " (" + inParens(text) + ")");
                    return 0;
                }
                const std::size_t at = closingParen(sql);
                std::string grown = sql;
                grown.insert(at, ", " + text);
                const std::uint32_t begin = std::uint32_t(at + 2), end = std::uint32_t(at + 2 + text.size());
                if (tc.kind == TableConstraint::Kind::PrimaryKey) {
                    if (!t.primaryKey.empty())
                        error("multiple primary keys for table \"" + tableName + "\" are not allowed");
                    for (const IndexedColumn& ic : tc.columns) {
                        if (!ic.expr || ic.expr->kind != ExprKind::Column || t.find(ic.expr->name) < 0)
                            throw Error(ErrorCode::NoSuchColumn, "column \"" + (ic.expr ? ic.expr->name : std::string()) +
                                                                     "\" of relation \"" + tableName + "\" does not exist");
                        if (anyRow(s, c, "SELECT 1 FROM " + qualified + " WHERE " + quoteIdentifier(ic.expr->name) +
                                             " IS NULL LIMIT 1"))
                            throw Error(ErrorCode::ConstraintViolation, Constraint::NotNull,
                                        "column \"" + ic.expr->name + "\" of relation \"" + tableName +
                                            "\" contains null values");
                    }
                    rebuild(c, s, cat, store, tableName, grown);
                    return 0;
                }
                NamedConstraint added;
                for (const NamedConstraint& nc : constraintsOf(grown, tableName))
                    if (nc.begin == begin && nc.end == end)
                        added = nc;
                if (added.kind == 'f') {
                    const Table* parent = nullptr;
                    std::vector<std::string> keys;
                    parentKey(cat, grown, added, parent, keys);
                }
                installTable(c, s, cat, store, tableName, grown);
                if (!st.notValid)
                    validate(c, s, cat, qualified, tableName, grown, added);
                return 0;
            }
            case A::ValidateConstraint: {
                const NamedConstraint* nc = find(st.column);
                if (!nc) {
                    if (uniqueIndex(st.column))
                        return 0;
                    missing(st.column);
                }
                if (nc->kind != 'c' && nc->kind != 'f')
                    error("constraint \"" + nc->name + "\" of relation \"" + tableName +
                          "\" is not a foreign key or check constraint");
                validate(c, s, cat, qualified, tableName, sql, *nc);
                return 0;
            }
            case A::DropConstraint: {
                const NamedConstraint* nc = find(st.column);
                if (!nc) {
                    if (const Index* ix = uniqueIndex(st.column)) {
                        std::vector<int> cols;
                        NamedConstraint as;
                        as.kind = 'u';
                        as.name = ix->name;
                        for (const IndexPart& part : ix->parts)
                            if (part.column >= 0)
                                as.columns.push_back(t.columns[std::size_t(part.column)].name);
                        dependents(as);
                        runSql(s, c, "DROP INDEX " + quoteIdentifier(s.stores[std::size_t(store)].name) + "." +
                                         quoteIdentifier(ix->name));
                        return 0;
                    }
                    if (st.ifExists)
                        return 0;
                    missing(st.column);
                }
                const std::string shrunk = withoutConstraint(sql, *nc);
                if (nc->kind == 'p' || nc->kind == 'u') {
                    dependents(*nc);
                    rebuild(c, s, cat, store, tableName, shrunk);
                } else {
                    installTable(c, s, cat, store, tableName, shrunk);
                }
                return 0;
            }
            case A::RenameConstraint: {
                if (find(st.newName) || !objectKind(cat, st.newName).empty())
                    error("constraint \"" + st.newName + "\" for relation \"" + tableName + "\" already exists");
                const NamedConstraint* nc = find(st.column);
                if (!nc) {
                    const Index* ix = uniqueIndex(st.column);
                    if (!ix)
                        missing(st.column);
                    // The index takes the new name: CREATE ... INDEX <name> ...
                    const StatementNode node = parseOne(ix->sql);
                    const std::uint32_t nb = std::get<CreateIndexStmt>(node.body).nameBegin;
                    std::size_t ne = nb;
                    for (const Token& tk : tokenize(ix->sql)) {
                        if (tk.offset == nb)
                            ne = nb + tk.length;
                    }
                    Index n = *ix;
                    n.name = st.newName;
                    n.sql = ix->sql.substr(0, nb) + sqlName(st.newName) + ix->sql.substr(ne);
                    const std::string old = ix->name;
                    cat.replaceIndex(old, std::move(n));
                    return 0;
                }
                std::string renamed = sql;
                if (nc->named) {
                    // CONSTRAINT <name>: the name is the second word.
                    const std::vector<Token> tk = tokenize(sql.substr(nc->begin, nc->end - nc->begin));
                    const std::size_t nb = nc->begin + tk[1].offset;
                    renamed.replace(nb, tk[1].length, sqlName(st.newName));
                } else {
                    renamed.insert(nc->begin, "CONSTRAINT " + sqlName(st.newName) + " ");
                }
                installTable(c, s, cat, store, tableName, renamed);
                return 0;
            }
            default: break;
        }
        return 0;
    }

    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<AlterTableStmt>(p->node->body);
        int store = -1;
        for (std::size_t i = 0; i < s.stores.size() && store < 0; ++i) {
            if (!s.stores[i].catalog)
                continue;
            if (!st.schema.empty() && !equalsNoCase(s.stores[i].name, st.schema))
                continue;
            if (s.catalog(i).findTable(st.table))
                store = int(i);
        }
        if (store < 0)
            throw Error(ErrorCode::NoSuchTable, "no such table: " + st.table);
        Catalog& cat = s.catalog(std::size_t(store));
        const Table& t = *cat.findTable(st.table);
        if (reservedName(t.name))
            error("table " + t.name + " may not be altered");
        const std::string tableName = t.name;
        switch (st.action) {
            case AlterTableStmt::Action::RenameTable: {
                if (!objectKind(cat, st.newName).empty())
                    error("there is already another table or index with this name: " + st.newName);
                if (reservedName(st.newName))
                    error("object name reserved for internal use: " + st.newName);
                // The table itself.
                Table nt = buildTable(
                    std::get<CreateTableStmt>(parseOne(renameTableIn(t.sql, tableName, st.newName)).body),
                    renameTableIn(t.sql, tableName, st.newName));
                const std::string newSql = renameTableIn(t.sql, tableName, st.newName);
                {
                    const StatementNode node = parseOne(newSql);
                    nt = buildTable(std::get<CreateTableStmt>(node.body), newSql);
                }
                nt.name = st.newName;
                cat.replaceTable(tableName, std::move(nt));
                // Its indexes (implicit ones are renamed as SQLite does).
                std::vector<std::pair<std::string, Index>> idx;
                for (const auto& ix : cat.schema().indexes) {
                    if (!equalsNoCase(ix->table, tableName))
                        continue;
                    Index n = *ix;
                    n.table = st.newName;
                    if (!n.sql.empty())
                        n.sql = renameTableIn(n.sql, tableName, st.newName);
                    else if (n.name.size() > 17)
                        n.name = "sqlite_autoindex_" + st.newName + n.name.substr(n.name.rfind('_'));
                    idx.emplace_back(ix->name, std::move(n));
                }
                for (auto& [old, n] : idx)
                    cat.replaceIndex(old, std::move(n));
                // Foreign keys, triggers and views that mention it.
                for (const auto& other : std::vector<const Table*>([&] {
                         std::vector<const Table*> v;
                         for (const auto& x : cat.schema().tables)
                             v.push_back(x.get());
                         return v;
                     }())) {
                    bool refs = false;
                    for (const ForeignKey& fk : other->foreignKeys)
                        refs = refs || equalsNoCase(fk.parentTable, tableName);
                    if (!refs)
                        continue;
                    const std::string sql = renameTableIn(other->sql, tableName, st.newName);
                    const StatementNode node = parseOne(sql);
                    Table rt = buildTable(std::get<CreateTableStmt>(node.body), sql);
                    rt.name = other->name;
                    const std::string oldName = other->name;
                    cat.replaceTable(oldName, std::move(rt));
                }
                std::vector<std::pair<std::string, Trigger>> trs;
                for (const auto& tr : cat.schema().triggers) {
                    Trigger n = *tr;
                    n.sql = renameTableIn(n.sql, tableName, st.newName);
                    if (equalsNoCase(n.table, tableName))
                        n.table = st.newName;
                    if (n.sql != tr->sql || n.table != tr->table)
                        trs.emplace_back(tr->name, std::move(n));
                }
                for (auto& [old, n] : trs)
                    cat.replaceTrigger(old, std::move(n));
                std::vector<std::pair<std::string, View>> vs;
                for (const auto& v : cat.schema().views) {
                    View n = *v;
                    n.sql = renameTableIn(n.sql, tableName, st.newName);
                    if (n.sql != v->sql)
                        vs.emplace_back(v->name, std::move(n));
                }
                for (auto& [old, n] : vs)
                    cat.replaceView(old, std::move(n));
                checkViews(s);
                return 0;
            }
            case AlterTableStmt::Action::RenameColumn: {
                const int col = t.find(st.column);
                if (col < 0 || col >= int(t.columns.size()))
                    error("no such column: \"" + st.column + "\"");
                if (t.find(st.newName) >= 0 && t.find(st.newName) < int(t.columns.size()))
                    error("duplicate column name: " + st.newName);
                const std::string oldCol = t.columns[std::size_t(col)].name;
                const std::string qn = quoteIdentifier(st.newName);
                // In the table's own text every bare mention is the column,
                // except the table name itself.
                const std::string tsql = rewrite(
                    t.sql,
                    [&](const std::vector<Token>& tk, std::size_t i) {
                        if (!isName(tk[i], oldCol))
                            return false;
                        if (i >= 2 && tk[i - 1].isKeyword("TABLE"))
                            return false;
                        if (i + 1 < tk.size() && tk[i + 1].isPunct("."))
                            return false;
                        if (i >= 1 && tk[i - 1].isKeyword("REFERENCES"))
                            return false;
                        return true;
                    },
                    qn);
                {
                    const StatementNode node = parseOne(tsql);
                    Table nt = buildTable(std::get<CreateTableStmt>(node.body), tsql);
                    nt.name = tableName;
                    cat.replaceTable(tableName, std::move(nt));
                }
                auto inTableContext = [&](const std::string& sql) {
                    return rewrite(
                        sql,
                        [&](const std::vector<Token>& tk, std::size_t i) {
                            if (!isName(tk[i], oldCol))
                                return false;
                            if (i >= 2 && tk[i - 1].isPunct(".")) {
                                const Token& q = tk[i - 2];
                                return isName(q, tableName) || q.isKeyword("new") || q.isKeyword("old");
                            }
                            return !(i + 1 < tk.size() && tk[i + 1].isPunct("."));
                        },
                        qn);
                };
                std::vector<std::pair<std::string, Index>> idx;
                for (const auto& ix : cat.schema().indexes) {
                    if (!equalsNoCase(ix->table, tableName) || ix->sql.empty())
                        continue;
                    Index n = *ix;
                    n.sql = inTableContext(ix->sql);
                    const StatementNode node = parseOne(n.sql);
                    Index rebuilt = buildIndex(std::get<CreateIndexStmt>(node.body), *cat.findTable(tableName), n.sql);
                    rebuilt.name = ix->name;
                    idx.emplace_back(ix->name, std::move(rebuilt));
                }
                for (auto& [old, n] : idx)
                    cat.replaceIndex(old, std::move(n));
                // Implicit indexes refer to columns by position: rebuild.
                cat.replaceTable(tableName, Table(*cat.findTable(tableName)));
                std::vector<std::pair<std::string, Trigger>> trs;
                for (const auto& tr : cat.schema().triggers) {
                    if (!equalsNoCase(tr->table, tableName))
                        continue;
                    Trigger n = *tr;
                    n.sql = inTableContext(tr->sql);
                    for (std::string& u : n.updateOf) {
                        if (equalsNoCase(u, oldCol))
                            u = st.newName;
                    }
                    trs.emplace_back(tr->name, std::move(n));
                }
                for (auto& [old, n] : trs)
                    cat.replaceTrigger(old, std::move(n));
                // Children whose foreign keys name the column.
                std::vector<const Table*> kids;
                for (const auto& x : cat.schema().tables)
                    kids.push_back(x.get());
                for (const Table* other : kids) {
                    bool refs = false;
                    for (const ForeignKey& fk : other->foreignKeys)
                        refs = refs || equalsNoCase(fk.parentTable, tableName);
                    if (!refs)
                        continue;
                    std::string sql = rewrite(
                        other->sql,
                        [&](const std::vector<Token>& tk, std::size_t i) {
                            if (!isName(tk[i], oldCol))
                                return false;
                            // Inside REFERENCES parent(...).
                            for (std::size_t k = i; k-- > 0;) {
                                if (tk[k].isPunct(")"))
                                    return false;
                                if (tk[k].isPunct("(")) {
                                    return k >= 2 && isName(tk[k - 1], tableName) &&
                                           tk[k - 2].isKeyword("REFERENCES");
                                }
                            }
                            return false;
                        },
                        qn);
                    if (sql == other->sql)
                        continue;
                    const StatementNode node = parseOne(sql);
                    Table rt = buildTable(std::get<CreateTableStmt>(node.body), sql);
                    rt.name = other->name;
                    const std::string oldName = other->name;
                    cat.replaceTable(oldName, std::move(rt));
                }
                checkViews(s);
                return 0;
            }
            case AlterTableStmt::Action::AddColumn: {
                const ColumnDef& d = st.def;
                if (t.find(d.name) >= 0 && t.find(d.name) < int(t.columns.size())) {
                    if (st.ifExists)
                        return 0;  // ADD COLUMN IF NOT EXISTS
                    error("duplicate column name: " + d.name);
                }
                if (d.primaryKey)
                    error("Cannot add a PRIMARY KEY column");
                if (d.unique)
                    error("Cannot add a UNIQUE column");
                if (d.generated && d.stored)
                    error("cannot add a STORED column");
                if (d.defaultExpr && d.defaultExpr->kind != ExprKind::Literal &&
                    !(d.defaultExpr->kind == ExprKind::Unary))
                    error("Cannot add a column with non-constant default");
                const bool nullDefault = !d.defaultExpr || (d.defaultExpr->kind == ExprKind::Literal &&
                                                            d.defaultExpr->literal.isNull());
                if (d.notNull && nullDefault && !d.generated)
                    error("Cannot add a NOT NULL column with default value NULL");
                if (!d.references.empty() && s.conn->foreignKeys && !nullDefault)
                    error("Cannot add a REFERENCES column with non-NULL default value");
                const std::string def = p->text.substr(st.defBegin, st.defEnd - st.defBegin);
                std::string sql = t.sql;
                const std::size_t at = closingParen(sql);
                sql.insert(at, ", " + def);
                const StatementNode node = parseOne(sql);
                Table nt = buildTable(std::get<CreateTableStmt>(node.body), sql);
                nt.name = tableName;
                cat.replaceTable(tableName, std::move(nt));
                // As CREATE TABLE does: a generated expression or CHECK that does not resolve would leave
                // the table unusable. A throw here rolls the statement back with its nested transaction.
                {
                    Scratch sc(s, c);
                    sc.writer->plan(*cat.findTable(tableName), store);
                }
                // Existing rows must satisfy a CHECK on the new column.
                if (!d.checks.empty() || (d.generated && d.notNull)) {
                    Program probe;
                    std::string q = "SELECT 1 FROM " + std::string(s.stores[std::size_t(store)].name) + "." +
                                    quoteIdentifier(tableName) + " WHERE NOT (";
                    bool first = true;
                    for (const CheckDef& ck : d.checks) {
                        q += (first ? "" : " AND ") + std::string("(") +
                             def.substr(ck.expr->begin - st.defBegin, ck.expr->end - ck.expr->begin) + ")";
                        first = false;
                    }
                    if (first)
                        q += quoteIdentifier(d.name) + " IS NOT NULL";
                    q += ") LIMIT 1";
                    probe.text = q;
                    probe.node = std::make_unique<StatementNode>(parseOne(q));
                    planStatement(probe, s, nullptr);
                    Ctx pc = c;
                    pc.slots = probe.frame.data();
                    pc.run = nextRun();
                    class Any final : public RowSink
                    {
                    public:
                        bool hit = false;
                        bool row(Ctx&, const Value*, std::size_t) override
                        {
                            hit = true;
                            return false;
                        }
                    } sink;
                    runSelect(*probe.select, pc, sink);
                    if (sink.hit)
                        throw Error(ErrorCode::ConstraintViolation, Constraint::Check,
                                    d.checks.empty() ? "NOT NULL constraint failed" : "CHECK constraint failed");
                }
                return 0;
            }
            case AlterTableStmt::Action::AlterColumn:
                return alterColumn(c, s, cat, store, t, st);
            case AlterTableStmt::Action::AddConstraint:
            case AlterTableStmt::Action::DropConstraint:
            case AlterTableStmt::Action::ValidateConstraint:
            case AlterTableStmt::Action::RenameConstraint:
                return constraintAction(c, s, cat, store, t, st);
            case AlterTableStmt::Action::DropColumn: {
                const int col = t.find(st.column);
                if (col < 0 || col >= int(t.columns.size())) {
                    if (st.ifExists)
                        return 0;  // DROP COLUMN IF EXISTS
                    error("no such column: \"" + st.column + "\"");
                }
                const std::string cn = t.columns[std::size_t(col)].name;
                const std::string why = "cannot drop column \"" + cn + "\": ";
                if (t.columns.size() == 1)
                    error(why + "no other columns exist");
                if (t.columns[std::size_t(col)].primaryKey)
                    error(why + "PRIMARY KEY");
                for (const Index* ix : t.indexes) {
                    for (const IndexPart& part : ix->parts) {
                        if (part.column == col)
                            error(why + (ix->origin ? "UNIQUE" : "indexed"));
                    }
                    if (!ix->whereSql.empty() || ix->hasExpressions()) {
                        for (const Token& tk : tokenize(ix->whereSql + " " + ix->sql)) {
                            if (isName(tk, cn))
                                error(why + "indexed");
                        }
                    }
                }
                for (const ForeignKey& fk : t.foreignKeys) {
                    if (std::find(fk.columns.begin(), fk.columns.end(), col) != fk.columns.end())
                        error(why + "foreign key");
                }
                for (const Column& other : t.columns) {
                    if (!other.generated)
                        continue;
                    for (const Token& tk : tokenize(other.generatedSql)) {
                        if (isName(tk, cn))
                            error(why + "generated column");
                    }
                }
                // Remove the column definition from the text.
                const std::vector<Token> tk = tokenize(t.sql);
                int depth = 0;
                std::size_t start = 0, stop = 0;
                bool atItemStart = false;
                for (std::size_t i = 0; i + 1 < tk.size(); ++i) {
                    if (tk[i].isPunct("(")) {
                        if (++depth == 1)
                            atItemStart = true;
                        continue;
                    }
                    if (tk[i].isPunct(")")) {
                        if (--depth == 0 && start) {
                            stop = tk[i].offset;
                            break;
                        }
                        continue;
                    }
                    if (depth == 1 && tk[i].isPunct(",")) {
                        if (start) {
                            stop = tk[i].offset;
                            break;
                        }
                        atItemStart = true;
                        continue;
                    }
                    if (depth == 1 && atItemStart) {
                        atItemStart = false;
                        if (isName(tk[i], cn) && !start)
                            start = tk[i].offset;
                    }
                }
                if (!start)
                    error("malformed table definition");
                std::string sql = t.sql;
                // Remove ", def" (or "def, " when it is the first column).
                std::size_t from = start, to = stop;
                std::size_t comma = sql.rfind(',', start);
                const std::size_t open = sql.find('(');
                if (comma != std::string::npos && comma > open)
                    from = comma;
                else if (sql[to] == ',')
                    to = to + 1;
                sql.erase(from, to - from);
                const StatementNode node = parseOne(sql);
                Table nt = buildTable(std::get<CreateTableStmt>(node.body), sql);
                nt.name = tableName;
                // CHECK constraints may not mention the dropped column.
                for (const Check& ck : nt.checks) {
                    for (const Token& x : tokenize(ck.sql)) {
                        if (isName(x, cn))
                            error(why + "CHECK constraint");
                    }
                }
                // Rewrite every row without the column, in place through the cursor (it re-anchors after a
                // write in its transaction): one row in memory whatever the table's size, and buffers reused.
                {
                    nosql::Cursor cur = cat.rows(t).cursor();
                    std::vector<Value> vals(t.columns.size());
                    std::string key, out;
                    for (bool ok = cur.first(); ok; ok = cur.next()) {
                        std::string_view payload = viewOf(cur.value());
                        out.clear();
                        if (t.payloadRowid())
                            putVarint(out, getVarint(payload));
                        const std::size_t have = decodeRowInto(payload, vals.data(), vals.size());
                        for (std::size_t i = have; i < vals.size(); ++i) {
                            const Column& cc = t.columns[i];
                            vals[i] = cc.hasDefault && cc.defaultConstant ? cc.defaultValue : Value();
                        }
                        // The dropped column's cell moves to the end, out of the encoded range.
                        std::rotate(vals.begin() + col, vals.begin() + col + 1, vals.end());
                        encodeRowInto(out, vals.data(), vals.size() - 1);
                        key.assign(viewOf(cur.key()));
                        cur.put(sliceOf(key), sliceOf(out));
                    }
                }
                cat.replaceTable(tableName, std::move(nt));
                checkViews(s);
                return 0;
            }
        }
        return 0;
    }
};

struct AnalyzePlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<AnalyzeStmt>(p->node->body);
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog)
                continue;
            Catalog& cat = s.catalog(i);
            std::vector<const Table*> targets;
            for (const auto& t : cat.schema().tables) {
                if (reservedName(t->name))
                    continue;
                if (!st.name.empty()) {
                    const bool schemaOnly = st.schema.empty() && s.storeIndex(st.name) == int(i);
                    if (!schemaOnly) {
                        if (!st.schema.empty() && !equalsNoCase(s.stores[i].name, st.schema))
                            continue;
                        const Index* ix = cat.findIndex(st.name);
                        if (!equalsNoCase(t->name, st.name) && !(ix && equalsNoCase(ix->table, t->name)))
                            continue;
                    }
                }
                targets.push_back(t.get());
            }
            if (targets.empty())
                continue;
            const std::string prefix = std::string(s.stores[i].name) + ".";
            if (!cat.findTable("sqlite_stat1")) {
                // Creating the table replaces the schema: look the targets up again.
                std::vector<std::string> names;
                for (const Table* t : targets)
                    names.push_back(t->name);
                runSql(s, c, "CREATE TABLE " + prefix + "sqlite_stat1(tbl,idx,stat)");
                for (std::size_t k = 0; k < names.size(); ++k)
                    targets[k] = cat.findTable(names[k]);
            }
            std::vector<std::vector<Value>> stats;
            for (const Table* t : targets) {
                const std::uint64_t n = cat.rows(*t).count();
                std::vector<Value> row{Value(t->name), Value(), Value(std::to_string(n))};
                if (t->indexes.empty()) {
                    stats.push_back(row);
                    continue;
                }
                for (const Index* ix : t->indexes) {
                    // Average rows per distinct prefix of 1..k parts.
                    const std::size_t k = ix->parts.size();
                    std::vector<std::uint64_t> distinct(k, 0);
                    std::vector<std::string> last(k);
                    std::uint64_t total = 0;
                    nosql::Cursor cur = cat.entries(*ix).cursor();
                    for (bool ok = cur.first(); ok; ok = cur.next()) {
                        ++total;
                        std::string_view key = viewOf(cur.key());
                        std::string_view rest = key;
                        bool changed = false;
                        for (std::size_t j = 0; j < k; ++j) {
                            skipKeys(rest, 1);
                            const std::string_view pre = key.substr(0, key.size() - rest.size());
                            if (changed || pre != last[j]) {
                                changed = true;
                                ++distinct[j];
                                last[j].assign(pre.data(), pre.size());
                            }
                        }
                    }
                    std::string stat = std::to_string(total);
                    for (std::size_t j = 0; j < k; ++j)
                        stat += " " + std::to_string(distinct[j] ? (total + distinct[j] - 1) / distinct[j] : 1);
                    stats.push_back({Value(t->name), Value(ix->name), Value(stat)});
                }
            }
            for (const Table* t : targets) {
                const std::vector<Value> params{Value(t->name)};
                runSql(s, c, "DELETE FROM " + prefix + "sqlite_stat1 WHERE tbl = ?", &params);
            }
            for (const std::vector<Value>& row : stats)
                runSql(s, c, "INSERT INTO " + prefix + "sqlite_stat1 VALUES(?,?,?)", &row);
        }
        return 0;
    }
};

struct ReindexPlan final : ExecPlan
{
    Program* p = nullptr;
    std::int64_t run(Ctx& c, ResultBuilder*) override
    {
        Session& s = *c.session;
        auto& st = std::get<ReindexStmt>(p->node->body);
        const auto coll = collationOfName(st.name);
        bool any = st.name.empty();
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog)
                continue;
            if (!st.schema.empty() && !equalsNoCase(s.stores[i].name, st.schema))
                continue;
            Catalog& cat = s.catalog(i);
            std::vector<std::pair<std::string, std::string>> todo;  // table, index
            for (const auto& ix : cat.schema().indexes) {
                bool hit = st.name.empty() || equalsNoCase(ix->name, st.name) || equalsNoCase(ix->table, st.name);
                if (coll) {
                    for (const IndexPart& part : ix->parts)
                        hit = hit || part.collation == *coll;
                }
                if (hit)
                    todo.emplace_back(ix->table, ix->name);
            }
            if (!todo.empty() || (!st.name.empty() && (cat.findTable(st.name) || cat.findIndex(st.name))))
                any = true;
            for (const auto& [table, index] : todo) {
                const Index* ix = cat.findIndex(index);
                cat.entries(*ix).clear();
                Scratch sc(s, c);
                TablePlan& tp = sc.writer->plan(*cat.findTable(table), i);
                sc.ready();
                sc.writer->backfill(tp, sc.ctx, *ix);
            }
        }
        if (!any && !coll)
            error("unable to identify the object to be reindexed");
        return 0;
    }
};

}  // namespace

std::unique_ptr<ExecPlan> planDdl(Program& p, Session& s)
{
    (void)s;
    StatementBody& body = p.node->body;
    if (std::holds_alternative<CreateTableStmt>(body)) {
        auto plan = std::make_unique<CreateTablePlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<CreateIndexStmt>(body)) {
        auto plan = std::make_unique<CreateIndexPlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<CreateViewStmt>(body)) {
        auto plan = std::make_unique<CreateViewPlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<CreateTriggerStmt>(body)) {
        auto plan = std::make_unique<CreateTriggerPlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<CreateRoutineStmt>(body)) {
        auto plan = std::make_unique<CreateRoutinePlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<DropStmt>(body)) {
        auto plan = std::make_unique<DropPlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<AlterTableStmt>(body)) {
        auto plan = std::make_unique<AlterPlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<AnalyzeStmt>(body)) {
        auto plan = std::make_unique<AnalyzePlan>();
        plan->p = &p;
        return plan;
    }
    if (std::holds_alternative<ReindexStmt>(body)) {
        auto plan = std::make_unique<ReindexPlan>();
        plan->p = &p;
        return plan;
    }
    throw Error(ErrorCode::Unsupported, "statement not supported here");
}

}  // namespace sql::internal

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Name resolution and SELECT planning.

#include <algorithm>
#include <set>

#include "internal/parser.hpp"
#include "internal/plan.hpp"
#include "internal/util.hpp"

namespace sql::internal {

void presentAsJson(SelectPlan& sp, const JsonOptions& options);

namespace {

/// Problems found while planning: the statement cannot run as written.
[[noreturn]] void error(const std::string& what)
{
    throw Error(ErrorCode::InvalidArgument, what);
}

[[noreturn]] void noColumn(const std::string& what)
{
    throw Error(ErrorCode::NoSuchColumn, "no such column: " + what);
}

bool isWindowBuiltin(std::string_view name, std::uint8_t& code)
{
    static const char* kNames[] = {"row_number",   "rank", "dense_rank", "percent_rank",
                                   "cume_dist",    "ntile", "lag",        "lead",
                                   "first_value",  "last_value", "nth_value"};
    for (std::uint8_t i = 0; i < std::size(kNames); ++i) {
        if (equalsNoCase(name, kNames[i])) {
            code = std::uint8_t(i + 1);
            return true;
        }
    }
    return false;
}

void windowArity(std::uint8_t code, std::size_t argc, const std::string& name)
{
    std::size_t lo = 0, hi = 0;
    switch (code) {
        case 1:
        case 2:
        case 3:
        case 4:
        case 5: lo = hi = 0; break;
        case 6: lo = hi = 1; break;
        case 7:
        case 8: lo = 1; hi = 3; break;
        case 9:
        case 10: lo = hi = 1; break;
        case 11: lo = hi = 2; break;
        default: break;
    }
    if (argc < lo || argc > hi)
        error("wrong number of arguments to function " + name + "()");
}

/// Walks every Column/Aggregate/Window/Slot slot an expression reads.
template <class Fn>
void forEachSlot(const Expr* e, Fn&& fn)
{
    if (!e)
        return;
    switch (e->kind) {
        case ExprKind::Column:
        case ExprKind::Slot:
        case ExprKind::Aggregate:
        case ExprKind::Window: fn(e->slot); break;
        default: break;
    }
    if (e->kind == ExprKind::Aggregate || e->kind == ExprKind::Window)
        return;
    forEachSlot(e->lhs.get(), fn);
    forEachSlot(e->rhs.get(), fn);
    forEachSlot(e->extra.get(), fn);
    for (const ExprPtr& x : e->list)
        forEachSlot(x.get(), fn);
}

bool containsKind(const Expr* e, ExprKind k)
{
    if (!e)
        return false;
    if (e->kind == k)
        return true;
    if (containsKind(e->lhs.get(), k) || containsKind(e->rhs.get(), k) ||
        containsKind(e->extra.get(), k) || containsKind(e->filter.get(), k))
        return true;
    for (const ExprPtr& x : e->list) {
        if (containsKind(x.get(), k))
            return true;
    }
    return false;
}

/// Copies parameter numbers from `from` onto the identical shape `to` (a
/// re-parse of the same text numbers its `?` from one again).
void copyParams(const Expr& from, Expr& to)
{
    if (from.kind == ExprKind::Parameter && to.kind == ExprKind::Parameter)
        to.param = from.param;
    if (from.lhs && to.lhs)
        copyParams(*from.lhs, *to.lhs);
    if (from.rhs && to.rhs)
        copyParams(*from.rhs, *to.rhs);
    if (from.extra && to.extra)
        copyParams(*from.extra, *to.extra);
    if (from.filter && to.filter)
        copyParams(*from.filter, *to.filter);
    for (std::size_t i = 0; i < from.list.size() && i < to.list.size(); ++i)
        copyParams(*from.list[i], *to.list[i]);
}

std::string ordinal(std::size_t n)
{
    const char* suffix = "th";
    if (n % 100 < 11 || n % 100 > 13) {
        if (n % 10 == 1)
            suffix = "st";
        else if (n % 10 == 2)
            suffix = "nd";
        else if (n % 10 == 3)
            suffix = "rd";
    }
    return std::to_string(n) + suffix;
}

}  // namespace

bool sameExpr(const Expr& a, const Expr& b) noexcept
{
    if (a.kind != b.kind || a.op != b.op || a.negated != b.negated || a.distinct != b.distinct ||
        a.star != b.star)
        return false;
    switch (a.kind) {
        case ExprKind::Literal:
            if (a.literal.type() != b.literal.type() || compareValues(a.literal, b.literal) != 0)
                return false;
            break;
        case ExprKind::Column:
        case ExprKind::Slot:
            if (a.slot != b.slot)
                return false;
            break;
        case ExprKind::Parameter:
            if (a.param != b.param)
                return false;
            break;
        case ExprKind::Function:
        case ExprKind::Aggregate:
        case ExprKind::Collate:
        case ExprKind::Cast:
            if (!equalsNoCase(a.name, b.name))
                return false;
            break;
        case ExprKind::Subquery:
        case ExprKind::Exists:
        case ExprKind::InSelect:
        case ExprKind::Window:
        case ExprKind::Raise: return &a == &b;
        default: break;
    }
    auto same = [](const ExprPtr& x, const ExprPtr& y) {
        if (!x || !y)
            return !x && !y;
        return sameExpr(*x, *y);
    };
    if (!same(a.lhs, b.lhs) || !same(a.rhs, b.rhs) || !same(a.extra, b.extra))
        return false;
    if (a.list.size() != b.list.size())
        return false;
    for (std::size_t i = 0; i < a.list.size(); ++i) {
        if (!sameExpr(*a.list[i], *b.list[i]))
            return false;
    }
    return true;
}

// ----------------------------------------------------------- utilities ---

std::size_t Planner::allocate(std::size_t n)
{
    const std::size_t at = prog_.frameSize;
    prog_.frameSize += n;
    return at;
}

SubqueryPlan* Planner::newSubquery(SubqueryPlan::Kind kind)
{
    prog_.subqueries.push_back(std::make_unique<SubqueryPlan>());
    prog_.subqueries.back()->kind = kind;
    return prog_.subqueries.back().get();
}

void Planner::conjuncts(Expr* e, std::vector<Expr*>& out)
{
    if (!e)
        return;
    if (e->kind == ExprKind::Binary && BinaryOp(e->op) == BinaryOp::And) {
        conjuncts(e->lhs.get(), out);
        conjuncts(e->rhs.get(), out);
        return;
    }
    out.push_back(e);
}

ExprPtr Planner::copyExpr(const Expr& e, std::string_view text)
{
    ExprPtr copy = parseExpression(text.substr(e.begin, e.end - e.begin));
    copyParams(e, *copy);
    // Keep the source positions, so that a copy can itself be copied from the same text.
    copy->begin = e.begin;
    copy->end = e.end;
    return copy;
}

const Table* Planner::findTable(std::string_view schema, std::string_view name, std::size_t& store)
{
    if (!schema.empty()) {
        const int i = session_.storeIndex(schema);
        // The catalog views of SQL Server are no store (see planSchemaTable).
        if (i < 0 && kMssql && (equalsNoCase(schema, "sys") || equalsNoCase(schema, "information_schema")))
            return nullptr;
        if (i < 0 && kPostgresql && equalsNoCase(schema, "information_schema"))
            return nullptr;
        if (i < 0)
            throw Error(ErrorCode::NoSuchTable, "unknown database " + std::string(schema));
        store = std::size_t(i);
        if (!session_.stores[store].catalog)
            return nullptr;  // e.g. temp, before anything created it
        return session_.catalog(store).findTable(name);
    }
    for (std::size_t i = 0; i < session_.stores.size(); ++i) {
        // temp (index 1) is searched before main.
        const std::size_t k = i == 0 ? (session_.stores.size() > 1 ? 1 : 0) : (i == 1 ? 0 : i);
        if (!session_.stores[k].catalog)
            continue;
        if (const Table* t = session_.catalog(k).findTable(name)) {
            store = k;
            return t;
        }
    }
    return nullptr;
}

SourceNode& Planner::addTableSource(std::vector<SourceNode>& sources, const Table& t,
                                    std::size_t storeIndex, std::string alias)
{
    SourceNode s;
    s.kind = SourceNode::Kind::Table;
    s.table = &t;
    s.schemaIndex = storeIndex;
    s.name = t.name;
    s.alias = alias.empty() ? t.name : std::move(alias);
    s.schema = session_.stores[storeIndex].name;
    for (const Column& c : t.columns) {
        s.columns.push_back(c.name);
        s.affinity.push_back(c.affinity);
        s.collation.push_back(c.collation);
        s.hidden.push_back(false);
    }
    s.width = t.width();
    s.base = allocate(s.width);
    // VIRTUAL generated columns are computed from the row as it is read.
    bool virtualColumns = false;
    for (const Column& c : t.columns)
        virtualColumns = virtualColumns || c.generated == 1;
    if (virtualColumns) {
        useAllColumns(s, t.columns.size());
        s.generated.resize(t.columns.size());
        std::vector<SourceNode> self;
        SourceNode row;
        row.kind = SourceNode::Kind::Pseudo;
        row.table = &t;
        row.alias = t.name;
        row.columns = s.columns;
        row.affinity = s.affinity;
        row.collation = s.collation;
        row.hidden = s.hidden;
        row.base = s.base;
        row.width = s.width;
        self.push_back(std::move(row));
        for (std::size_t i = 0; i < t.columns.size(); ++i) {
            const Column& c = t.columns[i];
            if (c.generated != 1)
                continue;
            prog_.extraTexts.push_back(std::make_unique<std::string>(c.generatedSql));
            Scope scope;
            scope.sources = &self;
            scope.text = *prog_.extraTexts.back();
            ExprPtr e = parseExpression(c.generatedSql);
            resolve(e, scope, kNoSubquery | kOnlyDeterministic);
            s.generated[i] = std::move(e);
        }
    }
    sources.push_back(std::move(s));
    return sources.back();
}

void Planner::setSourceFromSelect(SourceNode& src, SelectPlan& sp)
{
    std::set<std::string> seen;
    for (std::size_t i = 0; i < sp.columns; ++i) {
        std::string n = sp.subNames[i];
        // Duplicate names in a sub-query become name:1, name:2, ...
        if (seen.count(toLower(n))) {
            for (int k = 1;; ++k) {
                std::string cand = n + ":" + std::to_string(k);
                if (!seen.count(toLower(cand))) {
                    n = cand;
                    break;
                }
            }
        }
        seen.insert(toLower(n));
        src.columns.push_back(n);
        src.affinity.push_back(sp.hasAffinity[i] ? sp.affinity[i] : Affinity::Blob);
        // A column that is an expression with no collation of its own compares as the dialect's texts do.
        src.collation.push_back(i < sp.collationStrength.size() && sp.collationStrength[i] ? sp.collation[i] : kDefaultCollation);
        src.hidden.push_back(false);
    }
    src.width = sp.columns;
    src.base = allocate(src.width);
}

// ---------------------------------------------------------- resolution ---

namespace {

/// For a column joined by USING/NATURAL into a RIGHT or FULL join, the
/// unqualified name means coalesce(left, right): either side may be the NULL
/// padding. Returns the right side's source, or null when no such link.
const SourceNode* rightLink(const std::vector<SourceNode>& sources, int leftSlot, int& rightSlot)
{
    for (const SourceNode& s : sources) {
        if (s.join != JoinType::Right && s.join != JoinType::Full)
            continue;
        for (const auto& link : s.usingLinks) {
            if (link.second == leftSlot) {
                rightSlot = int(s.base) + link.first;
                return &s;
            }
        }
    }
    return nullptr;
}

ExprPtr coalesceOf(int leftSlot, int rightSlot, const std::string& name)
{
    ExprPtr e = makeExpr(ExprKind::Function);
    e->name = "coalesce";
    e->fn = FunctionRegistry::builtins().find("coalesce", 2);
    e->op = kCoalesce;
    for (const int slot : {leftSlot, rightSlot}) {
        ExprPtr c = makeExpr(ExprKind::Column);
        c->slot = slot;
        c->name = name;
        e->list.push_back(std::move(c));
    }
    return e;
}

}  // namespace

void Planner::computeExprMeta(Expr& e)
{
    switch (e.kind) {
        case ExprKind::Cast:
            e.affinity = affinityOfTypeName(e.name);
            e.hasAffinity = true;
            e.collation = e.lhs->collation;
            e.collationStrength = e.lhs->collationStrength;
            break;
        case ExprKind::Collate: {
            const auto c = collationOfName(e.name);
            if (!c)
                error("no such collation sequence: " + e.name);
            e.collation = *c;
            e.collationStrength = 2;
            e.affinity = e.lhs->affinity;
            e.hasAffinity = e.lhs->hasAffinity;
            e.strictDatetime = e.lhs->strictDatetime;
            break;
        }
        case ExprKind::Unary:
            if (UnaryOp(e.op) == UnaryOp::Plus) {
                e.collation = e.lhs->collation;
                e.collationStrength = e.lhs->collationStrength;
            }
            break;
        case ExprKind::Binary:
            switch (BinaryOp(e.op)) {
                case BinaryOp::Eq:
                case BinaryOp::Ne:
                case BinaryOp::Lt:
                case BinaryOp::Le:
                case BinaryOp::Gt:
                case BinaryOp::Ge: e.collation = comparisonCollation(*e.lhs, *e.rhs); break;
                default: break;
            }
            break;
        case ExprKind::Is: e.collation = comparisonCollation(*e.lhs, *e.rhs); break;
        case ExprKind::Subquery:
            if (e.sub && e.sub->select && e.sub->select->columns > 0) {
                e.affinity = e.sub->select->affinity[0];
                e.hasAffinity = e.sub->select->hasAffinity[0];
                e.collation = e.sub->select->collation[0];
                e.collationStrength = e.sub->select->collationStrength[0];
            }
            break;
        default: break;
    }
}

void Planner::resolve(ExprPtr& ep, Scope& scope, unsigned flags)
{
    Expr& e = *ep;
    switch (e.kind) {
        case ExprKind::Column: resolveColumn(ep, scope, flags); return;
        case ExprKind::Function: resolveFunction(ep, scope, flags); return;
        case ExprKind::Window:
            if (!(flags & kAllowWindow))
                error("misuse of window function " + e.name + "()");
            resolveWindow(e, scope, flags);
            return;
        case ExprKind::Subquery:
        case ExprKind::Exists:
        case ExprKind::InSelect:
            if (flags & kNoSubquery)
                error("subqueries prohibited in this context");
            if (e.lhs)
                resolve(e.lhs, scope, flags);
            planSubqueryExpr(e, scope);
            computeExprMeta(e);
            return;
        case ExprKind::Raise:
            if (!scope.trigger) {
                Scope* s = &scope;
                bool ok = false;
                for (; s; s = s->parent)
                    ok = ok || s->trigger;
                if (!ok)
                    error("RAISE() may only be used within a trigger-program");
            }
            return;
        case ExprKind::Like:
            if (LikeKind(e.op) == LikeKind::Regexp || LikeKind(e.op) == LikeKind::Match) {
                const char* fname = LikeKind(e.op) == LikeKind::Regexp ? "regexp" : "match";
                e.fn = findFunction(session_.conn, fname, 2);
                if (!e.fn)
                    error(std::string("no such function: ") + (LikeKind(e.op) == LikeKind::Regexp ? "REGEXP" : "MATCH"));
            }
            break;
        default: break;
    }
    if (e.lhs)
        resolve(e.lhs, scope, flags);
    if (e.rhs)
        resolve(e.rhs, scope, flags);
    if (e.extra)
        resolve(e.extra, scope, flags);
    for (ExprPtr& x : e.list)
        resolve(x, scope, flags);
    computeExprMeta(e);
    if constexpr (kPostgresql) {
        if (e.kind == ExprKind::Binary) {
            pgRetype(ep);
        } else if (e.kind == ExprKind::Cast && !session_.stores.empty() && session_.stores[0].catalog) {
            // x::an_enum or x::a_domain: the value is checked as the type's own.
            if (const UserType* ut = session_.catalog(0).findType(e.name)) {
                ExprPtr f = makeExpr(ExprKind::Function);
                f->name = "pg_user_cast";
                f->begin = e.begin;
                f->end = e.end;
                f->height = e.height;
                ExprPtr name = makeExpr(ExprKind::Literal);
                name->literal = Value(ut->name);
                name->begin = e.begin;
                name->end = e.begin;
                f->list.push_back(std::move(e.lhs));
                f->list.push_back(std::move(name));
                f->fn = findFunction(session_.conn, "pg_user_cast", 2);
                if (!f->fn)
                    error("no such function: pg_user_cast");
                computeExprMeta(*f);
                if (ut->isEnum) {
                    f->pgEnum = ut;
                } else if (ut->base.kind != PgStoreType::None) {
                    f->affinity = affinityOfTypeName(ut->baseType);
                    f->hasAffinity = true;
                }
                ep = std::move(f);
            }
        }
    }
}

namespace {

/// PostgreSQL: whether an expression is json, jsonb or an array, as far as the plan knows.
bool pgJsonish(const Expr& e)
{
    if (e.kind == ExprKind::Column)
        return e.pgJson != 0;
    if (e.kind != ExprKind::Function && e.kind != ExprKind::Aggregate)
        return false;
    static const char* const kNames[] = {
        "pg_json", "pg_array", "json_array", "json_object", "json_group_array", "json_group_object", "pg_to_json",
        "pg_jsonb_set", "pg_json_path", "pg_json_path_array", "->", "json", "jsonb", "json_set", "json_insert",
        "json_replace", "json_remove", "json_patch", "array_append", "array_prepend", "array_cat", "array_remove",
        "string_to_array", "pg_jsonb_concat", "pg_jsonb_minus", "pg_jsonb_delete_path", "jsonb_strip_nulls",
        "json_strip_nulls", "regexp_split_to_array", "regexp_match", "pg_array_fill"};
    for (const char* n : kNames)
        if (equalsNoCase(e.name, n))
            return true;
    return false;
}

}  // namespace

ExprPtr Planner::pgEnumPos(ExprPtr x, const UserType& t)
{
    ExprPtr f = makeExpr(ExprKind::Function);
    f->name = "pg_enum_pos";
    f->begin = x->begin;
    f->end = x->end;
    f->height = x->height + 1;
    std::string labels;
    for (const std::string& l : t.labels) {
        labels += l;
        labels += '\n';
    }
    ExprPtr list = makeExpr(ExprKind::Literal);
    list->literal = Value(std::move(labels));
    ExprPtr name = makeExpr(ExprKind::Literal);
    name->literal = Value(t.name);
    list->begin = list->end = name->begin = name->end = x->begin;
    f->list.push_back(std::move(x));
    f->list.push_back(std::move(list));
    f->list.push_back(std::move(name));
    f->fn = findFunction(session_.conn, "pg_enum_pos", 3);
    if (!f->fn)
        error("no such function: pg_enum_pos");
    computeExprMeta(*f);
    return f;
}

void Planner::pgRetype(ExprPtr& ep)
{
    Expr& e = *ep;
    const BinaryOp op = BinaryOp(e.op);
    if (op == BinaryOp::Lt || op == BinaryOp::Le || op == BinaryOp::Gt || op == BinaryOp::Ge) {
        // Enum values compare by the order of their labels.
        const UserType* t = e.lhs->pgEnum ? e.lhs->pgEnum : e.rhs->pgEnum;
        if (t) {
            e.lhs = pgEnumPos(std::move(e.lhs), *t);
            e.rhs = pgEnumPos(std::move(e.rhs), *t);
            computeExprMeta(e);
        }
        return;
    }
    const char* name = nullptr;
    if (op == BinaryOp::Concat && (pgJsonish(*e.lhs) || pgJsonish(*e.rhs)))
        name = "pg_jsonb_concat";
    else if (op == BinaryOp::Sub && pgJsonish(*e.lhs))
        name = "pg_jsonb_minus";
    if (!name)
        return;
    ExprPtr f = makeExpr(ExprKind::Function);
    f->name = name;
    f->begin = e.begin;
    f->end = e.end;
    f->height = e.height;
    f->list.push_back(std::move(e.lhs));
    f->list.push_back(std::move(e.rhs));
    f->fn = findFunction(session_.conn, name, 2);
    if (!f->fn)
        error(std::string("no such function: ") + name);
    computeExprMeta(*f);
    ep = std::move(f);
}

bool Planner::pgExpandRow(Expr& e, Scope& scope)
{
    if (e.list.size() != 1 || e.list[0]->kind != ExprKind::Column || !e.list[0]->table.empty())
        return false;
    const std::string alias = e.list[0]->name;
    for (Scope* s = &scope; s; s = s->parent) {
        if (!s->sources)
            continue;
        const std::size_t limit = std::min(s->visible, s->sources->size());
        // A column of that name wins over the row.
        for (std::size_t i = 0; i < limit; ++i) {
            const SourceNode& src = (*s->sources)[i];
            for (const std::string& c : src.columns)
                if (equalsNoCase(c, alias))
                    return false;
            if (src.table && src.table->find(alias) >= 0)
                return false;
        }
        for (std::size_t i = 0; i < limit; ++i) {
            const SourceNode& src = (*s->sources)[i];
            if (!equalsNoCase(src.alias, alias))
                continue;
            std::vector<std::string> names;
            std::vector<bool> json;
            if (src.table) {
                for (const Column& c : src.table->columns) {
                    names.push_back(c.name);
                    json.push_back(c.pgStore.kind == PgStoreType::Json || c.pgStore.kind == PgStoreType::Jsonb ||
                                   c.pgStore.kind == PgStoreType::Array);
                }
            } else {
                for (std::size_t k = 0; k < src.columns.size(); ++k)
                    if (k >= src.hidden.size() || !src.hidden[k])
                        names.push_back(src.columns[k]);
            }
            const std::uint32_t at = e.list[0]->begin;
            e.list.clear();
            json.resize(names.size(), false);
            for (std::size_t k = 0; k < names.size(); ++k) {
                const std::string& n = names[k];
                ExprPtr key = makeExpr(ExprKind::Literal);
                key->literal = Value(n);
                key->begin = key->end = at;
                ExprPtr col = makeExpr(ExprKind::Column);
                col->name = n;
                col->table = src.alias;
                col->begin = col->end = at;
                if (json[k]) {
                    // A json or array column is a JSON value in the object, not a string.
                    ExprPtr doc = makeExpr(ExprKind::Function);
                    doc->name = "json";
                    doc->begin = doc->end = at;
                    doc->list.push_back(std::move(col));
                    col = std::move(doc);
                }
                e.list.push_back(std::move(key));
                e.list.push_back(std::move(col));
            }
            e.name = "json_object";
            return true;
        }
    }
    return false;
}

void Planner::resolveColumn(ExprPtr& ep, Scope& scope, unsigned flags)
{
    Expr& e = *ep;
    int depth = 0;
    for (Scope* s = &scope; s; s = s->parent, ++depth) {
        if (!s->sources)
            continue;
        const std::size_t limit = std::min(s->visible, s->sources->size());
        SourceNode* found = nullptr;
        int foundCol = -1;
        int matches = 0;
        for (std::size_t i = 0; i < limit; ++i) {
            SourceNode& src = (*s->sources)[i];
            if (src.kind == SourceNode::Kind::Single)
                continue;
            if (src.qualifiedOnly && e.table.empty())
                continue;
            if (!e.table.empty()) {
                if (!equalsNoCase(src.alias, e.table))
                    continue;
                if (!e.schema.empty() && !equalsNoCase(src.schema, e.schema))
                    continue;
            }
            int col = -1;
            for (std::size_t k = 0; k < src.columns.size(); ++k) {
                if (equalsNoCase(src.columns[k], e.name)) {
                    col = int(k);
                    break;
                }
            }
            if (col < 0 && src.table)
                col = src.table->find(e.name);
            if (col < 0)
                continue;
            // A USING/NATURAL column of a later source coalesces with the
            // earlier one: an unqualified name means the earlier.
            if (e.table.empty() && found) {
                bool linked = false;
                for (const auto& link : src.usingLinks) {
                    if (link.first == col)
                        linked = true;
                }
                if (linked)
                    continue;
            }
            ++matches;
            if (!found) {
                found = &src;
                foundCol = col;
            }
        }
        if (matches > 1)
            throw Error(ErrorCode::AmbiguousColumn, "ambiguous column name: " + e.describe());
        if (!found)
            continue;
        e.slot = int(found->base) + foundCol;
        if (foundCol < int(found->columns.size())) {
            e.affinity = found->affinity[std::size_t(foundCol)];
            e.hasAffinity = true;
            e.collation = found->collation[std::size_t(foundCol)];
            e.collationStrength = 1;
            if (isCustom(e.collation) && !collationLive(e.collation))
                error(std::string("no such collation sequence: ") + toString(e.collation));
            if (found->table && found->table->strict &&
                found->table->columns[std::size_t(foundCol)].strictType == StrictType::Datetime)
                e.strictDatetime = true;
            if constexpr (kPostgresql) {
                if (found->table) {
                    const PgStoreType::Kind k = found->table->columns[std::size_t(foundCol)].pgStore.kind;
                    e.pgJson = k == PgStoreType::Json || k == PgStoreType::Jsonb ? 1 : k == PgStoreType::Array ? 2 : 0;
                    if (k == PgStoreType::Enum)
                        e.pgEnum = found->table->columns[std::size_t(foundCol)].userType;
                }
            }
            if (found->kind == SourceNode::Kind::Table)
                useColumn(*found, std::size_t(foundCol));
            if (found->table && found->table->rowidAlias == foundCol)
                found->needRowid = true;
        } else {
            e.affinity = Affinity::Integer;
            e.hasAffinity = true;
            found->needRowid = true;
        }
        if (e.table.empty()) {
            int rightSlot = -1;
            if (rightLink(*s->sources, e.slot, rightSlot)) {
                const std::string nm = e.name;
                const int left = e.slot;
                ep = coalesceOf(left, rightSlot, nm);
                ep->begin = e.begin;
                ep->end = e.end;
            }
        }
        // An outer reference makes every sub-query between here and there
        // correlated.
        if (depth > 0) {
            for (Scope* t = &scope; t && t != s; t = t->parent) {
                if (t->owner)
                    t->owner->correlated = true;
            }
        }
        return;
    }
    // A result alias may stand in for its expression outside the select list.
    if ((flags & kAllowAlias) && e.table.empty() && scope.resultColumns) {
        for (ResultColumn& rc : *scope.resultColumns) {
            if (rc.expr && !rc.alias.empty() && equalsNoCase(rc.alias, e.name)) {
                ExprPtr copy = copyExpr(*rc.expr, scope.text);
                ep = std::move(copy);
                resolve(ep, scope, flags & ~kAllowAlias);
                return;
            }
        }
    }
    noColumn(e.describe());
}

void Planner::checkDirect(const FunctionDef& def, const std::string& name, const Scope& scope) const
{
    if (!(def.flags & kDirectOnly))
        return;
    bool schema = inSchema_ || !viewsInProgress_.empty();
    for (const Scope* s = &scope; s && !schema; s = s->parent)
        schema = s->trigger;
    if (schema)
        error("unsafe use of " + name + "()");
}

void Planner::resolveFunction(ExprPtr& ep, Scope& scope, unsigned flags)
{
    Expr& e = *ep;
    if constexpr (kPostgresql) {
        if (equalsNoCase(e.name, "pg_to_json"))
            pgExpandRow(e, scope);
    }
    const int argc = int(e.list.size());
    const FunctionDef* def = findFunction(session_.conn, e.name, argc);
    if (!def && session_.conn && session_.conn->tsql.findFunction)
        def = session_.conn->tsql.findFunction(session_, e.name, argc);
    if (!def) {
        std::uint8_t code = 0;
        if (isWindowBuiltin(e.name, code))
            error("misuse of window function " + toLower(e.name) + "()");
        if (hasFunction(session_.conn, e.name))
            error("wrong number of arguments to function " + e.name + "()");
        throw Error(ErrorCode::Unsupported, "no such function: " + e.name);
    }
    if (e.star && !(def->aggregate && equalsNoCase(e.name, "count")))
        error("wrong number of arguments to function " + e.name + "()");
    if ((flags & kOnlyDeterministic) && !(def->flags & kDeterministic))
        error("non-deterministic functions prohibited in this context");
    checkDirect(*def, e.name, scope);
    if (def->aggregate) {
        if (flags & kInAggregate)
            error("misuse of aggregate function " + e.name + "()");
        if (!(flags & kAllowAggregate) || !scope.core)
            error("misuse of aggregate function " + e.name + "()");
        // PostgreSQL: string_agg(DISTINCT x, ','): the first argument is the one that is distinct.
        if (e.distinct && argc != 1 && !kPostgresql)
            error("DISTINCT aggregates must have exactly one argument");
        const unsigned inner = (flags & ~(kAllowWindow | kAllowAlias)) | kInAggregate;
        for (ExprPtr& x : e.list)
            resolve(x, scope, inner);
        if (e.filter)
            resolve(e.filter, scope, inner);
        for (OrderTerm& t : e.orderBy)
            resolve(t.expr, scope, inner);
        if constexpr (kPostgresql) {
            // min and max of an enum: by the order of the labels.
            if (argc == 1 && e.list[0]->pgEnum && (equalsNoCase(e.name, "min") || equalsNoCase(e.name, "max"))) {
                const UserType& t = *e.list[0]->pgEnum;
                e.name = equalsNoCase(e.name, "min") ? "pg_enum_min" : "pg_enum_max";
                ExprPtr pos = pgEnumPos(std::move(e.list[0]), t);
                e.list = std::move(pos->list);
                e.list.pop_back();
                e.pgEnum = &t;
                def = findFunction(session_.conn, e.name, 2);
                if (!def)
                    error("no such function: " + e.name);
            }
        }
        e.kind = ExprKind::Aggregate;
        e.fn = def;
        e.slot = int(allocate(1));
        if (!e.list.empty() && e.list[0]->collationStrength)
            e.collation = e.list[0]->collation;
        AggInfo info;
        info.call = &e;
        info.def = def;
        info.countStar = e.star;
        info.minMax = e.list.size() == 1 && (equalsNoCase(e.name, "min") || equalsNoCase(e.name, "max"));
        e.aggIndex = int(scope.core->aggs.size());
        scope.core->aggs.push_back(info);
        return;
    }
    if (e.distinct)
        error("DISTINCT aggregates must have exactly one argument");
    if (e.filter)
        error("FILTER may not be used with non-aggregate " + e.name + "()");
    if (!e.orderBy.empty())
        error("ORDER BY may not be used with non-aggregate " + e.name + "()");
    for (ExprPtr& x : e.list)
        resolve(x, scope, flags);
    e.fn = def;
    const std::string lname = toLower(e.name);
    if (lname == "coalesce" || lname == "ifnull")
        e.op = kCoalesce;
    else if (lname == "iif")
        e.op = kIif;
    else if (lname == "likely" || lname == "unlikely" || lname == "likelihood")
        e.op = kIdentity;
    // The collation a text-comparing function uses: the first argument's
    // explicit or column collation.
    for (const ExprPtr& x : e.list) {
        if (x->collationStrength == 2) {
            e.collation = x->collation;
            break;
        }
    }
    if (e.collation == Collation::Binary) {
        for (const ExprPtr& x : e.list) {
            if (x->collationStrength == 1) {
                e.collation = x->collation;
                break;
            }
        }
    }
    if (e.op == kIdentity && !e.list.empty()) {
        e.affinity = e.list[0]->affinity;
        e.hasAffinity = e.list[0]->hasAffinity;
    }
    if constexpr (kPostgresql) {
        // jsonb @> jsonb: containment of documents, not of arrays.
        if (equalsNoCase(e.name, "pg_array_contains") && e.list.size() == 2) {
            bool json = false;
            for (const ExprPtr& x : e.list)
                json = json || (pgJsonish(*x) && !(x->kind == ExprKind::Column && x->pgJson == 2) &&
                                !equalsNoCase(x->name, "pg_array") && !equalsNoCase(x->name, "json_array"));
            if (json) {
                e.name = "pg_jsonb_contains";
                e.fn = findFunction(session_.conn, e.name, 2);
            }
        }
    }
}

void Planner::resolveWindow(Expr& e, Scope& scope, unsigned flags)
{
    if (!scope.core)
        error("misuse of window function " + e.name + "()");
    CorePlan& core = *scope.core;
    WinInfo w;
    w.call = &e;
    std::uint8_t code = 0;
    const int argc = int(e.list.size());
    if (isWindowBuiltin(e.name, code)) {
        windowArity(code, e.list.size(), e.name);
        w.builtin = code;
        if (e.filter)
            error("FILTER clause may only be used with aggregate window functions");
    } else {
        const FunctionDef* def = findFunction(session_.conn, e.name, argc);
        if (!def) {
            if (hasFunction(session_.conn, e.name))
                error("wrong number of arguments to function " + e.name + "()");
            throw Error(ErrorCode::Unsupported, "no such function: " + e.name);
        }
        if (!def->aggregate || (def->flags & kNoWindow))
            error(e.name + "() may not be used as a window function");
        checkDirect(*def, e.name, scope);
        if (e.distinct)
            error("DISTINCT is not supported for window functions");
        w.def = def;
        e.fn = def;
    }
    const unsigned inner = (flags & ~(kAllowWindow | kAllowAlias)) | kAllowAggregate;
    for (ExprPtr& x : e.list)
        resolve(x, scope, inner);
    if (e.filter)
        resolve(e.filter, scope, inner);
    if (!e.list.empty() && e.list[0]->collationStrength)
        e.collation = e.list[0]->collation;

    // Merge a named window: OVER name, or OVER (name ...). A named window may itself be built on another
    // (`w2 AS (w1 ORDER BY o)`): the chain is flattened from its far end, and a repeat is an error.
    WindowSpec& spec = *e.window;
    std::function<void(WindowSpec&, bool, std::vector<std::string>&)> mergeBase =
        [&](WindowSpec& target, bool bare, std::vector<std::string>& visiting) {
            if (target.base.empty())
                return;
            WindowSpec* base = nullptr;
            if (core.core) {
                for (NamedWindow& nw : core.core->windows) {
                    if (equalsNoCase(nw.name, target.base))
                        base = &nw.spec;
                }
            }
            if (!base)
                error("no such window: " + target.base);
            const std::string baseName = toLower(target.base);
            if (std::find(visiting.begin(), visiting.end(), baseName) != visiting.end())
                error("circular window reference: " + target.base);
            visiting.push_back(baseName);
            mergeBase(*base, false, visiting);  // the base's own base first
            visiting.pop_back();
            if (!bare && !target.partition.empty())
                error("cannot override PARTITION clause of window " + target.base);
            if (!bare && !base->order.empty() && !target.order.empty())
                error("cannot override ORDER BY clause of window " + target.base);
            if (!bare && base->hasFrame)
                error("cannot override frame specification of window " + target.base);
            // Copy the base's clauses into this spec (re-parsed copies).
            for (const ExprPtr& p : base->partition)
                target.partition.push_back(copyExpr(*p, scope.text));
            if (target.order.empty()) {
                for (const OrderTerm& t : base->order) {
                    OrderTerm c;
                    c.expr = copyExpr(*t.expr, scope.text);
                    c.desc = t.desc;
                    c.nulls = t.nulls;
                    target.order.push_back(std::move(c));
                }
            }
            if (bare || (!target.hasFrame && base->hasFrame)) {
                target.hasFrame = base->hasFrame;
                target.unit = base->unit;
                target.startKind = base->startKind;
                target.endKind = base->endKind;
                if (base->startExpr)
                    target.startExpr = copyExpr(*base->startExpr, scope.text);
                if (base->endExpr)
                    target.endExpr = copyExpr(*base->endExpr, scope.text);
                target.exclude = base->exclude;
            }
            target.base.clear();
        };
    if (!spec.base.empty()) {
        std::vector<std::string> visiting;
        mergeBase(spec, e.literal.type() == Type::Integer, visiting);
    }
    for (ExprPtr& p : spec.partition)
        resolve(p, scope, inner);
    for (OrderTerm& t : spec.order)
        resolve(t.expr, scope, inner);
    if (spec.startExpr)
        resolve(spec.startExpr, scope, inner);
    if (spec.endExpr)
        resolve(spec.endExpr, scope, inner);
    if (spec.hasFrame) {
        if (spec.startKind == FrameBound::UnboundedFollowing ||
            spec.endKind == FrameBound::UnboundedPreceding ||
            (spec.startKind == FrameBound::CurrentRow && spec.endKind == FrameBound::Preceding) ||
            (spec.startKind == FrameBound::Following &&
             (spec.endKind == FrameBound::Preceding || spec.endKind == FrameBound::CurrentRow)))
            error("unsupported frame specification");
        if (spec.unit == FrameUnit::Range &&
            (spec.startKind == FrameBound::Preceding || spec.startKind == FrameBound::Following ||
             spec.endKind == FrameBound::Preceding || spec.endKind == FrameBound::Following) &&
            spec.order.size() != 1)
            error("RANGE with offset PRECEDING/FOLLOWING requires exactly one ORDER BY term");
    }
    e.slot = int(allocate(1));
    // Windows with identical PARTITION BY/ORDER BY/frame share one sort.
    w.spec = &spec;
    w.specIndex = core.windowSpecs.size();
    for (std::size_t i = 0; i < core.windowSpecs.size(); ++i) {
        const WindowSpec& o = *core.windowSpecs[i];
        bool same = o.partition.size() == spec.partition.size() && o.order.size() == spec.order.size();
        for (std::size_t k = 0; same && k < o.partition.size(); ++k)
            same = sameExpr(*o.partition[k], *spec.partition[k]);
        for (std::size_t k = 0; same && k < o.order.size(); ++k)
            same = sameExpr(*o.order[k].expr, *spec.order[k].expr) && o.order[k].desc == spec.order[k].desc &&
                   o.order[k].nulls == spec.order[k].nulls;
        if (same) {
            w.specIndex = i;
            break;
        }
    }
    if (w.specIndex == core.windowSpecs.size())
        core.windowSpecs.push_back(&spec);
    core.windows.push_back(w);
}

void Planner::planSubqueryExpr(Expr& e, Scope& scope)
{
    SubqueryPlan::Kind kind = e.kind == ExprKind::Exists   ? SubqueryPlan::Kind::Exists
                              : e.kind == ExprKind::InSelect ? SubqueryPlan::Kind::In
                                                             : SubqueryPlan::Kind::Scalar;
    SubqueryPlan* sub = newSubquery(kind);
    sub->select = planSelect(*e.select, &scope, scope.text, sub);
    sub->width = sub->select->columns;
    e.sub = sub;
    if (kind == SubqueryPlan::Kind::Scalar) {
        // A multi-column scalar sub-query is only valid as a row value.
        return;
    }
    if (kind == SubqueryPlan::Kind::In) {
        std::size_t lhsWidth = 1;
        std::vector<const Expr*> lhs;
        if (e.lhs->kind == ExprKind::RowValue) {
            lhsWidth = e.lhs->list.size();
            for (const ExprPtr& x : e.lhs->list)
                lhs.push_back(x.get());
        } else {
            lhs.push_back(e.lhs.get());
        }
        if (lhsWidth != sub->width)
            error("sub-select returns " + std::to_string(sub->width) + " columns - expected " +
                  std::to_string(lhsWidth));
        for (std::size_t i = 0; i < lhsWidth; ++i) {
            Expr rhs;
            rhs.affinity = sub->select->affinity[i];
            rhs.hasAffinity = sub->select->hasAffinity[i];
            rhs.collation = sub->select->collation[i];
            rhs.collationStrength = sub->select->collationStrength[i];
            sub->keyAffinity.push_back(comparisonAffinity(*lhs[i], rhs));
            sub->rowAffinity.push_back(comparisonAffinity(rhs, *lhs[i]));
            // For IN, the left operand's collation decides.
            sub->keyCollation.push_back(lhs[i]->collationStrength ? lhs[i]->collation
                                                                  : comparisonCollation(*lhs[i], rhs));
        }
    }
}

// --------------------------------------------------------------- FROM ----

SubqueryPlan* Planner::planCte(CteDef& d, Scope& scope)
{
    if (d.plan)
        return d.plan;
    NestingGuard nesting(nesting_);
    SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
    d.plan = sub;
    d.planning = true;
    SelectStmt& s = *d.cte->select;
    Scope* home = d.home ? d.home : &scope;

    std::size_t firstRecursive = s.cores.size();
    if (d.recursive) {
        std::function<bool(const std::vector<FromItem>&)> refs = [&](const std::vector<FromItem>& from) {
            for (const FromItem& f : from) {
                if (f.kind == FromItem::Kind::Table && f.schema.empty() &&
                    equalsNoCase(f.name, d.cte->name))
                    return true;
                if (f.kind == FromItem::Kind::Group && refs(f.group))
                    return true;
            }
            return false;
        };
        for (std::size_t i = 0; i < s.cores.size(); ++i) {
            if (refs(s.cores[i].from)) {
                firstRecursive = i;
                break;
            }
        }
    }

    if (firstRecursive == s.cores.size()) {
        sub->select = planSelect(s, home, d.text, sub);
        sub->width = sub->select->columns;
        // Single-use non-recursive CTEs (unless explicitly AS MATERIALIZED) can
        // have outer WHERE / join predicates pushed directly into their scans.
        sub->exclusive = (d.refs == 1 && d.cte->materialized != 1);
    } else {
        if (firstRecursive == 0)
            error("recursive reference in a subquery: " + d.cte->name);
        if (s.ops[firstRecursive - 1] != CompoundOp::UnionAll &&
            s.ops[firstRecursive - 1] != CompoundOp::Union)
            error("recursive reference in a subquery: " + d.cte->name);
        // Split into the initial select and the recursive one.
        auto initial = std::make_unique<SelectStmt>();
        auto rec = std::make_unique<SelectStmt>();
        for (std::size_t i = 0; i < s.cores.size(); ++i) {
            if (i < firstRecursive) {
                initial->cores.push_back(std::move(s.cores[i]));
                if (i > 0)
                    initial->ops.push_back(s.ops[i - 1]);
            } else {
                rec->cores.push_back(std::move(s.cores[i]));
                if (i > firstRecursive)
                    rec->ops.push_back(s.ops[i - 1]);
            }
        }
        sub->recursiveUnionAll = s.ops[firstRecursive - 1] == CompoundOp::UnionAll;
        for (CompoundOp& op : rec->ops)
            op = CompoundOp::UnionAll;
        sub->select = planSelect(*initial, home, d.text, sub);
        sub->width = sub->select->columns;
        d.names = d.cte->columns.empty() ? sub->select->subNames : d.cte->columns;
        if (d.names.size() != sub->width)
            error("table " + d.cte->name + " has " + std::to_string(sub->width) +
                  " values for " + std::to_string(d.names.size()) + " columns");
        sub->recursive = planSelect(*rec, home, d.text, sub);
        if (sub->recursive->columns != sub->width)
            error("SELECTs to the left and right of UNION do not have the same number of result columns");
        // ORDER BY and LIMIT of a recursive CTE govern the queue.
        for (OrderTerm& t : s.order) {
            std::size_t col = sub->width;
            if (t.expr->kind == ExprKind::Literal && t.expr->literal.type() == Type::Integer) {
                const std::int64_t k = t.expr->literal.integer();
                if (k >= 1 && std::size_t(k) <= sub->width)
                    col = std::size_t(k - 1);
            } else if (t.expr->kind == ExprKind::Column && t.expr->table.empty()) {
                for (std::size_t i = 0; i < d.names.size(); ++i) {
                    if (equalsNoCase(d.names[i], t.expr->name))
                        col = i;
                }
            }
            if (col >= sub->width)
                error("ORDER BY term of a recursive CTE must name a result column");
            sub->queueOrder.push_back(col);
            sub->queueDesc.push_back(t.desc);
        }
        Scope none;
        none.parent = home;
        none.text = d.text;
        if (s.limit) {
            resolve(s.limit, none, 0);
            sub->limit = s.limit.get();
        }
        if (s.offset) {
            resolve(s.offset, none, 0);
            sub->offset = s.offset.get();
        }
        prog_.ownedSelects.push_back(std::move(initial));
        prog_.ownedSelects.push_back(std::move(rec));
    }
    if (!d.cte->columns.empty()) {
        if (d.cte->columns.size() != sub->width)
            error("table " + d.cte->name + " has " + std::to_string(sub->width) +
                  " values for " + std::to_string(d.cte->columns.size()) + " columns");
        for (std::size_t i = 0; i < sub->width; ++i)
            sub->select->subNames[i] = d.cte->columns[i];
    }
    d.planning = false;
    return sub;
}

SubqueryPlan* Planner::planView(const View& v, std::size_t store)
{
    NestingGuard nesting(nesting_);
    (void)store;
    for (const std::string& n : viewsInProgress_) {
        if (equalsNoCase(n, v.name))
            error("view " + v.name + " is circularly defined");
    }
    viewsInProgress_.push_back(v.name);
    prog_.extraTexts.push_back(std::make_unique<std::string>(v.sql));
    const std::string& text = *prog_.extraTexts.back();
    prog_.extraAsts.push_back(std::make_unique<StatementNode>(parseOne(text)));
    auto& def = std::get<CreateViewStmt>(prog_.extraAsts.back()->body);
    SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
    sub->select = planSelect(*def.select, nullptr, text, sub);
    sub->width = sub->select->columns;
    sub->exclusive = true;
    if (!def.columns.empty()) {
        if (def.columns.size() != sub->width)
            error("expected " + std::to_string(def.columns.size()) + " columns for '" + v.name +
                  "' but got " + std::to_string(sub->width));
        for (std::size_t i = 0; i < sub->width; ++i)
            sub->select->subNames[i] = def.columns[i];
    }
    viewsInProgress_.pop_back();
    return sub;
}

/// AS t(a, b): the visible columns of a source take the names, in order.
void Planner::nameColumns(SourceNode& src, const FromItem& item)
{
    if (item.columnNames.empty())
        return;
    std::size_t k = 0;
    for (std::size_t i = 0; i < src.columns.size() && k < item.columnNames.size(); ++i) {
        if (i < src.hidden.size() && src.hidden[i])
            continue;
        src.columns[i] = item.columnNames[k++];
    }
    if (k < item.columnNames.size())
        error("table \"" + (item.alias.empty() ? item.name : item.alias) + "\" has " + std::to_string(k) +
              " columns available but " + std::to_string(item.columnNames.size()) + " columns specified");
}

void Planner::addSource(FromItem& item, CorePlan& core, Scope& scope)
{
    if (item.kind == FromItem::Kind::Group) {
        const std::size_t first = core.sources.size();
        for (FromItem& g : item.group)
            addSource(g, core, scope);
        if (core.sources.size() > first)
            core.sources[first].join = item.join;
        return;
    }
    SourceNode src;
    src.join = item.join;
    src.indexedBy = item.indexedBy;
    src.notIndexed = item.notIndexed;
    if (item.kind == FromItem::Kind::Subquery) {
        src.kind = SourceNode::Kind::Rows;
        SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
        if (item.lateral) {
            // LATERAL: the sub-query reads the items to its left, and runs again for each of their rows.
            const std::size_t saved = scope.visible;
            scope.visible = core.sources.size();
            sub->select = planSelect(*item.subquery, &scope, scope.text, sub);
            scope.visible = saved;
        } else {
            sub->select = planSelect(*item.subquery, scope.parent, scope.text, sub);
        }
        sub->width = sub->select->columns;
        sub->exclusive = true;
        src.rows = sub;
        src.alias = item.alias;
        src.name = item.alias;
        setSourceFromSelect(src, *sub->select);
        core.sources.push_back(std::move(src));
        return;
    }
    if (item.kind == FromItem::Kind::Function) {
        if (item.name.size() > 7 && equalsNoCase(item.name.substr(0, 7), "pragma_")) {
            SubqueryPlan* sub = planPragmaFunction(item.name.substr(7), item.args, scope);
            src.kind = SourceNode::Kind::Rows;
            src.rows = sub;
            src.name = item.name;
            src.alias = item.alias.empty() ? item.name : item.alias;
            setSourceFromSelect(src, *sub->select);
            for (std::size_t k = 0; k < src.columns.size(); ++k)
                src.hidden[k] = src.columns[k] == "arg" || src.columns[k] == "schema";
            core.sources.push_back(std::move(src));
            return;
        }
        const TableFunctionDef* fn = FunctionRegistry::builtins().findTable(item.name);
        if (!fn && session_.conn && session_.conn->tsql.findTableFunction)
            fn = session_.conn->tsql.findTableFunction(session_, item.name);
        if (!fn)
            throw Error(ErrorCode::NoSuchTable, "no such table: " + item.name);
        if (int(item.args.size()) > fn->maxArgs)
            error("too many arguments on " + item.name + "() - max " + std::to_string(fn->maxArgs));
        if (int(item.args.size()) < fn->minArgs)
            error("too few arguments on " + item.name + "()");
        src.kind = SourceNode::Kind::Function;
        src.function = fn;
        src.name = item.name;
        src.alias = item.alias.empty() ? item.name : item.alias;
        for (std::size_t i = 0; i < fn->columns.size(); ++i) {
            src.columns.push_back(fn->columns[i]);
            src.affinity.push_back(Affinity::Blob);
            src.collation.push_back(kDefaultCollation);
            src.hidden.push_back(int(i) >= fn->hiddenStart);
        }
        if (item.ordinality) {
            src.columns.push_back("ordinality");
            src.affinity.push_back(Affinity::Integer);
            src.collation.push_back(kDefaultCollation);
            src.hidden.push_back(false);
            src.ordinality = true;
        }
        if (item.aliasNamesColumn && item.columnNames.empty()) {
            int visible = 0;
            for (std::size_t i = 0; i < fn->columns.size(); ++i)
                visible += int(i) < fn->hiddenStart;
            if (visible == 1)
                src.columns[0] = item.alias;
        }
        nameColumns(src, item);
        src.width = src.columns.size();
        src.base = allocate(src.width);
        // Arguments may read the sources to the left (and outer queries).
        const std::size_t saved = scope.visible;
        scope.visible = core.sources.size();
        for (ExprPtr& a : item.args) {
            resolve(a, scope, 0);
            src.args.push_back(a.get());
        }
        scope.visible = saved;
        core.sources.push_back(std::move(src));
        return;
    }

    // A CTE in scope, a table, a view, or a schema table.
    CteDef* cte = nullptr;
    if (item.schema.empty()) {
        for (Scope* s = &scope; s && !cte; s = s->parent) {
            for (CteDef* d : s->ctes) {
                if (equalsNoCase(d->cte->name, item.name)) {
                    cte = d;
                    break;
                }
            }
        }
    }
    if (cte) {
        src.name = cte->cte->name;
        src.alias = item.alias.empty() ? cte->cte->name : item.alias;
        if (cte->planning) {
            if (!cte->recursive || cte->names.empty())
                error("circular reference: " + cte->cte->name);
            src.kind = SourceNode::Kind::Recursive;
            src.rows = cte->plan;
            for (const std::string& n : cte->names) {
                src.columns.push_back(n);
                src.affinity.push_back(Affinity::Blob);
                src.collation.push_back(Collation::Binary);
                src.hidden.push_back(false);
            }
            src.width = cte->names.size();
            src.base = allocate(src.width);
            core.sources.push_back(std::move(src));
            return;
        }
        SubqueryPlan* sub = planCte(*cte, scope);
        src.kind = SourceNode::Kind::Rows;
        src.rows = sub;
        setSourceFromSelect(src, *sub->select);
        core.sources.push_back(std::move(src));
        return;
    }
    std::size_t store = 0;
    if (item.schema.empty() && item.name.size() > 7 && equalsNoCase(item.name.substr(0, 7), "pragma_") &&
        !findTable(item.schema, item.name, store)) {
        // A table-valued pragma may be named without its parentheses.
        item.kind = FromItem::Kind::Function;
        addSource(item, core, scope);
        return;
    }
    if (const Table* t = findTable(item.schema, item.name, store)) {
        SourceNode& added = addTableSource(core.sources, *t, store, item.alias);
        nameColumns(added, item);
        added.join = item.join;
        added.indexedBy = item.indexedBy;
        added.notIndexed = item.notIndexed;
        if (!item.indexedBy.empty()) {
            bool ok = false;
            for (const Index* ix : t->indexes)
                ok = ok || equalsNoCase(ix->name, item.indexedBy);
            if (!ok)
                error("no such index: " + item.indexedBy);
        }
        return;
    }
    for (std::size_t i = 0; i < session_.stores.size(); ++i) {
        if (!session_.stores[i].catalog)
            continue;
        if (!item.schema.empty() && !equalsNoCase(session_.stores[i].name, item.schema))
            continue;
        if (const View* view = session_.catalog(i).findView(item.name)) {
            SubqueryPlan* sub = planView(*view, i);
            src.kind = SourceNode::Kind::Rows;
            src.rows = sub;
            src.name = view->name;
            src.alias = item.alias.empty() ? view->name : item.alias;
            setSourceFromSelect(src, *sub->select);
            core.sources.push_back(std::move(src));
            return;
        }
    }
    if (SubqueryPlan* sys = planSchemaTable(item.schema, item.name)) {
        src.kind = SourceNode::Kind::Rows;
        src.rows = sys;
        src.name = item.name;
        src.alias = item.alias.empty() ? item.name : item.alias;
        setSourceFromSelect(src, *sys->select);
        core.sources.push_back(std::move(src));
        return;
    }
    throw Error(ErrorCode::NoSuchTable,
                "no such table: " + (item.schema.empty() ? "" : item.schema + ".") + item.name);
}

void Planner::planFrom(std::vector<FromItem>& from, CorePlan& core, Scope& scope)
{
    core.slotBegin = prog_.frameSize;
    // Flatten parenthesized joins, remembering which FromItem each source
    // came from so its ON/USING can be applied.
    struct Entry
    {
        std::size_t source;
        FromItem* item;
    };
    std::vector<Entry> entries;
    // A parenthesized join contributes its own sources (and their ON
    // clauses); the group's join type goes to its first source and the
    // group's ON to its last.
    std::vector<std::pair<std::size_t, FromItem*>> groupOns;
    std::function<void(std::vector<FromItem>&)> walk = [&](std::vector<FromItem>& items) {
        for (FromItem& f : items) {
            const std::size_t before = core.sources.size();
            if (f.kind == FromItem::Kind::Group) {
                walk(f.group);
                if (core.sources.size() > before) {
                    core.sources[before].join = f.join;
                    if (f.on || !f.usingColumns.empty() || f.natural)
                        groupOns.emplace_back(core.sources.size() - 1, &f);
                }
                continue;
            }
            addSource(f, core, scope);
            if (core.sources.size() > before)
                entries.push_back({core.sources.size() - 1, &f});
        }
    };
    walk(from);
    for (auto& g : groupOns)
        entries.push_back({g.first, g.second});
    core.slotEnd = prog_.frameSize;
    for (SourceNode& s : core.sources) {
        if (s.join == JoinType::Right || s.join == JoinType::Full)
            core.hasRightJoin = true;
    }
    for (const Entry& en : entries) {
        const std::size_t d = en.source;
        FromItem& item = *en.item;
        SourceNode& right = core.sources[d];
        // USING / NATURAL: equality terms plus coalescing links.
        std::vector<std::string> names = item.usingColumns;
        if (item.natural) {
            for (std::size_t k = 0; k < right.columns.size(); ++k) {
                if (right.hidden[k])
                    continue;
                bool found = false;
                for (std::size_t l = 0; l < d && !found; ++l) {
                    const SourceNode& left = core.sources[l];
                    for (std::size_t m = 0; m < left.columns.size(); ++m)
                        found = found || (!left.hidden[m] && equalsNoCase(left.columns[m], right.columns[k]));
                }
                if (found)
                    names.push_back(right.columns[k]);
            }
        }
        for (const std::string& n : names) {
            int rcol = -1;
            for (std::size_t k = 0; k < right.columns.size(); ++k) {
                if (equalsNoCase(right.columns[k], n)) {
                    rcol = int(k);
                    break;
                }
            }
            SourceNode* lsrc = nullptr;
            int lcol = -1;
            for (std::size_t l = 0; l < d && !lsrc; ++l) {
                SourceNode& left = core.sources[l];
                for (std::size_t m = 0; m < left.columns.size(); ++m) {
                    if (equalsNoCase(left.columns[m], n)) {
                        lsrc = &left;
                        lcol = int(m);
                        break;
                    }
                }
            }
            if (rcol < 0 || !lsrc)
                error("cannot join using column " + n + " - column not present in both tables");
            right.usingLinks.emplace_back(rcol, int(lsrc->base) + lcol);
            auto column = [](SourceNode& src, int col, const std::string& nm) {
                ExprPtr c = makeExpr(ExprKind::Column);
                c->slot = int(src.base) + col;
                c->name = nm;
                c->affinity = src.affinity[std::size_t(col)];
                c->hasAffinity = true;
                c->collation = src.collation[std::size_t(col)];
                c->collationStrength = 1;
                if (src.kind == SourceNode::Kind::Table)
                    useColumn(src, std::size_t(col));
                return c;
            };
            ExprPtr eq = makeExpr(ExprKind::Binary);
            eq->op = std::uint8_t(BinaryOp::Eq);
            eq->lhs = column(*lsrc, lcol, n);
            eq->rhs = column(right, rcol, n);
            eq->collation = comparisonCollation(*eq->lhs, *eq->rhs);
            right.onTerms.push_back(eq.get());
            prog_.owned.push_back(std::move(eq));
        }
        if (item.on) {
            if (d == 0)
                error("a JOIN clause is required before ON");
            const std::size_t saved = scope.visible;
            scope.visible = d + 1;
            resolve(item.on, scope, 0);
            scope.visible = saved;
            if (containsKind(item.on.get(), ExprKind::Aggregate))
                error("misuse of aggregate function in ON clause");
            conjuncts(item.on.get(), right.onTerms);
        }
    }
}

namespace {

/// The source (by position in `core.sources`) that holds `slot`, or -1.
int sourceOfSlot(const CorePlan& core, int slot)
{
    for (std::size_t d = 0; d < core.sources.size(); ++d) {
        const SourceNode& s = core.sources[d];
        if (std::size_t(slot) >= s.base && std::size_t(slot) < s.base + s.width)
            return int(d);
    }
    return -1;
}

/// The sources an expression reads, as a bit set over core.sources positions
/// (a correlated sub-query reads them all).
void sourcesRead(const CorePlan& core, const Expr* x, std::vector<bool>& out, bool& all)
{
    if (!x)
        return;
    if (x->kind == ExprKind::Column || x->kind == ExprKind::Slot) {
        const int d = sourceOfSlot(core, x->slot);
        if (d >= 0)
            out[std::size_t(d)] = true;
    }
    if (x->sub && x->sub->correlated)
        all = true;
    sourcesRead(core, x->lhs.get(), out, all);
    sourcesRead(core, x->rhs.get(), out, all);
    sourcesRead(core, x->extra.get(), out, all);
    for (const ExprPtr& y : x->list)
        sourcesRead(core, y.get(), out, all);
}

/// Inner joins may run in any order; anything else keeps the written order.
bool reorderable(const CorePlan& core)
{
    if (core.sources.size() < 2 || core.hasRightJoin)
        return false;
    for (std::size_t d = 0; d < core.sources.size(); ++d) {
        const SourceNode& s = core.sources[d];
        if (s.kind != SourceNode::Kind::Table && s.kind != SourceNode::Kind::Rows)
            return false;
        if (d > 0 && s.join != JoinType::Inner)
            return false;
    }
    return true;
}

}  // namespace

namespace {

/// `e` reads no slot of an enclosing query, calls nothing volatile and holds
/// no correlated sub-query (nor, with `noRaise`, a RAISE): its value depends
/// only on the sources of this core it reads.
bool selfContained(const CorePlan& core, const Expr* e, bool noRaise)
{
    if (!e)
        return true;
    if ((e->kind == ExprKind::Column || e->kind == ExprKind::Slot) && std::size_t(e->slot) < core.slotBegin)
        return false;
    if (e->kind == ExprKind::Function && e->fn && !(e->fn->flags & kDeterministic))
        return false;
    if (e->sub && e->sub->correlated)
        return false;
    if (noRaise && e->kind == ExprKind::Raise)
        return false;
    if (!selfContained(core, e->lhs.get(), noRaise) || !selfContained(core, e->rhs.get(), noRaise) ||
        !selfContained(core, e->extra.get(), noRaise))
        return false;
    for (const ExprPtr& y : e->list) {
        if (!selfContained(core, y.get(), noRaise))
            return false;
    }
    return true;
}

/// Usable as one side of a hash-join key: deterministic, no sub-query, no
/// enclosing-query slot, so evaluating it once per row it belongs to changes
/// nothing.
bool plainKeySide(const CorePlan& core, const Expr* x)
{
    if (!x)
        return true;
    if (x->sub || x->select || x->kind == ExprKind::Raise || x->kind == ExprKind::RowValue ||
        (x->kind == ExprKind::Function && (!x->fn || !(x->fn->flags & kDeterministic))) ||
        ((x->kind == ExprKind::Column || x->kind == ExprKind::Slot) && std::size_t(x->slot) < core.slotBegin))
        return false;
    if (!plainKeySide(core, x->lhs.get()) || !plainKeySide(core, x->rhs.get()) || !plainKeySide(core, x->extra.get()))
        return false;
    for (const ExprPtr& z : x->list) {
        if (!plainKeySide(core, z.get()))
            return false;
    }
    return true;
}

/// Decides, for each source after the first, whether its rows can be read
/// once per execution and replayed (a table whose access path does not depend
/// on earlier sources), and which equality terms between it and earlier
/// sources can key a hash over those rows -- or over the materialized rows of
/// a sub-query, view or CTE -- so each outer row visits only its matches.
/// Inner and LEFT joins; RIGHT and FULL keep the plain loop.
void markCacheable(CorePlan& core)
{
    const std::size_t n = core.sources.size();
    for (std::size_t d = 1; d < n; ++d) {
        SourceNode& s = core.sources[d];
        s.cacheable = false;
        s.hashRows = false;
        s.localFilters.clear();
        s.joinFilters.clear();
        s.hashInner.clear();
        s.hashOuter.clear();
        s.hashInnerAffinity.clear();
        s.hashOuterAffinity.clear();
        s.hashCollation.clear();
        const bool inner = s.join == JoinType::Inner;
        if (!inner && s.join != JoinType::Left)
            continue;
        const bool table = s.kind == SourceNode::Kind::Table;
        if (!table && !(s.kind == SourceNode::Kind::Rows && s.rows && !s.rows->correlated))
            continue;
        // Which sources of this core an expression reads.
        auto reads = [&](const Expr* e, std::vector<bool>& r) {
            bool all = false;
            r.assign(n, false);
            sourcesRead(core, e, r, all);
            return !all;
        };
        std::vector<bool> r;
        if (table) {
            const AccessPath& ap = s.access;
            auto constant = [&](const Expr* e) {
                if (!e)
                    return true;
                if (!reads(e, r))
                    return false;
                for (bool b : r) {
                    if (b)
                        return false;
                }
                // Outer-scope slots change between runs of a correlated query.
                return selfContained(core, e, false);
            };
            bool ok = constant(ap.low) && constant(ap.high) && constant(ap.inList) && !ap.inSelect;
            for (const Expr* e : ap.equals)
                ok = ok && constant(e);
            if (!ok)
                continue;
        }
        // The terms that decide whether a row of this source joins: its ON
        // terms, and for an inner join the WHERE terms placed at its level
        // too. A LEFT join's WHERE terms run after the match (and on the
        // NULL row), so they stay out.
        std::vector<Expr*> terms = s.onTerms;
        if (inner)
            terms.insert(terms.end(), core.levelFilters[d].begin(), core.levelFilters[d].end());
        for (Expr* t : terms) {
            bool local = false;
            if (table && reads(t, r)) {
                local = true;
                for (std::size_t o = 0; o < n && local; ++o)
                    local = o == d || !r[o];
                // Local and free of outer references and volatile calls.
                local = local && selfContained(core, t, true);
            }
            (local ? s.localFilters : s.joinFilters).push_back(t);
        }
        s.cacheable = table;
        auto readsOnly = [&](const Expr* x, bool self) {
            if (!reads(x, r))
                return false;
            bool any = false;
            for (std::size_t o = 0; o < n; ++o) {
                if (!r[o])
                    continue;
                if (self ? o != d : o >= d)
                    return false;
                any = true;
            }
            return any;
        };
        for (const Expr* t : s.joinFilters) {
            if (t->kind != ExprKind::Binary || BinaryOp(t->op) != BinaryOp::Eq)
                continue;
            const Expr* a = t->lhs.get();
            const Expr* b = t->rhs.get();
            if (!plainKeySide(core, a) || !plainKeySide(core, b) || a->strictDatetime || b->strictDatetime)
                continue;
            if (readsOnly(b, true) && readsOnly(a, false))
                std::swap(a, b);
            else if (!(readsOnly(a, true) && readsOnly(b, false)))
                continue;
            s.hashInner.push_back(a);
            s.hashOuter.push_back(b);
            s.hashInnerAffinity.push_back(comparisonAffinity(*a, *b));
            s.hashOuterAffinity.push_back(comparisonAffinity(*b, *a));
            s.hashCollation.push_back(t->collation);
        }
        s.hashRows = !table && !s.hashInner.empty();
    }
}

/// One part of the key a table source's access path walks, in key order.
/// `plain`: ascending and BINARY, so key order is SQL order for it.
struct WalkedPart
{
    int column;  ///< the rowid is the column past the table's last
    bool plain;
    bool rowKey;  ///< the row key an index entry ends with
};

/// The parts of the key or index `s` reads, up to the first expression part;
/// an index's entries then continue with the row key.
std::vector<WalkedPart> walkedParts(const SourceNode& s)
{
    const Table& t = *s.table;
    const int rowid = int(t.columns.size());
    std::vector<WalkedPart> parts;
    auto key = [&](bool rowKey) {
        if (t.keyedByRowid()) {
            parts.push_back({rowid, true, rowKey});
            return;
        }
        for (std::size_t i = 0; i < t.primaryKey.size(); ++i)
            parts.push_back(
                {t.primaryKey[i], t.pkCollation[i] == Collation::Binary && !t.pkDesc[i], rowKey});
    };
    switch (s.access.kind) {
        case AccessPath::Kind::Scan: break;
        case AccessPath::Kind::Rowid:
        case AccessPath::Kind::Key: key(false); break;
        case AccessPath::Kind::Index: {
            bool expression = false;
            for (const IndexPart& p : s.access.index->parts) {
                expression = p.column == -1;
                if (expression)
                    break;
                parts.push_back({p.column == -2 ? rowid : p.column,
                                 p.collation == Collation::Binary && !p.desc, false});
            }
            if (!expression)
                key(true);
            break;
        }
    }
    for (WalkedPart& p : parts) {
        if (t.rowidAlias >= 0 && p.column == t.rowidAlias)
            p.column = rowid;
    }
    return parts;
}

/// The column of `s` that `e` is a bare reference to (the rowid alias as the
/// rowid), or -1.
int walkedColumn(const SourceNode& s, const Expr* e)
{
    if (e->kind != ExprKind::Column || e->slot < 0 || std::size_t(e->slot) < s.base ||
        std::size_t(e->slot) >= s.base + s.width)
        return -1;
    const int col = int(std::size_t(e->slot) - s.base);
    return s.table->rowidAlias >= 0 && col == s.table->rowidAlias ? int(s.table->columns.size())
                                                                  : col;
}

/// A lone table source whose access path is a plain window: Key, Rowid or
/// Index access with no IN list.
SourceNode* windowedSource(CorePlan& p)
{
    if (p.sources.size() != 1 || p.sources[0].kind != SourceNode::Kind::Table)
        return nullptr;
    SourceNode& s = p.sources[0];
    if (s.access.kind == AccessPath::Kind::Scan || s.access.inList || s.access.inSelect || !s.onTerms.empty())
        return nullptr;
    return &s;
}

/// Drops an ORDER BY the access path already delivers: one table read
/// through its key or an index, ordered by the parts after the pinned ones
/// (pinned parts may appear anywhere: each holds one value), all ascending
/// and BINARY. Rows then arrive in order and the stable sort would leave them
/// as they are. All descending works the same over a backward walk, when the
/// terms reach the end of a unique key so that no two rows tie.
void elideOrder(SelectPlan& sp)
{
    if (sp.order.empty() || sp.cores.size() != 1)
        return;
    CorePlan& p = sp.cores[0];
    if (p.aggregate || !p.windows.empty() || p.distinct || !p.values.empty())
        return;
    SourceNode* s = windowedSource(p);
    // DISTINCT ON keeps its key in sp.distinctOn, so the sort can go when the walk gives the order.
    if (!s)
        return;
    const std::vector<WalkedPart> parts = walkedParts(*s);
    const std::size_t pinned = s->access.equals.size();
    std::size_t next = pinned;
    int desc = -1;
    for (const SelectPlan::SortKey& k : sp.order) {
        const int col = walkedColumn(*s, p.outputs[k.column]);
        if (col < 0 || k.collation != Collation::Binary)
            return;
        bool constant = false;
        for (std::size_t i = 0; i < pinned && i < parts.size(); ++i)
            constant = constant || (parts[i].column == col && parts[i].plain);
        if (constant)
            continue;
        if (next >= parts.size() || parts[next].column != col || !parts[next].plain)
            return;
        // NULLs come first in key order: the default for ASC, last for DESC. Where they go does not matter for
        // a column that holds none (PostgreSQL puts them the other way by default). A column holds none when it
        // is the rowid, is NOT NULL, or is the part the walk's range bounds (a comparison with NULL is never true).
        const bool ranged = (s->access.low || s->access.high) && pinned < parts.size() && parts[pinned].column == col;
        const bool noNulls =
            ranged || col == int(s->table->columns.size()) || s->table->columns[std::size_t(col)].notNull;
        if (!noNulls && k.nulls != 0 && k.nulls != (k.desc ? 2 : 1))
            return;
        if (desc >= 0 && desc != int(k.desc))
            return;
        desc = int(k.desc);
        ++next;
    }
    if (desc == 1) {
        if (s->access.kind == AccessPath::Kind::Index || next != parts.size())
            return;
        s->reverse = true;
    }
    sp.order.clear();
}

}  // namespace

namespace {

/// May `e`, a term of an outer query over the sub-query source `s` whose
/// plain core is `inner`, be evaluated inside that sub-query instead: it
/// reads constants, parameters and columns of `s` that are bare columns
/// there, through operators and deterministic functions only. `reads` is set
/// when it reads at least one such column.
bool pushable(const Expr* e, const SourceNode& s, const CorePlan& inner, bool& reads, std::size_t outerBelow = 0)
{
    if (!e)
        return true;
    if (e->sub || e->select || e->window || e->filter || !e->orderBy.empty())
        return false;
    switch (e->kind) {
        case ExprKind::Literal:
        case ExprKind::Parameter: break;
        case ExprKind::Column: {
            // With `outerBelow`: a column in a frame slot below it is a value
            // the sub-query finds set when it runs, like any outer reference.
            if (e->slot >= 0 && std::size_t(e->slot) < outerBelow)
                break;
            if (e->slot < 0 || std::size_t(e->slot) < s.base || std::size_t(e->slot) >= s.base + s.width)
                return false;
            const std::size_t k = std::size_t(e->slot) - s.base;
            if (k >= inner.visible || k >= inner.outputs.size() || inner.outputs[k]->kind != ExprKind::Column ||
                inner.outputs[k]->slot < 0)
                return false;
            reads = true;
            break;
        }
        case ExprKind::Unary:
        case ExprKind::Binary:
        case ExprKind::Is:
        case ExprKind::Between:
        case ExprKind::InList:
        case ExprKind::Collate:
        case ExprKind::Cast:
        case ExprKind::Case: break;
        case ExprKind::Like:
            if (e->fn)
                return false;  // REGEXP and MATCH call a function the application supplies
            break;
        case ExprKind::Function:
            if (!e->fn || !(e->fn->flags & kDeterministic))
                return false;
            break;
        default: return false;
    }
    if (!pushable(e->lhs.get(), s, inner, reads, outerBelow) || !pushable(e->rhs.get(), s, inner, reads, outerBelow) ||
        !pushable(e->extra.get(), s, inner, reads, outerBelow))
        return false;
    for (const ExprPtr& x : e->list) {
        if (!pushable(x.get(), s, inner, reads, outerBelow))
            return false;
    }
    return true;
}

/// A view or FROM sub-query whose filters mean the same inside as outside:
/// one plain SELECT ... FROM ... WHERE, read by this source alone.
CorePlan* plainSubquery(const SourceNode& s)
{
    if (s.kind != SourceNode::Kind::Rows || !s.rows || !s.rows->exclusive || s.rows->recursive || s.rows->generator ||
        !s.rows->select)
        return nullptr;
    SelectPlan& isp = *s.rows->select;
    if (isp.cores.size() != 1 || !isp.order.empty() || isp.limit || isp.offset || isp.forJson)
        return nullptr;
    CorePlan& inner = isp.cores[0];
    if (inner.aggregate || !inner.windows.empty() || inner.distinct || inner.distinctOn || !inner.values.empty() ||
        inner.hasRightJoin || inner.sources.empty())
        return nullptr;
    return &inner;
}

/// Every filter of a planned core, as planFiltersImpl takes them.
std::vector<Expr*> filtersOf(const CorePlan& core)
{
    std::vector<Expr*> all;
    for (const std::vector<Expr*>& level : core.levelFilters)
        all.insert(all.end(), level.begin(), level.end());
    all.insert(all.end(), core.finalFilters.begin(), core.finalFilters.end());
    return all;
}

/// How narrowly a core's sources are read, summed.
int accessRanks(const CorePlan& core)
{
    int sum = 0;
    for (const SourceNode& s : core.sources)
        sum += accessRank(s);
    return sum;
}

/// A copy of `e` (which pushable() passed) that reads the sub-query's own
/// columns where `e` reads the source's. Each column node keeps what the
/// outer query knew of it -- affinity, collation -- so the copy compares
/// exactly as the original does; only the slot it reads changes, to the one
/// the value is copied out of.
ExprPtr retarget(const Expr& e, const SourceNode& s, const CorePlan& inner)
{
    ExprPtr c = makeExpr(e.kind);
    c->op = e.op;
    c->negated = e.negated;
    c->distinct = e.distinct;
    c->star = e.star;
    c->literal = e.literal;
    c->name = e.name;
    c->table = e.table;
    c->schema = e.schema;
    c->param = e.param;
    c->begin = e.begin;
    c->end = e.end;
    c->height = e.height;
    c->slot = e.kind == ExprKind::Column && std::size_t(e.slot) >= s.base && std::size_t(e.slot) < s.base + s.width
                  ? inner.outputs[std::size_t(e.slot) - s.base]->slot
                  : e.slot;
    c->fn = e.fn;
    c->affinity = e.affinity;
    c->hasAffinity = e.hasAffinity;
    c->strictDatetime = e.strictDatetime;
    c->collation = e.collation;
    c->collationStrength = e.collationStrength;
    c->escapeChar = e.escapeChar;
    if (e.lhs)
        c->lhs = retarget(*e.lhs, s, inner);
    if (e.rhs)
        c->rhs = retarget(*e.rhs, s, inner);
    if (e.extra)
        c->extra = retarget(*e.extra, s, inner);
    for (const ExprPtr& x : e.list)
        c->list.push_back(retarget(*x, s, inner));
    return c;
}

}  // namespace

void Planner::pushIntoSubqueries(CorePlan& core, const std::vector<Expr*>& terms)
{
    if (core.hasRightJoin)
        return;
    for (std::size_t d = 0; d < core.sources.size(); ++d) {
        SourceNode& s = core.sources[d];
        // A row the filter drops inside the sub-query must be one the outer
        // query would drop too: an inner-joined (or first) source only.
        CorePlan* plain = plainSubquery(s);
        if (!plain || s.rows->correlated || (d > 0 && s.join != JoinType::Inner))
            continue;
        CorePlan& inner = *plain;
        std::vector<Expr*> pushed;
        auto consider = [&](const Expr* t) {
            bool reads = false;
            if (!pushable(t, s, inner, reads) || !reads)
                return;
            ExprPtr copy = retarget(*t, s, inner);
            pushed.push_back(copy.get());
            prog_.owned.push_back(std::move(copy));
        };
        for (const Expr* t : terms)
            consider(t);
        if (d > 0) {
            for (const Expr* t : s.onTerms)
                consider(t);
        }
        if (pushed.empty())
            continue;
        // A view over a view: what arrived here may go further down.
        pushIntoSubqueries(inner, pushed);
        // Plan the sub-query's filters again, with these among them.
        std::vector<Expr*> all = filtersOf(inner);
        all.insert(all.end(), pushed.begin(), pushed.end());
        inner.levelFilters.clear();
        inner.finalFilters.clear();
        planFiltersImpl(inner, std::move(all), false);
        markCacheable(inner);
    }
}

void Planner::pushJoinTerms(CorePlan& core)
{
    if (core.hasRightJoin)
        return;
    for (std::size_t d = 1; d < core.sources.size(); ++d) {
        SourceNode& s = core.sources[d];
        CorePlan* plain = plainSubquery(s);
        const bool inner = s.join == JoinType::Inner;
        if (!plain || s.rows->correlated || (!inner && s.join != JoinType::Left))
            continue;
        CorePlan& sub = *plain;
        // The terms that decide whether a row of the sub-query joins (a LEFT
        // join's WHERE terms run after the match and stay outside). What
        // they read of other sources must be set before the sub-query runs
        // and be seen by it as an outer value: a slot below its own.
        std::vector<const Expr*> terms(s.onTerms.begin(), s.onTerms.end());
        if (inner)
            terms.insert(terms.end(), core.levelFilters[d].begin(), core.levelFilters[d].end());
        std::vector<ExprPtr> copies;
        for (const Expr* t : terms) {
            bool reads = false;
            if (pushable(t, s, sub, reads, sub.slotBegin) && reads)
                copies.push_back(retarget(*t, s, sub));
        }
        if (copies.empty())
            continue;
        // Worth it only if the sub-query then reads by a key or an index:
        // otherwise it would scan once per outer row what it now scans once.
        const std::vector<Expr*> before = filtersOf(sub);
        const int rankBefore = accessRanks(sub);
        std::vector<Expr*> all = before;
        for (const ExprPtr& c : copies)
            all.push_back(c.get());
        sub.levelFilters.clear();
        sub.finalFilters.clear();
        planFiltersImpl(sub, std::move(all), false);
        if (accessRanks(sub) > rankBefore) {
            for (ExprPtr& c : copies)
                prog_.owned.push_back(std::move(c));
            s.rows->correlated = true;
        } else {
            sub.levelFilters.clear();
            sub.finalFilters.clear();
            planFiltersImpl(sub, before, false);
        }
        markCacheable(sub);
    }
}

void Planner::planFilters(CorePlan& core, Expr* where)
{
    std::vector<Expr*> whereTerms;
    conjuncts(where, whereTerms);
    pushIntoSubqueries(core, whereTerms);
    planFiltersImpl(core, std::move(whereTerms), true);
    pushJoinTerms(core);
    markCacheable(core);
}

void Planner::planFiltersImpl(CorePlan& core, std::vector<Expr*> whereTerms, bool first)
{
    const std::size_t n = core.sources.size();
    if (first) {
        for (std::size_t d = 0; d < n; ++d)
            core.sources[d].written = d;
    }

    ReadySet ready;
    ready.outer = core.slotBegin;

    if (reorderable(core)) {
        // Inner join: every ON term is just another WHERE term.
        std::vector<Expr*> pool = whereTerms;
        for (SourceNode& s : core.sources) {
            pool.insert(pool.end(), s.onTerms.begin(), s.onTerms.end());
            s.onTerms.clear();
        }
        // Which sources each term reads.
        std::vector<std::vector<bool>> reads(pool.size(), std::vector<bool>(n, false));
        std::vector<bool> readsAll(pool.size(), false);
        for (std::size_t k = 0; k < pool.size(); ++k) {
            bool all = false;
            sourcesRead(core, pool[k], reads[k], all);
            readsAll[k] = all;
        }
        // Greedy: next is the unplaced source with the narrowest access path
        // given what is placed, then the most terms it completes, then the
        // written order. A plan is never narrower than the predicate, so any
        // order is correct; this only decides how fast.
        std::vector<bool> placed(n, false);
        std::vector<std::size_t> order;
        for (std::size_t step = 0; step < n; ++step) {
            int best = -1;
            int bestRank = -1, bestTerms = -1;
            for (std::size_t d = 0; d < n; ++d) {
                if (placed[d])
                    continue;
                SourceNode& s = core.sources[d];
                int rank = 0;
                if (s.kind == SourceNode::Kind::Table && !s.notIndexed) {
                    planAccess(s, pool, ready);
                    rank = accessRank(s);
                }
                int completes = 0;
                for (std::size_t k = 0; k < pool.size(); ++k) {
                    if (readsAll[k] || !reads[k][d])
                        continue;
                    bool others = true;
                    for (std::size_t o = 0; o < n && others; ++o)
                        others = o == d || !reads[k][o] || placed[o];
                    if (others)
                        ++completes;
                }
                if (rank > bestRank || (rank == bestRank && completes > bestTerms)) {
                    best = int(d);
                    bestRank = rank;
                    bestTerms = completes;
                }
            }
            placed[std::size_t(best)] = true;
            order.push_back(std::size_t(best));
            const SourceNode& s = core.sources[std::size_t(best)];
            ready.ranges.emplace_back(s.base, s.base + s.width);
        }
        std::vector<SourceNode> sorted;
        sorted.reserve(n);
        for (const std::size_t d : order)
            sorted.push_back(std::move(core.sources[d]));
        core.sources = std::move(sorted);
        core.levelFilters.assign(n, {});
        for (std::size_t k = 0; k < pool.size(); ++k) {
            std::vector<bool> r(n, false);
            bool all = false;
            sourcesRead(core, pool[k], r, all);
            std::size_t level = 0;
            for (std::size_t d = 0; d < n; ++d) {
                if (r[d])
                    level = d;
            }
            if (all)
                level = n - 1;
            core.levelFilters[level].push_back(pool[k]);
        }
        ready.ranges.clear();
        for (std::size_t d = 0; d < n; ++d) {
            SourceNode& s = core.sources[d];
            if (s.kind == SourceNode::Kind::Table)
                planAccess(s, s.notIndexed ? std::vector<Expr*>() : pool, ready);
            ready.ranges.emplace_back(s.base, s.base + s.width);
        }
        return;
    }

    core.levelFilters.assign(n, {});
    if (core.hasRightJoin || n == 0) {
        core.finalFilters = whereTerms;
    } else {
        for (Expr* t : whereTerms) {
            std::vector<bool> r(n, false);
            bool all = false;
            sourcesRead(core, t, r, all);
            std::size_t level = 0;
            for (std::size_t d = 0; d < n; ++d) {
                if (r[d])
                    level = d;
            }
            if (all)
                level = n - 1;
            core.levelFilters[level].push_back(t);
        }
    }
    for (std::size_t d = 0; d < n; ++d) {
        SourceNode& s = core.sources[d];
        if (s.kind == SourceNode::Kind::Table) {
            std::vector<Expr*> avail = s.onTerms;
            const bool outer = s.join == JoinType::Left || s.join == JoinType::Full;
            if (!outer && !core.hasRightJoin)
                avail.insert(avail.end(), whereTerms.begin(), whereTerms.end());
            if (s.notIndexed)
                avail.clear();
            planAccess(s, avail, ready);
        }
        ready.ranges.emplace_back(s.base, s.base + s.width);
    }
}

// --------------------------------------------------------------- cores ---

std::string Planner::outputName(const Expr& e, const CorePlan& plan, std::string_view text, bool sub)
{
    if (e.kind == ExprKind::Column && e.slot >= 0) {
        if (sub)
            return e.name;
        for (const SourceNode& s : plan.sources) {
            if (std::size_t(e.slot) >= s.base && std::size_t(e.slot) < s.base + s.width) {
                const std::size_t k = std::size_t(e.slot) - s.base;
                if (k < s.columns.size())
                    return s.columns[k];
                return "rowid";
            }
        }
        return e.name;
    }
    if (e.end > e.begin && e.end <= text.size())
        return std::string(text.substr(e.begin, e.end - e.begin));
    return e.describe();
}

void Planner::expandStar(const ResultColumn& rc, CorePlan& plan, SelectPlan& sp, bool first)
{
    bool matched = false;
    for (SourceNode& s : plan.sources) {
        if (s.kind == SourceNode::Kind::Single)
            continue;
        if (!rc.starTable.empty() && !equalsNoCase(rc.starTable, s.alias))
            continue;
        matched = true;
        for (std::size_t k = 0; k < s.columns.size(); ++k) {
            if (s.hidden[k])
                continue;
            if (rc.starTable.empty()) {
                bool linked = false;
                for (const auto& link : s.usingLinks)
                    linked = linked || link.first == int(k);
                if (linked)
                    continue;
            }
            int rightSlot = -1;
            if (rc.starTable.empty() && rightLink(plan.sources, int(s.base + k), rightSlot)) {
                ExprPtr co = coalesceOf(int(s.base + k), rightSlot, s.columns[k]);
                plan.outputs.push_back(co.get());
                if (first) {
                    sp.names.push_back(s.columns[k]);
                    sp.subNames.push_back(s.columns[k]);
                    sp.qualified.push_back(s.alias + "." + s.columns[k]);
                    sp.columnTypes.emplace_back();
                }
                plan.synthetic.push_back(std::move(co));
                continue;
            }
            ExprPtr col = makeExpr(ExprKind::Column);
            col->slot = int(s.base + k);
            col->name = s.columns[k];
            col->table = s.alias;
            col->affinity = s.affinity[k];
            col->hasAffinity = true;
            col->collation = s.collation[k];
            col->collationStrength = 1;
            if (s.table && s.table->strict &&
                s.table->columns[k].strictType == StrictType::Datetime)
                col->strictDatetime = true;
            if (s.kind == SourceNode::Kind::Table)
                useColumn(s, k);
            plan.outputs.push_back(col.get());
            if (first) {
                sp.names.push_back(s.columns[k]);
                sp.subNames.push_back(s.columns[k]);
                sp.qualified.push_back(s.alias + "." + s.columns[k]);
                sp.columnTypes.push_back(s.table && k < s.table->columns.size() ? s.table->columns[k].declType
                                                                         : std::string());
            }
            plan.synthetic.push_back(std::move(col));
        }
    }
    if (!matched) {
        if (rc.starTable.empty())
            error("no tables specified");
        error("no such table: " + rc.starTable);
    }
}

/// SELECT DISTINCT ON (d, ...): each term names a result column as an ORDER BY term does (position, alias or
/// expression). As in PostgreSQL the terms must match the leading ORDER BY terms, in any order; terms that ORDER BY
/// does not name are sorted after them, ascending. The key is the leading terms of the sort.
void Planner::planDistinctOn(SelectCore& core, CorePlan& plan, Scope& scope, SelectPlan& sp, bool compound)
{
    if (compound)
        error("SELECT DISTINCT ON in a compound SELECT is not supported");
    plan.distinctOn = true;
    std::vector<std::size_t> keys;
    for (ExprPtr& d : core.distinctOn) {
        int out = -1;
        const Expr* e = d.get();
        if (e->kind == ExprKind::Literal && e->literal.type() == Type::Integer) {
            const std::int64_t k = e->literal.integer();
            if (k < 1 || std::size_t(k) > plan.visible)
                error("DISTINCT ON position " + std::to_string(k) + " is not in select list");
            out = int(k - 1);
        } else if (e->kind == ExprKind::Column && e->table.empty()) {
            for (std::size_t k = 0; k < core.columns.size() && k < plan.visible && out < 0; ++k)
                if (!core.columns[k].alias.empty() && equalsNoCase(core.columns[k].alias, e->name))
                    out = int(k);
        }
        if (out < 0) {
            resolve(d, scope, kAllowAggregate | kAllowWindow);
            // Any output, hidden ORDER BY terms included: the same term on both sides is one key.
            for (std::size_t k = 0; k < plan.outputs.size() && out < 0; ++k)
                if (sameExpr(*plan.outputs[k], *d))
                    out = int(k);
            if (out < 0) {
                out = int(plan.outputs.size());
                plan.outputs.push_back(d.get());
            }
        }
        if (std::find(keys.begin(), keys.end(), std::size_t(out)) == keys.end())
            keys.push_back(std::size_t(out));
    }
    const auto isKey = [&](std::size_t col) { return std::find(keys.begin(), keys.end(), col) != keys.end(); };
    const char* const mismatch = "SELECT DISTINCT ON expressions must match initial ORDER BY expressions";
    std::vector<SelectPlan::SortKey> lead, rest;
    bool skipped = false;
    for (const SelectPlan::SortKey& k : sp.order) {
        if (isKey(k.column)) {
            if (skipped)
                error(mismatch);
            lead.push_back(k);
        } else {
            skipped = true;
            rest.push_back(k);
        }
    }
    for (const std::size_t col : keys) {
        bool there = false;
        for (const SelectPlan::SortKey& k : lead)
            there = there || k.column == col;
        if (there)
            continue;
        if (skipped)
            error(mismatch);
        SelectPlan::SortKey k;
        k.column = col;
        k.nulls = kPostgresql ? 2 : 0;
        const Expr* o = plan.outputs[col];
        k.collation = o->collationStrength ? o->collation : kDefaultCollation;
        lead.push_back(k);
    }
    sp.distinctOn = lead;
    sp.order = std::move(lead);
    sp.order.insert(sp.order.end(), rest.begin(), rest.end());
}

void Planner::planCore(SelectCore& core, CorePlan& plan, Scope& scope, SelectPlan& sp, bool first,
                       std::vector<OrderTerm>* order, bool compound)
{
    plan.core = &core;
    plan.distinct = core.distinct;
    if (!core.values.empty()) {
        SourceNode single;
        single.kind = SourceNode::Kind::Single;
        plan.sources.push_back(std::move(single));
        plan.slotBegin = plan.slotEnd = prog_.frameSize;
        for (auto& row : core.values) {
            std::vector<Expr*> exprs;
            for (ExprPtr& e : row) {
                resolve(e, scope, 0);
                exprs.push_back(e.get());
            }
            plan.values.push_back(std::move(exprs));
        }
        plan.visible = core.values.front().size();
        for (Expr* e : plan.values.front())
            plan.outputs.push_back(e);
        if (first) {
            for (std::size_t i = 0; i < plan.visible; ++i) {
                sp.names.push_back("column" + std::to_string(i + 1));
                sp.subNames.push_back(sp.names.back());
                sp.qualified.emplace_back();
                sp.columnTypes.emplace_back();
            }
        }
        plan.levelFilters.assign(1, {});
        plan.frameEnd = prog_.frameSize;
        return;
    }
    if (core.from.empty()) {
        SourceNode single;
        single.kind = SourceNode::Kind::Single;
        plan.sources.push_back(std::move(single));
        plan.slotBegin = plan.slotEnd = prog_.frameSize;
    } else {
        planFrom(core.from, plan, scope);
    }

    for (ResultColumn& rc : core.columns) {
        if (rc.star) {
            expandStar(rc, plan, sp, first);
            continue;
        }
        resolve(rc.expr, scope, kAllowAggregate | kAllowWindow);
        plan.outputs.push_back(rc.expr.get());
        if (first) {
            if (!rc.alias.empty()) {
                sp.names.push_back(rc.alias);
                sp.subNames.push_back(rc.alias);
            } else {
                sp.names.push_back(outputName(*rc.expr, plan, scope.text, false));
                sp.subNames.push_back(outputName(*rc.expr, plan, scope.text, true));
            }
            if (rc.expr->kind == ExprKind::Column) {
                std::string q, type;
                for (const SourceNode& s : plan.sources) {
                    if (std::size_t(rc.expr->slot) >= s.base &&
                        std::size_t(rc.expr->slot) < s.base + s.width) {
                        q = s.alias + "." + rc.expr->name;
                        const std::size_t k = std::size_t(rc.expr->slot) - s.base;
                        type = s.table && k < s.table->columns.size() ? s.table->columns[k].declType : std::string();
                    }
                }
                sp.qualified.push_back(q);
                sp.columnTypes.push_back(type);
            } else {
                sp.qualified.emplace_back();
                sp.columnTypes.emplace_back();
            }
        }
    }
    plan.visible = plan.outputs.size();

    if (core.where) {
        resolve(core.where, scope, kAllowAlias);
        if (containsKind(core.where.get(), ExprKind::Aggregate))
            error("misuse of aggregate function in WHERE clause");
    }
    for (ExprPtr& g : core.groupBy) {
        if (g->kind == ExprKind::Literal && g->literal.type() == Type::Integer) {
            const std::int64_t k = g->literal.integer();
            if (k < 1 || std::size_t(k) > plan.visible)
                error(ordinal(std::size_t(&g - core.groupBy.data()) + 1) +
                      " GROUP BY term out of range - should be between 1 and " +
                      std::to_string(plan.visible));
            const Expr& out = *plan.outputs[std::size_t(k - 1)];
            if (containsKind(&out, ExprKind::Aggregate))
                error("aggregate functions are not allowed in the GROUP BY clause");
            ExprPtr slot = makeExpr(ExprKind::Slot);
            // Point at the output expression by evaluating it: reuse via copy.
            if (out.kind == ExprKind::Column) {
                slot->kind = ExprKind::Column;
                slot->slot = out.slot;
                slot->affinity = out.affinity;
                slot->hasAffinity = out.hasAffinity;
                slot->collation = out.collation;
                slot->collationStrength = out.collationStrength;
                g = std::move(slot);
            } else {
                g = copyExpr(out, scope.text);
                resolve(g, scope, 0);
            }
        } else {
            resolve(g, scope, kAllowAlias);
        }
        if (containsKind(g.get(), ExprKind::Aggregate))
            error("aggregate functions are not allowed in the GROUP BY clause");
        plan.groupBy.push_back(g.get());
        plan.groupCollation.push_back(g->collationStrength ? g->collation : kDefaultCollation);
    }
    if (core.having)
        resolve(core.having, scope, kAllowAggregate | kAllowAlias);

    if (order && !compound) {
        for (std::size_t i = 0; i < order->size(); ++i) {
            OrderTerm& t = (*order)[i];
            SelectPlan::SortKey key;
            key.desc = t.desc;
            key.nulls = t.nulls;
            Expr* e = t.expr.get();
            Collation explicitColl = Collation::Binary;
            bool hasColl = false;
            while (e->kind == ExprKind::Collate) {
                const auto c = collationOfName(e->name);
                if (!c)
                    error("no such collation sequence: " + e->name);
                if (!hasColl)
                    explicitColl = *c;
                hasColl = true;
                e = e->lhs.get();
            }
            int out = -1;
            if (e->kind == ExprKind::Literal && e->literal.type() == Type::Integer) {
                const std::int64_t k = e->literal.integer();
                if (k < 1 || std::size_t(k) > plan.visible)
                    error(ordinal(i + 1) + " ORDER BY term out of range - should be between 1 and " +
                          std::to_string(plan.visible));
                out = int(k - 1);
            } else if (e->kind == ExprKind::Column && e->table.empty()) {
                for (std::size_t k = 0; k < core.columns.size() && k < plan.visible; ++k) {
                    if (!core.columns[k].alias.empty() && equalsNoCase(core.columns[k].alias, e->name)) {
                        out = int(k);
                        break;
                    }
                }
            }
            if (out < 0) {
                resolve(t.expr, scope, kAllowAggregate | kAllowWindow);
                for (std::size_t k = 0; k < plan.visible; ++k) {
                    if (sameExpr(*plan.outputs[k], *t.expr)) {
                        out = int(k);
                        break;
                    }
                }
                if (out < 0) {
                    out = int(plan.outputs.size());
                    plan.outputs.push_back(t.expr.get());
                }
                if (t.expr->collationStrength) {
                    explicitColl = t.expr->collation;
                    hasColl = true;
                }
            }
            if constexpr (kPostgresql) {
                // An enum orders by the position of its label.
                Expr* o = plan.outputs[std::size_t(out)];
                if (o->pgEnum) {
                    ExprPtr ref = makeExpr(ExprKind::Column);
                    ref->slot = o->slot;
                    ref->begin = o->begin;
                    ref->end = o->end;
                    if (o->kind != ExprKind::Column) {
                        ref = copyExpr(*o, scope.text);
                        resolve(ref, scope, kAllowAggregate | kAllowWindow);
                    }
                    ExprPtr pos = pgEnumPos(std::move(ref), *o->pgEnum);
                    out = int(plan.outputs.size());
                    plan.outputs.push_back(pos.get());
                    prog_.owned.push_back(std::move(pos));
                    hasColl = true;
                    explicitColl = Collation::Binary;
                }
            }
            key.column = std::size_t(out);
            if (hasColl)
                key.collation = explicitColl;
            else if (plan.outputs[std::size_t(out)]->collationStrength)
                key.collation = plan.outputs[std::size_t(out)]->collation;
            else
                key.collation = kDefaultCollation;
            sp.order.push_back(key);
        }
    }

    if (!core.distinctOn.empty())
        planDistinctOn(core, plan, scope, sp, compound);

    plan.aggregate = !plan.aggs.empty() || !plan.groupBy.empty();
    if (core.having && !plan.aggregate)
        error("a GROUP BY clause is required before HAVING");
    plan.having = core.having.get();
    plan.singleMinMax = plan.aggs.size() == 1 && plan.aggs[0].minMax;
    planFilters(plan, core.where.get());
    if (plan.distinct && !plan.aggregate && plan.windows.empty() && !core.where && plan.sources.size() == 1 &&
        plan.sources[0].kind == SourceNode::Kind::Table && plan.sources[0].onTerms.empty() &&
        plan.finalFilters.empty() && plan.outputs.size() == plan.visible) {
        SourceNode& s = plan.sources[0];
        bool ok = true;
        for (const auto& level : plan.levelFilters)
            ok = ok && level.empty();
        std::vector<int> cols;
        for (std::size_t i = 0; i < plan.visible && ok; ++i) {
            const Expr* o = plan.outputs[i];
            ok = o->kind == ExprKind::Column && std::size_t(o->slot) >= s.base &&
                 std::size_t(o->slot) < s.base + s.table->columns.size() &&
                 int(std::size_t(o->slot) - s.base) != s.table->rowidAlias;
            if (ok)
                cols.push_back(int(std::size_t(o->slot) - s.base));
        }
        if (ok) {
            s.distinctColumns = std::move(cols);
            plan.distinctBinary = true;
            for (std::size_t i = 0; i < plan.visible; ++i)
                plan.distinctBinary = plan.distinctBinary &&
                                      (plan.outputs[i]->collationStrength ? plan.outputs[i]->collation
                                                                          : kDefaultCollation) == Collation::Binary;
        }
    }
    if (plan.aggregate && plan.groupBy.empty() && plan.windows.empty() && !core.where &&
        plan.sources.size() == 1 && plan.sources[0].kind == SourceNode::Kind::Table &&
        plan.sources[0].onTerms.empty() && plan.finalFilters.empty()) {
        bool onlyCount = true;
        for (const AggInfo& a : plan.aggs)
            onlyCount = onlyCount && a.countStar && !a.call->filter && !a.call->distinct && a.call->orderBy.empty();
        for (const auto& level : plan.levelFilters)
            onlyCount = onlyCount && level.empty();
        // A bare column beside count(*) reads a row.
        const SourceNode& s = plan.sources[0];
        onlyCount = onlyCount && !s.needRowid && s.generated.empty();
        for (const std::uint8_t u : s.used)
            onlyCount = onlyCount && !u;
        plan.countRows = onlyCount;
    }
    if (plan.aggregate && plan.groupBy.empty() && plan.windows.empty() && core.where && !plan.countRows &&
        plan.sources.size() == 1 && plan.sources[0].kind == SourceNode::Kind::Table &&
        plan.sources[0].onTerms.empty() && plan.finalFilters.empty() && plan.sources[0].generated.empty()) {
        bool onlyCount = true;
        for (const AggInfo& a : plan.aggs)
            onlyCount = onlyCount && a.countStar && !a.call->filter && !a.call->distinct && a.call->orderBy.empty();
        // Nothing but the filters may read the row: no bare column beside
        // count(*), none in HAVING.
        const SourceNode& s = plan.sources[0];
        std::function<bool(const Expr*)> readsRow = [&](const Expr* e) {
            if (!e)
                return false;
            if (e->sub || e->select)
                return true;
            if ((e->kind == ExprKind::Column || e->kind == ExprKind::Slot) && e->slot >= 0 &&
                std::size_t(e->slot) >= s.base && std::size_t(e->slot) < s.base + s.width)
                return true;
            if (readsRow(e->lhs.get()) || readsRow(e->rhs.get()) || readsRow(e->extra.get()) ||
                readsRow(e->filter.get()))
                return true;
            for (const ExprPtr& x : e->list) {
                if (readsRow(x.get()))
                    return true;
            }
            return false;
        };
        for (const Expr* o : plan.outputs)
            onlyCount = onlyCount && !readsRow(o);
        onlyCount = onlyCount && !readsRow(plan.having);
        plan.countWindow = onlyCount;
    }
    if (plan.aggregate && plan.groupBy.empty() && plan.windows.empty() && plan.aggs.size() == 1 &&
        plan.aggs[0].minMax && plan.finalFilters.empty()) {
        const Expr& call = *plan.aggs[0].call;
        const SourceNode* s = windowedSource(plan);
        if (s && s->generated.empty() && !call.filter && call.orderBy.empty() &&
            call.collation == Collation::Binary) {
            const std::vector<WalkedPart> parts = walkedParts(*s);
            const std::size_t pinned = s->access.equals.size();
            const int col = walkedColumn(*s, call.list[0].get());
            // Nothing but the call may read the row: a bare column beside
            // min() or max() takes that row's value, and the seek reads one.
            std::function<bool(const Expr*)> readsRow = [&](const Expr* e) {
                if (!e || e == &call)
                    return false;
                if (e->sub || e->select)
                    return true;
                if ((e->kind == ExprKind::Column || e->kind == ExprKind::Slot) && e->slot >= 0 &&
                    std::size_t(e->slot) >= s->base && std::size_t(e->slot) < s->base + s->width)
                    return true;
                if (readsRow(e->lhs.get()) || readsRow(e->rhs.get()) || readsRow(e->extra.get()) ||
                    readsRow(e->filter.get()))
                    return true;
                for (const ExprPtr& x : e->list) {
                    if (readsRow(x.get()))
                        return true;
                }
                return false;
            };
            bool only = col >= 0 && pinned < parts.size() && parts[pinned].column == col &&
                        parts[pinned].plain && !parts[pinned].rowKey && !readsRow(plan.having);
            for (const Expr* o : plan.outputs)
                only = only && !readsRow(o);
            if (only)
                plan.extremeSeek = equalsNoCase(call.name, "max") ? 2 : 1;
        }
    }
    plan.frameEnd = prog_.frameSize;
    if (plan.aggregate) {
        plan.fastAggCount = 0;
        plan.generalAggCount = 0;
        const FunctionRegistry& builtins = FunctionRegistry::builtins();
        for (AggInfo& a : plan.aggs) {
            a.fast = AggInfo::FastAgg::None;
            const bool builtinOk = !a.call->distinct && a.call->orderBy.empty() && a.def &&
                                   a.def == builtins.find(a.def->name, int(a.call->list.size()));
            if (builtinOk) {
                if (a.countStar)
                    a.fast = AggInfo::FastAgg::CountStar;
                else if (a.def->name == "count")
                    a.fast = AggInfo::FastAgg::Count;
                else if (a.def->name == "sum")
                    a.fast = AggInfo::FastAgg::Sum;
                else if (a.def->name == "total")
                    a.fast = AggInfo::FastAgg::Total;
                else if (a.def->name == "avg")
                    a.fast = AggInfo::FastAgg::Avg;
                else if (a.def->name == "min")
                    a.fast = AggInfo::FastAgg::Min;
                else if (a.def->name == "max")
                    a.fast = AggInfo::FastAgg::Max;
            }
            if (a.fast != AggInfo::FastAgg::None)
                a.slotIndex = plan.fastAggCount++;
            else
                a.slotIndex = plan.generalAggCount++;
        }
        plan.sampleSlots.clear();
        const std::size_t span = plan.slotEnd > plan.slotBegin ? plan.slotEnd - plan.slotBegin : 0;
        if (span > 0) {
            std::vector<std::uint8_t> needed(span, 0);
            bool needAll = false;
            auto isAggCall = [&](const Expr* e) {
                for (const AggInfo& a : plan.aggs) {
                    if (a.call == e)
                        return true;
                }
                return false;
            };
            std::function<void(const Expr*)> mark = [&](const Expr* e) {
                if (!e || needAll || isAggCall(e))
                    return;
                if (e->sub || e->select) {
                    needAll = true;
                    return;
                }
                if ((e->kind == ExprKind::Column || e->kind == ExprKind::Slot) && e->slot >= 0 &&
                    std::size_t(e->slot) >= plan.slotBegin && std::size_t(e->slot) < plan.slotEnd) {
                    needed[std::size_t(e->slot) - plan.slotBegin] = 1;
                    return;
                }
                mark(e->lhs.get());
                mark(e->rhs.get());
                mark(e->extra.get());
                mark(e->filter.get());
                for (const ExprPtr& x : e->list)
                    mark(x.get());
                for (const OrderTerm& t : e->orderBy)
                    mark(t.expr.get());
            };
            mark(plan.having);
            for (const Expr* o : plan.outputs)
                mark(o);
            for (const WinInfo& w : plan.windows) {
                if (w.call) {
                    mark(w.call->filter.get());
                    for (const ExprPtr& x : w.call->list)
                        mark(x.get());
                }
                if (w.spec) {
                    for (const ExprPtr& x : w.spec->partition)
                        mark(x.get());
                    for (const OrderTerm& t : w.spec->order)
                        mark(t.expr.get());
                    mark(w.spec->startExpr.get());
                    mark(w.spec->endExpr.get());
                }
            }
            for (std::size_t k = 0; k < span; ++k) {
                if (needAll || needed[k])
                    plan.sampleSlots.push_back(std::uint32_t(plan.slotBegin + k));
            }
        }
    }
}

namespace {

std::size_t countCteRefsInSelect(const SelectStmt& s, std::string_view name, std::size_t startCteIdx);

void countCteRefsInExpr(const Expr* e, std::string_view name, std::size_t& out)
{
    if (!e)
        return;
    countCteRefsInExpr(e->lhs.get(), name, out);
    countCteRefsInExpr(e->rhs.get(), name, out);
    countCteRefsInExpr(e->extra.get(), name, out);
    countCteRefsInExpr(e->filter.get(), name, out);
    for (const ExprPtr& x : e->list)
        countCteRefsInExpr(x.get(), name, out);
    for (const OrderTerm& t : e->orderBy)
        countCteRefsInExpr(t.expr.get(), name, out);
    if (e->window) {
        for (const ExprPtr& x : e->window->partition)
            countCteRefsInExpr(x.get(), name, out);
        for (const OrderTerm& t : e->window->order)
            countCteRefsInExpr(t.expr.get(), name, out);
        countCteRefsInExpr(e->window->startExpr.get(), name, out);
        countCteRefsInExpr(e->window->endExpr.get(), name, out);
    }
    if (e->select)
        out += countCteRefsInSelect(*e->select, name, 0);
}

void countCteRefsInFrom(const std::vector<FromItem>& from, std::string_view name, std::size_t& out)
{
    for (const FromItem& f : from) {
        if (f.kind == FromItem::Kind::Table && f.schema.empty() && equalsNoCase(f.name, name))
            ++out;
        if (f.subquery)
            out += countCteRefsInSelect(*f.subquery, name, 0);
        if (!f.group.empty())
            countCteRefsInFrom(f.group, name, out);
        countCteRefsInExpr(f.on.get(), name, out);
        for (const ExprPtr& a : f.args)
            countCteRefsInExpr(a.get(), name, out);
    }
}

std::size_t countCteRefsInSelect(const SelectStmt& s, std::string_view name, std::size_t startCteIdx)
{
    std::size_t out = 0;
    if (s.with) {
        if (startCteIdx == 0) {
            // Check whether a nested WITH clause shadows `name`.
            std::size_t shadow = s.with->ctes.size();
            for (std::size_t i = 0; i < s.with->ctes.size(); ++i) {
                if (equalsNoCase(s.with->ctes[i].name, name)) {
                    shadow = i;
                    break;
                }
            }
            if (shadow < s.with->ctes.size()) {
                if (!s.with->recursive) {
                    for (std::size_t i = 0; i < shadow; ++i) {
                        if (s.with->ctes[i].select)
                            out += countCteRefsInSelect(*s.with->ctes[i].select, name, 0);
                    }
                }
                return out;
            }
        }
        for (std::size_t i = startCteIdx; i < s.with->ctes.size(); ++i) {
            if (s.with->ctes[i].select)
                out += countCteRefsInSelect(*s.with->ctes[i].select, name, 0);
        }
    }
    for (const SelectCore& c : s.cores) {
        countCteRefsInFrom(c.from, name, out);
        for (const ResultColumn& rc : c.columns) {
            countCteRefsInExpr(rc.expr.get(), name, out);
            if (rc.starMods) {
                for (const auto& rp : rc.starMods->replace)
                    countCteRefsInExpr(rp.second.get(), name, out);
                countCteRefsInExpr(rc.starMods->like.get(), name, out);
            }
        }
        countCteRefsInExpr(c.where.get(), name, out);
        countCteRefsInExpr(c.having.get(), name, out);
        countCteRefsInExpr(c.qualify.get(), name, out);
        for (const ExprPtr& g : c.groupBy)
            countCteRefsInExpr(g.get(), name, out);
        for (const ExprPtr& d : c.distinctOn)
            countCteRefsInExpr(d.get(), name, out);
        for (const auto& row : c.values) {
            for (const ExprPtr& v : row)
                countCteRefsInExpr(v.get(), name, out);
        }
        for (const NamedWindow& nw : c.windows) {
            for (const ExprPtr& x : nw.spec.partition)
                countCteRefsInExpr(x.get(), name, out);
            for (const OrderTerm& t : nw.spec.order)
                countCteRefsInExpr(t.expr.get(), name, out);
            countCteRefsInExpr(nw.spec.startExpr.get(), name, out);
            countCteRefsInExpr(nw.spec.endExpr.get(), name, out);
        }
    }
    for (const OrderTerm& t : s.order)
        countCteRefsInExpr(t.expr.get(), name, out);
    countCteRefsInExpr(s.limit.get(), name, out);
    countCteRefsInExpr(s.offset.get(), name, out);
    return out;
}

}  // namespace

std::unique_ptr<SelectPlan> Planner::planSelect(SelectStmt& s, Scope* outer, std::string_view text,
                                                SubqueryPlan* owner)
{
    auto sp = std::make_unique<SelectPlan>();
    Scope withScope;
    withScope.parent = outer;
    withScope.owner = owner;
    withScope.text = text;
    withScope.trigger = outer && outer->trigger;
    if (s.with) {
        for (std::size_t idx = 0; idx < s.with->ctes.size(); ++idx) {
            CommonTableExpr& cte = s.with->ctes[idx];
            for (CteDef* other : withScope.ctes) {
                if (equalsNoCase(other->cte->name, cte.name))
                    error("duplicate WITH table name: " + cte.name);
            }
            auto d = std::make_unique<CteDef>();
            d->cte = &cte;
            d->text = text;
            d->recursive = s.with->recursive;
            d->refs = countCteRefsInSelect(s, cte.name, s.with->recursive ? 0 : idx + 1);
            d->home = &withScope;
            withScope.ctes.push_back(d.get());
            prog_.ctes.push_back(std::move(d));
        }
    }
    const bool compound = s.cores.size() > 1;
    sp->cores.resize(s.cores.size());
    for (std::size_t i = 0; i < s.cores.size(); ++i) {
        Scope scope;
        scope.parent = &withScope;
        scope.core = &sp->cores[i];
        scope.sources = &sp->cores[i].sources;
        scope.owner = owner;
        scope.text = text;
        scope.resultColumns = &s.cores[i].columns;
        scope.trigger = withScope.trigger;
        planCore(s.cores[i], sp->cores[i], scope, *sp, i == 0, &s.order, compound);
        if (i > 0 && sp->cores[i].visible != sp->cores[0].visible) {
            const char* op = "UNION";
            switch (s.ops[i - 1]) {
                case CompoundOp::UnionAll: op = "UNION ALL"; break;
                case CompoundOp::Union: op = "UNION"; break;
                case CompoundOp::Intersect: op = "INTERSECT"; break;
                case CompoundOp::Except: op = "EXCEPT"; break;
            }
            error(std::string("SELECTs to the left and right of ") + op +
                  " do not have the same number of result columns");
        }
    }
    sp->ops = s.ops;
    sp->columns = sp->cores[0].visible;
    for (std::size_t k = 0; k < sp->columns; ++k) {
        const Expr* e = sp->cores[0].outputs[k];
        sp->affinity.push_back(e->hasAffinity ? e->affinity : Affinity::Blob);
        sp->hasAffinity.push_back(e->hasAffinity);
        sp->collation.push_back(e->collation);
        sp->collationStrength.push_back(e->collationStrength);
        std::string decl;
        if (e->hasAffinity) {
            switch (e->affinity) {
                case Affinity::Integer: decl = "INT"; break;
                case Affinity::Real: decl = "REAL"; break;
                case Affinity::Text: decl = "TEXT"; break;
                case Affinity::Numeric: decl = "NUM"; break;
                case Affinity::Blob: break;
            }
        }
        sp->declTypes.push_back(decl);
    }
    if (compound && !s.order.empty()) {
        // A compound's ORDER BY can only name result columns.
        for (std::size_t i = 0; i < s.order.size(); ++i) {
            OrderTerm& t = s.order[i];
            SelectPlan::SortKey key;
            key.desc = t.desc;
            key.nulls = t.nulls;
            Expr* e = t.expr.get();
            bool hasColl = false;
            while (e->kind == ExprKind::Collate) {
                const auto c = collationOfName(e->name);
                if (!c)
                    error("no such collation sequence: " + e->name);
                if (!hasColl)
                    key.collation = *c;
                hasColl = true;
                e = e->lhs.get();
            }
            int out = -1;
            if (e->kind == ExprKind::Literal && e->literal.type() == Type::Integer) {
                const std::int64_t k = e->literal.integer();
                if (k < 1 || std::size_t(k) > sp->columns)
                    error(ordinal(i + 1) + " ORDER BY term out of range - should be between 1 and " +
                          std::to_string(sp->columns));
                out = int(k - 1);
            } else if (e->kind == ExprKind::Column && e->table.empty()) {
                for (std::size_t k = 0; k < sp->columns && out < 0; ++k) {
                    if (equalsNoCase(sp->names[k], e->name) || equalsNoCase(sp->subNames[k], e->name))
                        out = int(k);
                }
            }
            if (out < 0) {
                // An expression equal to a result column of the first core.
                const std::string want = std::string(text.substr(e->begin, e->end - e->begin));
                for (std::size_t k = 0; k < sp->columns && out < 0; ++k) {
                    const ResultColumn& rc = s.cores[0].columns[std::min(k, s.cores[0].columns.size() - 1)];
                    if (rc.expr && equalsNoCase(std::string(text.substr(rc.expr->begin, rc.expr->end - rc.expr->begin)), want))
                        out = int(k);
                }
            }
            if (out < 0)
                error(ordinal(i + 1) + " ORDER BY term does not match any column in the result set");
            key.column = std::size_t(out);
            if (!hasColl && sp->collationStrength[std::size_t(out)])
                key.collation = sp->collation[std::size_t(out)];
            sp->order.push_back(key);
        }
    }
    // Every core produces the same row width: visible plus hidden sort keys.
    std::size_t width = 0;
    for (const CorePlan& c : sp->cores)
        width = std::max(width, c.outputs.size());
    sp->rowWidth = width;
    elideOrder(*sp);
    if (s.limit) {
        resolve(s.limit, withScope, 0);
        sp->limit = s.limit.get();
    }
    if (s.offset) {
        resolve(s.offset, withScope, 0);
        sp->offset = s.offset.get();
    }
    if (s.forJson) {
        // Property paths: see docs/design.md, FOR JSON.
        const CorePlan& planned = sp->cores[0];
        // Nesting follows the FROM clause as written, whatever order the
        // joins run in.
        struct Written
        {
            std::vector<const SourceNode*> sources;
        } c0w;
        c0w.sources.resize(planned.sources.size());
        for (const SourceNode& src : planned.sources)
            c0w.sources[src.written < c0w.sources.size() ? src.written : 0] = &src;
        struct WrittenView
        {
            const std::vector<const SourceNode*>& v;
            std::size_t size() const { return v.size(); }
            const SourceNode& operator[](std::size_t i) const { return *v[i]; }
        };
        struct Core0
        {
            WrittenView sources;
        } c0{WrittenView{c0w.sources}};
        const bool autoMode = s.forJson->mode() == JsonMode::Auto;
        std::vector<std::string> prefix(c0.sources.size());
        for (std::size_t d = 1; d < c0.sources.size(); ++d)
            prefix[d] = prefix[d - 1] + c0.sources[d].alias + ".";
        std::size_t col = 0;
        for (const ResultColumn& rc : s.cores[0].columns) {
            if (rc.star) {
                for (std::size_t d = 0; d < c0.sources.size(); ++d) {
                    const SourceNode& src = c0.sources[d];
                    if (src.kind == SourceNode::Kind::Single || src.kind == SourceNode::Kind::Pseudo)
                        continue;
                    if (!rc.starTable.empty() && !equalsNoCase(rc.starTable, src.alias))
                        continue;
                    for (std::size_t k = 0; k < src.columns.size(); ++k) {
                        if (src.hidden[k])
                            continue;
                        if (rc.starTable.empty()) {
                            bool linked = false;
                            for (const auto& link : src.usingLinks)
                                linked = linked || link.first == int(k);
                            if (linked)
                                continue;
                        }
                        const std::string& name = src.columns[k];
                        const bool many = c0.sources.size() > 1;
                        sp->jsonPaths.push_back(autoMode ? prefix[d] + name
                                                         : (many ? src.alias + "." + name : name));
                        ++col;
                    }
                }
                continue;
            }
            const Expr& e = *rc.expr;
            const std::string property =
                (!rc.alias.empty()) ? rc.alias : (e.kind == ExprKind::Column ? e.name : sp->names[col]);
            if (autoMode) {
                int deep = 0;
                std::function<void(const Expr*)> walk = [&](const Expr* x) {
                    if (!x || x->kind == ExprKind::Aggregate)
                        return;
                    if (x->kind == ExprKind::Column) {
                        for (std::size_t d = 0; d < c0.sources.size(); ++d) {
                            const SourceNode& src = c0.sources[d];
                            if (std::size_t(x->slot) >= src.base && std::size_t(x->slot) < src.base + src.width)
                                deep = std::max(deep, int(d));
                        }
                    }
                    walk(x->lhs.get());
                    walk(x->rhs.get());
                    walk(x->extra.get());
                    for (const ExprPtr& y : x->list)
                        walk(y.get());
                };
                walk(&e);
                sp->jsonPaths.push_back(prefix[std::size_t(deep)] + property);
            } else {
                sp->jsonPaths.push_back(property);
            }
            ++col;
        }
    }
    if (s.forJson)
        presentAsJson(*sp, *s.forJson);
    return sp;
}

void presentAsJson(SelectPlan& sp, const JsonOptions& options)
{
    sp.forJson = options;
    sp.innerColumns = sp.columns;
    sp.innerNames = sp.names;
    sp.innerQualified = sp.qualified;
    sp.columns = 1;
    sp.names = {"json"};
    sp.subNames = {"json"};
    sp.qualified = {std::string()};
    sp.columnTypes = {std::string()};
    sp.affinity = {Affinity::Blob};
    sp.hasAffinity = {false};
    sp.collation = {Collation::Binary};
    sp.collationStrength = {0};
    sp.declTypes = {std::string()};
}

void planSelectProgram(Program& p, Session& session)
{
    Planner planner(p, session);
    auto& s = std::get<SelectStmt>(p.node->body);
    p.select = planner.planSelect(s, nullptr, p.text, nullptr);
}

}  // namespace sql::internal

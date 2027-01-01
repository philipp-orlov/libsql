// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "internal/schema.hpp"

#include <algorithm>
#include <atomic>

#include "internal/func.hpp"
#include "internal/lexer.hpp"
#include "internal/parser.hpp"
#include "internal/util.hpp"

namespace sql::internal {

namespace {

[[noreturn]] void invalid(const std::string& what)
{
    throw Error(ErrorCode::InvalidArgument, what);
}

/// A stored key orders as bytes that must mean the same in every process. A collation of the caller's is a
/// function of one process, so it cannot order a primary key, a UNIQUE constraint or an index.
void storedKeyCollation(Collation c)
{
    if (isCustom(c))
        invalid(std::string("the collation ") + toString(c) +
                " cannot order a key or an index: it orders comparisons, ORDER BY, GROUP BY and DISTINCT only");
}

template <class T>
const T* findByName(const std::vector<std::shared_ptr<T>>& v, std::string_view name) noexcept
{
    for (const auto& p : v) {
        if (equalsNoCase(p->name, name))
            return p.get();
    }
    return nullptr;
}

int compareNoCase(std::string_view a, std::string_view b) noexcept
{
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca + 32);
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb + 32);
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}

/// The text of `e` as it appears in `source` (for stored expressions).
std::string spanText(std::string_view source, const Expr& e)
{
    if (e.end <= e.begin || e.end > source.size())
        return {};
    return std::string(source.substr(e.begin, e.end - e.begin));
}

}  // namespace

bool Index::hasExpressions() const noexcept
{
    for (const IndexPart& p : parts) {
        if (p.column == -1)
            return true;
    }
    return false;
}

int Table::find(std::string_view column) const noexcept
{
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (equalsNoCase(columns[i].name, column))
            return int(i);
    }
    if (hasRowid() && (equalsNoCase(column, "rowid") || equalsNoCase(column, "oid") ||
                       equalsNoCase(column, "_rowid_")))
        return rowidAlias >= 0 ? rowidAlias : int(columns.size());
    return -1;
}

bool Table::hasGenerated() const noexcept
{
    for (const Column& c : columns) {
        if (c.generated)
            return true;
    }
    return false;
}

const Table* Schema::findTable(std::string_view name) const noexcept
{
    auto it = std::lower_bound(tables.begin(), tables.end(), name,
                               [](const std::shared_ptr<Table>& t, std::string_view n) {
                                   return compareNoCase(t->name, n) < 0;
                               });
    if (it != tables.end() && equalsNoCase((*it)->name, name))
        return it->get();
    return nullptr;
}
const Index* Schema::findIndex(std::string_view name) const noexcept
{
    return findByName(indexes, name);
}
const View* Schema::findView(std::string_view name) const noexcept
{
    return findByName(views, name);
}
const Trigger* Schema::findTrigger(std::string_view name) const noexcept
{
    return findByName(triggers, name);
}
const Routine* Schema::findRoutine(std::string_view name) const noexcept
{
    return findByName(routines, name);
}
const Sequence* Schema::findSequence(std::string_view name) const noexcept
{
    return findByName(sequences, name);
}

/// A domain's CHECK text with VALUE read as `column`.
std::string pgDomainCheckOn(const std::string& sql, std::string_view column)
{
    std::string out;
    std::uint32_t from = 0;
    for (const Token& tk : tokenize(sql)) {
        if (tk.kind == Tok::End)
            break;
        if (!tk.isKeyword("VALUE"))
            continue;
        out.append(sql, from, tk.offset - from);
        out += '"';
        for (const char ch : column)
            out += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        out += '"';
        from = tk.offset + tk.length;
    }
    out.append(sql, from, std::string::npos);
    return out;
}

const UserType* Schema::findType(std::string_view name) const noexcept
{
    return findByName(types, name);
}

std::vector<const Trigger*> Schema::triggersOn(std::string_view table) const
{
    std::vector<const Trigger*> out;
    for (const auto& t : triggers) {
        if (equalsNoCase(t->table, table))
            out.push_back(t.get());
    }
    return out;
}

std::vector<const Table*> Schema::childrenOf(std::string_view parent) const
{
    std::vector<const Table*> out;
    for (const auto& t : tables) {
        for (const ForeignKey& fk : t->foreignKeys) {
            if (equalsNoCase(fk.parentTable, parent)) {
                out.push_back(t.get());
                break;
            }
        }
    }
    return out;
}

std::shared_ptr<Schema> Schema::clone() const
{
    auto s = std::make_shared<Schema>();
    s->version = version;
    s->userVersion = userVersion;
    s->applicationId = applicationId;
    s->tables = tables;
    s->indexes = indexes;
    s->views = views;
    s->triggers = triggers;
    s->routines = routines;
    s->sequences = sequences;
    s->types = types;
    return s;
}

std::uint64_t nextSchemaStamp() noexcept
{
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

void Schema::settle()
{
    std::sort(tables.begin(), tables.end(), [](const auto& a, const auto& b) {
        return compareNoCase(a->name, b->name) < 0;
    });
    for (std::size_t i = 0; i < tables.size(); ++i) {
        if (tables[i].use_count() > 1)
            tables[i] = std::make_shared<Table>(*tables[i]);
        tables[i]->position = unsigned(i);
        tables[i]->indexes.clear();
    }
    for (std::size_t i = 0; i < indexes.size(); ++i) {
        if (indexes[i].use_count() > 1)
            indexes[i] = std::make_shared<Index>(*indexes[i]);
        indexes[i]->position = unsigned(i);
        auto it = std::lower_bound(tables.begin(), tables.end(), indexes[i]->table,
                                   [](const std::shared_ptr<Table>& t, std::string_view n) {
                                       return compareNoCase(t->name, n) < 0;
                                   });
        if (it != tables.end() && equalsNoCase((*it)->name, indexes[i]->table))
            (*it)->indexes.push_back(indexes[i].get());
    }
    // A column whose type names an enum or a domain: it converts to that, and a domain's rules apply to it.
    if constexpr (!kPostgresql)
        return;
    for (auto& t : tables) {
        for (Column& c : t->columns) {
            if (c.userType || c.pgStore.kind == PgStoreType::None) {
                const UserType* ut = types.empty() || c.declType.empty() ? nullptr : findType(c.declType);
                c.userType = ut;
                if (ut)
                    c.pgStore = ut->isEnum ? PgStoreType{PgStoreType::Enum} : ut->base;
                else
                    c.pgStore = PgStoreType{};
            }
        }
    }
}

/// The constraints of `sql`, named as PostgreSQL names those without a name: t_pkey, t_a_key, t_a_check,
/// t_a_fkey, with a number after a name taken.
std::vector<PgConstraint> pgConstraints(const CreateTableStmt& ct, std::string_view sql, std::string_view table)
{
    std::vector<PgConstraint> out;
    for (const ColumnDef& col : ct.columns) {
        for (const ColumnDef::Clause& cl : col.clauses)
            out.push_back(PgConstraint{cl.kind, cl.name, !cl.name.empty(), false, cl.begin, cl.end, {col.name}});
    }
    for (const TableConstraint& tc : ct.constraints) {
        PgConstraint nc;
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
    for (const PgConstraint& nc : out) {
        if (nc.named)
            taken.push_back(toLower(nc.name));
    }
    for (PgConstraint& nc : out) {
        if (nc.named)
            continue;
        std::string base(table);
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


std::vector<PgConstraint> pgConstraints(const std::string& sql, std::string_view table)
{
    const StatementNode node = parseOne(sql);
    return pgConstraints(std::get<CreateTableStmt>(node.body), sql, table);
}

std::string pgConstraintName(const Table& t, char kind, std::size_t nth)
{
    try {
        std::size_t k = 0;
        for (const PgConstraint& pc : pgConstraints(t.sql, t.name)) {
            if (pc.kind == kind && k++ == nth)
                return pc.name;
        }
    } catch (const Error&) {
        // a table without a CREATE TABLE text of its own: the default name
    }
    return t.name + (kind == 'c' ? "_check" : "_fkey");
}

std::string pgUniqueName(const Table& t, const Index* ix)
{
    if (ix && !ix->sql.empty())
        return ix->name;  // CREATE UNIQUE INDEX, and UNIQUE added by ALTER TABLE
    const bool primary = !ix || ix->origin == 2;
    std::vector<std::string> cols;
    if (ix) {
        for (const IndexPart& part : ix->parts)
            if (part.column >= 0 && std::size_t(part.column) < t.columns.size())
                cols.push_back(t.columns[std::size_t(part.column)].name);
    } else {
        for (const int k : t.primaryKey)
            cols.push_back(t.columns[std::size_t(k)].name);
    }
    try {
        for (const PgConstraint& pc : pgConstraints(t.sql, t.name)) {
            if (pc.kind != (primary ? 'p' : 'u') || pc.columns.size() != cols.size())
                continue;
            bool same = true;
            for (std::size_t i = 0; same && i < cols.size(); ++i)
                same = equalsNoCase(pc.columns[i], cols[i]);
            if (same)
                return pc.name;
        }
    } catch (const Error&) {
    }
    return primary ? t.name + "_pkey" : ix->name;
}

std::string normalizedCreateSql(std::string_view source, const StatementNode& node,
                                std::uint32_t nameBegin, const char* prefix)
{
    std::string out = prefix;
    if (nameBegin >= node.begin && nameBegin <= node.end)
        out.append(source.substr(nameBegin, node.end - nameBegin));
    return out;
}

// --------------------------------------------------------------- tables ---

Table buildTable(const CreateTableStmt& s, std::string sql)
{
    Table t;
    t.name = s.name;
    t.sql = std::move(sql);
    t.strict = s.strict;
    t.withoutRowid = s.withoutRowid;
    if (s.columns.empty())
        invalid("table " + s.name + " has no columns");
    // Expression spans index into the text `s` was parsed from, which is
    // always the stored SQL itself (the catalog parses what it stores).
    const std::string_view src = t.sql;

    bool sawPk = false;
    for (const ColumnDef& d : s.columns) {
        for (const Column& c : t.columns) {
            if (equalsNoCase(c.name, d.name))
                invalid("duplicate column name: " + d.name);
        }
        Column c;
        c.name = d.name;
        c.declType = d.type;
        c.affinity = affinityOfTypeName(d.type);
        if (kPostgresql)
            c.pgStore = pgStoreTypeOf(d.type);
        if (s.strict) {
            if (d.type.empty())
                invalid("missing datatype for " + s.name + "." + d.name);
            const auto st = strictTypeOfName(d.type);
            if (!st)
                invalid("unknown datatype for " + s.name + "." + d.name + ": \"" + d.type + "\"");
            c.strictType = *st;
            switch (*st) {
                case StrictType::Integer: c.affinity = Affinity::Integer; break;
                case StrictType::Real: c.affinity = Affinity::Real; break;
                case StrictType::Text: c.affinity = Affinity::Text; break;
                case StrictType::Blob:
                case StrictType::Any:
                case StrictType::Datetime: c.affinity = Affinity::Blob; break;
            }
        }
        if (!d.collation.empty()) {
            const auto coll = collationOfName(d.collation);
            if (!coll)
                invalid("no such collation sequence: " + d.collation);
            c.collation = *coll;
        } else if (c.affinity == Affinity::Text) {
            c.collation = kDefaultCollation;
        }
        c.notNull = d.notNull;
        c.declaredNotNull = d.notNull;
        c.notNullConflict = d.notNullConflict;
        if (d.defaultExpr) {
            if (d.generated)
                invalid("cannot use DEFAULT on a generated column");
            c.hasDefault = true;
            c.defaultSql = spanText(src, *d.defaultExpr);
            if (d.defaultExpr->kind == ExprKind::Literal) {
                c.defaultConstant = true;
                c.defaultValue = d.defaultExpr->literal;
            } else {
                c.defaultConstant = false;
            }
        }
        if (d.generated) {
            c.generated = d.stored ? 2 : 1;
            c.generatedSql = spanText(src, *d.generated);
        }
        if (d.primaryKey) {
            if (sawPk)
                invalid("table \"" + s.name + "\" has more than one primary key");
            sawPk = true;
            if (d.generated)
                invalid("generated columns cannot be part of the PRIMARY KEY");
            t.primaryKey.push_back(int(t.columns.size()));
            t.pkDesc.push_back(d.pkDesc);
            t.pkCollation.push_back(c.collation);
            t.pkConflict = d.pkConflict;
            t.autoincrement = d.autoincrement;
        }
        for (const CheckDef& ck : d.checks)
            t.checks.push_back(Check{ck.name, spanText(src, *ck.expr)});
        for (const ForeignKeyDef& fk : d.references) {
            ForeignKey f;
            f.columns.push_back(int(t.columns.size()));
            f.parentTable = fk.table;
            f.parentColumns = fk.parentColumns;
            f.onDelete = fk.onDelete;
            f.onUpdate = fk.onUpdate;
            f.deferred = fk.deferred;
            t.foreignKeys.push_back(std::move(f));
        }
        t.columns.push_back(std::move(c));
    }

    for (const TableConstraint& tc : s.constraints) {
        switch (tc.kind) {
            case TableConstraint::Kind::PrimaryKey: {
                if (sawPk)
                    invalid("table \"" + s.name + "\" has more than one primary key");
                sawPk = true;
                for (const IndexedColumn& ic : tc.columns) {
                    if (ic.expr->kind != ExprKind::Column || !ic.expr->table.empty())
                        invalid("expressions prohibited in PRIMARY KEY and UNIQUE constraints");
                    const int pos = t.find(ic.expr->name);
                    if (pos < 0 || pos >= int(t.columns.size()))
                        throw Error(ErrorCode::NoSuchColumn, "no such column: " + ic.expr->name);
                    if (t.columns[std::size_t(pos)].generated)
                        invalid("generated columns cannot be part of the PRIMARY KEY");
                    if (std::find(t.primaryKey.begin(), t.primaryKey.end(), pos) !=
                        t.primaryKey.end())
                        continue;
                    t.primaryKey.push_back(pos);
                    t.pkDesc.push_back(ic.desc);
                    Collation coll = t.columns[std::size_t(pos)].collation;
                    if (!ic.collation.empty()) {
                        const auto c = collationOfName(ic.collation);
                        if (!c)
                            invalid("no such collation sequence: " + ic.collation);
                        coll = *c;
                    }
                    t.pkCollation.push_back(coll);
                }
                t.pkConflict = tc.conflict;
                t.autoincrement = tc.autoincrement;
                break;
            }
            case TableConstraint::Kind::Check:
                t.checks.push_back(Check{tc.name, spanText(src, *tc.check)});
                break;
            case TableConstraint::Kind::ForeignKey: {
                ForeignKey f;
                for (const std::string& cn : tc.fk.columns) {
                    const int pos = t.find(cn);
                    if (pos < 0 || pos >= int(t.columns.size()))
                        invalid("unknown column \"" + cn + "\" in foreign key definition");
                    f.columns.push_back(pos);
                }
                f.parentTable = tc.fk.table;
                f.parentColumns = tc.fk.parentColumns;
                if (!f.parentColumns.empty() && f.parentColumns.size() != f.columns.size())
                    invalid("number of columns in foreign key does not match the number of "
                            "columns in the referenced table");
                f.onDelete = tc.fk.onDelete;
                f.onUpdate = tc.fk.onUpdate;
                f.deferred = tc.fk.deferred;
                t.foreignKeys.push_back(std::move(f));
                break;
            }
            case TableConstraint::Kind::Unique:
                for (const IndexedColumn& ic : tc.columns) {
                    if (ic.expr->kind != ExprKind::Column || !ic.expr->table.empty())
                        invalid("expressions prohibited in PRIMARY KEY and UNIQUE constraints");
                    if (t.find(ic.expr->name) < 0)
                        throw Error(ErrorCode::NoSuchColumn, "no such column: " + ic.expr->name);
                }
                break;
        }
    }

    // INTEGER PRIMARY KEY (exactly that type name, ascending) aliases the rowid.
    if (t.primaryKey.size() == 1 && !t.withoutRowid) {
        const Column& c = t.columns[std::size_t(t.primaryKey[0])];
        if (equalsNoCase(c.declType, "INTEGER") && !t.pkDesc[0])
            t.rowidAlias = t.primaryKey[0];
    }
    if (t.autoincrement && t.rowidAlias < 0)
        invalid("AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
    if (t.withoutRowid && t.primaryKey.empty())
        invalid("PRIMARY KEY missing on table " + s.name);
    // Primary key columns never hold NULL (libsql divergence V5); the rowid
    // alias is assigned when left NULL instead.
    for (const int pk : t.primaryKey) {
        if (pk != t.rowidAlias)
            t.columns[std::size_t(pk)].notNull = true;
        t.columns[std::size_t(pk)].primaryKey = true;
    }
    for (const Collation c : t.pkCollation)
        storedKeyCollation(c);
    return t;
}

namespace {

/// The same set of columns as the primary key, under the same collations:
/// uniqueness over a set does not depend on its order, so such a UNIQUE
/// constraint adds nothing the key does not already enforce.
bool sameColumns(const std::vector<IndexPart>& a, const Table& t)
{
    if (a.size() != t.primaryKey.size())
        return false;
    for (const IndexPart& p : a) {
        bool found = false;
        for (std::size_t k = 0; k < t.primaryKey.size(); ++k)
            found = found || (t.primaryKey[k] == p.column && t.pkCollation[k] == p.collation);
        if (!found)
            return false;
    }
    return true;
}

}  // namespace

std::vector<Index> implicitIndexes(const Table& t, const CreateTableStmt& s)
{
    std::vector<Index> out;
    int ordinal = 0;
    // SQLite numbers its autoindexes across the key of a rowid table (which
    // libsql clusters on instead of indexing) and every UNIQUE constraint.
    const bool pkCounts = t.hasRowid() && !t.primaryKey.empty() && t.rowidAlias < 0;
    auto add = [&](std::vector<IndexPart> parts, Conflict conflict) {
        ++ordinal;
        for (const IndexPart& p : parts)
            storedKeyCollation(p.collation);
        if (sameColumns(parts, t))
            return;
        for (const Index& ix : out) {
            if (ix.parts.size() == parts.size()) {
                bool same = true;
                for (std::size_t i = 0; i < parts.size(); ++i)
                    same = same && ix.parts[i].column == parts[i].column &&
                           ix.parts[i].collation == parts[i].collation;
                if (same)
                    return;
            }
        }
        Index ix;
        ix.name = "sqlite_autoindex_" + t.name + "_" + std::to_string(ordinal);
        ix.table = t.name;
        ix.parts = std::move(parts);
        ix.unique = true;
        ix.onConflict = conflict;
        ix.origin = 1;
        out.push_back(std::move(ix));
    };
    bool pkSeen = false;
    for (const ColumnDef& d : s.columns) {
        if (d.primaryKey && pkCounts) {
            ++ordinal;
            pkSeen = true;
        }
        if (d.unique) {
            const int pos = t.find(d.name);
            IndexPart p;
            p.column = pos;
            p.collation = t.columns[std::size_t(pos)].collation;
            add({p}, d.uniqueConflict);
        }
    }
    for (const TableConstraint& tc : s.constraints) {
        if (tc.kind == TableConstraint::Kind::PrimaryKey && pkCounts && !pkSeen) {
            ++ordinal;
            pkSeen = true;
        }
        if (tc.kind != TableConstraint::Kind::Unique)
            continue;
        std::vector<IndexPart> parts;
        for (const IndexedColumn& ic : tc.columns) {
            IndexPart p;
            p.column = t.find(ic.expr->name);
            p.collation = t.columns[std::size_t(p.column)].collation;
            if (!ic.collation.empty()) {
                const auto c = collationOfName(ic.collation);
                if (!c)
                    invalid("no such collation sequence: " + ic.collation);
                p.collation = *c;
            }
            p.desc = ic.desc;
            parts.push_back(p);
        }
        add(std::move(parts), tc.conflict);
    }
    return out;
}

Index buildIndex(const CreateIndexStmt& s, const Table& t, std::string sql)
{
    Index ix;
    ix.name = s.name;
    ix.table = t.name;
    ix.unique = s.unique;
    ix.sql = std::move(sql);
    const std::string_view src = ix.sql;
    for (const IndexedColumn& ic : s.columns) {
        IndexPart p;
        p.desc = ic.desc;
        if (ic.expr->kind == ExprKind::Column && ic.expr->table.empty()) {
            p.column = t.find(ic.expr->name);
            if (p.column < 0)
                throw Error(ErrorCode::NoSuchColumn, "no such column: " + ic.expr->name);
            if (p.column == int(t.columns.size()))
                p.column = -2;
            else
                p.collation = t.columns[std::size_t(p.column)].collation;
        } else {
            p.column = -1;
            p.exprSql = spanText(src, *ic.expr);
        }
        if (!ic.collation.empty()) {
            const auto c = collationOfName(ic.collation);
            if (!c)
                invalid("no such collation sequence: " + ic.collation);
            p.collation = *c;
        }
        storedKeyCollation(p.collation);
        ix.parts.push_back(std::move(p));
    }
    if (s.where)
        ix.whereSql = spanText(src, *s.where);
    return ix;
}

}  // namespace sql::internal

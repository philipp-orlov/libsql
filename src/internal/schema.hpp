// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The schema: tables, indexes, views and triggers of one store, decoded from
// the CREATE statements kept in its catalog. Decoded once per schema version
// and shared, immutable, by every transaction that sees that version.
//
// Expressions (defaults, CHECK, generated columns, index expressions, partial
// index predicates) are kept as SQL text; whoever needs to evaluate one parses
// it into a tree of its own, so nothing here is mutated after decoding.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "internal/ast.hpp"
#include "internal/types.hpp"

namespace sql::internal {

/// PostgreSQL: the type a column converts a value to when a row is written (an assignment cast).
struct PgStoreType
{
    enum Kind : std::uint8_t
    {
        None,
        Int16,
        Int32,
        Int64,
        Numeric,
        Float,
        Text,       ///< text, varchar(n), char(n): n is the length, -1 for none
        Bool,
        Date,
        Timestamp,
        Timestamptz,
        Time,
        Interval,
        Uuid,
        Json,
        Jsonb,
        Bytea,
        Array,
        Enum,  ///< a CREATE TYPE ... AS ENUM: the column's userType holds the labels
    };
    Kind kind = None;
    bool fixed = false;  ///< Text: char(n), not varchar(n)
    std::int32_t n = -1;          ///< Text: the length
    std::int32_t precision = -1;  ///< Numeric
    std::int32_t scale = -1;      ///< Numeric
};

struct Column
{
    std::string name;
    std::string declType;  ///< as written; empty when none
    Affinity affinity = Affinity::Blob;
    StrictType strictType = StrictType::Any;  ///< meaningful in STRICT tables
    Collation collation = Collation::Binary;
    bool notNull = false;
    bool declaredNotNull = false;  ///< NOT NULL as written (PRAGMA table_info)
    Conflict notNullConflict = Conflict::Default;
    bool primaryKey = false;
    std::uint8_t generated = 0;  ///< 0 none, 1 VIRTUAL, 2 STORED
    std::string generatedSql;
    bool hasDefault = false;
    std::string defaultSql;    ///< the DEFAULT expression's text
    bool defaultConstant = true;  ///< a literal, so `defaultValue` holds it
    Value defaultValue;
    PgStoreType pgStore;  ///< PostgreSQL: what a written value converts to
    /// PostgreSQL: the enum or domain the column's type names, in the same schema; set by Schema::settle.
    const struct UserType* userType = nullptr;
};

struct IndexPart
{
    int column = -1;        ///< table column, -1 for an expression, -2 for the rowid
    std::string exprSql;    ///< expression index part
    Collation collation = Collation::Binary;
    bool desc = false;
};

struct Index
{
    std::string name;
    std::string table;
    std::vector<IndexPart> parts;
    bool unique = false;
    Conflict onConflict = Conflict::Default;
    std::string whereSql;     ///< partial index predicate, or empty
    std::uint8_t origin = 0;  ///< 0 CREATE INDEX, 1 UNIQUE constraint, 2 PRIMARY KEY
    std::string sql;          ///< empty for implicit indexes
    std::uint64_t id = 0;
    std::string entriesDb;
    unsigned position = 0;    ///< in Schema::indexes, for handle caches

    bool hasExpressions() const noexcept;
};

struct ForeignKey
{
    std::vector<int> columns;  ///< child columns, positions
    std::string parentTable;
    std::vector<std::string> parentColumns;  ///< empty: the parent's primary key
    FkAction onDelete = FkAction::NoAction;
    FkAction onUpdate = FkAction::NoAction;
    bool deferred = false;
};

struct Check
{
    std::string name;
    std::string sql;
};

struct Table
{
    std::string name;
    std::string sql;
    std::uint64_t id = 0;
    std::string dataDb;
    bool strict = false;
    bool withoutRowid = false;
    bool autoincrement = false;
    std::vector<Column> columns;
    std::vector<int> primaryKey;         ///< column positions, in key order
    std::vector<bool> pkDesc;
    std::vector<Collation> pkCollation;
    Conflict pkConflict = Conflict::Default;
    int rowidAlias = -1;                 ///< the INTEGER PRIMARY KEY column, or -1
    std::vector<ForeignKey> foreignKeys;
    std::vector<Check> checks;
    std::vector<const Index*> indexes;   ///< filled in by the schema
    unsigned position = 0;

    bool hasRowid() const noexcept { return !withoutRowid; }
    /// Rows are stored under the rowid (8 raw bytes) rather than the declared key.
    bool keyedByRowid() const noexcept { return hasRowid() && (primaryKey.empty() || rowidAlias >= 0); }
    /// A rowid table clustered by a declared key keeps its rowid in the payload.
    bool payloadRowid() const noexcept { return hasRowid() && !keyedByRowid(); }
    /// Slots in a row buffer: the columns, then the rowid for rowid tables.
    std::size_t width() const noexcept { return columns.size() + (hasRowid() ? 1 : 0); }
    int rowidSlot() const noexcept { return hasRowid() ? int(columns.size()) : -1; }
    /// Case-insensitive; understands rowid/oid/_rowid_ unless a column has
    /// that name. -1 when absent.
    int find(std::string_view column) const noexcept;
    bool hasGenerated() const noexcept;
};

struct View
{
    std::string name;
    std::string sql;
    std::uint64_t id = 0;
};

struct Trigger
{
    std::string name;
    std::string table;
    std::string sql;
    TriggerTime time = TriggerTime::Before;
    TriggerEvent event = TriggerEvent::Insert;
    std::vector<std::string> updateOf;
    std::uint64_t id = 0;
    /// The Transact-SQL form: the writer keeps the changed rows, and the body runs as a batch after the statement.
    bool script = false;
    std::uint8_t events = 0;      ///< a bit for each TriggerEvent
    std::uint32_t bodyBegin = 0;  ///< where the batch starts in `sql`
};

/// A stored procedure or a function (Transact-SQL): its CREATE text.
struct Routine
{
    std::string name;
    std::string sql;
    bool function = false;
    std::uint64_t id = 0;
};

/// A sequence (PostgreSQL's CREATE SEQUENCE): its options. The value it is at is kept apart from the schema, so
/// nextval() does not edit the schema.
struct Sequence
{
    std::string name;
    std::uint64_t id = 0;
    std::int64_t increment = 1;
    std::int64_t minValue = 1;
    std::int64_t maxValue = 0x7FFFFFFFFFFFFFFF;
    std::int64_t start = 1;
    std::int64_t cache = 1;
    bool cycle = false;
    std::uint8_t bits = 64;  ///< AS smallint (16), integer (32) or bigint (64)
    /// OWNED BY table.column: the sequence goes with the table. Empty when it belongs to none.
    std::string ownerTable, ownerColumn;
};

/// PostgreSQL: a type of CREATE TYPE ... AS ENUM, or of CREATE DOMAIN.
struct UserType
{
    std::string name;
    std::uint64_t id = 0;
    bool isEnum = true;
    std::vector<std::string> labels;  ///< enum: in their order
    // Domain:
    std::string baseType;  ///< as written
    PgStoreType base;
    bool notNull = false;
    std::string defaultSql;     ///< empty: none
    std::vector<Check> checks;  ///< CHECK (VALUE ...), by name

    /// The position of `label`, or -1.
    int labelIndex(std::string_view label) const noexcept
    {
        for (std::size_t i = 0; i < labels.size(); ++i)
            if (labels[i] == label)
                return int(i);
        return -1;
    }
};

/// A domain's CHECK text with VALUE read as the column `column`.
std::string pgDomainCheckOn(const std::string& sql, std::string_view column);

/// A process-wide counter: every schema object, and every edit made to one,
/// takes a fresh value.
std::uint64_t nextSchemaStamp() noexcept;

/// One immutable decoded schema.
struct Schema
{
    std::uint64_t version = 0;
    /// Changes whenever the object is edited (a transaction's DDL edits its
    /// copy in place), so a plan can tell "same object" from "same content".
    std::uint64_t stamp = nextSchemaStamp();
    std::vector<std::unique_ptr<Table>> tables;
    std::vector<std::unique_ptr<Index>> indexes;
    std::vector<std::unique_ptr<View>> views;
    std::vector<std::unique_ptr<Trigger>> triggers;
    std::vector<std::unique_ptr<Routine>> routines;
    std::vector<std::unique_ptr<Sequence>> sequences;
    std::vector<std::unique_ptr<UserType>> types;
    std::int64_t userVersion = 0;
    std::int64_t applicationId = 0;

    const Table* findTable(std::string_view name) const noexcept;
    const Index* findIndex(std::string_view name) const noexcept;
    const View* findView(std::string_view name) const noexcept;
    const Trigger* findTrigger(std::string_view name) const noexcept;
    const Routine* findRoutine(std::string_view name) const noexcept;
    const Sequence* findSequence(std::string_view name) const noexcept;
    const UserType* findType(std::string_view name) const noexcept;
    /// Triggers on `table` for `event`, in creation order.
    std::vector<const Trigger*> triggersOn(std::string_view table) const;
    /// Tables whose foreign keys name `parent`.
    std::vector<const Table*> childrenOf(std::string_view parent) const;

    /// Deep copy, for editing under DDL.
    std::shared_ptr<Schema> clone() const;
    /// Rebuilds positions and the table -> index links after an edit.
    void settle();
};

/// Builds a Table from its CREATE TABLE statement, validating it the way
/// SQLite does. `sql` is the text to store. Throws on invalid definitions.
Table buildTable(const CreateTableStmt& s, std::string sql);

/// The implicit indexes a table's UNIQUE (and, for WITHOUT ROWID tables, no)
/// constraints need, named sqlite_autoindex_<table>_<n>.
std::vector<Index> implicitIndexes(const Table& t, const CreateTableStmt& s);

/// Builds an Index from CREATE INDEX against `t`.
Index buildIndex(const CreateIndexStmt& s, const Table& t, std::string sql);

/// A constraint of a CREATE TABLE text, by the name PostgreSQL gives it: its own (CONSTRAINT name), or t_pkey,
/// t_a_key, t_a_check, t_a_fkey, with a number after a name taken. `kind` is 'p', 'u', 'c' or 'f'. In the order of
/// the text: each column's clauses, then the table constraints, which is also the order of Table::checks and
/// Table::foreignKeys for each kind.
struct PgConstraint
{
    char kind = 0;
    std::string name;
    bool named = false;  ///< written with CONSTRAINT name
    bool tableLevel = false;
    std::uint32_t begin = 0, end = 0;  ///< span in the text, with the CONSTRAINT name
    std::vector<std::string> columns;
};
std::vector<PgConstraint> pgConstraints(const CreateTableStmt& ct, std::string_view sql, std::string_view table);
std::vector<PgConstraint> pgConstraints(const std::string& sql, std::string_view table);
/// PostgreSQL's name of the `nth` CHECK ('c') or FOREIGN KEY ('f') of `t`, as Table::checks and Table::foreignKeys
/// hold them.
std::string pgConstraintName(const Table& t, char kind, std::size_t nth);
/// PostgreSQL's name of the key a duplicate breaks: the primary key (`ix` null) or the UNIQUE constraint or index.
std::string pgUniqueName(const Table& t, const Index* ix);

/// "CREATE TABLE name..." text from a statement and its source.
std::string normalizedCreateSql(std::string_view source, const StatementNode& node,
                                std::uint32_t nameBegin, const char* prefix);

}  // namespace sql::internal

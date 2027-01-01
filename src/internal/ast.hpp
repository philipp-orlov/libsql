// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The statement tree the parser builds. Planning works on a tree it owns (a
// fresh parse of the statement's text), and writes its resolutions -- slots,
// functions, affinities, sub-plans -- into the nodes, so evaluation is a walk
// over this same tree.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "internal/arena.hpp"
#include "internal/types.hpp"
#include "sql/json.hpp"
#include "sql/sql.hpp"

namespace sql::internal {

struct FunctionDef;
struct SelectStmt;
struct Expr;
struct SubqueryPlan;
/// Destroys an expression node: a node the parser placed in its statement's
/// arena is only destructed, its memory going with the arena.
struct ExprDelete
{
    void operator()(Expr* e) const noexcept;
};
using ExprPtr = std::unique_ptr<Expr, ExprDelete>;

// ---------------------------------------------------------- expressions ---

enum class ExprKind : std::uint8_t
{
    Literal,
    Column,     ///< [schema.][table.]column; resolved to a frame slot
    Parameter,  ///< `param` is the zero-based parameter index
    Unary,
    Binary,
    Is,         ///< lhs IS [NOT] rhs (null-safe equality); also IS [NOT] DISTINCT FROM, ISNULL, NOTNULL
    InList,     ///< lhs [NOT] IN (list...)
    InSelect,   ///< lhs [NOT] IN (select)
    Between,    ///< lhs [NOT] BETWEEN list[0] AND list[1]
    Like,       ///< lhs [NOT] LIKE/GLOB rhs [ESCAPE extra]
    Cast,       ///< CAST(lhs AS name)
    Case,       ///< CASE [lhs] WHEN list[2k] THEN list[2k+1] ... [ELSE rhs] END
    Collate,    ///< lhs COLLATE name
    Function,   ///< scalar call: name(list...)
    Aggregate,  ///< aggregate call, after resolution
    Window,     ///< function call with OVER
    Subquery,   ///< (SELECT ...)
    Exists,     ///< [NOT] EXISTS (SELECT ...)
    RowValue,   ///< (a, b, ...)
    Raise,      ///< RAISE(IGNORE|ROLLBACK|ABORT|FAIL[, message])
    Slot,       ///< planner-made: read frame slot `slot` (a computed value)
};

enum class UnaryOp : std::uint8_t
{
    Negate,
    Plus,
    Not,
    BitNot,
};

enum class BinaryOp : std::uint8_t
{
    Or,
    And,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Concat,
    BitAnd,
    BitOr,
    ShiftLeft,
    ShiftRight,
};

enum class LikeKind : std::uint8_t
{
    Like,
    Glob,
    Regexp,
    Match,
};

enum class RaiseKind : std::uint8_t
{
    Ignore,
    Rollback,
    Abort,
    Fail,
};

const char* spell(BinaryOp op) noexcept;

struct OrderTerm
{
    ExprPtr expr;  ///< typed parse: a Column with `star` for ORDER BY ALL
    bool desc = false;
    std::uint8_t nulls = 0;  ///< 0 default, 1 NULLS FIRST, 2 NULLS LAST
    bool ascending = false;  ///< ASC is in the text
    /// Resolved: the result column this term names (alias or position), or -1.
    int output = -1;
};

enum class FrameUnit : std::uint8_t
{
    Rows,
    Range,
    Groups,
};

enum class FrameBound : std::uint8_t
{
    UnboundedPreceding,
    Preceding,
    CurrentRow,
    Following,
    UnboundedFollowing,
};

enum class FrameExclude : std::uint8_t
{
    NoOthers,
    CurrentRow,
    Group,
    Ties,
};

struct WindowSpec
{
    std::string base;  ///< a named window this one builds on, or empty
    std::vector<ExprPtr> partition;
    std::vector<OrderTerm> order;
    bool hasFrame = false;
    FrameUnit unit = FrameUnit::Range;
    FrameBound startKind = FrameBound::UnboundedPreceding;
    FrameBound endKind = FrameBound::CurrentRow;
    ExprPtr startExpr, endExpr;
    FrameExclude exclude = FrameExclude::NoOthers;
    bool ignoreNulls = false;  ///< Typed parse: f(x IGNORE NULLS) OVER ...
};

/// One node for every expression shape. Only the fields its `kind` names are
/// meaningful.
struct Expr
{
    // User-provided, so make_unique<Expr>() runs the member initializers
    // without first zero-filling the whole node.
    Expr() noexcept {}

    ExprKind kind = ExprKind::Literal;
    std::uint8_t op = 0;  ///< UnaryOp, BinaryOp, LikeKind or RaiseKind
    bool negated = false; ///< Is (IS NOT), InList, InSelect, Between, Like, Exists
    bool distinct = false;  ///< Aggregate/Window: f(DISTINCT x). Typed parse: TRY_CAST, ILIKE, IS DISTINCT FROM
    bool star = false;      ///< count(*)
    bool inArena = false;   ///< allocated in a statement's arena (makeExpr)

    Value literal;       ///< Literal; Raise message
    std::string name;    ///< Column name; function name; collation name; cast type name; window name
    std::string table;   ///< Column qualifier
    std::string schema;  ///< Column schema qualifier
    std::size_t param = 0;

    ExprPtr lhs, rhs, extra;   ///< extra: LIKE's ESCAPE
    std::vector<ExprPtr> list; ///< arguments, IN list, CASE arms, BETWEEN bounds, row values
    std::unique_ptr<SelectStmt> select;  ///< Subquery, Exists, InSelect
    std::unique_ptr<WindowSpec> window;  ///< Window
    ExprPtr filter;                      ///< FILTER (WHERE ...)
    std::vector<OrderTerm> orderBy;      ///< ORDER BY inside an aggregate's arguments

    std::uint32_t begin = 0, end = 0;  ///< source span, for result column names
    unsigned height = 1;

    // ---- written by the planner ----
    int slot = -1;                 ///< Column/Aggregate/Window/Slot: frame slot
    const FunctionDef* fn = nullptr;
    SubqueryPlan* sub = nullptr;   ///< Subquery/Exists/InSelect
    Affinity affinity = Affinity::Blob;     ///< expression affinity (column's, cast's)
    bool hasAffinity = false;               ///< a column or CAST: affinity applies in comparisons
    bool strictDatetime = false;            ///< a DATETIME column: legacy-style comparison
    std::uint8_t pgJson = 0;                ///< PostgreSQL: a json, jsonb or array column
    const struct UserType* pgEnum = nullptr;  ///< PostgreSQL: a value of this enum type (a column, a cast)
    Collation collation = Collation::Binary;
    std::uint8_t collationStrength = 0;     ///< 0 none, 1 from a column, 2 explicit COLLATE
    std::uint32_t escapeChar = 0;           ///< LIKE: constant ESCAPE character, resolved
    int aggIndex = -1;                      ///< Aggregate: index in the core's aggregate list
    /// Comparisons: the shape eval.cpp classified on first evaluation, for
    /// its direct compare path (0 not yet classified).
    mutable std::uint8_t fastShape = 0;
    mutable Value scratch;                  ///< where computed results live
    mutable std::vector<const Value*> argv; ///< Function: argument pointers, reused

    std::string describe() const;
};

/// libsql bounds expression trees more generously than SQLite's 1000, so that
/// long flat chains (`a OR b OR ...`) generated by applications keep working.
inline constexpr unsigned kMaxExprHeight = 2048;

/// A new node: in the arena of the statement being parsed, if any, else on
/// the heap.
ExprPtr makeExpr(ExprKind kind);
/// Nodes made by makeExpr on this thread go to `a` (null: the heap) while
/// the guard lives.
class ArenaScope
{
public:
    explicit ArenaScope(Arena* a) noexcept;
    ~ArenaScope();
    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;

private:
    Arena* saved_;
};
/// Block size of the arenas statements parsed on this thread get.
void setArenaBlockSize(std::size_t bytes) noexcept;
std::size_t arenaBlockSize() noexcept;

// ------------------------------------------------------------- SELECT ----

struct ResultColumn
{
    /// Typed parse: `* EXCLUDE (a, b)`, `* REPLACE (e AS a)`, `* RENAME (a AS b)`, and `* [NOT] LIKE 'a%'`: a Like without lhs.
    struct StarModifiers
    {
        std::vector<std::string> exclude;
        std::vector<std::pair<std::string, ExprPtr>> replace;
        std::vector<std::pair<std::string, std::string>> rename;
        ExprPtr like;
    };
    ExprPtr expr;  ///< null for a star
    std::string alias;
    std::string starTable;  ///< `t.*`; empty for a bare `*`
    std::unique_ptr<StarModifiers> starMods;
    std::uint32_t begin = 0, end = 0;
    bool star = false;
};
static_assert(sizeof(ResultColumn) <= 96, "ResultColumn exceeded 96-byte budget");

enum class JoinType : std::uint8_t
{
    Inner,
    Left,
    Right,
    Full,
    Cross,
    Semi,        ///< typed parse, as the ones after it
    Anti,
    Positional,
};

/// Typed parse: TABLESAMPLE and USING SAMPLE.
struct SampleClause
{
    ExprPtr size;
    bool percent = false;
    std::string method;  ///< in lower case; empty when not given
    ExprPtr seed;
};

/// Typed parse: PIVOT and UNPIVOT.
struct PivotClause
{
    /// PIVOT: an expression whose values become columns. `in` and `names` are for IN (value AS name, ...).
    struct On
    {
        ExprPtr expr;
        bool hasIn = false;
        std::vector<ExprPtr> in;
        std::vector<std::string> names;  ///< empty for a value without a name
    };
    bool unpivot = false, includeNulls = false;
    std::vector<On> on;
    std::vector<ResultColumn> columns;   ///< PIVOT: the aggregates; UNPIVOT: the columns, or a RowValue of several
    bool grouped = false;
    std::vector<std::string> groupBy;
    std::string nameColumn;              ///< UNPIVOT; empty when not given
    std::vector<std::string> valueColumns;
};

struct FromItem
{
    enum class Kind : std::uint8_t
    {
        Table,
        Subquery,
        Function,
        Group,  ///< a parenthesized join: `(a JOIN b)`
    };
    Kind kind = Kind::Table;
    std::string schema, name, alias;
    std::unique_ptr<SelectStmt> subquery;
    std::vector<ExprPtr> args;      ///< table-valued function arguments
    std::vector<std::string> argNames;  ///< typed parse: the name of each argument, empty for a positional one
    std::vector<FromItem> group;    ///< Group
    /// How this item joins the items before it; ignored on the first.
    JoinType join = JoinType::Inner;
    bool natural = false;
    ExprPtr on;
    std::vector<std::string> usingColumns;
    std::string indexedBy;
    bool notIndexed = false;
    /// PostgreSQL: LATERAL (a sub-query that reads the items to its left), WITH ORDINALITY, and AS t(a, b): the names
    /// of the columns. A function of one column that is only aliased takes the alias as the column's name.
    bool lateral = false;
    bool ordinality = false;
    bool aliasNamesColumn = false;
    std::vector<std::string> columnNames;
    std::unique_ptr<SampleClause> sample;
    bool asof = false;                   ///< typed parse: ASOF before the join
    std::unique_ptr<PivotClause> pivot;  ///< typed parse: of the items in `group`, whose kind is Group
};

struct NamedWindow
{
    std::string name;
    WindowSpec spec;
};

struct SelectCore
{
    bool distinct = false;
    /// PostgreSQL: SELECT DISTINCT ON (expressions): the first row of each group of equal values, in ORDER BY order.
    std::vector<ExprPtr> distinctOn;
    std::vector<ResultColumn> columns;
    std::vector<FromItem> from;
    ExprPtr where;
    std::vector<ExprPtr> groupBy;
    ExprPtr having;
    std::vector<NamedWindow> windows;
    /// Typed parse: GROUP BY ROLLUP, CUBE and GROUPING SETS, as positions in groupBy; GROUP BY ALL; QUALIFY.
    std::vector<std::vector<std::size_t>> groupingSets;
    bool groupByAll = false;
    ExprPtr qualify;
    bool compoundAll = false;  ///< Typed parse: INTERSECT ALL or EXCEPT ALL is before this SELECT
    bool byName = false;       ///< Typed parse: UNION [ALL] BY NAME is before this SELECT
    std::unique_ptr<SampleClause> sample;
    /// Non-empty for `VALUES (...), (...)`.
    std::vector<std::vector<ExprPtr>> values;
};

enum class CompoundOp : std::uint8_t
{
    UnionAll,
    Union,
    Intersect,
    Except,
};

struct StatementNode;

struct CommonTableExpr
{
    std::string name;
    std::vector<std::string> columns;
    std::unique_ptr<SelectStmt> select;
    std::unique_ptr<StatementNode> statement;  ///< typed parse: INSERT, UPDATE, DELETE or MERGE, in place of `select`
    std::vector<std::string> usingKey;         ///< typed parse: USING KEY (a, b)
    std::uint8_t materialized = 0;  ///< 0 default, 1 MATERIALIZED, 2 NOT MATERIALIZED
};

struct WithClause
{
    bool recursive = false;
    std::vector<CommonTableExpr> ctes;
};

struct SelectStmt
{
    std::unique_ptr<WithClause> with;
    std::vector<SelectCore> cores;
    std::vector<CompoundOp> ops;  ///< between cores; cores.size() - 1 entries
    std::vector<OrderTerm> order;
    ExprPtr limit, offset;
    bool limitPercent = false;  ///< Typed parse: LIMIT n%
    std::optional<JsonOptions> forJson;
};

// ---------------------------------------------------------------- DML ----

enum class Conflict : std::uint8_t
{
    Default,  ///< none given: the constraint's own, else ABORT
    Rollback,
    Abort,
    Fail,
    Ignore,
    Replace,
};

struct SetClause
{
    std::vector<std::string> columns;  ///< one, or several for `(a, b) = (...)`
    ExprPtr value;
};

struct IndexedColumn
{
    ExprPtr expr;          ///< a Column node, or any expression for an expression index
    std::string collation; ///< empty when not given
    bool desc = false;
    std::uint32_t begin = 0, end = 0;
};

struct Upsert
{
    std::vector<IndexedColumn> target;
    ExprPtr targetWhere;
    bool doNothing = false;
    std::vector<SetClause> set;
    ExprPtr where;
};

struct InsertStmt
{
    std::unique_ptr<WithClause> with;
    Conflict orAction = Conflict::Default;
    std::string schema, table, alias;
    std::vector<std::string> columns;
    bool defaultValues = false;
    bool byName = false;  ///< Typed parse: INSERT INTO t BY NAME
    std::unique_ptr<SelectStmt> select;  ///< VALUES arrive as a select of one VALUES core
    std::vector<Upsert> upserts;
    std::vector<ResultColumn> returning;
};

struct UpdateStmt
{
    std::unique_ptr<WithClause> with;
    Conflict orAction = Conflict::Default;
    std::string schema, table, alias;
    std::string indexedBy;
    bool notIndexed = false;
    std::vector<SetClause> set;
    std::vector<FromItem> from;
    ExprPtr where;
    std::vector<ResultColumn> returning;
    std::vector<OrderTerm> order;
    ExprPtr limit, offset;
};

struct DeleteStmt
{
    std::unique_ptr<WithClause> with;
    std::string schema, table, alias;
    std::string indexedBy;
    bool notIndexed = false;
    ExprPtr where;
    std::vector<ResultColumn> returning;
    std::vector<OrderTerm> order;
    ExprPtr limit, offset;
};

// ---------------------------------------------------------------- DDL ----

enum class FkAction : std::uint8_t
{
    NoAction,
    Restrict,
    SetNull,
    SetDefault,
    Cascade,
};

struct ForeignKeyDef
{
    std::vector<std::string> columns;  ///< child columns
    std::string table;                 ///< parent
    std::vector<std::string> parentColumns;  ///< empty: the parent's primary key
    FkAction onDelete = FkAction::NoAction;
    FkAction onUpdate = FkAction::NoAction;
    bool deferred = false;
};

struct CheckDef
{
    std::string name;
    ExprPtr expr;
};

struct ColumnDef
{
    std::string name;
    std::string type;  ///< declared type, as written (normalized spacing)
    bool primaryKey = false;
    bool pkDesc = false;
    bool autoincrement = false;
    bool identity = false;  ///< IDENTITY (Transact-SQL): the key that the engine gives
    Conflict pkConflict = Conflict::Default;
    bool notNull = false;
    Conflict notNullConflict = Conflict::Default;
    bool unique = false;
    Conflict uniqueConflict = Conflict::Default;
    std::vector<CheckDef> checks;
    ExprPtr defaultExpr;
    std::string collation;
    ExprPtr generated;
    bool stored = false;
    std::vector<ForeignKeyDef> references;
    /// Spans in the statement text, for ALTER TABLE ... ALTER COLUMN to edit the stored definition: the type (empty
    /// when none: both at the end of the name), the DEFAULT clause, each NULL or NOT NULL clause, and the whole.
    std::uint32_t typeBegin = 0, typeEnd = 0;
    std::uint32_t defaultBegin = 0, defaultEnd = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> nullSpans;
    std::uint32_t end = 0;
    /// The PRIMARY KEY, UNIQUE, CHECK and REFERENCES clauses, with their CONSTRAINT names: for ALTER TABLE ... DROP
    /// CONSTRAINT. `kind` is 'p', 'u', 'c' or 'f'.
    struct Clause
    {
        char kind = 0;
        std::string name;
        std::uint32_t begin = 0, end = 0;
    };
    std::vector<Clause> clauses;
};

struct TableConstraint
{
    enum class Kind : std::uint8_t
    {
        PrimaryKey,
        Unique,
        Check,
        ForeignKey,
    };
    Kind kind = Kind::PrimaryKey;
    std::string name;
    std::vector<IndexedColumn> columns;
    Conflict conflict = Conflict::Default;
    bool autoincrement = false;
    ExprPtr check;
    ForeignKeyDef fk;
    std::uint32_t begin = 0, end = 0;  ///< span in the statement text, with the CONSTRAINT name
};

struct CreateTableStmt
{
    std::uint32_t nameBegin = 0;  ///< offset of the object name, for the stored SQL text
    bool temp = false;
    bool ifNotExists = false;
    std::string schema, name;
    std::vector<ColumnDef> columns;
    std::vector<TableConstraint> constraints;
    bool withoutRowid = false;
    bool strict = false;
    bool replace = false;  ///< Typed parse: CREATE OR REPLACE TABLE
    bool noData = false;   ///< Typed parse: AS query WITH NO DATA
    std::unique_ptr<SelectStmt> asSelect;
};

struct CreateIndexStmt
{
    std::uint32_t nameBegin = 0;  ///< offset of the object name, for the stored SQL text
    bool unique = false;
    bool ifNotExists = false;
    std::string schema, name, table;
    std::vector<IndexedColumn> columns;
    ExprPtr where;
};

struct CreateViewStmt
{
    std::uint32_t nameBegin = 0;  ///< offset of the object name, for the stored SQL text
    bool temp = false;
    bool ifNotExists = false;
    std::string schema, name;
    std::vector<std::string> columns;
    std::unique_ptr<SelectStmt> select;
};

enum class TriggerTime : std::uint8_t
{
    Before,
    After,
    InsteadOf,
};

enum class TriggerEvent : std::uint8_t
{
    Delete,
    Insert,
    Update,
};

struct CreateTriggerStmt
{
    std::uint32_t nameBegin = 0;  ///< offset of the object name, for the stored SQL text
    bool temp = false;
    bool ifNotExists = false;
    std::string schema, name, table;
    TriggerTime time = TriggerTime::Before;
    TriggerEvent event = TriggerEvent::Insert;
    std::vector<std::string> updateOf;
    ExprPtr when;
    std::vector<std::unique_ptr<StatementNode>> body;
    /// The Transact-SQL form (ON table AFTER events AS batch): the body is a batch that runs after the statement.
    bool script = false;
    std::uint8_t events = 0;      ///< a bit for each TriggerEvent
    std::uint32_t bodyBegin = 0;  ///< where the batch starts in the text
    bool orAlter = false;         ///< CREATE OR ALTER
    bool mustExist = false;       ///< ALTER
};

struct DropStmt
{
    enum class Kind : std::uint8_t
    {
        Table,
        Index,
        View,
        Trigger,
        Procedure,
        Function,
        Schema,  ///< typed parse, as the ones after it
        Type,
        Macro,
        Secret,
        Sequence,
    };
    Kind kind = Kind::Table;
    bool ifExists = false;
    bool cascade = false;  ///< typed parse: CASCADE
    std::string schema, name;
};

struct AlterTableStmt
{
    enum class Action : std::uint8_t
    {
        RenameTable,
        RenameColumn,
        AddColumn,
        DropColumn,
        AlterColumn,  ///< PostgreSQL: ALTER [COLUMN] c TYPE | SET/DROP DEFAULT | SET/DROP NOT NULL
        AddConstraint,       ///< PostgreSQL: ADD table_constraint [NOT VALID]; `constraint`, its text in defBegin..defEnd
        DropConstraint,      ///< PostgreSQL: DROP CONSTRAINT [IF EXISTS] `column`
        ValidateConstraint,  ///< PostgreSQL: VALIDATE CONSTRAINT `column`
        RenameConstraint,    ///< PostgreSQL: RENAME CONSTRAINT `column` TO `newName`
    };
    enum class ColumnChange : std::uint8_t
    {
        Type,
        SetDefault,
        DropDefault,
        SetNotNull,
        DropNotNull,
    };
    Action action = Action::RenameTable;
    ColumnChange change = ColumnChange::Type;
    std::uint32_t typeBegin = 0, typeEnd = 0;    ///< ALTER COLUMN ... TYPE: the new type, as written
    std::uint32_t usingBegin = 0, usingEnd = 0;  ///< ... USING expression; empty when none
    std::uint32_t exprBegin = 0, exprEnd = 0;    ///< ... SET DEFAULT expression
    std::string schema, table;
    std::string column, newName;
    std::unique_ptr<ColumnDef> def;
    std::unique_ptr<TableConstraint> constraint;
    bool notValid = false;  ///< ADD CONSTRAINT ... NOT VALID: the rows there are not checked
    std::uint32_t defBegin = 0, defEnd = 0;  ///< span of the column definition
    /// PostgreSQL: ADD COLUMN IF NOT EXISTS and DROP COLUMN IF EXISTS do nothing when the column is there, or is not.
    bool ifExists = false;
    /// Typed parse: ALTER TABLE IF EXISTS; ALTER VIEW v RENAME TO w; the fields after the column in s.a.b.
    bool tableIfExists = false, view = false;
    std::vector<std::string> path;
};

struct TransactionStmt
{
    enum class Kind : std::uint8_t
    {
        Begin,
        Commit,
        Rollback,
        Savepoint,
        Release,
        RollbackTo,
    };
    Kind kind = Kind::Begin;
    std::uint8_t mode = 0;  ///< BEGIN: 0 deferred, 1 immediate, 2 exclusive
    std::string name;
};

struct PragmaStmt
{
    std::string schema, name;
    ExprPtr value;  ///< null for a query
};

struct AttachStmt
{
    ExprPtr file;
    ExprPtr schema;
    /// Typed parse; `schema` can be null there.
    bool ifNotExists = false, replace = false;
    std::vector<std::pair<std::string, ExprPtr>> options;
};

struct DetachStmt
{
    ExprPtr schema;
    bool ifExists = false;  ///< typed parse
};

struct AnalyzeStmt
{
    std::string schema, name;
};

struct ReindexStmt
{
    std::string schema, name;
};

struct VacuumStmt
{
    std::string schema;
    ExprPtr into;
};

struct ExplainStmt
{
    bool queryPlan = false;
    bool analyze = false;  ///< typed parse: EXPLAIN ANALYZE
    std::string format;    ///< typed parse: EXPLAIN (FORMAT json), in lower case
    std::unique_ptr<StatementNode> statement;
};

/// Typed parse: COPY table FROM 'file', COPY table TO 'file' and COPY (SELECT ...) TO 'file'.
struct CopyStmt
{
    std::string schema, table;           ///< empty when `select` is set
    std::vector<std::string> columns;
    std::unique_ptr<SelectStmt> select;
    bool from = false;
    std::string path;
    std::vector<std::pair<std::string, ExprPtr>> options;  ///< names in lower case; null for an option with no value
};

/// Typed parse: DESCRIBE of a query, and SUMMARIZE of a query or a table.
struct DescribeStmt
{
    bool summarize = false;
    std::unique_ptr<SelectStmt> select;
};

/// Typed parse: PREPARE name AS statement. The numbers of its parameters start at 0.
struct PrepareStmt
{
    std::string name;
    std::unique_ptr<StatementNode> statement;
    std::vector<std::string> parameters;  ///< the spelling of each one; empty for ?
};

/// Typed parse: EXECUTE name [(value, name := value)] and DEALLOCATE [PREPARE] name.
struct ExecuteStmt
{
    bool deallocate = false;
    std::string name;
    std::vector<ExprPtr> args;
    std::vector<std::string> argNames;  ///< empty for a value by position
};

/// CREATE or ALTER of a stored procedure or a function (Transact-SQL). The statement's text is what the catalog
/// keeps; parseRoutine() reads the parameters and the body from it.
struct CreateRoutineStmt
{
    bool function = false;
    bool orAlter = false;    ///< CREATE OR ALTER
    bool mustExist = false;  ///< ALTER
    std::string schema, name;
};

/// Typed parse: MERGE INTO t USING s ON condition WHEN ... THEN ... [RETURNING ...].
struct MergeStmt
{
    enum class When : std::uint8_t
    {
        Matched,
        NotMatchedByTarget,
        NotMatchedBySource,
    };
    enum class Kind : std::uint8_t
    {
        Update,
        Insert,
        Delete,
        Nothing,
        Error,
    };
    struct Action
    {
        When when = When::Matched;
        Kind kind = Kind::Nothing;
        ExprPtr condition;
        std::vector<SetClause> set;
        std::vector<std::string> columns;  ///< INSERT (a, b) VALUES ...
        std::vector<ExprPtr> values;
        bool all = false;            ///< UPDATE and INSERT without values: each column of the source
        bool byName = false;
        bool defaultValues = false;
        ExprPtr message;             ///< ERROR 'text'; can be null
    };
    std::unique_ptr<WithClause> with;
    std::string schema, table, alias;
    std::vector<FromItem> source;  ///< one item
    std::uint32_t withBegin = 0, withEnd = 0, sourceBegin = 0, sourceEnd = 0;  ///< their spans; withEnd: 0 for none
    ExprPtr on;
    std::vector<std::string> usingColumns;
    std::vector<Action> actions;
    std::vector<ResultColumn> returning;
};

/// Typed parse: COMMENT ON {TABLE | COLUMN | ...} name IS {'text' | NULL}.
struct CommentStmt
{
    std::string kind;                ///< in lower case
    std::string schema, name, column;
    ExprPtr text;
};

/// Typed parse: EXPORT DATABASE [a TO] 'dir', IMPORT DATABASE 'dir', COPY FROM DATABASE a TO b.
struct DatabaseStmt
{
    enum class Kind : std::uint8_t
    {
        Export,
        Import,
        Copy,
    };
    Kind kind = Kind::Export;
    std::string from, to;  ///< databases
    std::string path;
    std::vector<std::pair<std::string, ExprPtr>> options;
};

/// Typed parse: CREATE SCHEMA, CREATE TYPE, CREATE MACRO, CREATE SECRET and CREATE SEQUENCE.
struct CreateObjectStmt
{
    enum class Kind : std::uint8_t
    {
        Schema,
        Type,
        Macro,
        Secret,
        Sequence,
    };
    /// A macro has one or more of these: (parameters) AS expression, or (parameters) AS TABLE query.
    struct Form
    {
        std::vector<std::string> parameters;
        std::vector<ExprPtr> defaults;  ///< one for each parameter; null for none
        std::vector<std::string> types;  ///< one for each parameter; empty for none
        ExprPtr expr;
        std::unique_ptr<SelectStmt> table;
    };
    Kind kind = Kind::Schema;
    bool temp = false, persistent = false, replace = false, ifNotExists = false;
    std::string schema, name;  ///< a secret can have no name
    std::string type;                    ///< the type as written; ENUM when its values come from `values`
    std::unique_ptr<SelectStmt> values;  ///< CREATE TYPE ... AS ENUM (SELECT ...)
    std::vector<Form> forms;
    std::vector<std::pair<std::string, ExprPtr>> options;  ///< of a secret, as in CopyStmt; of a sequence: start, increment, minvalue, maxvalue, cycle
};

using StatementBody =
    std::variant<SelectStmt, InsertStmt, UpdateStmt, DeleteStmt, CreateTableStmt,
                 CreateIndexStmt, CreateViewStmt, CreateTriggerStmt, DropStmt, AlterTableStmt,
                 TransactionStmt, PragmaStmt, AttachStmt, DetachStmt, AnalyzeStmt, ReindexStmt,
                 VacuumStmt, ExplainStmt, CreateRoutineStmt, CopyStmt, DescribeStmt, PrepareStmt, ExecuteStmt,
                 CreateObjectStmt, MergeStmt, CommentStmt, DatabaseStmt>;

/// What a Transact-SQL batch does with one of its statements besides running it. The parser turns IF, WHILE,
/// TRY and the other control statements into a flat list of statements with jumps between them.
struct ScriptStep
{
    enum class Kind : std::uint8_t
    {
        Nop,
        /// The columns of the last row go to the variables `slots` (by name, when `names` has the names of the
        /// columns). PostgreSQL's SELECT INTO: `end` 1 takes the first row, and NULL with no row; `end` 2 (STRICT)
        /// wants exactly one row.
        Assign,
        Branch,     ///< jump to `target` when the value is not true
        Jump,
        Return,     ///< ends the batch; the value, if any, is what the procedure or function returns
        Print,
        Throw,      ///< number, message, state; with no columns, the error of the CATCH block again
        Raiserror,  ///< message, severity, state, arguments
        Exec,       ///< runs the procedure `name`; the columns are its arguments
        ExecSql,    ///< runs the text of the first column: EXEC (text) and sp_executesql
        TryBegin,   ///< an error up to the statement `end` continues at `target`
        TryEnd,     ///< jump to `target`, over the CATCH block
        CatchEnd,
        TableVar,          ///< DECLARE @t TABLE: `text` makes the temporary table `name` and empties it
        TempTable,         ///< the statement makes the temporary table `name`; a routine drops it at its end
        OutputInto,        ///< the rows the statement gives go to the table of `text`
        CursorDeclare,     ///< the statement is the SELECT of a cursor; OPEN runs it
        CursorOpen,        ///< `target` is the statement of the cursor, here and below
        CursorFetch,       ///< `end` is the direction; the row goes to `slots`
        CursorClose,
        CursorDeallocate,
        /// The rows go to a table in memory: column i is its column slots[i]. `target` 0 is the table that the function
        /// returns; `names` are the types of the columns.
        Collect,
        Hidden,            ///< runs `text`
        Wait,              ///< WAITFOR DELAY: the value is the time, as 'hh:mm:ss.fff'
        MemTable,          ///< DECLARE @t TABLE in a function: empties the table `target` that the frame has in memory
        BlockBegin,        ///< PL/pgSQL: a block with EXCEPTION starts; the savepoint `name`
        BlockEnd,          ///< PL/pgSQL: the block ends with no error; RELEASE `name`
        BlockUndo,         ///< PL/pgSQL: an error in the block; ROLLBACK TO `name` and RELEASE it
        Changes,           ///< MERGE: the value of the query `text` is the count of rows the statement changed
    };
    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;

    Kind kind = Kind::Nop;
    /// The statement is a SELECT that runs first, and its rows are not a result of the batch.
    bool query = false;
    std::size_t target = 0;
    std::size_t end = 0;
    std::vector<std::uint32_t> slots;  ///< Assign: by column. Exec: the variable an OUTPUT argument writes, by argument
    std::vector<std::string> names;    ///< Exec: the parameter each argument names, or empty for one by position
    std::string name;
    /// SQL that the runner runs. Exec: the INSERT that takes the rows of the procedure (INSERT ... EXEC).
    std::string text;
    std::uint32_t resultSlot = kNoSlot;  ///< Exec: the variable that takes the return value
    /// PostgreSQL's EXECUTE ... INTO: the variables that take the first row of the last result.
    std::vector<std::uint32_t> into;
};

struct StatementNode
{
    /// Declared before the body, so the body's nodes go first.
    std::unique_ptr<Arena> arena;
    StatementBody body;
    std::uint32_t begin = 0, end = 0;  ///< span in the source text, without the ';'
    std::unique_ptr<ScriptStep> step;  ///< Transact-SQL batches only
    /// The statement writes though its form reads: a SELECT that calls nextval(), a sequence's DDL.
    bool writes = false;
};
static_assert(sizeof(StatementNode) <= 320, "StatementNode exceeded 320-byte budget");

/// True for statements that need a write transaction.
bool mutates(const StatementNode& s) noexcept;
/// True for BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE.
bool controlsTransaction(const StatementNode& s) noexcept;

}  // namespace sql::internal

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The executor's runtime: what a compiled statement looks like and what it
// runs against.
//
// A statement compiles into a Program that owns its own parse tree, annotated
// in place by the planner, and one flat frame of value slots. Every column of
// every source, every aggregate and window result and every computed key
// lives at a fixed slot, so evaluating an expression is a walk over the tree
// that reads slots -- correlated sub-queries included, since an outer column
// is just a slot further up the same frame.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "internal/ast.hpp"
#include "internal/catalog.hpp"
#include "internal/encoding.hpp"
#include "internal/flat_hash.hpp"
#include "mem/arena.hpp"
#include "internal/func.hpp"
#include "sql/json.hpp"

namespace sql::internal {

/// A number for one run of a statement that no other run gets, in any connection or thread: the sub-query caches
/// tell runs apart by it. Each thread takes a block of 2^32 numbers once and counts through it with no atomic
/// operation (a run is one call of a statement; an atomic add on each was measurable).
inline std::uint64_t nextRun() noexcept
{
    static std::atomic<std::uint64_t> blocks{0};
    thread_local std::uint64_t next = 0, end = 0;
    if (SQL_UNLIKELY(next == end)) {
        next = (blocks.fetch_add(1, std::memory_order_relaxed) << 32) | 1;
        end = next - 1 + (std::uint64_t(1) << 32);
    }
    return next++;
}

struct Session;
struct ConnectionState;
struct SelectPlan;
struct Program;

// ------------------------------------------------------------ runtime ----

/// Everything evaluation needs: the frame, the bound parameters, the session
/// (catalogs, connection state) and the function context.
struct Ctx
{
    Value* slots = nullptr;
    const std::vector<Value>* params = nullptr;
    Session* session = nullptr;
    FuncContext* fctx = nullptr;
    /// Trigger nesting depth.
    int depth = 0;
    /// Identifies this execution of the program, so uncorrelated sub-query
    /// results are reused within it and recomputed by the next one.
    std::uint64_t run = 0;
    /// Table reads may leave text and blobs in the store's pages (see
    /// Value::borrowed): nothing writes while this statement runs.
    bool borrow = false;
    /// Writes of ALTER TABLE ... ALTER COLUMN TYPE: the rows change form, not content, and fire no trigger.
    bool noTriggers = false;
};

/// Rows of a fixed width, stored flat. Clearing keeps both the vector and
/// each cell's buffer, so a store that is refilled every run stops
/// allocating once it has grown.
class RowStore
{
public:
    void reset(std::size_t width)
    {
        width_ = width;
        rows_ = 0;
        payloadBytes_ = 0;
        if (bytes_)
            bytes_->reset();
    }
    std::size_t width() const noexcept { return width_; }
    std::size_t size() const noexcept { return rows_; }
    bool empty() const noexcept { return rows_ == 0; }
    Value* append(bool charge = true)
    {
        const std::size_t need = (rows_ + 1) * width_;
        if (cells_.size() < need) {
            if (charge)
                chargeStatement((need - cells_.size()) * sizeof(Value));
            cells_.resize(need);
        }
        return &cells_[rows_++ * width_];
    }
    void copyCell(Value& dst, const Value& src, bool charge = true)
    {
        const Type t = src.type();
        if (t == Type::Text || t == Type::Blob) {
            const std::string_view b = src.bytes();
            if (b.size() > Value::kInlineBytes) {
                if (!bytes_)
                    bytes_ = std::make_unique<mem::Arena>(mem::Arena::Options{nullptr, 16u << 10, 2});
                char* mem = static_cast<char*>(bytes_->allocate(b.size() + 1, 1));
                if (!b.empty())
                    std::memcpy(mem, b.data(), b.size());
                mem[b.size()] = '\0';
                dst.setArenaBytes(t, mem, std::uint32_t(b.size()), src.subtype());
                payloadBytes_ += b.size();
                if (charge)
                    chargeStatement(b.size());
                return;
            }
        }
        dst = src;
    }
    void copyInto(Value* dst, const Value* src, std::size_t n, bool charge = true)
    {
        const std::size_t lim = std::min(n, width_);
        for (std::size_t i = 0; i < lim; ++i)
            copyCell(dst[i], src[i], charge);
    }
    void appendRow(const Value* v, bool charge = true)
    {
        Value* out = append(charge);
        for (std::size_t i = 0; i < width_; ++i)
            copyCell(out[i], v[i], charge);
    }
    void swap(RowStore& other) noexcept
    {
        cells_.swap(other.cells_);
        bytes_.swap(other.bytes_);
        std::swap(width_, other.width_);
        std::swap(rows_, other.rows_);
        std::swap(payloadBytes_, other.payloadBytes_);
    }
    void overwriteRow(std::size_t r, const Value* v)
    {
        Value* out = &cells_[r * width_];
        for (std::size_t i = 0; i < width_; ++i)
            copyCell(out[i], v[i]);
    }
    Value* row(std::size_t i) noexcept { return &cells_[i * width_]; }
    const Value* row(std::size_t i) const noexcept { return &cells_[i * width_]; }
    void truncate(std::size_t n) noexcept
    {
        if (n < rows_)
            rows_ = n;
    }
    /// Frees the cells outright once they exceed `cells`, so one huge run
    /// does not pin its memory for the life of the plan.
    void releaseAbove(std::size_t cells)
    {
        if (cells_.capacity() > cells) {
            std::vector<Value>().swap(cells_);
            bytes_.reset();
            rows_ = 0;
            payloadBytes_ = 0;
        }
    }
    /// Frees cells and arena once tracked bytes exceed `maxBytes`.
    void releaseAboveBytes(std::size_t maxBytes)
    {
        if (capacityBytes() + payloadBytes_ + (bytes_ ? bytes_->retainedBytes() : 0) > maxBytes) {
            std::vector<Value>().swap(cells_);
            bytes_.reset();
            rows_ = 0;
            payloadBytes_ = 0;
        }
    }
    /// Gives memory back after an unusually large run.
    std::size_t capacityBytes() const noexcept { return cells_.capacity() * sizeof(Value); }
    std::size_t payloadBytes() const noexcept { return payloadBytes_; }
    std::size_t arenaRetainedBytes() const noexcept { return bytes_ ? bytes_->retainedBytes() : 0; }
    void shrink()
    {
        if (cells_.capacity() > (rows_ * width_) * 4 + 1024) {
            std::vector<Value> fresh(cells_.begin(), cells_.begin() + std::ptrdiff_t(rows_ * width_));
            cells_.swap(fresh);
        }
    }

private:
    std::vector<Value> cells_;
    std::unique_ptr<mem::Arena> bytes_;
    std::size_t width_ = 0;
    std::size_t rows_ = 0;
    std::size_t payloadBytes_ = 0;
};

/// Receives the rows a select produces. `row` returns false to stop early.
class RowSink
{
public:
    virtual ~RowSink() = default;
    virtual bool row(Ctx& c, const Value* values, std::size_t count) = 0;
    /// The same for values the caller no longer needs: a sink may move them.
    virtual bool take(Ctx& c, Value* values, std::size_t count) { return row(c, values, count); }
    /// An ORDER BY ... LIMIT collector: the produced-row columns that decide
    /// whether a row can still make the cut, or null when the sink keeps
    /// every row. A producer may fill just these and ask `rejects` first.
    virtual const std::vector<std::size_t>* rejectKeys() const { return nullptr; }
    virtual bool rejects(const Value*) const { return false; }
    /// Such a collector once it holds as many rows as it will keep: the row
    /// a new one must beat, or null. `version` changes whenever the answer
    /// does, so a producer asks again only then.
    virtual const Value* cutoff(std::uint64_t& version) const
    {
        version = 0;
        return nullptr;
    }
};

// ------------------------------------------------------- expressions ----

/// Function nodes whose arguments must not all be evaluated up front; kept in
/// Expr::op by the planner.
enum LazyFn : std::uint8_t
{
    kEager = 0,
    kCoalesce,  ///< coalesce, ifnull
    kIif,
    kIdentity,  ///< likely, unlikely, likelihood
};

/// Evaluates `e`. Leaves come back as a reference to where they already live;
/// computed values land in `e.scratch`.
const Value& eval(const Expr& e, Ctx& c);
/// 1 true, 0 false, -1 NULL, 2 not decided here (use the general path).
int directCompare(const Expr& e, const Ctx& c) noexcept;
/// A comparison directCompare settles for two numbers as they are.
bool comparesNumbersDirectly(const Expr& e) noexcept;
/// holds() past its fast path.
bool holdsEval(const Expr& e, Ctx& c);
/// `!e` is true; otherwise the expression's SQL truth (NULL is false).
inline bool holds(const Expr* e, Ctx& c)
{
    if (!e)
        return true;
    // Expr::fastShape 1 (kShapeNone, eval.cpp) marks a comparison
    // directCompare cannot settle.
    if (e->kind == ExprKind::Binary && e->op >= std::uint8_t(BinaryOp::Eq) &&
        e->op <= std::uint8_t(BinaryOp::Ge) && e->fastShape != 1) {
        if (const int d = directCompare(*e, c); d != 2)
            return d == 1;
    }
    return holdsEval(*e, c);
}
/// Comparison of two values after SQLite's affinity rules for the
/// expressions they came from. Returns false (and sets `isNull`) when either
/// side is NULL.
int compareOperands(const Expr& l, const Value& a, const Expr& r, const Value& b, Collation coll,
                    bool& isNull);
/// The collation a comparison between `l` and `r` uses.
Collation comparisonCollation(const Expr& l, const Expr& r) noexcept;
/// Affinity SQLite applies to a comparison operand; Blob means none.
Affinity comparisonAffinity(const Expr& self, const Expr& other) noexcept;

// --------------------------------------------------------- sub-queries ---

struct SubqueryPlan
{
    enum class Kind : std::uint8_t
    {
        Scalar,
        Exists,
        In,
        Rows,  ///< a FROM sub-query or CTE: materialized rows
    };
    Kind kind = Kind::Scalar;
    std::unique_ptr<SelectPlan> select;
    bool correlated = false;
    /// Rows: read by exactly one source (a view reference or a FROM
    /// sub-query, not a CTE, which every reference shares), so that source's
    /// filters may be pushed into it.
    bool exclusive = false;
    /// Runs with this statement execution's results already cached?
    std::uint64_t cachedRun = 0;
    // Scalar / Exists
    Value scalar;
    bool exists = false;
    // In
    FlatKeySet keys;
    bool hasNull = false;
    std::vector<Affinity> keyAffinity;  ///< applied to the left-hand values
    std::vector<Affinity> rowAffinity;  ///< applied to the sub-query's values
    std::vector<Collation> keyCollation;
    std::size_t width = 1;
    // Rows
    RowStore rows;
    /// Counts the times `rows` has been refilled, so what a source derived
    /// from them (a join's hash table) knows whether it still describes them.
    std::uint64_t version = 0;
    /// Rows produced by code rather than a select (schema tables, pragmas).
    std::function<void(Ctx&, RowStore&)> generator;
    // Recursive CTE: `select` is the initial part, `recursive` the rest.
    std::unique_ptr<SelectPlan> recursive;
    bool recursiveUnionAll = true;
    const Value* current = nullptr;  ///< the queue row the recursive part reads
    std::vector<std::size_t> queueOrder;   ///< ORDER BY columns of the CTE
    std::vector<bool> queueDesc;
    Expr* limit = nullptr;
    Expr* offset = nullptr;
};

// ------------------------------------------------------------ sources ----

/// How a table source reads its rows.
struct AccessPath
{
    enum class Kind : std::uint8_t
    {
        Scan,
        Rowid,  ///< rowid equality or range (rowid-keyed tables)
        Key,    ///< leading declared-key columns (clustered tables)
        Index,
    };
    Kind kind = Kind::Scan;
    const Index* index = nullptr;
    /// Values pinning the leading key/index parts.
    std::vector<const Expr*> equals;
    /// Per pinned part: affinity applied to the value before encoding.
    std::vector<Affinity> equalAffinity;
    /// Multi-probe: the last pinned part takes each of `inValues` in turn.
    /// `inList` is the conjunct they came from: an IN list, or an OR of
    /// equalities on the one column (`c = 1 OR c = 2`).
    const Expr* inList = nullptr;
    std::vector<const Expr*> inValues;
    Affinity inAffinity = Affinity::Blob;
    /// Multi-probe by `c IN (SELECT ...)`, the sub-query uncorrelated: the
    /// last pinned part takes each value the sub-query returns, unless there
    /// are so many that reading the whole table is cheaper.
    const Expr* inSelect = nullptr;
    const Expr* low = nullptr;
    const Expr* high = nullptr;
    bool lowStrict = false, highStrict = false;  ///< > and < rather than >= and <=
    Affinity rangeAffinity = Affinity::Blob;
    /// The conjuncts the bounds came from, so a run can skip re-checking the
    /// ones its window enforces exactly (see SourceNode::enforced).
    std::vector<const Expr*> equalTerms;
    const Expr* lowTerm = nullptr;
    const Expr* highTerm = nullptr;
    // scratch
    std::string prefix, lo, hi, probe;
};

struct SourceNode
{
    enum class Kind : std::uint8_t
    {
        Table,
        Rows,      ///< materialized rows of a sub-query, view or CTE
        Function,  ///< table-valued function
        Recursive, ///< the recursive reference inside a recursive CTE
        Single,    ///< no FROM clause: one empty row
        Pseudo,    ///< NEW, OLD, excluded, a row being written: slots, never scanned
    };
    Kind kind = Kind::Table;
    std::string name;   ///< table/view/CTE/function name
    std::string alias;  ///< what qualifies its columns
    std::string schema;
    std::vector<std::string> columns;
    std::vector<Affinity> affinity;
    std::vector<Collation> collation;
    std::vector<bool> hidden;
    bool qualifiedOnly = false;  ///< `excluded`: only `excluded.x` reaches it
    std::size_t base = 0;
    std::size_t width = 0;
    JoinType join = JoinType::Inner;
    std::size_t written = 0;  ///< position in the FROM clause as written
    /// ON (and USING/NATURAL) conjuncts, checked once this source is positioned.
    std::vector<Expr*> onTerms;
    /// USING/NATURAL: column positions here that coalesce with an earlier source.
    std::vector<int> usingColumns;
    std::vector<std::pair<int, int>> usingLinks;  ///< (this column, slot of the left column)

    // Table
    const Table* table = nullptr;
    std::size_t schemaIndex = 0;
    AccessPath access;
    std::size_t decodeWidth = 0;
    /// Per column: referenced by the statement, so loadRow decodes it.
    std::vector<std::uint8_t> used;
    bool needRowid = false;
    /// Index-only access, decided at the first open once every reference to
    /// the source is known: 0 undecided, 1 reads rows, 2 reads only entries.
    std::uint8_t coverState = 0;
    /// Index-only: per component of an entry (the index parts, then the
    /// parts of the row key for a clustered table) the column it fills, or
    /// -1 to skip it.
    std::vector<int> coverColumns;
    /// SELECT DISTINCT over exactly these columns and nothing else (set by
    /// the planner); with a covering index that leads with them the scan
    /// seeks past each distinct prefix instead of reading every entry.
    std::vector<int> distinctColumns;
    std::size_t skipComponents = 0;  ///< entry components a skip steps over
    std::string skipKey;             ///< scratch: the next prefix to seek to
    std::vector<ExprPtr> generated;  ///< virtual generated columns, by column position
    /// Two-phase rows (run_select.cpp, decideSplit): 0 undecided, 1 whole
    /// rows, 2 the columns in `firstUsed` first and the rest of `used` once
    /// the row has passed this level's filters (finishRow).
    std::uint8_t split = 0;
    std::vector<std::uint8_t> firstUsed, restUsed;
    bool firstEmpty = false;       ///< firstUsed marks no column: the first phase decodes nothing
    bool restPending = false;      ///< the current row still lacks restUsed
    bool holdEntry = false;        ///< skipEntries left the cursor on the next row to read
    std::string_view restRecord;   ///< its record, valid while the cursor stays
    /// Level filters `column op constant` over numbers that nextSource tests
    /// on the stored record, so a row they reject is never decoded
    /// (run_select.cpp, decideRecordTests). `recordLive` holds those that
    /// apply to this open, with their constants.
    struct RecordTest
    {
        const Expr* filter = nullptr;
        const Expr* constant = nullptr;  ///< a literal or a parameter
        std::size_t column = 0;
        BinaryOp op = BinaryOp::Eq;  ///< with the column on the left
        bool real = false;
        std::int64_t n = 0;
        double r = 0;
    };
    bool recordTestsDecided = false;
    std::vector<RecordTest> recordTests, recordLive;
    /// The current row passed every armed record test for certain: the
    /// filters they stand for (the first recordLive.size() of the level's
    /// live filters) hold.
    bool testsDecided = false;
    /// The armed tests stand for all of this open's filters, so a row that
    /// passes them for certain is decoded whole, in one pass.
    bool wholeOnPass = false;
    /// ORDER BY ... LIMIT whose first term is a column of this source: once
    /// the collector is full, a row whose stored number cannot beat its last
    /// row is rejected on the record, before any of it is decoded
    /// (run_select.cpp, armCutoff). `op` is the comparison a row must pass.
    RecordTest cutoff;
    bool cutoffLive = false;
    std::string indexedBy;
    bool notIndexed = false;
    // Rows
    SubqueryPlan* rows = nullptr;
    // Function
    const TableFunctionDef* function = nullptr;
    bool ordinality = false;  ///< WITH ORDINALITY: the last column is the row's number
    std::vector<Expr*> args;
    std::unique_ptr<TableFunctionCursor> fnCursor;
    // Recursive
    const Value* recursiveRow = nullptr;

    // ---- scan state ----
    nosql::Cursor cursor;
    /// Index reads fetch rows through this one, kept across rows and opens,
    /// so rows stored near the last one are found within its leaf.
    nosql::Cursor rowCursor;
    /// A point lookup reads with Db::get and no cursor at the source's first open; a join's
    /// later probes go through `cursor`.
    bool pointGet = false;
    std::uint32_t pointOpens = 0;
    bool started = false;
    bool exhausted = false;
    bool point = false;       ///< a single exact lookup
    /// Walks the window from its last entry back (set by the planner for an
    /// ORDER BY ... DESC that the key order serves).
    bool reverse = false;
    /// Every part of a UNIQUE index pinned: one entry at most, so the
    /// source is done once it has yielded it.
    bool single = false;
    /// This open walks its window forward entry by entry: no probe list, no
    /// distinct-prefix skips (set by openSource).
    bool plainStep = false;
    std::size_t probeAt = 0;  ///< multi-probe position / Rows position
    std::vector<std::string> probes;
    /// Conjuncts this open's window guarantees for every row it yields, which
    /// the join loop therefore does not evaluate again.
    std::vector<const Expr*> enforced;
    /// The level's filters and ON terms minus `enforced`, rebuilt per open
    /// only when something is enforced.
    std::vector<Expr*> liveFilters, liveOn;
    std::string rowKey;       ///< storage key of the current row (RIGHT/FULL joins)
    bool keepRowKey = false;  ///< rowKey is only filled for RIGHT/FULL joins
    std::string_view entryKey, entryValue;  ///< the cursor's current entry
    const nosql::Db* rowsDb = nullptr;      ///< the table's rows, for index lookups
    std::size_t rowIndex = 0;
    std::vector<const Value*> argv;

    // runtime state for RIGHT/FULL joins (allocated lazily)
    std::unique_ptr<FlatKeySet> matchedKeys;

    /// An inner or LEFT-joined table whose rows do not depend on the sources
    /// before it is read once per execution and replayed from memory
    /// (SQLite's automatic materialization). The terms that decide whether a
    /// row joins -- its ON terms and, for an inner join, the WHERE terms of
    /// its level -- are split: `localFilters` read only this source and are
    /// applied while filling, `joinFilters` are the rest, checked per visit.
    bool cacheable = false;
    std::vector<Expr*> localFilters;
    std::vector<Expr*> joinFilters;
    /// A sub-query, view or CTE source (its rows are materialized already)
    /// that the hash below can serve. The table is built the second time one
    /// materialization is opened, so a single probe costs nothing extra;
    /// `hashStamp` is the SubqueryPlan::version it was built over.
    bool hashRows = false;
    std::uint64_t hashStamp = 0, seenStamp = 0;
    RowStore cache;
    std::uint64_t cachedRun = 0;
    std::size_t cachePos = 0;
    bool replaying = false;
    /// Hash join over the cache or the materialized rows (SQLite's automatic index): join terms
    /// `inner = outer` whose inner side reads only this source and whose
    /// outer side reads only sources placed before it. Cached rows are
    /// bucketed by the inner sides' key when filled, so each outer row visits
    /// only its bucket instead of every cached row. Keys are built as the
    /// comparison would compare: affinity applied, then the collation's key
    /// encoding; every join term is still checked on each visited row.
    std::vector<const Expr*> hashInner, hashOuter;
    std::vector<Affinity> hashInnerAffinity, hashOuterAffinity;
    std::vector<Collation> hashCollation;
    FlatKeySet hashKeys;
    std::vector<std::uint32_t> hashFirst, hashLast, hashNext;
    std::string hashKey;
};

/// Marks column `col` of a table source as read by the statement.
inline void useColumn(SourceNode& s, std::size_t col)
{
    // The INTEGER PRIMARY KEY column is the rowid, which every read fills.
    if (s.table && int(col) == s.table->rowidAlias && s.table->keyedByRowid()) {
        s.needRowid = true;
        return;
    }
    s.decodeWidth = std::max(s.decodeWidth, col + 1);
    if (s.used.size() < s.decodeWidth)
        s.used.resize(s.columns.size() > s.decodeWidth ? s.columns.size() : s.decodeWidth, 0);
    s.used[col] = 1;
}

/// Every stored column is read (writes, virtual generated columns).
inline void useAllColumns(SourceNode& s, std::size_t columns)
{
    s.decodeWidth = columns;
    s.used.assign(columns, 1);
}

/// Rows beyond which a source is not cached but scanned each time.
inline constexpr std::size_t kSourceCacheRows = 65536;
/// A cached source that serves a hash join may grow to this many cells: past
/// kSourceCacheRows the alternative is to scan the whole table once per outer
/// row, which no amount of memory saved makes worthwhile. The statement memory
/// limit applies as the cache grows.
inline constexpr std::size_t kHashCacheCells = (std::size_t(1) << 30) / sizeof(Value);

// -------------------------------------------------------------- select ---

struct AggInfo
{
    enum class FastAgg : std::uint8_t
    {
        None = 0,
        CountStar,
        Count,
        Sum,
        Total,
        Avg,
        Min,
        Max,
    };
    Expr* call = nullptr;
    const FunctionDef* def = nullptr;
    bool countStar = false;
    bool minMax = false;  ///< min() or max(), for the bare-column rule
    FastAgg fast = FastAgg::None;
    std::uint32_t slotIndex = 0;  ///< index within inlineAggs (fast != None) or generalAggs
};

struct WinInfo
{
    Expr* call = nullptr;
    const FunctionDef* def = nullptr;  ///< aggregate used as a window, or null for a built-in
    std::uint8_t builtin = 0;          ///< row_number... see run_select.cpp
    WindowSpec* spec = nullptr;        ///< resolved (named windows merged)
    std::size_t specIndex = 0;         ///< windows sharing PARTITION/ORDER share an index
};

struct OrderedStep
{
    std::vector<Value> keys;
    std::vector<Value> args;
};

struct AggSlot
{
    std::unique_ptr<AggregateState> state;
    std::unique_ptr<FlatKeySet> distinct;
    std::vector<OrderedStep> ordered;
};

/// Inline running state for standard non-distinct, non-ordered built-in
/// aggregates (count, sum, total, avg, min, max): zero per-group heap alloc.
struct InlineAgg
{
    std::int64_t cnt = 0;
    std::int64_t isum = 0;
    double sum = 0.0;
    double err = 0.0;
    Value best;
    bool approx = false;
    bool overflow = false;
    bool have = false;

    void reset() noexcept
    {
        cnt = 0;
        isum = 0;
        sum = 0.0;
        err = 0.0;
        best.setNull();
        approx = false;
        overflow = false;
        have = false;
    }
};

/// The groups of one run, kept flat on the plan and reused by the next run,
/// so a repeated aggregate query stops allocating once its groups are seen.
struct GroupTable
{
    std::size_t used = 0;
    FlatKeySet index;                   ///< group key -> group id [0, used)
    RowStore samples;                   ///< width == CorePlan::sampleSlots.size()
    std::vector<InlineAgg> inlineAggs;  ///< gi * fastAggCount + a.slotIndex
    std::vector<AggSlot> generalAggs;   ///< gi * generalAggCount + a.slotIndex
    std::vector<std::uint32_t> order;
};

/// One SELECT core (or VALUES list) after planning.
struct CorePlan
{
    SelectCore* core = nullptr;
    std::vector<SourceNode> sources;
    std::size_t slotBegin = 0, slotEnd = 0;  ///< the sources' slots
    /// Conjuncts checked once source d is positioned (inner joins), or at the
    /// end when pushing down is not safe.
    std::vector<std::vector<Expr*>> levelFilters;
    std::vector<Expr*> finalFilters;
    std::vector<Expr*> outputs;   ///< visible columns, then hidden sort keys
    std::size_t visible = 0;
    std::vector<ExprPtr> synthetic;  ///< columns a `*` expanded to
    bool aggregate = false;
    std::vector<AggInfo> aggs;
    std::vector<Expr*> groupBy;
    std::vector<Collation> groupCollation;
    Expr* having = nullptr;
    std::vector<WinInfo> windows;
    std::vector<WindowSpec*> windowSpecs;  ///< distinct specs, by specIndex
    bool distinct = false;
    bool distinctOn = false;  ///< SELECT DISTINCT ON: SelectPlan::distinctOn holds the key
    /// DISTINCT compares every output byte for byte, as index keys do, so a
    /// source skipping from one distinct index prefix to the next (its
    /// skipComponents) needs no set of rows seen.
    bool distinctBinary = false;
    bool hasRightJoin = false;
    bool singleMinMax = false;
    /// `SELECT count(*) FROM t` and nothing else: the store's entry count
    /// answers it without reading a row.
    bool countRows = false;
    /// `SELECT count(*) FROM t WHERE ...` and nothing else: when the access
    /// window enforces every term, the store counts the window's entries
    /// (nosql::Db::countRange) without reading them.
    bool countWindow = false;
    /// `SELECT min(c) (or max(c)) FROM t WHERE ...` and nothing else, where c
    /// is the key or index part after the pinned ones: when the access window
    /// enforces every term, one seek finds the row instead of a scan. 1 min,
    /// 2 max.
    std::uint8_t extremeSeek = 0;
    /// Set by runSelect for a plain one-table core under OFFSET: the offset
    /// still to drop, which the source may satisfy by skipping entries.
    std::int64_t* offsetLeft = nullptr;
    std::vector<std::vector<Expr*>> values;  ///< VALUES rows
    /// End of the frame range planned for this core (sources, aggregate and
    /// window slots); snapshots for grouping and windows copy
    /// [slotBegin, frameEnd).
    std::size_t frameEnd = 0;
    // scratch
    std::string key;
    std::vector<Value> outRow;
    /// Plain core feeding ORDER BY ... LIMIT: the innermost source's row may
    /// be completed in project, after the sort keys showed it can place.
    bool deferToProject = false;
    std::vector<std::size_t> sortKeys;  ///< output columns the ORDER BY reads
    bool sortDesc = false;              ///< its first term descends
    /// The stored column of the innermost source that the first term is, when
    /// rows may be rejected against the collector's cutoff; else -1.
    int cutoffColumn = -1;
    std::uint64_t cutoffSeen = 0;  ///< the collector's cutoff version the source's test reflects
    bool keysFirst = false;  ///< the innermost source's first phase covers sortKeys
    /// Per output: the innermost source's slot it may take by swapping
    /// rather than copying (it reads nothing else, and nothing else reads
    /// that slot before the next row replaces it), or -1. Empty until the
    /// first projection decides.
    std::vector<int> swapFrom;
    /// Per output: a bare column it may borrow from (the slot stays as it is
    /// until the sink has taken the row), or -1.
    std::vector<int> borrowFrom;
    /// The first of the slots every output takes in order, when they are
    /// consecutive: the row goes to the sink from there, uncopied. Else -1.
    int directFrom = -1;
    bool swapDecided = false;
    /// This run hands rows to the sink straight from directFrom (set by runCore).
    bool passThrough = false;
    FlatKeySet seen;
    std::vector<const Value*> argv;
    std::vector<std::uint32_t> sampleSlots;
    std::uint32_t fastAggCount = 0;
    std::uint32_t generalAggCount = 0;
    GroupTable groupTable;
};

/// A whole select statement (compound, ORDER BY, LIMIT) after planning.
struct SelectPlan
{
    std::vector<CorePlan> cores;
    std::vector<CompoundOp> ops;
    std::size_t columns = 0;  ///< visible result width
    std::vector<std::string> names;      ///< result names (declared names for columns)
    std::vector<std::string> subNames;   ///< names when used as a sub-query's columns
    std::vector<std::string> qualified;  ///< alias.column for plain column outputs, else ""
    /// The declared type, as written, of plain column outputs of a table; else "".
    std::vector<std::string> columnTypes;
    std::vector<Affinity> affinity;      ///< for sub-query columns
    std::vector<Collation> collation;
    std::vector<std::uint8_t> collationStrength;
    std::vector<bool> hasAffinity;
    std::vector<std::string> declTypes;
    struct SortKey
    {
        std::size_t column;  ///< index into the produced row (visible or hidden)
        bool desc = false;
        std::uint8_t nulls = 0;
        Collation collation = Collation::Binary;
    };
    std::vector<SortKey> order;
    /// SELECT DISTINCT ON: the leading terms of `order` that form the key. Rows come out sorted (or walked in order),
    /// and only the first row of each run of equal keys passes.
    std::vector<SortKey> distinctOn;
    std::size_t rowWidth = 0;  ///< visible + hidden sort keys
    Expr* limit = nullptr;
    Expr* offset = nullptr;
    std::vector<std::string> jsonPaths;  ///< FOR JSON property paths
    /// FOR JSON: the rows below are rendered into one TEXT value, so the plan
    /// presents one column named `json`; these describe the rows themselves.
    std::optional<JsonOptions> forJson;
    std::size_t innerColumns = 0;
    std::vector<std::string> innerNames, innerQualified;
    /// The result's column names, shared by every Result this plan produces.
    std::shared_ptr<const ColumnNames> sharedNames;
    std::size_t lastRows = 0;  ///< rows the last top-level run returned (capped)
    // scratch
    RowStore sorted;
    std::vector<std::uint32_t> orderIndex;
    /// One row's encoded ORDER BY key in sortArena (run_select.cpp, sortRows).
    struct SortEntry
    {
        std::uint64_t prefix;  ///< its first eight bytes, as a number
        std::size_t offset;
        std::uint32_t size;
        std::uint32_t row;
    };
    std::string sortArena;
    std::vector<SortEntry> sortEntries;
    std::size_t sortCharged = 0;  ///< bytes of the two charged to a statement, as they grew
};

/// Marks in `mask` the columns of `s` that `e` reads. False when `e` might
/// read the row some other way (a sub-query may read any column).
bool columnsRead(const Expr* e, const SourceNode& s, std::vector<std::uint8_t>& mask);

/// Runs `p`, delivering visible rows to `sink`.
void runSelect(SelectPlan& p, Ctx& c, RowSink& sink);
/// Runs a sub-query plan as its kind requires, caching when uncorrelated.
void runSubquery(SubqueryPlan& s, Ctx& c);

/// Opens/advances one source (filling its slots). Defined in access.cpp.
void openSource(SourceNode& s, Ctx& c);
/// Settles whether the source can be read from an index alone (and, for a
/// plain scan, switches it to the narrowest covering index). Idempotent.
void decideCovering(SourceNode& s);
/// Settles SourceNode::recordTests from the source's level filters, once,
/// after the first open.
void decideRecordTests(SourceNode& s, const std::vector<Expr*>& filters);
/// After an open: arms the record tests for `filters`, the filters this open
/// evaluates per row, in order.
void armRecordTests(SourceNode& s, const Ctx& c, const std::vector<Expr*>& filters);
bool nextSource(SourceNode& s, Ctx& c);
void closeSource(SourceNode& s);
/// After a run: frees the row cache and hash table of a source when they hold
/// more than `retainBytes`, so one large join does not pin its memory for the
/// life of a prepared statement.
void releaseSourceScratch(SourceNode& s, std::size_t retainBytes);
/// Decodes the columns a two-phase row deferred.
void finishRowSlow(SourceNode& s, Ctx& c);
/// The same, a no-op when none are -- which is checked here, where the row loop is.
inline void finishRow(SourceNode& s, Ctx& c)
{
    if (s.restPending)
        finishRowSlow(s, c);
}
/// Before the first row of an open table source: passes over up to `n`
/// entries of its window without reading them (O(log n), by the store's
/// entry counts). Returns how many it passed over.
std::uint64_t skipEntries(SourceNode& s, Ctx& c, std::uint64_t n);
/// After an open of a windowed table source: loads the row whose value of
/// the part after the pinned ones is the smallest (or, with `max`, the
/// largest) non-NULL one: among equal ones the first in key order for min()
/// and the last for max(), as SQLite's seek finds them. False when no row has
/// one.
bool seekExtreme(SourceNode& s, Ctx& c, bool max);
/// Sets the source's slots to NULL (outer join padding).
void nullSource(SourceNode& s, Ctx& c);
/// Which frame slots hold values when a source is opened: everything below
/// `outer` (enclosing queries, parameters' neighbors) plus the sources placed
/// before it in join order.
struct ReadySet
{
    std::size_t outer = 0;
    std::vector<std::pair<std::size_t, std::size_t>> ranges;  ///< [begin, end)
    bool has(std::size_t slot) const noexcept
    {
        if (slot < outer)
            return true;
        for (const auto& r : ranges) {
            if (slot >= r.first && slot < r.second)
                return true;
        }
        return false;
    }
};

/// Chooses an access path for a table source from the conjuncts available.
void planAccess(SourceNode& s, const std::vector<Expr*>& conjuncts, const ReadySet& ready);
/// How good the chosen path is, for join ordering: higher is narrower.
int accessRank(const SourceNode& s) noexcept;

// ------------------------------------------------------------- session ---

/// Per-connection settings and counters (PRAGMAs, changes()).
struct ConnectionState
{
    ConnectionState() = default;
    ~ConnectionState();  // func_user.cpp: takes this connection's function names out of the process's list

    /// PostgreSQL checks foreign keys always; SQLite and SQL Server builds start with them off (PRAGMA foreign_keys).
    bool foreignKeys = kPostgresql;
    bool recursiveTriggers = false;
    bool caseSensitiveLike = kLikeHonorsCase;
    bool deferForeignKeys = false;
    bool ignoreCheckConstraints = false;
    bool queryOnly = false;
    bool reverseUnorderedSelects = false;
    bool legacyAlterTable = false;
    /// Milliseconds a writer waits for the writer slot; 0 waits as long as it
    /// takes. Read by transactions on any thread.
    std::atomic<std::int64_t> busyTimeout{0};
    std::int64_t cacheSize = -2000;
    /// PRAGMA temp_store: 0 default, 1 file, 2 memory (sorts never spill).
    std::atomic<int> tempStore{0};
    /// Bytes of working memory one statement may use; 0 = no limit. PRAGMA hard_heap_limit.
    std::atomic<std::uint64_t> statementMemory{0};
    /// Bytes a sort may hold before it spills sorted runs to a temp file.
    std::atomic<std::uint64_t> sortMemory{64ull << 20};
    /// Bytes of per-run scratch (group tables, DISTINCT and IN key sets) a
    /// statement keeps for its next run; larger ones are freed after the run.
    std::atomic<std::uint64_t> scratchRetain{1ull << 20};
    // Transactions of one Database may run on different threads, so the
    // counters they all update are atomic.
    std::atomic<std::int64_t> changes{0};
    std::atomic<std::int64_t> totalChanges{0};
    std::atomic<std::int64_t> lastInsertRowid{0};
    /// Triggers whose body is executing now, innermost last: without recursive_triggers none fires again.
    std::vector<const void*> runningTriggers;
    /// Functions of the caller's. An entry stays for the life of the connection, because plans point at it; a
    /// removed one has no `user`. A plan made under another functionStamp is made again before it runs.
    std::vector<std::unique_ptr<UserFunctionDef>> functions;
    std::uint64_t functionStamp = 0;
    /// PRAGMA synchronous: the nosql::Durability (as an int) each store, by index, gets when the
    /// connection's transaction has ended. See applyPendingDurability in database.cpp.
    std::mutex pendingMutex;
    std::vector<std::pair<std::size_t, int>> pendingDurability;
    std::atomic<bool> anyPendingDurability{false};
    /// Called after each row written to a rowid table: 0 insert, 1 update, 2 delete.
    std::function<void(int op, std::string_view schema, std::string_view table, std::int64_t rowid)> updateHook;
    /// Called before a write transaction commits; false turns the commit into a rollback.
    std::function<bool()> commitHook;
    /// Called after a write transaction rolled back.
    std::function<void()> rollbackHook;

    /// What a Transact-SQL batch keeps between its statements (SQL_DIALECT=mssql).
    struct TsqlError
    {
        int number = 0;
        int severity = 0;
        int state = 0;
        std::string message;
        std::string sqlstate;  ///< PostgreSQL's five-character code (SQLSTATE); empty: derived from the error
    };
    struct Tsql
    {
        std::int64_t rowCount = 0;  ///< @@ROWCOUNT
        int tranCount = 0;          ///< @@TRANCOUNT
        int nestLevel = 0;          ///< @@NESTLEVEL
        int lastError = 0;          ///< @@ERROR
        int fetchStatus = 0;        ///< @@FETCH_STATUS
        /// The table variables of the batches and routines that run now, by the name of the temporary table.
        std::vector<std::string> liveTables;
        /// The errors of the CATCH blocks that run now, innermost last (ERROR_MESSAGE and the others).
        std::vector<TsqlError> handling;
        /// The error that THROW or RAISERROR is raising: the C++ exception carries only its message.
        TsqlError thrown;
        bool thrownSet = false;
        /// The first error of a RAISERROR outside TRY: the batch goes on, and the error goes out at its end.
        TsqlError pending;
        bool pendingSet = false;
        int tryDepth = 0;  ///< the TRY blocks that run now
        /// PRINT, and RAISERROR below severity 11.
        std::function<void(std::string_view)> onMessage;
        /// PostgreSQL: SET name = value, which SHOW and current_setting() read.
        std::map<std::string, std::string> settings;
        /// PostgreSQL: the value nextval() last gave in this session, by the lowercase name of the sequence (currval),
        /// and of any sequence (lastval).
        std::map<std::string, std::int64_t> currval;
        std::int64_t lastval = 0;
        bool lastvalSet = false;
        /// The session of the statement that runs now, and its transaction (a TxnImpl).
        Session* session = nullptr;
        void* txn = nullptr;
        void* owner = nullptr;  ///< the DatabaseImpl
        /// The tables in memory of the batches and routines that run now, innermost last: the table that a function
        /// returns, and the table variables of a function.
        struct MemFrame
        {
            std::vector<std::vector<Value>>* returned = nullptr;
            std::vector<std::vector<std::vector<Value>>>* tables = nullptr;
        };
        std::vector<MemFrame> memFrames;
        /// The rows that the statement that runs now changed in a table with a Transact-SQL trigger.
        struct Changed
        {
            std::string trigger;
            std::size_t store = 0;
            std::size_t width = 0;  ///< the columns of the table
            std::vector<Value> inserted, deleted;
            std::vector<int> columns;  ///< the columns that the statement set
            bool allColumns = false;
        };
        /// UPDATE(column) in the triggers that run now: the names of the columns that the statement set.
        std::vector<std::vector<std::string>> updated;
        std::vector<Changed> changed;
        std::vector<std::string> triggers;  ///< the Transact-SQL triggers that run now, in lower case
        /// Finds a function of the database for the planner, as a function of this connection.
        const FunctionDef* (*findFunction)(Session&, std::string_view name, int argc) = nullptr;
        /// The same for a table-valued function in FROM.
        const TableFunctionDef* (*findTableFunction)(Session&, std::string_view name) = nullptr;
    } tsql;
};

/// One open store (main, temp or attached) inside a session.
struct SessionStore
{
    /// Views of strings the connection owns for as long as the store is open.
    std::string_view name;
    std::string_view path;
    nosql::Env* env = nullptr;
    nosql::Txn* txn = nullptr;
    Catalog* catalog = nullptr;
};

/// The transaction(s) a statement runs in, across every store it can see.
struct Session
{
    ConnectionState* conn = nullptr;
    std::vector<SessionStore> stores;  ///< 0 main, 1 temp (when open), then attached
    bool writable = false;
    std::int64_t deferredFkViolations = 0;
    std::int64_t immediateFkViolations = 0;
    /// PostgreSQL: the message of the violation that made each counter positive, which names the constraint.
    std::string immediateFkMessage, deferredFkMessage;
    /// The error for violations of the counter: its message, or SQLite's "FOREIGN KEY constraint failed".
    std::string takeFkMessage(bool deferred)
    {
        std::string& m = deferred ? deferredFkMessage : immediateFkMessage;
        std::string out = m.empty() ? std::string("FOREIGN KEY constraint failed") : std::move(m);
        m.clear();
        return out;
    }
    /// Looks up a schema by name ("main", "temp", attached); -1 if unknown.
    int storeIndex(std::string_view name) const;
    Catalog& catalog(std::size_t i) { return *stores[i].catalog; }
    /// Called when a statement needs the temp store and it is not open yet.
    void (*openTemp)(void*) = nullptr;
    void* openTempArg = nullptr;
    /// Set from another thread by Database::interrupt().
    const std::atomic<bool>* interrupt = nullptr;
    /// True inside an explicit transaction (PRAGMA foreign_keys is then a no-op).
    bool explicitTxn = false;
    /// Opens the statement's nested transaction, so that a failure part way
    /// through undoes the statement alone. Set by the connection when the
    /// statement runs inside a larger transaction; DML calls it before its
    /// first write unless that write cannot fail half-done. Idempotent.
    /// A plain function and its argument: set and cleared on every run (a std::function was measurable).
    void (*beginAtomic)(void*) = nullptr;
    void* beginAtomicArg = nullptr;
    void ensureAtomic()
    {
        if (beginAtomic)
            beginAtomic(beginAtomicArg);
    }
};

/// The connection's scratchRetain, or its default outside a session.
inline std::size_t scratchRetain(const Ctx& c) noexcept
{
    return c.session && c.session->conn ? std::size_t(c.session->conn->scratchRetain.load(std::memory_order_relaxed))
                                        : std::size_t(1) << 20;
}

/// Streaming FOR JSON renderer implemented in src/json.cpp.
/// Streams JSON directly into `out` (with `O(1)` row memory for FOR JSON PATH
/// and flat FOR JSON AUTO), falling back to a flat RowStore only for nested
/// FOR JSON AUTO grouping.
void streamForJson(const JsonOptions& options, const std::vector<std::string>& paths,
                   std::size_t columns, std::size_t retainBytes,
                   const std::function<void(RowSink&)>& produce, std::string& out);

}  // namespace sql::internal

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Running a planned SELECT: nested-loop joins over the sources, then
// grouping, window functions, projection, DISTINCT, compound operators,
// ORDER BY and LIMIT -- each stage only when the statement asks for it, so a
// plain filtered scan runs as a single loop.

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <deque>
#include <limits>
#include <map>

#include "base/overflow.hpp"
#include "internal/encoding.hpp"
#include "internal/exec.hpp"
#include "internal/stmt.hpp"

namespace sql::internal {

namespace {

[[noreturn]] void error(const std::string& what)
{
    throw Error(ErrorCode::Runtime, what);
}

// ------------------------------------------------------------- sinks -----

class CollectSink final : public RowSink
{
public:
    explicit CollectSink(RowStore& store) : store_(store) {}
    bool row(Ctx&, const Value* v, std::size_t n) override
    {
        Value* out = store_.append();
        for (std::size_t i = 0; i < n && i < store_.width(); ++i)
            out[i] = v[i];
        return true;
    }

private:
    RowStore& store_;
};

/// Applies OFFSET and LIMIT to rows on their way to `next`.
class LimitSink final : public RowSink
{
public:
    LimitSink(RowSink& next, std::int64_t limit, std::int64_t offset)
        : next_(next), limit_(limit), offset_(offset)
    {}
    bool row(Ctx& c, const Value* v, std::size_t n) override
    {
        if (limit_ == 0)
            return false;
        if (offset_ > 0) {
            --offset_;
            return true;
        }
        if (!next_.row(c, v, n))
            return false;
        if (limit_ > 0 && --limit_ == 0)
            return false;
        return true;
    }
    bool take(Ctx& c, Value* v, std::size_t n) override
    {
        if (limit_ == 0)
            return false;
        if (offset_ > 0) {
            --offset_;
            return true;
        }
        if (!next_.take(c, v, n))
            return false;
        if (limit_ > 0 && --limit_ == 0)
            return false;
        return true;
    }
    /// Rows still to drop; a source that skips entries counts them off.
    std::int64_t* offsetLeft() noexcept { return &offset_; }

private:
    RowSink& next_;
    std::int64_t limit_;
    std::int64_t offset_;
};

/// Passes through the first `width` columns only.
class TrimSink final : public RowSink
{
public:
    TrimSink(RowSink& next, std::size_t width) : next_(next), width_(width) {}
    bool row(Ctx& c, const Value* v, std::size_t n) override
    {
        return next_.row(c, v, std::min(n, width_));
    }
    bool take(Ctx& c, Value* v, std::size_t n) override { return next_.take(c, v, std::min(n, width_)); }

private:
    RowSink& next_;
    std::size_t width_;
};

/// SELECT DISTINCT ON: rows arrive in key order, and only the first row of each run of equal keys goes on to
/// `next`. NULLs equal each other. It holds one key, whatever the row count.
class DistinctOnSink final : public RowSink
{
public:
    DistinctOnSink(RowSink& next, const std::vector<SelectPlan::SortKey>& keys)
        : next_(next), keys_(keys), prev_(keys.size())
    {}
    bool row(Ctx& c, const Value* v, std::size_t n) override { return !first(v) || next_.row(c, v, n); }
    bool take(Ctx& c, Value* v, std::size_t n) override { return !first(v) || next_.take(c, v, n); }

private:
    /// Whether `v` starts a new key; if so it becomes the key to match.
    bool first(const Value* v)
    {
        if (have_) {
            bool same = true;
            for (std::size_t i = 0; i < keys_.size() && same; ++i) {
                const Value& a = prev_[i];
                const Value& b = v[keys_[i].column];
                same = a.isNull() == b.isNull() && (a.isNull() || compareValues(a, b, keys_[i].collation) == 0);
            }
            if (same)
                return false;
        }
        // Copied (into the cells' own buffers, which are reused) before `next` can take the row's values.
        for (std::size_t i = 0; i < keys_.size(); ++i)
            prev_[i] = v[keys_[i].column];
        have_ = true;
        return true;
    }

    RowSink& next_;
    const std::vector<SelectPlan::SortKey>& keys_;
    std::vector<Value> prev_;
    bool have_ = false;
};

std::int64_t evalLimit(Expr* e, Ctx& c, const char* what)
{
    if (!e)
        return what[0] == 'L' ? -1 : 0;
    Value v = eval(*e, c);
    applyAffinity(v, Affinity::Numeric);
    if (v.type() != Type::Integer)
        error("datatype mismatch");
    std::int64_t n = v.integer();
    if (what[0] == 'L')
        return n < 0 ? -1 : n;
    return n < 0 ? 0 : n;
}

void appendRowKey(std::string& key, const Value* v, std::size_t n, const std::vector<Collation>* coll)
{
    for (std::size_t i = 0; i < n; ++i)
        appendKey(key, v[i], coll && i < coll->size() ? (*coll)[i] : kDefaultCollation);
}

// -------------------------------------------------------------- joins ----

/// A conjunct the source's window already guarantees for this open.
inline bool enforced(const SourceNode& s, const Expr* f) noexcept
{
    for (const Expr* e : s.enforced) {
        if (e == f)
            return true;
    }
    return false;
}

[[noreturn]] void interrupted()
{
    throw Error(ErrorCode::Interrupted, "interrupted");
}

/// The hash key of `exprs` under the comparison's affinities and
/// collations; false when a part is NULL (`=` matches nothing then).
bool joinKey(const std::vector<const Expr*>& exprs, const std::vector<Affinity>& affinity,
             const std::vector<Collation>& collation, Ctx& c, std::string& out)
{
    out.clear();
    for (std::size_t i = 0; i < exprs.size(); ++i) {
        const Value& v = eval(*exprs[i], c);
        if (v.isNull())
            return false;
        // As compareOperands: affinity only changes text into a number or a
        // number into text, so copy only when that is about to happen.
        const Affinity a = affinity[i];
        const bool converts = a != Affinity::Blob &&
                              (a == Affinity::Text ? v.type() == Type::Integer || v.type() == Type::Real
                                                   : v.type() == Type::Text);
        if (converts) {
            Value x = v;
            applyComparisonAffinity(x, a);
            appendKey(out, x, collation[i]);
        } else {
            appendKey(out, v, collation[i]);
        }
    }
    return true;
}

}  // namespace

bool columnsRead(const Expr* e, const SourceNode& s, std::vector<std::uint8_t>& mask)
{
    if (!e)
        return true;
    switch (e->kind) {
        case ExprKind::Subquery:
        case ExprKind::Exists:
        case ExprKind::InSelect:
        case ExprKind::Aggregate:
        case ExprKind::Window:
        case ExprKind::Raise: return false;
        case ExprKind::Column:
        case ExprKind::Slot:
            if (e->slot >= 0 && std::size_t(e->slot) >= s.base && std::size_t(e->slot) < s.base + s.width) {
                const std::size_t col = std::size_t(e->slot) - s.base;
                if (col < mask.size())
                    mask[col] = 1;
            }
            return true;
        default: break;
    }
    if (e->sub || e->select)
        return false;
    if (!columnsRead(e->lhs.get(), s, mask) || !columnsRead(e->rhs.get(), s, mask) ||
        !columnsRead(e->extra.get(), s, mask) || !columnsRead(e->filter.get(), s, mask))
        return false;
    for (const ExprPtr& x : e->list) {
        if (!columnsRead(x.get(), s, mask))
            return false;
    }
    return true;
}

namespace {

/// Decides whether source `d` reads its rows in two phases: first the
/// columns its level's filters (and, for the innermost source of a core whose
/// sort keys project checks first, those keys) read, then the rest of the
/// used columns for rows that pass. Worth it when filters or a LIMIT reject
/// rows, harmless otherwise.
void decideSplit(CorePlan& p, std::size_t d)
{
    SourceNode& s = p.sources[d];
    s.split = 1;
    if (d + 1 == p.sources.size())
        p.keysFirst = false;
    if (s.kind != SourceNode::Kind::Table || s.coverState != 1 || !s.generated.empty() || s.decodeWidth == 0 ||
        s.used.size() < s.decodeWidth)
        return;
    std::vector<std::uint8_t> first(s.decodeWidth, 0);
    // Terms the access path pins or bounds its window with are normally
    // enforced by the window and reject nothing per row, so alone they are no
    // reason to split. Their columns still go first: a path that falls back to
    // a scan, or a bound that could not be made exact, evaluates them.
    auto pinned = [&](const Expr* e) {
        return e == s.access.lowTerm || e == s.access.highTerm ||
               std::find(s.access.equalTerms.begin(), s.access.equalTerms.end(), e) != s.access.equalTerms.end();
    };
    bool filtered = false;
    auto take = [&](const std::vector<Expr*>& v) {
        for (const Expr* e : v) {
            filtered = filtered || !pinned(e);
            if (!columnsRead(e, s, first))
                return false;
        }
        return true;
    };
    if (!take(p.levelFilters[d]) || !take(s.onTerms) || !take(s.localFilters))
        return;
    bool keys = false;
    if (d + 1 == p.sources.size() && p.deferToProject) {
        keys = true;
        for (const std::size_t k : p.sortKeys) {
            if (k >= p.outputs.size() || !columnsRead(p.outputs[k], s, first)) {
                keys = false;
                break;
            }
        }
        if (!keys)
            return;
    }
    // Nothing at this level can reject a row before it is complete.
    if (!filtered && !keys)
        return;
    std::vector<std::uint8_t> rest(s.decodeWidth, 0);
    bool any = false;
    for (std::size_t i = 0; i < s.decodeWidth; ++i) {
        // The rowid alias is stored as NULL; loadRow fills it from the key.
        rest[i] = s.used[i] && !first[i] && int(i) != s.table->rowidAlias;
        any = any || rest[i];
    }
    if (!any)
        return;
    s.firstEmpty = std::find(first.begin(), first.end(), std::uint8_t(1)) == first.end();
    s.firstUsed = std::move(first);
    s.restUsed = std::move(rest);
    s.split = 2;
    p.keysFirst = keys;
}

/// Starts an empty hash table over the rows of `s`.
void resetJoinHash(SourceNode& s, Ctx& c)
{
    s.hashKeys.releaseAbove(scratchRetain(c));
    s.hashKeys.clear();
    s.hashFirst.clear();
    s.hashLast.clear();
    s.hashNext.clear();
}

/// Adds row `row`, whose values are in the frame, to the hash table of `s`. A
/// row with a NULL key part joins nothing and goes in no bucket.
void addJoinHashRow(SourceNode& s, Ctx& c, std::uint32_t row)
{
    s.hashNext.push_back(FlatKeySet::npos);
    if (!joinKey(s.hashInner, s.hashInnerAffinity, s.hashCollation, c, s.hashKey))
        return;
    bool added = false;
    const std::uint32_t id = s.hashKeys.insert(s.hashKey, added);
    if (added) {
        s.hashFirst.push_back(row);
        s.hashLast.push_back(row);
    } else {
        s.hashNext[s.hashLast[id]] = row;
        s.hashLast[id] = row;
    }
}

/// The first row of the bucket the current outer row's key selects, or npos.
std::uint32_t joinHashBucket(SourceNode& s, Ctx& c)
{
    if (!joinKey(s.hashOuter, s.hashOuterAffinity, s.hashCollation, c, s.hashKey))
        return FlatKeySet::npos;
    const std::uint32_t id = s.hashKeys.find(s.hashKey);
    return id == FlatKeySet::npos ? FlatKeySet::npos : s.hashFirst[id];
}

/// How many rows a cached table source is about to read, from the store's
/// entry counts: exact for a scan or a plain window, 0 when not known cheaply.
std::uint64_t cacheEstimate(SourceNode& s, Ctx& c)
{
    if (s.exhausted || s.point || !s.probes.empty() || s.rowIndex == std::size_t(-1))
        return 0;
    const AccessPath& ap = s.access;
    Catalog& cat = c.session->catalog(s.schemaIndex);
    const nosql::Db& db = ap.kind == AccessPath::Kind::Index ? cat.entries(*ap.index) : cat.rows(*s.table);
    return ap.kind == AccessPath::Kind::Scan ? db.count() : db.countRange(sliceOf(ap.lo), sliceOf(ap.hi));
}

template <class Emit>
bool nest(CorePlan& p, Ctx& c, std::size_t d, Emit& emit)
{
    const std::atomic<bool>* const interrupt = c.session ? c.session->interrupt : nullptr;
    if (interrupt && interrupt->load(std::memory_order_relaxed))
        interrupted();
    if (d == p.sources.size()) {
        for (Expr* f : p.finalFilters) {
            if (!holds(f, c))
                return true;
        }
        return emit();
    }
    SourceNode& s = p.sources[d];
    // The innermost source hands its rows to `emit` here rather than through
    // one more call of this function per row.
    const bool innermost = d + 1 == p.sources.size();
    auto descend = [&] {
        if (!innermost)
            return nest(p, c, d + 1, emit);
        if (interrupt && interrupt->load(std::memory_order_relaxed))
            interrupted();
        for (Expr* f : p.finalFilters) {
            if (!holds(f, c))
                return true;
        }
        return emit();
    };
    bool matched = false;
    const bool outer = s.join == JoinType::Left || s.join == JoinType::Full;
    // The NULL row of an outer join that matched nothing.
    auto unmatched = [&] {
        nullSource(s, c);
        for (Expr* f : p.levelFilters[d]) {
            if (!holds(f, c))
                return true;
        }
        return descend();
    };
    if (s.cacheable) {
        const bool hashing = !s.hashInner.empty();
        if (s.cachedRun != c.run || c.run == 0) {
            // Fill: this source's rows, with its own terms applied.
            s.cachedRun = c.run;
            s.cache.reset(s.width);
            s.replaying = true;
            if (hashing)
                resetJoinHash(s, c);
            // A hash join is worth far more rows than a replayed scan is.
            const std::size_t cacheLimit =
                hashing ? std::max(kSourceCacheRows, kHashCacheCells / std::max<std::size_t>(s.width, 1))
                        : kSourceCacheRows;
            openSource(s, c);
            if (s.split == 0)
                decideSplit(p, d);
            // More rows than the cache may hold, and no term of its own to
            // thin them: not worth starting.
            if (s.localFilters.empty() && cacheEstimate(s, c) > cacheLimit)
                s.replaying = false;
            while (s.replaying && nextSource(s, c)) {
                bool ok = true;
                for (Expr* f : s.localFilters) {
                    if (!enforced(s, f) && !holds(f, c)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    continue;
                finishRow(s, c);
                if (s.cache.size() >= cacheLimit) {
                    // Too big to keep: scan it each time from now on.
                    s.replaying = false;
                    break;
                }
                s.cache.appendRow(c.slots + s.base);
                if (hashing)
                    addJoinHashRow(s, c, std::uint32_t(s.cache.size() - 1));
            }
            closeSource(s);
            if (!s.replaying) {
                s.cacheable = false;
                s.cachedRun = 0;
                s.cache.reset(s.width);
                s.cache.shrink();
                return nest(p, c, d, emit);
            }
        }
        // An outer join's WHERE terms run on the joined row, matched or not.
        const std::vector<Expr*>* post = outer ? &p.levelFilters[d] : nullptr;
        auto visit = [&](std::size_t r) {
            const Value* row = s.cache.row(r);
            for (std::size_t i = 0; i < s.width; ++i)
                c.slots[s.base + i].borrow(row[i]);
            for (Expr* f : s.joinFilters) {
                if (!holds(f, c))
                    return true;
            }
            matched = true;
            if (post) {
                for (Expr* f : *post) {
                    if (!holds(f, c))
                        return true;
                }
            }
            return descend();
        };
        if (hashing) {
            // Only the bucket of this outer row's key can match.
            for (std::uint32_t r = joinHashBucket(s, c); r != FlatKeySet::npos; r = s.hashNext[r]) {
                if (!visit(r))
                    return false;
            }
        } else {
            for (std::size_t r = 0; r < s.cache.size(); ++r) {
                if (!visit(r))
                    return false;
            }
        }
        return matched || !outer ? true : unmatched();
    }
    openSource(s, c);
    if (s.split == 0)
        decideSplit(p, d);
    // The innermost source of a core whose sort keys project checks first
    // leaves the rest of its row to project.
    const bool finishHere = !(p.deferToProject && p.keysFirst && d + 1 == p.sources.size());
    // Terms the window guarantees are not evaluated per row.
    const std::vector<Expr*>* levelPtr = &p.levelFilters[d];
    const std::vector<Expr*>* onPtr = &s.onTerms;
    if (!s.enforced.empty()) {
        s.liveFilters.clear();
        for (Expr* f : p.levelFilters[d]) {
            if (!enforced(s, f))
                s.liveFilters.push_back(f);
        }
        s.liveOn.clear();
        for (Expr* f : s.onTerms) {
            if (!enforced(s, f))
                s.liveOn.push_back(f);
        }
        levelPtr = &s.liveFilters;
        onPtr = &s.liveOn;
    }
    const std::vector<Expr*>& onTerms = *onPtr;
    if (!s.recordTestsDecided)
        decideRecordTests(s, p.levelFilters[d]);
    if (!s.recordTests.empty() && onTerms.empty()) {
        armRecordTests(s, c, *levelPtr);
        s.wholeOnPass = finishHere && !s.recordLive.empty() && s.recordLive.size() == levelPtr->size();
    }
    // OFFSET over a lone source whose window decides every row: pass over
    // the offset in the store instead of producing rows to drop.
    if (p.offsetLeft && *p.offsetLeft > 0 && p.sources.size() == 1 && levelPtr->empty() && onTerms.empty() &&
        p.finalFilters.empty())
        *p.offsetLeft -= std::int64_t(skipEntries(s, c, std::uint64_t(*p.offsetLeft)));
    const bool trackRight = s.join == JoinType::Right || s.join == JoinType::Full;
    // The source holds a candidate row: the rest of this level, then the next.
    auto accept = [&] {
        for (Expr* on : onTerms) {
            if (!holds(on, c))
                return true;
        }
        matched = true;
        if (trackRight) {
            if (!s.matchedKeys)
                s.matchedKeys = std::make_unique<FlatKeySet>();
            s.matchedKeys->insert(s.rowKey);
        }
        // Filters the record tests settled for this row are not run again.
        const std::vector<Expr*>& filters = *levelPtr;
        for (std::size_t i = s.testsDecided ? s.recordLive.size() : 0; i < filters.size(); ++i) {
            if (!holds(filters[i], c))
                return true;
        }
        if (finishHere)
            finishRow(s, c);
        return descend();
    };
    if (s.hashRows) {
        // Materialized rows joined by equality: the second open of one
        // materialization builds a hash table over them, and from then on
        // each outer row visits its bucket instead of every row.
        const std::uint64_t version = s.rows->version;
        RowStore& rows = s.rows->rows;
        if (s.hashStamp != version) {
            if (s.seenStamp != version) {
                s.seenStamp = version;
            } else {
                resetJoinHash(s, c);
                for (std::size_t r = 0; r < rows.size(); ++r) {
                    const Value* row = rows.row(r);
                    for (std::size_t i = 0; i < s.width; ++i)
                        c.slots[s.base + i].borrow(row[i]);
                    addJoinHashRow(s, c, std::uint32_t(r));
                }
                s.hashStamp = version;
            }
        }
        if (s.hashStamp == version) {
            for (std::uint32_t r = joinHashBucket(s, c); r != FlatKeySet::npos; r = s.hashNext[r]) {
                const Value* row = rows.row(r);
                for (std::size_t i = 0; i < s.width; ++i)
                    c.slots[s.base + i].borrow(row[i]);
                if (!accept())
                    return false;
            }
            return matched || !outer ? true : unmatched();
        }
    }
    while (nextSource(s, c)) {
        if (!accept())
            return false;
    }
    return matched || !outer ? true : unmatched();
}

/// The unmatched rows of RIGHT/FULL joined sources: everything to their left
/// is NULL.
template <class Emit>
bool rightRemainder(CorePlan& p, Ctx& c, Emit& emit)
{
    for (std::size_t d = 0; d < p.sources.size(); ++d) {
        SourceNode& s = p.sources[d];
        if (s.join != JoinType::Right && s.join != JoinType::Full)
            continue;
        for (std::size_t l = 0; l < d; ++l)
            nullSource(p.sources[l], c);
        // Every row of the right side is a candidate here, matched or not: the access path the ON terms
        // gave it looks rows up by values of the left side, which are all NULL now, and would find none.
        AccessPath joinPath = std::move(s.access);
        s.access = AccessPath{};
        openSource(s, c);
        bool keepGoing = true;
        while (nextSource(s, c)) {
            if (s.matchedKeys && s.matchedKeys->contains(s.rowKey))
                continue;
            finishRow(s, c);
            if (!nest(p, c, d + 1, emit)) {
                keepGoing = false;
                break;
            }
        }
        s.access = std::move(joinPath);
        if (!keepGoing)
            return false;
    }
    return true;
}

template <class Emit>
bool runJoins(CorePlan& p, Ctx& c, Emit& emit)
{
    for (SourceNode& s : p.sources) {
        if (s.matchedKeys)
            s.matchedKeys->clear();
    }
    if (!nest(p, c, 0, emit))
        return false;
    if (p.hasRightJoin)
        return rightRemainder(p, c, emit);
    return true;
}

// ---------------------------------------------------------- projection ---

/// Counts the reads of each frame slot in `e`; false when `e` holds a
/// sub-query (which may read any slot).
bool countSlotReads(const Expr* e, std::vector<std::uint16_t>& reads, std::size_t base)
{
    if (!e)
        return true;
    if (e->sub || e->select || e->kind == ExprKind::Subquery || e->kind == ExprKind::Exists ||
        e->kind == ExprKind::InSelect)
        return false;
    if ((e->kind == ExprKind::Column || e->kind == ExprKind::Slot) && e->slot >= 0 &&
        std::size_t(e->slot) >= base && std::size_t(e->slot) - base < reads.size())
        ++reads[std::size_t(e->slot) - base];
    if (!countSlotReads(e->lhs.get(), reads, base) || !countSlotReads(e->rhs.get(), reads, base) ||
        !countSlotReads(e->extra.get(), reads, base) || !countSlotReads(e->filter.get(), reads, base))
        return false;
    for (const ExprPtr& x : e->list) {
        if (!countSlotReads(x.get(), reads, base))
            return false;
    }
    return true;
}

/// Settles CorePlan::swapFrom: plain cores only, outputs that are a bare
/// column of the innermost source, which is reloaded for every row project
/// sees, read by no other output.
void decideSwaps(CorePlan& p)
{
    p.swapDecided = true;
    p.swapFrom.assign(p.outputs.size(), -1);
    p.borrowFrom.assign(p.outputs.size(), -1);
    if (p.aggregate || !p.windows.empty() || p.sources.empty() || !p.values.empty())
        return;
    const SourceNode& s = p.sources.back();
    if (s.kind != SourceNode::Kind::Table && s.kind != SourceNode::Kind::Rows &&
        s.kind != SourceNode::Kind::Function)
        return;
    std::vector<std::uint16_t> reads(s.width, 0);
    for (const Expr* e : p.outputs) {
        if (!countSlotReads(e, reads, s.base))
            return;
    }
    for (std::size_t i = 0; i < p.outputs.size(); ++i) {
        const Expr* e = p.outputs[i];
        if (e->kind == ExprKind::Column && e->slot >= 0 && std::size_t(e->slot) >= s.base &&
            std::size_t(e->slot) < s.base + s.width && reads[std::size_t(e->slot) - s.base] == 1)
            p.swapFrom[i] = e->slot;
        else if (e->kind == ExprKind::Column && e->slot >= 0)
            p.borrowFrom[i] = e->slot;
    }
    p.directFrom = p.swapFrom.empty() ? -1 : p.swapFrom[0];
    for (std::size_t i = 0; i < p.swapFrom.size() && p.directFrom >= 0; ++i) {
        if (p.swapFrom[i] != p.directFrom + int(i))
            p.directFrom = -1;
    }
}

/// Output `i` of the current row: swapped out of its slot or borrowed from it
/// when allowed.
inline void produce(CorePlan& p, Ctx& c, std::size_t i)
{
    const int from = p.swapFrom[i];
    if (from >= 0) {
        Value& v = c.slots[from];
        // Only text and blobs are worth trading; a scalar copies cheaper.
        if (v.type() == Type::Text || v.type() == Type::Blob)
            p.outRow[i].swap(v);
        else
            p.outRow[i] = v;
    } else if (p.borrowFrom[i] >= 0) {
        p.outRow[i].borrow(c.slots[p.borrowFrom[i]]);
    } else {
        p.outRow[i] = eval(*p.outputs[i], c);
    }
}

/// CorePlan::countWindow: counts the source's window in the store when it
/// enforces every term; false (nothing counted) when rows must be read.
bool countByWindow(CorePlan& p, Ctx& c, std::int64_t& counted)
{
    SourceNode& s = p.sources[0];
    openSource(s, c);
    if (s.exhausted) {
        // No key can match a pinned value (or an empty IN list): no rows.
        counted = 0;
        return true;
    }
    if (s.point || !s.probes.empty() || s.rowIndex == std::size_t(-1) || s.skipComponents ||
        s.access.kind == AccessPath::Kind::Scan)
        return false;
    for (const Expr* f : p.levelFilters[0]) {
        if (!enforced(s, f))
            return false;
    }
    const AccessPath& ap = s.access;
    Catalog& cat = c.session->catalog(s.schemaIndex);
    const nosql::Db& db = ap.kind == AccessPath::Kind::Index ? cat.entries(*ap.index) : cat.rows(*s.table);
    counted = std::int64_t(db.countRange(sliceOf(ap.lo), sliceOf(ap.hi)));
    return true;
}

/// CorePlan::extremeSeek: hands `emit` the one row holding the min() or
/// max() when the source's window enforces every term; false (nothing
/// emitted) when rows must be read.
template <class Emit>
bool extremeByWindow(CorePlan& p, Ctx& c, Emit& emit)
{
    SourceNode& s = p.sources[0];
    openSource(s, c);
    if (s.exhausted)
        return true;
    if (s.point || !s.probes.empty() || s.rowIndex == std::size_t(-1) || s.skipComponents ||
        s.access.kind == AccessPath::Kind::Scan)
        return false;
    for (const Expr* f : p.levelFilters[0]) {
        if (!enforced(s, f))
            return false;
    }
    if (seekExtreme(s, c, p.extremeSeek == 2))
        emit();
    return true;
}

/// CorePlan::cutoffColumn for this run: the first ORDER BY term is a stored
/// column of the innermost source, a table read row by row whose every row
/// reaches the projection (so one rejected early is missed by nothing).
void decideCutoff(CorePlan& p)
{
    p.cutoffColumn = -1;
    p.cutoffSeen = 0;
    if (p.sources.empty())
        return;
    SourceNode& s = p.sources.back();
    s.cutoffLive = false;
    if (!p.deferToProject || p.sortKeys.empty() || p.sortKeys[0] >= p.outputs.size() ||
        s.kind != SourceNode::Kind::Table || !s.generated.empty() || s.cacheable || !s.onTerms.empty() ||
        s.join != JoinType::Inner)
        return;
    const Expr* e = p.outputs[p.sortKeys[0]];
    if (e->kind != ExprKind::Column || e->slot < int(s.base))
        return;
    const std::size_t col = std::size_t(e->slot) - s.base;
    // The rowid alias is stored as NULL; loadRow fills it from the key.
    if (col >= s.table->columns.size() || int(col) == s.table->rowidAlias)
        return;
    p.cutoffColumn = int(col);
}

/// Sets the innermost source's cutoff test from the collector's last row.
void armCutoff(CorePlan& p, const Value* last)
{
    SourceNode& s = p.sources.back();
    s.cutoffLive = false;
    if (!last)
        return;
    const Value& k = last[p.sortKeys[0]];
    SourceNode::RecordTest& t = s.cutoff;
    if (k.type() == Type::Integer) {
        t.real = false;
        t.n = k.integer();
    } else if (k.type() == Type::Real) {
        t.real = true;
        t.r = k.real();
    } else {
        return;
    }
    t.column = std::size_t(p.cutoffColumn);
    // A row must sort before the last one kept; with more terms to come, a
    // tie on the first is still undecided.
    const bool single = p.sortKeys.size() == 1;
    t.op = p.sortDesc ? (single ? BinaryOp::Gt : BinaryOp::Ge) : (single ? BinaryOp::Lt : BinaryOp::Le);
    s.cutoffLive = true;
}

void finishSources(CorePlan& p, Ctx& c)
{
    for (SourceNode& s : p.sources)
        finishRow(s, c);
}

bool project(CorePlan& p, Ctx& c, RowSink& sink)
{
    // Every output is the next slot of the innermost source: the row goes to
    // the sink from where it was loaded.
    if (p.passThrough)
        return sink.take(c, c.slots + p.directFrom, p.outputs.size());
    const std::size_t n = p.outputs.size();
    if (p.outRow.size() < n)
        p.outRow.resize(n);
    if (!p.swapDecided)
        decideSwaps(p);
    if (p.deferToProject) {
        // ORDER BY ... LIMIT: the sort keys first; a row that cannot make the
        // cut is dropped before the rest of it is decoded or copied.
        if (const std::vector<std::size_t>* keys = sink.rejectKeys()) {
            if (!p.keysFirst)
                finishSources(p, c);
            for (const std::size_t k : *keys)
                p.outRow[k] = eval(*p.outputs[k], c);
            if (sink.rejects(p.outRow.data()))
                return true;
            finishSources(p, c);
            for (std::size_t i = 0; i < n; ++i) {
                if (std::find(keys->begin(), keys->end(), i) == keys->end())
                    produce(p, c, i);
            }
            const bool more = sink.take(c, p.outRow.data(), n);
            if (p.cutoffColumn >= 0) {
                std::uint64_t version = 0;
                const Value* last = sink.cutoff(version);
                if (version != p.cutoffSeen) {
                    p.cutoffSeen = version;
                    armCutoff(p, last);
                }
            }
            return more;
        }
        finishSources(p, c);
    }
    // A source that steps from one distinct index prefix to the next has
    // already left out the repeats.
    const bool distinct = p.distinct && !(p.distinctBinary && p.sources[0].skipComponents);
    if (p.directFrom >= 0 && !distinct)
        return sink.take(c, c.slots + p.directFrom, n);
    for (std::size_t i = 0; i < n; ++i)
        produce(p, c, i);
    if (distinct) {
        p.key.clear();
        for (std::size_t i = 0; i < p.visible; ++i)
            appendKey(p.key, p.outRow[i], p.outputs[i]->collationStrength ? p.outputs[i]->collation : kDefaultCollation);
        if (!p.seen.insert(p.key))
            return true;
    }
    return sink.take(c, p.outRow.data(), n);
}

// ---------------------------------------------------------- aggregates ---

void snapshot(CorePlan& p, const Ctx& c, std::uint32_t gi)
{
    if (p.sampleSlots.empty())
        return;
    RowStore& samples = p.groupTable.samples;
    Value* dst = samples.row(gi);
    for (std::size_t i = 0; i < p.sampleSlots.size(); ++i)
        samples.copyCell(dst[i], c.slots[p.sampleSlots[i]]);
}

void restore(const CorePlan& p, Ctx& c, std::uint32_t gi)
{
    if (p.sampleSlots.empty())
        return;
    const Value* src = p.groupTable.samples.row(gi);
    for (std::size_t i = 0; i < p.sampleSlots.size(); ++i) {
        const Value& sv = src[i];
        Value& dv = c.slots[p.sampleSlots[i]];
        if (sv.type() == Type::Text)
            dv.setTextRef(sv.text());
        else if (sv.type() == Type::Blob) {
            const BlobView b = sv.blob();
            dv.setBlobRef(b.data(), b.size());
        } else {
            dv = sv;
        }
    }
}

void inlineKbn(InlineAgg& st, double r) noexcept
{
    const volatile double s = st.sum;
    const volatile double t = s + r;
    if (std::fabs(s) > std::fabs(r))
        st.err += (s - t) + r;
    else
        st.err += (r - t) + s;
    st.sum = t;
}

void inlineKbnInt(InlineAgg& st, std::int64_t v) noexcept
{
    if (v <= -4503599627370496LL || v >= 4503599627370496LL) {
        const std::int64_t big = v % 16384;
        inlineKbn(st, double(v - big));
        inlineKbn(st, double(big));
    } else {
        inlineKbn(st, double(v));
    }
}

void inlineEnterApprox(InlineAgg& st) noexcept
{
    st.approx = true;
    const std::int64_t i = st.isum;
    st.sum = st.err = 0.0;
    inlineKbnInt(st, i);
}

void inlineSumAdd(InlineAgg& st, const Value& v) noexcept
{
    if (v.isNull())
        return;
    ++st.cnt;
    if (v.type() == Type::Integer || v.type() == Type::Datetime) {
        const std::int64_t x = v.type() == Type::Integer ? v.integer() : v.datetime().usec;
        if (!st.approx) {
            std::int64_t r = 0;
            if (!base::addOverflow(st.isum, x, &r)) {
                st.isum = r;
                return;
            }
            st.overflow = true;
            inlineEnterApprox(st);
        }
        inlineKbnInt(st, x);
        return;
    }
    if (!st.approx)
        inlineEnterApprox(st);
    inlineKbn(st, toDouble(v));
}

/// The group index for `key`, initializing reusable flat slots when new.
std::uint32_t findGroup(CorePlan& p, std::string_view key, bool& fresh)
{
    GroupTable& gt = p.groupTable;
    const std::uint32_t at = gt.index.insert(key, fresh);
    if (!fresh)
        return at;
    const std::uint32_t gi = std::uint32_t(gt.used++);
    if (!p.sampleSlots.empty())
        gt.samples.append();
    if (p.fastAggCount > 0) {
        const std::size_t need = gt.used * p.fastAggCount;
        if (gt.inlineAggs.size() < need) {
            const std::size_t grow = need - gt.inlineAggs.size();
            chargeStatement(grow * sizeof(InlineAgg));
            gt.inlineAggs.resize(need);
        }
        InlineAgg* base = gt.inlineAggs.data() + std::size_t(gi) * p.fastAggCount;
        for (std::size_t i = 0; i < p.fastAggCount; ++i)
            base[i].reset();
    }
    if (p.generalAggCount > 0) {
        const std::size_t need = gt.used * p.generalAggCount;
        if (gt.generalAggs.size() < need) {
            const std::size_t grow = need - gt.generalAggs.size();
            chargeStatement(grow * sizeof(AggSlot));
            gt.generalAggs.resize(need);
        }
        AggSlot* base = gt.generalAggs.data() + std::size_t(gi) * p.generalAggCount;
        for (std::size_t i = 0; i < p.aggs.size(); ++i) {
            const AggInfo& info = p.aggs[i];
            if (info.fast != AggInfo::FastAgg::None)
                continue;
            AggSlot& a = base[info.slotIndex];
            if (a.state)
                a.state->reset();
            else
                a.state = makeAggregate(*info.def);
            if (info.call->distinct) {
                if (a.distinct) {
                    a.distinct->releaseAbove(std::size_t(64) << 10);
                    a.distinct->clear();
                } else {
                    a.distinct = std::make_unique<FlatKeySet>();
                }
            }
            a.ordered.clear();
        }
    }
    return gi;
}

int compareKeys(const std::vector<Value>& a, const std::vector<Value>& b, const std::vector<OrderTerm>& order)
{
    for (std::size_t i = 0; i < a.size(); ++i) {
        const OrderTerm& t = order[i];
        const Collation coll = t.expr->collationStrength ? t.expr->collation : kDefaultCollation;
        int r;
        if (a[i].isNull() != b[i].isNull()) {
            const bool nullsFirst = t.nulls == 1 || (t.nulls == 0 && !t.desc);
            r = a[i].isNull() ? -1 : 1;
            if (!nullsFirst)
                r = -r;
            if (t.desc)
                r = -r;
        } else {
            r = compareValues(a[i], b[i], coll);
        }
        if (r != 0)
            return t.desc ? -r : r;
    }
    return 0;
}

void stepAggregates(CorePlan& p, Ctx& c, std::uint32_t gi, bool& extremeChanged)
{
    extremeChanged = false;
    GroupTable& gt = p.groupTable;
    InlineAgg* fastBase = p.fastAggCount ? gt.inlineAggs.data() + std::size_t(gi) * p.fastAggCount : nullptr;
    AggSlot* genBase = p.generalAggCount ? gt.generalAggs.data() + std::size_t(gi) * p.generalAggCount : nullptr;
    std::vector<const Value*>& argv = p.argv;
    for (std::size_t i = 0; i < p.aggs.size(); ++i) {
        const AggInfo& info = p.aggs[i];
        Expr& call = *info.call;
        if (call.filter && !holds(call.filter.get(), c))
            continue;
        if (info.fast != AggInfo::FastAgg::None) {
            InlineAgg& st = fastBase[info.slotIndex];
            switch (info.fast) {
                case AggInfo::FastAgg::CountStar:
                    ++st.cnt;
                    break;
                case AggInfo::FastAgg::Count:
                    if (call.list.empty() || !eval(*call.list[0], c).isNull())
                        ++st.cnt;
                    break;
                case AggInfo::FastAgg::Sum:
                case AggInfo::FastAgg::Total:
                case AggInfo::FastAgg::Avg:
                    inlineSumAdd(st, eval(*call.list[0], c));
                    break;
                case AggInfo::FastAgg::Min:
                case AggInfo::FastAgg::Max: {
                    const Value& v = eval(*call.list[0], c);
                    if (v.isNull())
                        break;
                    const bool isMax = info.fast == AggInfo::FastAgg::Max;
                    if (!st.have || (isMax ? compareValues(v, st.best, call.collation) > 0
                                             : compareValues(v, st.best, call.collation) < 0)) {
                        gt.samples.copyCell(st.best, v);
                        st.have = true;
                        if (p.singleMinMax)
                            extremeChanged = true;
                    }
                    break;
                }
                case AggInfo::FastAgg::None:
                    break;
            }
            continue;
        }
        AggSlot& slot = genBase[info.slotIndex];
        if (!call.orderBy.empty()) {
            OrderedStep st;
            for (const OrderTerm& t : call.orderBy)
                st.keys.push_back(eval(*t.expr, c));
            for (const ExprPtr& a : call.list)
                st.args.push_back(eval(*a, c));
            if (slot.distinct) {
                c.fctx->buf2.clear();
                appendKey(c.fctx->buf2, st.args[0], call.collation);
                if (st.args[0].isNull() || !slot.distinct->insert(c.fctx->buf2))
                    continue;
            }
            slot.ordered.push_back(std::move(st));
            continue;
        }
        argv.clear();
        for (const ExprPtr& a : call.list)
            argv.push_back(&eval(*a, c));
        if (slot.distinct) {
            if (argv[0]->isNull())
                continue;
            c.fctx->buf2.clear();
            appendKey(c.fctx->buf2, *argv[0], call.collation);
            if (!slot.distinct->insert(c.fctx->buf2))
                continue;
        }
        c.fctx->collation = call.collation;
        if (p.singleMinMax && !argv.empty() && !argv[0]->isNull()) {
            Value before;
            slot.state->value(*c.fctx, before);
            slot.state->step(*c.fctx, int(argv.size()), argv.data());
            Value after;
            slot.state->value(*c.fctx, after);
            if (before.isNull() || compareValues(before, after, call.collation) != 0)
                extremeChanged = true;
            continue;
        }
        slot.state->step(*c.fctx, int(argv.size()), argv.data());
    }
}

void finishAggregates(CorePlan& p, Ctx& c, std::uint32_t gi)
{
    GroupTable& gt = p.groupTable;
    InlineAgg* fastBase = p.fastAggCount ? gt.inlineAggs.data() + std::size_t(gi) * p.fastAggCount : nullptr;
    AggSlot* genBase = p.generalAggCount ? gt.generalAggs.data() + std::size_t(gi) * p.generalAggCount : nullptr;
    std::vector<const Value*>& argv = p.argv;
    for (std::size_t i = 0; i < p.aggs.size(); ++i) {
        const AggInfo& info = p.aggs[i];
        Value& out = c.slots[info.call->slot];
        if (info.fast != AggInfo::FastAgg::None) {
            const InlineAgg& st = fastBase[info.slotIndex];
            switch (info.fast) {
                case AggInfo::FastAgg::CountStar:
                case AggInfo::FastAgg::Count:
                    out.setInteger(st.cnt);
                    break;
                case AggInfo::FastAgg::Sum:
                    if (st.cnt <= 0) {
                        out.setNull();
                    } else if (st.approx) {
                        if (st.overflow)
                            c.fctx->error("integer overflow");
                        out.setReal(std::isinf(st.err) || std::isnan(st.err) ? st.sum : st.sum + st.err);
                    } else {
                        out.setInteger(st.isum);
                    }
                    break;
                case AggInfo::FastAgg::Total:
                    if (st.approx)
                        out.setReal(std::isinf(st.err) || std::isnan(st.err) ? st.sum : st.sum + st.err);
                    else
                        out.setReal(double(st.isum));
                    break;
                case AggInfo::FastAgg::Avg:
                    if (st.cnt <= 0) {
                        out.setNull();
                    } else {
                        double r = st.approx ? st.sum : double(st.isum);
                        if (st.approx && !(std::isinf(st.err) || std::isnan(st.err)))
                            r += st.err;
                        out.setReal(r / double(st.cnt));
                    }
                    break;
                case AggInfo::FastAgg::Min:
                case AggInfo::FastAgg::Max:
                    if (!st.have) {
                        out.setNull();
                    } else if (st.best.type() == Type::Text) {
                        out.setTextRef(st.best.text());
                    } else if (st.best.type() == Type::Blob) {
                        const BlobView b = st.best.blob();
                        out.setBlobRef(b.data(), b.size());
                    } else {
                        out = st.best;
                    }
                    break;
                case AggInfo::FastAgg::None:
                    break;
            }
            continue;
        }
        AggSlot& slot = genBase[info.slotIndex];
        c.fctx->collation = info.call->collation;
        if (!slot.ordered.empty()) {
            std::stable_sort(slot.ordered.begin(), slot.ordered.end(),
                             [&](const OrderedStep& a, const OrderedStep& b) {
                                 return compareKeys(a.keys, b.keys, info.call->orderBy) < 0;
                             });
            for (const OrderedStep& st : slot.ordered) {
                argv.clear();
                for (const Value& v : st.args)
                    argv.push_back(&v);
                slot.state->step(*c.fctx, int(argv.size()), argv.data());
            }
            slot.ordered.clear();
        }
        slot.state->value(*c.fctx, out);
    }
}

// ------------------------------------------------------------- windows ---

class WindowRunner
{
public:
    WindowRunner(CorePlan& p, Ctx& c) : p_(p), c_(c) {}

    void add()
    {
        const std::size_t w = p_.frameEnd - p_.slotBegin;
        chargeStatement(w * sizeof(Value));
        rows_.emplace_back(c_.slots + p_.slotBegin, c_.slots + p_.frameEnd);
    }

    bool finish(RowSink& sink)
    {
        const std::size_t n = rows_.size();
        results_.assign(p_.windows.size(), std::vector<Value>(n));
        std::vector<std::uint32_t> order(n);
        for (std::size_t si = 0; si < p_.windowSpecs.size(); ++si) {
            const WindowSpec& spec = *p_.windowSpecs[si];
            // Partition and order keys per row.
            std::vector<std::string> part(n);
            std::vector<std::vector<Value>> okeys(n);
            for (std::size_t r = 0; r < n; ++r) {
                load(r);
                for (const ExprPtr& e : spec.partition)
                    appendKey(part[r], eval(*e, c_), e->collationStrength ? e->collation : kDefaultCollation);
                for (const OrderTerm& t : spec.order)
                    okeys[r].push_back(eval(*t.expr, c_));
            }
            for (std::size_t r = 0; r < n; ++r)
                order[r] = std::uint32_t(r);
            std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) {
                const int pc = part[a].compare(part[b]);
                if (pc != 0)
                    return pc < 0;
                return compareKeys(okeys[a], okeys[b], spec.order) < 0;
            });
            // Windows sharing PARTITION BY and ORDER BY share this sort, but
            // each keeps its own frame and EXCLUDE clause.
            for (std::size_t w = 0; w < p_.windows.size(); ++w) {
                if (p_.windows[w].specIndex != si)
                    continue;
                compute(w, *p_.windows[w].spec, order, part, okeys);
            }
            lastOrder_ = order;
        }
        if (p_.windowSpecs.empty()) {
            lastOrder_.resize(n);
            for (std::size_t r = 0; r < n; ++r)
                lastOrder_[r] = std::uint32_t(r);
        }
        for (const std::uint32_t r : lastOrder_) {
            load(r);
            for (std::size_t w = 0; w < p_.windows.size(); ++w)
                c_.slots[p_.windows[w].call->slot] = results_[w][r];
            if (!project(p_, c_, sink))
                return false;
        }
        return true;
    }

private:
    void load(std::size_t r)
    {
        const std::vector<Value>& v = rows_[r];
        for (std::size_t i = 0; i < v.size(); ++i)
            c_.slots[p_.slotBegin + i] = v[i];
    }

    std::int64_t offsetValue(const Expr* e, const char* what)
    {
        Value v = eval(*e, c_);
        applyAffinity(v, Affinity::Numeric);
        if ((v.type() != Type::Integer && v.type() != Type::Real) ||
            (v.type() == Type::Integer ? v.integer() < 0 : v.real() < 0))
            error(std::string("frame ") + what + " offset must be a non-negative number");
        if (v.type() == Type::Integer)
            return v.integer();
        // Past INT64_MAX the frame reaches the partition's edge anyway.
        return v.real() < 9223372036854775808.0 ? std::int64_t(v.real())
                                                : std::numeric_limits<std::int64_t>::max();
    }

    void compute(std::size_t w, const WindowSpec& spec, const std::vector<std::uint32_t>& order,
                 const std::vector<std::string>& part, const std::vector<std::vector<Value>>& okeys)
    {
        const WinInfo& info = p_.windows[w];
        Expr& call = *info.call;
        const std::size_t n = order.size();
        // Arguments and filter per row (in sorted position order).
        std::vector<std::vector<Value>> args(n);
        std::vector<char> pass(n, 1);
        for (std::size_t i = 0; i < n; ++i) {
            load(order[i]);
            for (const ExprPtr& a : call.list)
                args[i].push_back(eval(*a, c_));
            if (call.filter)
                pass[i] = holds(call.filter.get(), c_);
        }
        auto peer = [&](std::size_t a, std::size_t b) {
            return compareKeys(okeys[order[a]], okeys[order[b]], spec.order) == 0;
        };
        std::size_t ps = 0;
        while (ps < n) {
            std::size_t pe = ps + 1;
            while (pe < n && part[order[pe]] == part[order[ps]])
                ++pe;
            // Peer groups inside the partition.
            std::vector<std::size_t> groupStart(pe - ps), groupEnd(pe - ps), groupNo(pe - ps);
            {
                std::size_t g = ps, no = 0;
                while (g < pe) {
                    std::size_t ge = g + 1;
                    while (ge < pe && peer(g, ge))
                        ++ge;
                    for (std::size_t k = g; k < ge; ++k) {
                        groupStart[k - ps] = g;
                        groupEnd[k - ps] = ge;
                        groupNo[k - ps] = no;
                    }
                    ++no;
                    g = ge;
                }
            }
            if (info.builtin)
                builtin(info, spec, order, args, ps, pe, groupStart, groupEnd, groupNo, okeys, results_[w]);
            else
                aggregate(info, spec, order, args, pass, ps, pe, groupStart, groupEnd, groupNo, okeys,
                          results_[w]);
            ps = pe;
        }
    }

    /// Frame [start, end) of row i (sorted positions), partition [ps, pe).
    void frame(const WindowSpec& spec, std::size_t i, std::size_t ps, std::size_t pe,
               const std::vector<std::size_t>& gs, const std::vector<std::size_t>& ge,
               const std::vector<std::size_t>& gn, const std::vector<std::uint32_t>& order,
               const std::vector<std::vector<Value>>& okeys, std::size_t& start, std::size_t& end)
    {
        if (!spec.hasFrame) {
            start = ps;
            end = spec.order.empty() ? pe : ge[i - ps];
            return;
        }
        auto bound = [&](FrameBound kind, const Expr* e, bool isStart) -> std::size_t {
            switch (kind) {
                case FrameBound::UnboundedPreceding: return ps;
                case FrameBound::UnboundedFollowing: return pe;
                case FrameBound::CurrentRow:
                    if (spec.unit == FrameUnit::Rows)
                        return isStart ? i : i + 1;
                    return isStart ? gs[i - ps] : ge[i - ps];
                case FrameBound::Preceding:
                case FrameBound::Following: {
                    const bool preceding = kind == FrameBound::Preceding;
                    if (spec.unit == FrameUnit::Rows) {
                        // Clamped to the partition first: i +/- INT64_MAX overflows, and nothing past the
                        // partition's size matters anyway.
                        const std::int64_t off = std::min<std::int64_t>(
                            offsetValue(e, isStart ? "starting" : "ending"), std::int64_t(pe - ps) + 1);
                        std::int64_t pos = std::int64_t(i) + (preceding ? -off : off);
                        if (!isStart)
                            ++pos;
                        pos = std::max<std::int64_t>(std::int64_t(ps), std::min<std::int64_t>(pos, std::int64_t(pe)));
                        return std::size_t(pos);
                    }
                    if (spec.unit == FrameUnit::Groups) {
                        const std::int64_t off = std::min<std::int64_t>(
                            offsetValue(e, isStart ? "starting" : "ending"), std::int64_t(pe - ps) + 1);
                        const std::int64_t target = std::int64_t(gn[i - ps]) + (preceding ? -off : off);
                        // Find the peer group `target`.
                        if (target < 0)
                            return isStart ? ps : ps;
                        for (std::size_t k = ps; k < pe; ++k) {
                            if (std::int64_t(gn[k - ps]) == target)
                                return isStart ? gs[k - ps] : ge[k - ps];
                        }
                        return pe;
                    }
                    // RANGE: by the value of the single ORDER BY key.
                    const OrderTerm& t = spec.order[0];
                    const Value& cur = okeys[order[i]][0];
                    if (cur.isNull())
                        return isStart ? gs[i - ps] : ge[i - ps];
                    Value offv = eval(*e, c_);
                    applyAffinity(offv, Affinity::Numeric);
                    if (offv.type() != Type::Integer && offv.type() != Type::Real)
                        error("frame starting offset must be a non-negative number");
                    double off = offv.type() == Type::Integer ? double(offv.integer()) : offv.real();
                    if (off < 0)
                        error("frame starting offset must be a non-negative number");
                    double c0 = toDouble(cur);
                    const bool towardStart = preceding != t.desc;
                    const double limit = towardStart ? c0 - off : c0 + off;
                    // rows ordered by key (desc flips); start: first row whose
                    // key is not before `limit`; end: past the last not after it.
                    std::size_t k = ps;
                    if (isStart) {
                        for (k = ps; k < pe; ++k) {
                            const Value& v = okeys[order[k]][0];
                            if (v.isNull())
                                continue;
                            const double x = toDouble(v);
                            if (t.desc ? x <= limit : x >= limit)
                                break;
                        }
                        return k;
                    }
                    for (k = pe; k > ps; --k) {
                        const Value& v = okeys[order[k - 1]][0];
                        if (v.isNull()) {
                            continue;
                        }
                        const double x = toDouble(v);
                        if (t.desc ? x >= limit : x <= limit)
                            break;
                    }
                    return k;
                }
            }
            return ps;
        };
        start = bound(spec.startKind, spec.startExpr.get(), true);
        end = bound(spec.endKind, spec.endExpr.get(), false);
        if (end < start)
            end = start;
    }

    bool excluded(const WindowSpec& spec, std::size_t i, std::size_t k, std::size_t ps,
                  const std::vector<std::size_t>& gs)
    {
        switch (spec.exclude) {
            case FrameExclude::NoOthers: return false;
            case FrameExclude::CurrentRow: return k == i;
            case FrameExclude::Group: return gs[k - ps] == gs[i - ps];
            case FrameExclude::Ties: return k != i && gs[k - ps] == gs[i - ps];
        }
        return false;
    }

    void aggregate(const WinInfo& info, const WindowSpec& spec, const std::vector<std::uint32_t>& order,
                   const std::vector<std::vector<Value>>& args, const std::vector<char>& pass,
                   std::size_t ps, std::size_t pe, const std::vector<std::size_t>& gs,
                   const std::vector<std::size_t>& ge, const std::vector<std::size_t>& gn,
                   const std::vector<std::vector<Value>>& okeys, std::vector<Value>& out)
    {
        Expr& call = *info.call;
        if (!state_ || stateFor_ != info.def) {
            state_ = makeAggregate(*info.def);
            stateFor_ = info.def;
        }
        state_->reset();
        c_.fctx->collation = call.collation;
        const bool invertible = (info.def->flags & kInvertible) != 0;
        std::vector<const Value*> argv;
        auto apply = [&](std::size_t k, bool add) {
            if (!pass[k])
                return;
            argv.clear();
            for (const Value& v : args[k])
                argv.push_back(&v);
            if (add)
                state_->step(*c_.fctx, int(argv.size()), argv.data());
            else
                state_->inverse(*c_.fctx, int(argv.size()), argv.data());
        };
        std::size_t curStart = ps, curEnd = ps;
        for (std::size_t i = ps; i < pe; ++i) {
            std::size_t start, end;
            frame(spec, i, ps, pe, gs, ge, gn, order, okeys, start, end);
            const bool slide = spec.exclude == FrameExclude::NoOthers && start >= curStart &&
                               end >= curEnd && (start == curStart || invertible);
            if (slide && start >= curEnd) {
                // The new frame lies wholly past the old one (it starts N FOLLOWING): nothing of the
                // old frame is in it, and the rows between the two were never added.
                state_->reset();
                for (std::size_t k = start; k < end; ++k)
                    apply(k, true);
                curStart = start;
                curEnd = std::max(end, start);
            } else if (slide) {
                for (std::size_t k = curEnd; k < end; ++k)
                    apply(k, true);
                for (std::size_t k = curStart; k < start && k < curEnd; ++k)
                    apply(k, false);
                curStart = start;
                curEnd = std::max(end, curEnd);
            } else {
                state_->reset();
                for (std::size_t k = start; k < end; ++k) {
                    if (!excluded(spec, i, k, ps, gs))
                        apply(k, true);
                }
                curStart = start;
                curEnd = end;
                if (spec.exclude != FrameExclude::NoOthers) {
                    // The state now excludes rows; force a recompute next time.
                    curStart = pe;
                    curEnd = pe;
                }
            }
            state_->value(*c_.fctx, out[order[i]]);
        }
    }

    void builtin(const WinInfo& info, const WindowSpec& spec, const std::vector<std::uint32_t>& order,
                 const std::vector<std::vector<Value>>& args, std::size_t ps, std::size_t pe,
                 const std::vector<std::size_t>& gs, const std::vector<std::size_t>& ge,
                 const std::vector<std::size_t>& gn, const std::vector<std::vector<Value>>& okeys,
                 std::vector<Value>& out)
    {
        const std::size_t count = pe - ps;
        for (std::size_t i = ps; i < pe; ++i) {
            Value& r = out[order[i]];
            switch (info.builtin) {
                case 1: r.setInteger(std::int64_t(i - ps + 1)); break;  // row_number
                case 2: r.setInteger(std::int64_t(gs[i - ps] - ps + 1)); break;  // rank
                case 3: r.setInteger(std::int64_t(gn[i - ps] + 1)); break;  // dense_rank
                case 4:  // percent_rank
                    r.setReal(count > 1 ? double(gs[i - ps] - ps) / double(count - 1) : 0.0);
                    break;
                case 5: r.setReal(double(ge[i - ps] - ps) / double(count)); break;  // cume_dist
                case 6: {  // ntile
                    const Value& nv = args[i][0];
                    Value conv = nv;
                    applyAffinity(conv, Affinity::Numeric);
                    if (conv.type() != Type::Integer || conv.integer() <= 0)
                        error("argument of ntile must be a positive integer");
                    const std::int64_t buckets = conv.integer();
                    const std::int64_t k = std::int64_t(i - ps);
                    const std::int64_t size = std::int64_t(count) / buckets;
                    const std::int64_t large = std::int64_t(count) % buckets;
                    std::int64_t b;
                    if (size == 0)
                        b = k + 1;
                    else if (k < large * (size + 1))
                        b = k / (size + 1) + 1;
                    else
                        b = (k - large * (size + 1)) / size + large + 1;
                    r.setInteger(b);
                    break;
                }
                case 7:    // lag
                case 8: {  // lead
                    std::int64_t off = 1;
                    if (args[i].size() > 1) {
                        if (args[i][1].isNull()) {
                            r.setNull();
                            break;
                        }
                        off = toInt64(args[i][1]);
                    }
                    const std::int64_t at = std::int64_t(i) + (info.builtin == 7 ? -off : off);
                    if (at >= std::int64_t(ps) && at < std::int64_t(pe))
                        r = args[std::size_t(at)][0];
                    else if (args[i].size() > 2)
                        r = args[i][2];
                    else
                        r.setNull();
                    break;
                }
                case 9:    // first_value
                case 10:   // last_value
                case 11: { // nth_value
                    std::size_t start, end;
                    frame(spec, i, ps, pe, gs, ge, gn, order, okeys, start, end);
                    if (info.builtin == 11) {
                        Value nv = args[i][1];
                        applyAffinity(nv, Affinity::Numeric);
                        if (nv.type() != Type::Integer || nv.integer() <= 0)
                            error("second argument to nth_value must be a positive integer");
                        std::size_t rem = std::size_t(nv.integer());
                        bool found = false;
                        for (std::size_t k = start; k < end; ++k) {
                            if (!excluded(spec, i, k, ps, gs) && --rem == 0) {
                                r = args[k][0];
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                            r.setNull();
                    } else if (info.builtin == 9) {
                        bool found = false;
                        for (std::size_t k = start; k < end; ++k) {
                            if (!excluded(spec, i, k, ps, gs)) {
                                r = args[k][0];
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                            r.setNull();
                    } else {
                        bool found = false;
                        for (std::size_t k = end; k-- > start;) {
                            if (!excluded(spec, i, k, ps, gs)) {
                                r = args[k][0];
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                            r.setNull();
                    }
                    break;
                }
                default: r.setNull(); break;
            }
        }
    }

    CorePlan& p_;
    Ctx& c_;
    std::vector<std::vector<Value>> rows_;
    std::vector<std::vector<Value>> results_;
    std::vector<std::uint32_t> lastOrder_;
    std::unique_ptr<AggregateState> state_;
    const FunctionDef* stateFor_ = nullptr;
};

// --------------------------------------------------------------- cores ---

/// Runs one core, delivering rows of `p.outputs.size()` values.
bool runCore(CorePlan& p, Ctx& c, RowSink& sink)
{
    p.seen.releaseAbove(scratchRetain(c));
    p.seen.clear();
    if (!p.values.empty()) {
        if (p.outRow.size() < p.visible)
            p.outRow.resize(p.visible);
        for (auto& row : p.values) {
            for (std::size_t i = 0; i < row.size(); ++i)
                p.outRow[i] = eval(*row[i], c);
            if (!sink.row(c, p.outRow.data(), row.size()))
                return false;
        }
        return true;
    }
    const bool windowed = !p.windows.empty();
    if (!p.swapDecided)
        decideSwaps(p);
    p.passThrough = p.directFrom >= 0 && !p.distinct && !p.deferToProject;
    decideCutoff(p);
    if (!p.aggregate) {
        if (!windowed) {
            auto emit = [&] { return project(p, c, sink); };
            const bool more = runJoins(p, c, emit);
            if (!p.sources.empty())
                p.sources.back().cutoffLive = false;
            return more;
        }
        WindowRunner wr(p, c);
        auto emit = [&] {
            wr.add();
            return true;
        };
        runJoins(p, c, emit);
        return wr.finish(sink);
    }

    GroupTable& gt = p.groupTable;
    gt.used = 0;
    gt.index.clear();
    gt.samples.reset(p.sampleSlots.size());
    std::uint32_t only = UINT32_MAX;  // without GROUP BY every row lands in one group
    auto emit = [&] {
        bool fresh = false;
        std::uint32_t gi = only;
        if (gi == UINT32_MAX) {
            p.key.clear();
            for (std::size_t i = 0; i < p.groupBy.size(); ++i)
                appendKey(p.key, eval(*p.groupBy[i], c), p.groupCollation[i]);
            gi = findGroup(p, p.key, fresh);
            if (p.groupBy.empty())
                only = gi;
        }
        bool changed = false;
        stepAggregates(p, c, gi, changed);
        if (fresh || changed)
            snapshot(p, c, gi);
        return true;
    };
    std::int64_t counted = 0;
    bool counting = p.countRows;
    if (p.countRows) {
        const SourceNode& s = p.sources[0];
        counted = std::int64_t(c.session->catalog(s.schemaIndex).rows(*s.table).count());
    } else if (p.countWindow && countByWindow(p, c, counted)) {
        counting = true;
    } else if (!(p.extremeSeek && extremeByWindow(p, c, emit))) {
        runJoins(p, c, emit);
    }
    if (gt.used == 0 && p.groupBy.empty()) {
        bool fresh = false;
        const std::uint32_t gi = findGroup(p, std::string_view(), fresh);
        for (std::size_t i = p.slotBegin; i < p.frameEnd; ++i)
            c.slots[i].setNull();
        snapshot(p, c, gi);
    }
    // Groups come out in key order, as SQLite's sorter delivers them.
    gt.order.resize(gt.used);
    for (std::size_t i = 0; i < gt.used; ++i)
        gt.order[i] = std::uint32_t(i);
    std::sort(gt.order.begin(), gt.order.end(),
              [&](std::uint32_t a, std::uint32_t b) { return gt.index.key(a) < gt.index.key(b); });
    WindowRunner wr(p, c);
    bool more = true;
    for (const std::uint32_t gi : gt.order) {
        restore(p, c, gi);
        finishAggregates(p, c, gi);
        if (counting) {
            for (const AggInfo& a : p.aggs)
                c.slots[a.call->slot].setInteger(counted);
        }
        if (p.having && !holds(p.having, c))
            continue;
        if (windowed) {
            wr.add();
            continue;
        }
        if (!project(p, c, sink)) {
            more = false;
            break;
        }
    }
    if (more && windowed)
        more = wr.finish(sink);
    // One unusually large result should not pin its groups or sample buffers for ever.
    // Trim only after WindowRunner finishes so refs into gt.samples stay live during window eval.
    const std::size_t groupBytes =
        gt.index.memory() + gt.samples.capacityBytes() + gt.samples.payloadBytes() +
        gt.samples.arenaRetainedBytes() + gt.inlineAggs.capacity() * sizeof(InlineAgg) +
        gt.generalAggs.capacity() * sizeof(AggSlot) + gt.order.capacity() * sizeof(std::uint32_t);
    const std::size_t retain = scratchRetain(c);
    if (groupBytes > retain) {
        std::vector<InlineAgg>().swap(gt.inlineAggs);
        std::vector<AggSlot>().swap(gt.generalAggs);
        std::vector<std::uint32_t>().swap(gt.order);
        gt.samples.releaseAboveBytes(0);
        gt.index.releaseAbove(0);
    }
    return more;
}

// ------------------------------------------------------------ sorting ----

/// ORDER BY order between two produced rows: <0, 0 or >0.
int compareSortRows(const SelectPlan& sp, const Value* x, const Value* y)
{
    for (const SelectPlan::SortKey& k : sp.order) {
        const Value& u = x[k.column];
        const Value& v = y[k.column];
        if (u.isNull() != v.isNull()) {
            const bool nullsFirst = k.nulls == 1 || (k.nulls == 0 && !k.desc);
            return u.isNull() ? (nullsFirst ? -1 : 1) : (nullsFirst ? 1 : -1);
        }
        const int r = compareValues(u, v, k.collation);
        if (r != 0)
            return k.desc ? -r : r;
    }
    return 0;
}

/// Sorts the rows of sp.sorted into sp.orderIndex; with `limit` below the
/// row count only the first `limit` positions are settled.
///
/// Each row's ORDER BY values are encoded once into one byte string that
/// compares, with memcmp, as compareSortRows compares the rows: per term a
/// byte that places NULL first or last, then the value's order-preserving
/// key under the term's collation, complemented when the term descends. The
/// sort then compares the first eight bytes of two keys as one integer and
/// looks further only when those agree, instead of walking two rows of cells
/// through compareValues for every comparison.
void sortRows(SelectPlan& sp, std::size_t limit)
{
    RowStore& rows = sp.sorted;
    std::vector<std::uint32_t>& idx = sp.orderIndex;
    const std::size_t n = rows.size();
    idx.resize(n);
    if (n < 2 || sp.order.empty()) {
        for (std::size_t i = 0; i < n; ++i)
            idx[i] = std::uint32_t(i);
        return;
    }
    std::string& arena = sp.sortArena;
    std::vector<SelectPlan::SortEntry>& entries = sp.sortEntries;
    arena.clear();
    entries.resize(n);
    for (std::size_t r = 0; r < n; ++r) {
        const Value* row = rows.row(r);
        const std::size_t at = arena.size();
        for (const SelectPlan::SortKey& k : sp.order) {
            const Value& v = row[k.column];
            if (v.isNull()) {
                const bool nullsFirst = k.nulls == 1 || (k.nulls == 0 && !k.desc);
                arena.push_back(nullsFirst ? '\x00' : '\xff');
            } else {
                arena.push_back('\x80');
                appendKey(arena, v, k.collation, k.desc);
            }
        }
        SelectPlan::SortEntry& e = entries[r];
        e.offset = at;
        e.size = std::uint32_t(arena.size() - at);
        e.row = std::uint32_t(r);
    }
    // The prefix is read only now that the arena has stopped moving; a key
    // shorter than eight bytes is padded with zeros, which the full
    // comparison below sorts out.
    for (SelectPlan::SortEntry& e : entries) {
        if (e.size >= 8) {
            e.prefix = loadBigEndian64(arena.data() + e.offset);
        } else {
            char pad[8] = {0, 0, 0, 0, 0, 0, 0, 0};
            std::memcpy(pad, arena.data() + e.offset, e.size);
            e.prefix = loadBigEndian64(pad);
        }
    }
    const std::size_t keyBytes = arena.capacity() + entries.capacity() * sizeof(SelectPlan::SortEntry);
    if (keyBytes > sp.sortCharged) {
        chargeStatement(keyBytes - sp.sortCharged);
        sp.sortCharged = keyBytes;
    }
    const char* base = arena.data();
    // Ties keep arrival order, so the sort is stable.
    auto less = [base](const SelectPlan::SortEntry& a, const SelectPlan::SortEntry& b) {
        if (a.prefix != b.prefix)
            return a.prefix < b.prefix;
        const std::size_t common = std::min(a.size, b.size);
        if (common > 8) {
            const int r = std::memcmp(base + a.offset + 8, base + b.offset + 8, common - 8);
            if (r != 0)
                return r < 0;
        }
        if (a.size != b.size)
            return a.size < b.size;
        return a.row < b.row;
    };
    if (limit < n)
        std::partial_sort(entries.begin(), entries.begin() + std::ptrdiff_t(limit), entries.end(), less);
    else
        std::sort(entries.begin(), entries.end(), less);
    for (std::size_t i = 0; i < n; ++i)
        idx[i] = entries[i].row;
}

/// Frees what sortRows keeps between calls once it is larger than `retain`.
void releaseSortScratch(SelectPlan& sp, std::size_t retain)
{
    if (sp.sortArena.capacity() + sp.sortEntries.capacity() * sizeof(SelectPlan::SortEntry) > retain) {
        std::string().swap(sp.sortArena);
        std::vector<SelectPlan::SortEntry>().swap(sp.sortEntries);
        sp.sortCharged = 0;
    }
    if (sp.orderIndex.capacity() * sizeof(std::uint32_t) > retain)
        std::vector<std::uint32_t>().swap(sp.orderIndex);
}

/// A temporary file that is gone when closed, holding sorted runs.
struct TempFile
{
    std::FILE* f = nullptr;
    TempFile() = default;
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    ~TempFile()
    {
        if (f)
            std::fclose(f);
    }
    void seek(std::uint64_t at)
    {
#ifdef _WIN32
        const int rc = _fseeki64(f, static_cast<__int64>(at), SEEK_SET);
#else
        const int rc = fseeko(f, static_cast<off_t>(at), SEEK_SET);
#endif
        if (rc != 0)
            throw Error(ErrorCode::Runtime, "disk I/O error while sorting");
    }
};

/// ORDER BY's collector. With LIMIT it keeps only the rows that can still
/// make the cut (pruning to them whenever it holds twice as many); without,
/// once its rows pass the connection's sort memory it writes them as a
/// sorted run to a temporary file, and emit() merges the runs. Ties keep
/// arrival order throughout, so the output is that of one stable sort.
class SortCollector final : public RowSink
{
public:
    SortCollector(SelectPlan& sp, Ctx& c, std::int64_t keep) : sp_(sp), rows_(sp.sorted), keep_(keep)
    {
        rows_.reset(sp.rowWidth);
        const ConnectionState* conn = c.session ? c.session->conn : nullptr;
        if (conn) {
            spill_ = conn->tempStore.load(std::memory_order_relaxed) != 2;
            limit_ = conn->sortMemory.load(std::memory_order_relaxed);
        }
        if (keep_ >= 0)
            pruneAt_ = std::max<std::size_t>(std::size_t(keep_) * 2, 1024);
    }

    const std::vector<std::size_t>* rejectKeys() const override { return keep_ > 0 ? keys_ : nullptr; }
    bool rejects(const Value* v) const override { return cannotPlace(v); }
    const Value* cutoff(std::uint64_t& version) const override
    {
        version = cutoffVersion_;
        return pruned_ ? rows_.row(std::size_t(keep_) - 1) : nullptr;
    }
    void keys(const std::vector<std::size_t>* k) { keys_ = k; }

    bool row(Ctx&, const Value* v, std::size_t n) override
    {
        if (cannotPlace(v))
            return true;
        Value* out = rows_.append();
        rows_.copyInto(out, v, n);
        added(out);
        return true;
    }
    bool take(Ctx&, Value* v, std::size_t n) override
    {
        if (cannotPlace(v))
            return true;
        Value* out = rows_.append();
        rows_.copyInto(out, v, n);
        added(out);
        return true;
    }

    /// Hands rows [offset, want) of the sorted whole to `sink`; `want` < 0
    /// means all of them.
    void emit(Ctx& c, RowSink& sink, std::size_t offset, std::int64_t limit, std::size_t columns)
    {
        const std::uint64_t total = spilled_ + rows_.size();
        const std::uint64_t want = limit < 0 ? total : std::min<std::uint64_t>(total, std::uint64_t(limit) + offset);
        if (runs_.empty()) {
            sortRows(sp_, std::size_t(want));
            for (std::size_t i = offset; i < want; ++i) {
                if (!sink.take(c, rows_.row(sp_.orderIndex[i]), columns))
                    break;
            }
            return;
        }
        sortRows(sp_, rows_.size());
        merge(c, sink, offset, want, columns);
    }

private:
    static std::size_t bytesOf(const Value* row, std::size_t width) noexcept
    {
        std::size_t b = width * sizeof(Value);
        for (std::size_t i = 0; i < width; ++i) {
            if (row[i].type() == Type::Text)
                b += row[i].text().size();
            else if (row[i].type() == Type::Blob)
                b += row[i].blob().size();
        }
        return b;
    }

    /// With LIMIT, once pruned: a row no better than the worst one kept
    /// (a tie loses to the earlier arrival) can never make the cut.
    bool cannotPlace(const Value* v) const
    {
        return pruned_ && compareSortRows(sp_, v, rows_.row(std::size_t(keep_) - 1)) >= 0;
    }

    void added(const Value* row)
    {
        bytes_ += bytesOf(row, rows_.width());
        if (keep_ >= 0) {
            // Rows past the cut are dropped when there are twice as many as can matter, or when the memory limit
            // is passed and the drop would free a worthwhile share of it (at least doubling since the last prune,
            // so a retained set that is itself over the limit is not re-sorted on every row).
            if (rows_.size() >= pruneAt_ ||
                (bytes_ > limit_ && rows_.size() > std::size_t(keep_) && bytes_ >= 2 * prunedBytes_))
                prune();
            // What the cut needs does not fit either: it goes to disk as a sorted run, like an unlimited sort, and
            // emit() merges the runs under the same limit and offset.
            if (spill_ && bytes_ > limit_ && rows_.size() > 1)
                writeRun();
            return;
        }
        if (spill_ && bytes_ > limit_ && rows_.size() > 1)
            writeRun();
    }

    /// Keeps the `keep_` best rows, in order.
    void prune()
    {
        sortRows(sp_, std::size_t(keep_));
        const std::size_t width = rows_.width();
        scratch_.reset(width);
        for (std::size_t i = 0; i < std::size_t(keep_); ++i)
            scratch_.appendRow(rows_.row(sp_.orderIndex[i]), false);
        rows_.swap(scratch_);
        scratch_.reset(width);
        // Rows 0..keep_-1 are now the best so far, in order.
        pruned_ = rows_.size() == std::size_t(keep_) && keep_ > 0;
        ++cutoffVersion_;
        bytes_ = 0;
        for (std::size_t i = 0; i < rows_.size(); ++i)
            bytes_ += bytesOf(rows_.row(i), width);
        prunedBytes_ = bytes_;
    }

    /// Sorts what is in memory and appends it to the file as one run.
    void writeRun()
    {
        if (!file_.f) {
            file_.f = std::tmpfile();
            if (!file_.f)
                throw Error(ErrorCode::Runtime, "unable to open a temporary file for sorting");
        }
        sortRows(sp_, rows_.size());
        const std::size_t width = rows_.width();
        Run run;
        run.begin = fileEnd_;
        run.rows = rows_.size();
        file_.seek(fileEnd_);
        std::string record;
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            const Value* row = rows_.row(sp_.orderIndex[i]);
            body_.clear();
            for (std::size_t k = 0; k < width; ++k) {
                body_.push_back(char(row[k].subtype()));
                putValue(body_, row[k]);
            }
            record.clear();
            putVarint(record, body_.size());
            record += body_;
            if (std::fwrite(record.data(), 1, record.size(), file_.f) != record.size())
                throw Error(ErrorCode::Runtime, "disk I/O error while sorting (is the temp directory full?)");
            fileEnd_ += record.size();
        }
        run.end = fileEnd_;
        runs_.push_back(run);
        spilled_ += rows_.size();
        rows_.reset(width);
        bytes_ = 0;
        prunedBytes_ = 0;
        pruned_ = false;  // the rows the cut was measured against are on disk now
        ++cutoffVersion_;
    }

    struct Run
    {
        std::uint64_t begin = 0, end = 0;
        std::size_t rows = 0;
    };

    /// Reads a run back row by row through a buffer of its own.
    struct Reader
    {
        std::uint64_t pos = 0, end = 0;
        std::string buf;
        std::size_t at = 0;
        std::vector<Value> row;
        bool done = false;
    };

    bool fill(Reader& r, std::size_t need)
    {
        if (r.buf.size() - r.at >= need)
            return true;
        r.buf.erase(0, r.at);
        r.at = 0;
        const std::uint64_t left = r.end - r.pos;
        if (left == 0)
            return r.buf.size() >= need;
        const std::size_t chunk = std::size_t(std::min<std::uint64_t>(left, std::max<std::size_t>(need, 64u << 10)));
        const std::size_t have = r.buf.size();
        r.buf.resize(have + chunk);
        file_.seek(r.pos);
        if (std::fread(&r.buf[have], 1, chunk, file_.f) != chunk)
            throw Error(ErrorCode::Runtime, "disk I/O error while sorting");
        r.pos += chunk;
        return r.buf.size() >= need;
    }

    void advance(Reader& r, std::size_t width)
    {
        if (r.at == r.buf.size() && r.pos == r.end) {
            r.done = true;
            return;
        }
        fill(r, 10);
        std::string_view head(r.buf.data() + r.at, r.buf.size() - r.at);
        const std::size_t before = head.size();
        const std::uint64_t len = getVarint(head);
        const std::size_t prefix = before - head.size();
        if (!fill(r, prefix + std::size_t(len)))
            throw Error(ErrorCode::Internal, "truncated sort run");
        std::string_view body(r.buf.data() + r.at + prefix, std::size_t(len));
        r.row.resize(width);
        for (std::size_t k = 0; k < width; ++k) {
            const std::uint8_t sub = std::uint8_t(body.front());
            body.remove_prefix(1);
            getValueInto(body, r.row[k]);
            r.row[k].setSubtype(sub);
        }
        r.at += prefix + std::size_t(len);
    }

    void merge(Ctx& c, RowSink& sink, std::uint64_t offset, std::uint64_t want, std::size_t columns)
    {
        const std::size_t width = rows_.width();
        // Sources: the runs in the order they were written, then the rows
        // still in memory -- the order rows arrived in, for ties.
        std::vector<Reader> readers(runs_.size());
        for (std::size_t i = 0; i < runs_.size(); ++i) {
            readers[i].pos = runs_[i].begin;
            readers[i].end = runs_[i].end;
            advance(readers[i], width);
        }
        const std::size_t memory = runs_.size();
        std::size_t memAt = 0;
        auto current = [&](std::size_t s) -> Value* {
            return s == memory ? rows_.row(sp_.orderIndex[memAt]) : readers[s].row.data();
        };
        auto exhausted = [&](std::size_t s) {
            return s == memory ? memAt >= rows_.size() : readers[s].done;
        };
        auto later = [&](std::size_t a, std::size_t b) {
            const int r = compareSortRows(sp_, current(a), current(b));
            return r != 0 ? r > 0 : a > b;
        };
        std::vector<std::size_t> heap;
        for (std::size_t s = 0; s <= memory; ++s) {
            if (!exhausted(s))
                heap.push_back(s);
        }
        std::make_heap(heap.begin(), heap.end(), later);
        for (std::uint64_t n = 0; n < want && !heap.empty(); ++n) {
            std::pop_heap(heap.begin(), heap.end(), later);
            const std::size_t s = heap.back();
            if (n >= offset && !sink.take(c, current(s), columns))
                return;
            if (s == memory)
                ++memAt;
            else
                advance(readers[s], width);
            if (exhausted(s))
                heap.pop_back();
            else
                std::push_heap(heap.begin(), heap.end(), later);
        }
    }

    SelectPlan& sp_;
    RowStore& rows_;
    RowStore scratch_;
    std::int64_t keep_;
    const std::vector<std::size_t>* keys_ = nullptr;
    std::size_t pruneAt_ = 0;
    bool pruned_ = false;
    std::uint64_t cutoffVersion_ = 0;  // counts the changes of the row a new one must beat
    bool spill_ = false;
    std::uint64_t limit_ = 64ull << 20;
    std::uint64_t bytes_ = 0;
    std::uint64_t prunedBytes_ = 0;  // what the last prune left in memory
    std::uint64_t spilled_ = 0;
    TempFile file_;
    std::uint64_t fileEnd_ = 0;
    std::vector<Run> runs_;
    std::string body_;
};

}  // namespace

namespace {

void runRows(SelectPlan& sp, Ctx& c, RowSink& sink);

}  // namespace

void runSelect(SelectPlan& sp, Ctx& c, RowSink& sink)
{
    if (!sp.forJson) {
        runRows(sp, c, sink);
        return;
    }
    const std::size_t retain = scratchRetain(c);
    static thread_local std::string tlsJsonBuf;
    static thread_local bool jsonBufBusy = false;
    std::string localJsonBuf;
    const bool useTls = !jsonBufBusy;
    if (useTls)
        jsonBufBusy = true;
    struct JsonBufGuard
    {
        bool& flag;
        bool owned;
        ~JsonBufGuard()
        {
            if (owned)
                flag = false;
        }
    } bufGuard{jsonBufBusy, useTls};
    std::string& jsonBuf = useTls ? tlsJsonBuf : localJsonBuf;
    streamForJson(
        *sp.forJson, sp.jsonPaths, sp.innerColumns, retain,
        [&](RowSink& out) { runRows(sp, c, out); },
        jsonBuf);
    Value doc;
    doc.setText(jsonBuf);
    doc.setSubtype(kJsonSubtype);
    if (useTls && jsonBuf.capacity() > retain)
        std::string().swap(jsonBuf);
    sink.take(c, &doc, 1);
}

namespace {

void runRows(SelectPlan& sp, Ctx& c, RowSink& sink)
{
    const std::size_t columns = sp.forJson ? sp.innerColumns : sp.columns;
    const std::int64_t limit = evalLimit(sp.limit, c, "LIMIT");
    const std::int64_t offset = evalLimit(sp.offset, c, "OFFSET");
    if (limit == 0)
        return;
    const bool compound = sp.cores.size() > 1;

    if (!compound && !sp.distinctOn.empty()) {
        // DISTINCT ON: whole rows (the key may be hidden) in key order, then the first of each key, then
        // OFFSET and LIMIT, then the visible columns.
        TrimSink trim(sink, columns);
        LimitSink lim(trim, limit, offset);
        DistinctOnSink first(lim, sp.distinctOn);
        CorePlan& core = sp.cores[0];
        if (sp.order.empty()) {
            // The source walks in key order: nothing to sort.
            runCore(core, c, first);
            return;
        }
        SortCollector collect(sp, c, -1);
        if (core.sortKeys.size() != sp.order.size()) {
            core.sortKeys.clear();
            for (const SelectPlan::SortKey& k : sp.order)
                core.sortKeys.push_back(k.column);
        }
        core.sortDesc = sp.order[0].desc;
        collect.keys(&core.sortKeys);
        runCore(core, c, collect);
        collect.emit(c, first, 0, -1, sp.rowWidth);
        sp.sorted.releaseAbove(scratchRetain(c) / sizeof(Value));
        releaseSortScratch(sp, scratchRetain(c));
        return;
    }

    if (!compound && sp.order.empty()) {
        TrimSink trim(sink, columns);
        if (limit < 0 && offset == 0) {
            // Nothing hidden to trim: one virtual call per row fewer.
            if (sp.cores[0].outputs.size() <= columns)
                runCore(sp.cores[0], c, sink);
            else
                runCore(sp.cores[0], c, trim);
            return;
        }
        LimitSink lim(trim, limit, offset);
        CorePlan& core = sp.cores[0];
        const bool plain = !core.aggregate && core.windows.empty() && !core.distinct && core.values.empty() &&
                           core.sources.size() == 1 && !core.hasRightJoin;
        core.offsetLeft = plain && offset > 0 ? lim.offsetLeft() : nullptr;
        runCore(core, c, lim);
        core.offsetLeft = nullptr;
        return;
    }

    if (!compound) {
        // ORDER BY over one core: bounded by LIMIT, spilled when large.
        const std::int64_t keep =
            limit < 0 || limit > std::numeric_limits<std::int64_t>::max() - offset ? -1 : limit + offset;
        SortCollector collect(sp, c, keep);
        CorePlan& core = sp.cores[0];
        if (core.sortKeys.size() != sp.order.size()) {
            core.sortKeys.clear();
            for (const SelectPlan::SortKey& k : sp.order)
                core.sortKeys.push_back(k.column);
        }
        core.sortDesc = sp.order[0].desc;
        core.deferToProject = keep > 0 && !core.aggregate && core.windows.empty() && !core.distinct &&
                              core.finalFilters.empty() && !core.hasRightJoin && core.values.empty();
        collect.keys(&core.sortKeys);
        runCore(core, c, collect);
        core.deferToProject = false;
        collect.emit(c, sink, std::size_t(offset), limit, columns);
        sp.sorted.releaseAbove(scratchRetain(c) / sizeof(Value));
        releaseSortScratch(sp, scratchRetain(c));
        return;
    }
    if (compound && sp.order.empty()) {
        bool allUnionAll = true;
        for (const CompoundOp op : sp.ops) {
            if (op != CompoundOp::UnionAll) {
                allUnionAll = false;
                break;
            }
        }
        if (allUnionAll) {
            TrimSink trim(sink, columns);
            if (limit < 0 && offset == 0) {
                for (CorePlan& core : sp.cores) {
                    if (!runCore(core, c, trim))
                        break;
                }
            } else {
                LimitSink lim(trim, limit, offset);
                for (CorePlan& core : sp.cores) {
                    if (!runCore(core, c, lim))
                        break;
                }
            }
            return;
        }
    }
    RowStore& rows = sp.sorted;
    rows.reset(columns);
    {
        // Left to right: UNION ALL appends; the others work on flat keyed sets.
        std::vector<Collation> coll = sp.collation;
        CollectSink collect(rows);
        runCore(sp.cores[0], c, collect);
        RowStore right, merged, next;
        FlatKeySet leftSet, rightSet;
        std::vector<std::uint32_t> ord;
        std::string key;
        for (std::size_t i = 0; i < sp.ops.size(); ++i) {
            const CompoundOp op = sp.ops[i];
            right.reset(columns);
            CollectSink rs(right);
            runCore(sp.cores[i + 1], c, rs);
            if (op == CompoundOp::UnionAll) {
                for (std::size_t r = 0; r < right.size(); ++r)
                    rows.appendRow(right.row(r));
                continue;
            }
            leftSet.clear();
            rightSet.clear();
            merged.reset(columns);
            for (std::size_t r = 0; r < rows.size(); ++r) {
                key.clear();
                appendRowKey(key, rows.row(r), columns, &coll);
                bool fresh = false;
                leftSet.insert(key, fresh);
                if (fresh)
                    merged.appendRow(rows.row(r));
            }
            for (std::size_t r = 0; r < right.size(); ++r) {
                key.clear();
                appendRowKey(key, right.row(r), columns, &coll);
                if (op == CompoundOp::Union) {
                    bool fresh = false;
                    leftSet.insert(key, fresh);
                    if (fresh)
                        merged.appendRow(right.row(r));
                } else {
                    rightSet.insert(key);
                }
            }
            // Rebuild `rows` in key order, as SQLite's compound results come out.
            ord.resize(leftSet.size());
            for (std::size_t idx = 0; idx < leftSet.size(); ++idx)
                ord[idx] = std::uint32_t(idx);
            std::sort(ord.begin(), ord.end(),
                      [&](std::uint32_t a, std::uint32_t b) { return leftSet.key(a) < leftSet.key(b); });
            next.reset(columns);
            for (const std::uint32_t at : ord) {
                if (op != CompoundOp::Union) {
                    const bool inRight = rightSet.contains(leftSet.key(at));
                    if (op == CompoundOp::Intersect && !inRight)
                        continue;
                    if (op == CompoundOp::Except && inRight)
                        continue;
                }
                next.appendRow(merged.row(at));
            }
            rows.swap(next);
        }
    }

    const std::size_t want =
        limit < 0 || limit > std::numeric_limits<std::int64_t>::max() - offset
            ? rows.size()
            : std::size_t(std::min<std::int64_t>(std::int64_t(rows.size()), limit + offset));
    if (!sp.order.empty()) {
        sortRows(sp, want);
    } else {
        sp.orderIndex.resize(rows.size());
        for (std::size_t i = 0; i < rows.size(); ++i)
            sp.orderIndex[i] = std::uint32_t(i);
    }
    for (std::size_t i = std::size_t(offset); i < want; ++i) {
        if (!sink.take(c, rows.row(sp.orderIndex[i]), columns))
            break;
    }
    rows.releaseAbove(scratchRetain(c) / sizeof(Value));
    releaseSortScratch(sp, scratchRetain(c));
}

}  // namespace

// --------------------------------------------------------- sub-queries ---

namespace {

class FirstRowSink final : public RowSink
{
public:
    explicit FirstRowSink(SubqueryPlan& s) : s_(s) {}
    bool row(Ctx&, const Value* v, std::size_t n) override
    {
        s_.exists = true;
        if (s_.kind == SubqueryPlan::Kind::Scalar) {
            s_.scalar = v[0];
            s_.rows.reset(n);
            s_.rows.appendRow(v);
        }
        return false;
    }

private:
    SubqueryPlan& s_;
};

class KeySink final : public RowSink
{
public:
    explicit KeySink(SubqueryPlan& s) : s_(s) {}
    bool row(Ctx&, const Value* v, std::size_t n) override
    {
        key_.clear();
        for (std::size_t i = 0; i < n; ++i) {
            if (v[i].isNull()) {
                s_.hasNull = true;
                return true;
            }
            if (s_.rowAffinity[i] != Affinity::Blob) {
                Value conv = v[i];
                applyComparisonAffinity(conv, s_.rowAffinity[i]);
                appendKey(key_, conv, s_.keyCollation[i]);
            } else {
                appendKey(key_, v[i], s_.keyCollation[i]);
            }
        }
        s_.keys.insert(key_);
        return true;
    }

private:
    SubqueryPlan& s_;
    std::string key_;
};

void runRecursive(SubqueryPlan& s, Ctx& c)
{
    const std::size_t w = s.width;
    s.rows.reset(w);
    std::int64_t limit = evalLimit(s.limit, c, "LIMIT");
    std::int64_t offset = evalLimit(s.offset, c, "OFFSET");
    FlatKeySet seen;
    std::string key;
    const bool useOrdered = !s.queueOrder.empty();
    const std::uint64_t memCap =
        (c.session && c.session->conn) ? c.session->conn->statementMemory.load(std::memory_order_relaxed) : 0;

    if (!useOrdered) {
        RowStore frontier, nextFrontier;
        frontier.reset(w);
        nextFrontier.reset(w);
        class FifoPush final : public RowSink
        {
        public:
            FifoPush(SubqueryPlan& sub, RowStore& target, FlatKeySet& seenSet, std::string& k, std::size_t width,
                     std::uint64_t cap)
                : sub_(sub), target_(target), seen_(seenSet), key_(k), w_(width), cap_(cap)
            {}
            bool row(Ctx&, const Value* v, std::size_t) override
            {
                if (!sub_.recursiveUnionAll) {
                    key_.clear();
                    appendRowKey(key_, v, w_, nullptr);
                    if (!seen_.insert(key_))
                        return true;
                }
                target_.appendRow(v, false);
                if (cap_ != 0) {
                    const std::uint64_t held =
                        sub_.rows.capacityBytes() + sub_.rows.payloadBytes() +
                        target_.capacityBytes() + target_.payloadBytes() + seen_.memory();
                    if (held > cap_)
                        throw Error(ErrorCode::Runtime, "recursive query exceeded the statement memory limit");
                }
                return true;
            }

        private:
            SubqueryPlan& sub_;
            RowStore& target_;
            FlatKeySet& seen_;
            std::string& key_;
            std::size_t w_;
            std::uint64_t cap_;
        };
        {
            FifoPush seedPush(s, frontier, seen, key, w, memCap);
            runSelect(*s.select, c, seedPush);
        }
        bool done = false;
        while (!frontier.empty() && !done) {
            nextFrontier.reset(w);
            FifoPush recPush(s, nextFrontier, seen, key, w, memCap);
            for (std::size_t r = 0; r < frontier.size(); ++r) {
                if (c.session && c.session->interrupt && c.session->interrupt->load(std::memory_order_relaxed))
                    interrupted();
                const Value* cur = frontier.row(r);
                if (offset > 0) {
                    --offset;
                } else {
                    s.rows.appendRow(cur);
                    if (limit > 0 && std::int64_t(s.rows.size()) >= limit) {
                        done = true;
                        break;
                    }
                }
                s.current = cur;
                runSelect(*s.recursive, c, recPush);
                s.current = nullptr;
            }
            frontier.swap(nextFrontier);
        }
        s.current = nullptr;
        return;
    }

    // Ordered queue (recursive CTE with ORDER BY): rows live in a flat RowStore pool,
    // ordered by row index in a multiset.
    RowStore pool;
    pool.reset(w);
    auto cmp = [&](std::uint32_t ai, std::uint32_t bi) {
        const Value* a = pool.row(ai);
        const Value* b = pool.row(bi);
        for (std::size_t i = 0; i < s.queueOrder.size(); ++i) {
            const int r = compareValues(a[s.queueOrder[i]], b[s.queueOrder[i]]);
            if (r != 0)
                return s.queueDesc[i] ? r > 0 : r < 0;
        }
        return false;
    };
    std::multiset<std::uint32_t, decltype(cmp)> ordered(cmp);
    class OrderedPush final : public RowSink
    {
    public:
        OrderedPush(SubqueryPlan& sub, RowStore& p, decltype(ordered)& ord, FlatKeySet& seenSet, std::string& k,
                    std::size_t width, std::uint64_t cap)
            : sub_(sub), pool_(p), ordered_(ord), seen_(seenSet), key_(k), w_(width), cap_(cap)
        {}
        bool row(Ctx&, const Value* v, std::size_t) override
        {
            if (!sub_.recursiveUnionAll) {
                key_.clear();
                appendRowKey(key_, v, w_, nullptr);
                if (!seen_.insert(key_))
                    return true;
            }
            const std::uint32_t idx = std::uint32_t(pool_.size());
            pool_.appendRow(v, false);
            ordered_.insert(idx);
            if (cap_ != 0) {
                const std::uint64_t held =
                    sub_.rows.capacityBytes() + sub_.rows.payloadBytes() +
                    pool_.capacityBytes() + pool_.payloadBytes() + seen_.memory();
                if (held > cap_)
                    throw Error(ErrorCode::Runtime, "recursive query exceeded the statement memory limit");
            }
            return true;
        }

    private:
        SubqueryPlan& sub_;
        RowStore& pool_;
        decltype(ordered)& ordered_;
        FlatKeySet& seen_;
        std::string& key_;
        std::size_t w_;
        std::uint64_t cap_;
    } push(s, pool, ordered, seen, key, w, memCap);
    runSelect(*s.select, c, push);
    std::vector<Value> current(w);
    while (!ordered.empty()) {
        if (c.session && c.session->interrupt && c.session->interrupt->load(std::memory_order_relaxed))
            interrupted();
        const std::uint32_t idx = *ordered.begin();
        ordered.erase(ordered.begin());
        const Value* row = pool.row(idx);
        for (std::size_t i = 0; i < w; ++i)
            current[i] = row[i];
        if (offset > 0) {
            --offset;
        } else {
            s.rows.appendRow(current.data());
            if (limit > 0 && std::int64_t(s.rows.size()) >= limit)
                break;
        }
        s.current = current.data();
        runSelect(*s.recursive, c, push);
        s.current = nullptr;
    }
    s.current = nullptr;
}

}  // namespace

void runSubquery(SubqueryPlan& s, Ctx& c)
{
    if (!s.correlated && s.cachedRun == c.run && c.run != 0)
        return;
    s.cachedRun = c.run;
    switch (s.kind) {
        case SubqueryPlan::Kind::Scalar:
        case SubqueryPlan::Kind::Exists: {
            s.exists = false;
            s.scalar.setNull();
            s.rows.reset(s.width);
            FirstRowSink sink(s);
            runSelect(*s.select, c, sink);
            return;
        }
        case SubqueryPlan::Kind::In: {
            s.keys.releaseAbove(scratchRetain(c));
            s.keys.clear();
            s.hasNull = false;
            KeySink sink(s);
            runSelect(*s.select, c, sink);
            return;
        }
        case SubqueryPlan::Kind::Rows: {
            ++s.version;
            if (s.generator) {
                s.rows.reset(s.width);
                s.generator(c, s.rows);
                return;
            }
            if (s.recursive) {
                runRecursive(s, c);
                return;
            }
            s.rows.reset(s.width);
            CollectSink sink(s.rows);
            runSelect(*s.select, c, sink);
            return;
        }
    }
}

}  // namespace sql::internal

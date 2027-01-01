// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Collations of the caller's (Database::createCollation, sqlite3_create_collation).
//
// The engine sorts, groups and joins on keys that compare as bytes, and a caller's collation is only a comparison.
// Each thread keeps a statement-scoped map of seen texts to order-preserving byte labels, charged to StatementMemory
// and cleared when the outermost statement ends — avoiding unbounded process-global retention and global atomic
// contention on every comparison.
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "internal/flat_hash.hpp"
#include "internal/types.hpp"
#include "internal/util.hpp"
#include "sql/error.hpp"

namespace sql::internal {

namespace {

constexpr std::size_t kSlots = 252;  // Collation values 3..254
constexpr std::uint64_t kRunStep = std::uint64_t(1) << 32;

std::uint64_t digit(const std::string& label, std::size_t i) noexcept
{
    std::uint64_t d = 0;
    for (std::size_t k = 0; k < 8; ++k)
        d = d << 8 | static_cast<unsigned char>(label[i * 8 + k]);
    return d;
}

void appendDigit(std::string& label, std::uint64_t d)
{
    for (int shift = 56; shift >= 0; shift -= 8)
        label.push_back(char(d >> shift));
}

/// A label above lo and below hi (lo null: no lower bound; hi null: no upper bound).
std::string between(const std::string* lo, const std::string* hi, int run)
{
    std::string out;
    bool lower = lo != nullptr, upper = hi != nullptr;
    for (std::size_t i = 0;; ++i) {
        const std::uint64_t a = lower && i * 8 < lo->size() ? digit(*lo, i) : 0;
        const bool bounded = upper && i * 8 < hi->size();
        const std::uint64_t b = bounded ? digit(*hi, i) : ~std::uint64_t(0);
        const std::uint64_t room = b - a;
        if (room > 1) {
            std::uint64_t step = room / 2;
            if (run != 0 && step > kRunStep)
                step = kRunStep;
            appendDigit(out, run < 0 && bounded ? b - step : a + step);
            return out;
        }
        appendDigit(out, a);
        if (a < b)
            upper = false;
    }
}

int safeCompare(const CollationFn& fn, std::string_view a, std::string_view b) noexcept
{
    try {
        const int r = fn(a, b);
        return r < 0 ? -1 : (r > 0 ? 1 : 0);
    } catch (...) {
        return 0;
    }
}

struct Registry
{
    std::mutex mtx;
    std::array<std::string, kSlots> names;
    std::atomic<std::size_t> used{0};
    std::array<std::shared_ptr<const CollationFn>, kSlots> live{};
};

Registry& registry()
{
    static Registry* r = new Registry;  // never destroyed: statements may compare while the process ends
    return *r;
}

std::shared_ptr<const CollationFn> fnOf(Collation c) noexcept
{
    const std::size_t slot = std::size_t(c) - 3;
    return slot < kSlots ? std::atomic_load_explicit(&registry().live[slot], std::memory_order_acquire) : nullptr;
}

struct LocalLabels
{
    struct Less
    {
        using is_transparent = void;
        const CollationFn* fn;
        bool operator()(std::string_view a, std::string_view b) const noexcept
        {
            return safeCompare(*fn, a, b) < 0;
        }
    };
    struct Bucket
    {
        std::shared_ptr<const CollationFn> fn;
        std::map<std::string, std::string, Less> labels;
        std::string last;
        explicit Bucket(std::shared_ptr<const CollationFn> f)
            : fn(std::move(f)), labels(Less{fn.get()})
        {}
    };
    std::array<std::unique_ptr<Bucket>, kSlots> buckets{};

    void key(Collation c, const std::shared_ptr<const CollationFn>& fn, std::string_view s, std::string& out)
    {
        const std::size_t slot = std::size_t(c) - 3;
        if (!buckets[slot] || buckets[slot]->fn.get() != fn.get())
            buckets[slot] = std::make_unique<Bucket>(fn);
        Bucket& b = *buckets[slot];
        auto at = b.labels.lower_bound(s);
        if (at != b.labels.end() && !b.labels.key_comp()(s, at->first)) {
            out = at->second;
            return;
        }
        const std::string* above = at == b.labels.end() ? nullptr : &at->second;
        const std::string* below = at == b.labels.begin() ? nullptr : &std::prev(at)->second;
        const int run = below && *below == b.last ? 1 : above && *above == b.last ? -1 : 0;
        std::string label = between(below, above, run);
        chargeStatement(s.size() + label.size() + 64);
        b.last = label;
        out = label;
        b.labels.emplace_hint(at, std::string(s), std::move(label));
    }

    void clear() noexcept
    {
        for (auto& b : buckets)
            b.reset();
    }
};

thread_local LocalLabels t_labels;
thread_local int schemaLoads = 0;

}  // namespace

void clearStatementCollationLabels() noexcept
{
    t_labels.clear();
}

void registerCollation(std::string_view name, CollationFn fn)
{
    if (name.empty() || !fn)
        throw Error(ErrorCode::InvalidArgument, "a collation needs a name and a comparison");
    if (equalsNoCase(name, "BINARY") || equalsNoCase(name, "NOCASE") || equalsNoCase(name, "RTRIM"))
        throw Error(ErrorCode::InvalidArgument, "cannot replace the built-in collation " + std::string(name));
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    const std::size_t used = r.used.load(std::memory_order_relaxed);
    std::size_t slot = 0;
    while (slot < used && !equalsNoCase(r.names[slot], name))
        ++slot;
    if (slot == used) {
        // Reuse an unregistered slot if no schema load is referencing it by number.
        std::size_t deadSlot = used;
        if (used == kSlots && schemaLoads == 0) {
            for (std::size_t i = 0; i < used; ++i) {
                if (!std::atomic_load_explicit(&r.live[i], std::memory_order_relaxed)) {
                    deadSlot = i;
                    break;
                }
            }
        }
        if (deadSlot < used) {
            slot = deadSlot;
            r.names[slot] = std::string(name);
        } else {
            if (used == kSlots)
                throw Error(ErrorCode::Unsupported, "too many collations: a process can register 252 names");
            r.names[slot] = std::string(name);
            r.used.store(used + 1, std::memory_order_release);
        }
    }
    auto fresh = std::make_shared<const CollationFn>(std::move(fn));
    std::atomic_store_explicit(&r.live[slot], std::move(fresh), std::memory_order_release);
}

bool unregisterCollation(std::string_view name) noexcept
{
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    const std::size_t used = r.used.load(std::memory_order_relaxed);
    for (std::size_t slot = 0; slot < used; ++slot) {
        if (equalsNoCase(r.names[slot], name)) {
            const auto old = std::atomic_exchange_explicit(
                &r.live[slot], std::shared_ptr<const CollationFn>{}, std::memory_order_release);
            return old != nullptr;
        }
    }
    return false;
}

SchemaLoad::SchemaLoad() noexcept
{
    ++schemaLoads;
}

SchemaLoad::~SchemaLoad()
{
    --schemaLoads;
}

std::optional<Collation> customCollationOfName(std::string_view name)
{
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    const std::size_t used = r.used.load(std::memory_order_relaxed);
    for (std::size_t slot = 0; slot < used; ++slot) {
        if (equalsNoCase(r.names[slot], name)) {
            if (std::atomic_load_explicit(&r.live[slot], std::memory_order_relaxed) || schemaLoads > 0)
                return Collation(slot + 3);
            return std::nullopt;
        }
    }
    if (schemaLoads == 0 || used == kSlots || name.empty())
        return std::nullopt;
    r.names[used] = std::string(name);
    r.used.store(used + 1, std::memory_order_release);
    return Collation(used + 3);
}

bool collationLive(Collation c) noexcept
{
    const std::size_t slot = std::size_t(c) - 3;
    return slot >= kSlots ||
           std::atomic_load_explicit(&registry().live[slot], std::memory_order_acquire) != nullptr;
}

const char* customCollationName(Collation c) noexcept
{
    const std::size_t slot = std::size_t(c) - 3;
    Registry& r = registry();
    return slot < r.used.load(std::memory_order_acquire) ? r.names[slot].c_str() : "BINARY";
}

std::vector<std::string> customCollationNames()
{
    Registry& r = registry();
    const std::size_t used = r.used.load(std::memory_order_acquire);
    std::vector<std::string> out;
    for (std::size_t slot = 0; slot < used; ++slot) {
        if (std::atomic_load_explicit(&r.live[slot], std::memory_order_acquire))
            out.push_back(r.names[slot]);
    }
    return out;
}

int customCompare(std::string_view a, std::string_view b, Collation c) noexcept
{
    if (const auto fn = fnOf(c))
        return safeCompare(*fn, a, b);
    const int r = a.compare(b);
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
}

void customKey(std::string& out, std::string_view s, Collation c)
{
    if (const auto fn = fnOf(c))
        t_labels.key(c, fn, s, out);
    else
        out.assign(s.data(), s.size());
}

}  // namespace sql::internal

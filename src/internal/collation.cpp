// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Collations of the caller's (Database::createCollation, sqlite3_create_collation).
//
// The engine sorts, groups and joins on keys that compare as bytes, and a caller's collation is only a comparison.
// So each collation keeps the texts it has seen in its own order, and gives each of them a label: a byte string
// whose order among the labels is the order of the texts. A label never changes, and a new one always fits
// between its neighbors, so the keys made earlier stay right. Texts that compare equal share a label.
//
// The labels live as long as the registration and are not stored: a custom collation cannot order an index or a key
// (schema.cpp refuses that, or keeps such an index in byte order).
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#include "sql/error.hpp"

#include "internal/types.hpp"
#include "internal/util.hpp"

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

/// A label above lo and below hi (lo null: no lower bound; hi null: no upper bound). A label is a row of 8-byte
/// numbers, most significant byte first, so labels order as their bytes do. The new label takes the middle of the
/// gap. In a run of texts that arrive in ascending (run > 0) or descending (run < 0) order it stays near the
/// neighbor it follows, so that a long run does not halve the gap at each text.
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
            upper = false;  // below hi from here on, whatever follows
    }
}

struct Custom
{
    explicit Custom(CollationFn f) : fn(std::move(f)), labels(Less{this}) {}

    int compare(std::string_view a, std::string_view b) const noexcept
    {
        try {
            const int r = fn(a, b);
            return r < 0 ? -1 : (r > 0 ? 1 : 0);
        } catch (...) {
            return 0;  // a comparison has no way to fail
        }
    }

    struct Less
    {
        using is_transparent = void;
        const Custom* owner;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return owner->compare(a, b) < 0; }
    };

    /// The label of s, made on its first use.
    void key(std::string_view s, std::string& out)
    {
        std::lock_guard<std::mutex> lock(mtx);
        auto at = labels.lower_bound(s);
        if (at != labels.end() && !labels.key_comp()(s, at->first)) {
            out = at->second;
            return;
        }
        const std::string* above = at == labels.end() ? nullptr : &at->second;
        const std::string* below = at == labels.begin() ? nullptr : &std::prev(at)->second;
        const int run = below && *below == last ? 1 : above && *above == last ? -1 : 0;
        std::string label = between(below, above, run);
        last = label;
        out = label;
        labels.emplace_hint(at, std::string(s), std::move(label));
    }

    CollationFn fn;
    std::mutex mtx;
    std::map<std::string, std::string, Less> labels;
    std::string last;  ///< the label made last: tells a run of ordered texts
};

struct Registry
{
    /// Calls inside a comparison now. A replaced collation is freed when this is seen at zero after it was unlinked.
    std::atomic<int> users{0};
    std::vector<Custom*> retired;
    std::mutex mtx;                         ///< for the writers; readers load the pointers
    std::array<std::string, kSlots> names;  ///< a slot keeps its name for good: schemas and plans hold its number
    std::atomic<std::size_t> used{0};
    std::array<std::atomic<Custom*>, kSlots> live{};
};

Registry& registry()
{
    static Registry* r = new Registry;  // never destroyed: statements may compare while the process ends
    return *r;
}

struct Use
{
    Use() { registry().users.fetch_add(1); }
    ~Use() { registry().users.fetch_sub(1); }
};

/// Call with a Use alive.
Custom* customOf(Collation c) noexcept
{
    const std::size_t slot = std::size_t(c) - 3;
    return slot < kSlots ? registry().live[slot].load() : nullptr;
}

/// Takes `old` out of use. Call with the registry locked, after the slot stopped pointing at it.
void retire(Registry& r, Custom* old)
{
    if (old)
        r.retired.push_back(old);
    if (r.users.load() != 0)
        return;  // a comparison is running: the next change of the registry frees them
    for (Custom* c : r.retired)
        delete c;
    r.retired.clear();
}

thread_local int schemaLoads = 0;

}  // namespace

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
        if (used == kSlots)
            throw Error(ErrorCode::Unsupported, "too many collations: a process can register 252 names");
        r.names[slot] = std::string(name);
        r.used.store(used + 1, std::memory_order_release);
    }
    retire(r, r.live[slot].exchange(new Custom(std::move(fn))));
}

bool unregisterCollation(std::string_view name) noexcept
{
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mtx);
    const std::size_t used = r.used.load(std::memory_order_relaxed);
    for (std::size_t slot = 0; slot < used; ++slot)
        if (equalsNoCase(r.names[slot], name)) {
            Custom* old = r.live[slot].exchange(nullptr);
            retire(r, old);
            return old != nullptr;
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
    for (std::size_t slot = 0; slot < used; ++slot)
        if (equalsNoCase(r.names[slot], name)) {
            if (r.live[slot].load() || schemaLoads > 0)
                return Collation(slot + 3);
            return std::nullopt;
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
    return slot >= kSlots || registry().live[slot].load() != nullptr;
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
    for (std::size_t slot = 0; slot < used; ++slot)
        if (r.live[slot].load(std::memory_order_acquire))
            out.push_back(r.names[slot]);
    return out;
}

int customCompare(std::string_view a, std::string_view b, Collation c) noexcept
{
    const Use use;
    if (Custom* custom = customOf(c))
        return custom->compare(a, b);
    // Unregistered while a schema or a plan still names it: byte order.
    const int r = a.compare(b);
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
}

void customKey(std::string& out, std::string_view s, Collation c)
{
    const Use use;
    if (Custom* custom = customOf(c))
        custom->key(s, out);
    else
        out.assign(s.data(), s.size());
}

}  // namespace sql::internal

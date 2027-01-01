// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JSON rendering. Two passes over the result: one that counts bytes and one
// that writes them, so the output buffer is grown exactly once and the writer
// can be recycled for the life of the process without fragmenting the heap.
// Nothing here allocates a temporary string -- numbers, datetimes and blobs
// are formatted into stack buffers and appended straight to the output.

#include "sql/json.hpp"

#include "internal/cnumeric.hpp"
#include "internal/exec.hpp"

#include "base/encoding.hpp"
#include "json/escape.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace sql {

namespace {

/// The sink both passes write through. With no string behind it, it counts;
/// with one, it appends. One perfectly predicted branch per call is cheaper
/// than keeping two copies of the emit logic in step.
class Out
{
public:
    Out() = default;
    explicit Out(std::string& s) noexcept : s_(&s) {}

    void put(char c)
    {
        if (s_)
            s_->push_back(c);
        else
            ++n_;
    }
    void put(std::string_view v)
    {
        if (s_)
            s_->append(v);
        else
            n_ += v.size();
    }
    void put(const char* p, std::size_t k)
    {
        if (s_)
            s_->append(p, k);
        else
            n_ += k;
    }

    bool counting() const noexcept { return s_ == nullptr; }
    void skip(std::size_t k) noexcept { n_ += k; }
    std::size_t counted() const noexcept { return n_; }

private:
    std::string* s_ = nullptr;
    std::size_t n_ = 0;
};

void putEscaped(Out& o, std::string_view s)
{
    json::escapeTo(o, s);
}

void putKey(Out& o, std::string_view name)
{
    o.put('"');
    putEscaped(o, name);
    o.put("\":", 2);
}

void putInteger(Out& o, std::int64_t v)
{
    char buf[24];
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    o.put(buf, std::size_t(r.ptr - buf));
}

void putReal(Out& o, double v)
{
    if (!std::isfinite(v)) {  // JSON has no infinity or NaN
        o.put("null", 4);
        return;
    }
    char buf[40];
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    o.put(buf, std::size_t(r.ptr - buf));
#else
    // Without std::to_chars for doubles, find the shortest of the three
    // precisions that still round-trips, the way to_chars would -- in the C
    // locale, so the output is always JSON.
    const int n = internal::formatShortest(buf, sizeof buf, v);
    o.put(buf, std::size_t(n));
#endif
}

void putDatetime(Out& o, Datetime when)
{
    char buf[32];
    const std::size_t n = formatDatetimeIso(when, buf, sizeof buf);
    o.put('"');
    o.put(buf, n);
    o.put('"');
}

void putBase64(Out& o, BlobView bytes)
{
    // Encoded through a stack buffer in 3 KiB slices: no temporary string, one append per slice.
    o.put('"');
    if (!o.counting()) {
        constexpr std::size_t kIn = 3 * 1024;
        char quad[base::base64Size(kIn)];
        for (std::size_t i = 0; i < bytes.size(); i += kIn) {
            const std::size_t n = std::min(kIn, bytes.size() - i);
            o.put(quad, base::base64Encode(bytes.data() + i, n, quad));
        }
    } else {
        o.skip(base::base64Size(bytes.size()));
    }
    o.put('"');
}

void putValue(Out& o, const Value& v)
{
    switch (v.type()) {
        case Type::Null: o.put("null", 4); break;
        case Type::Integer: putInteger(o, v.integer()); break;
        case Type::Real: putReal(o, v.real()); break;
        case Type::Datetime: putDatetime(o, v.datetime()); break;
        case Type::Text:
            // Text that is already JSON (a nested FOR JSON, a json_* result)
            // is embedded, not quoted.
            if (v.subtype() == kJsonSubtype && !v.text().empty()) {
                o.put(v.text().data(), v.text().size());
                break;
            }
            o.put('"');
            putEscaped(o, v.text());
            o.put('"');
            break;
        case Type::Blob: putBase64(o, v.blob()); break;
    }
}

const Value& cell(const Value* values, std::size_t count, int column)
{
    static const Value kNull;
    return std::size_t(column) < count ? values[std::size_t(column)] : kNull;
}

const Value& cell(const Row& row, int column)
{
    const Values& values = row.values();
    return cell(values.begin(), values.size(), column);
}

struct JsonState
{
    JsonOptions options;
    std::string buffer;

    /// One object in the tree the column names describe. `columns` are the
    /// properties that live directly on it; `children` index back into
    /// `nodes`. Node 0 is the row object itself.
    struct Node
    {
        std::string_view name;
        std::vector<int> columns;
        std::vector<int> children;
    };

    // The plan. `paths` owns the text; every string_view below points into it,
    // which is why the plan is rebuilt only when the names actually change.
    std::vector<std::string> paths;
    std::vector<Node> nodes;
    std::size_t nodeCount = 0;
    std::vector<std::string_view> property;  ///< column -> its property name
    bool planned = false;

    void plan(const std::vector<std::string>& names, std::size_t columns);
    void emit(Out& o, const Result& result) const;
    void emitAuto(Out& o, int node, std::size_t begin, std::size_t end, const Result& r) const;
    void emitAutoRows(Out& o, int node, std::size_t begin, std::size_t end,
                      const internal::RowStore& r, std::size_t width) const;
    bool emitPath(Out& o, int node, const Value* values, std::size_t count) const;
    bool emitPath(Out& o, int node, const Row& row) const;
    bool anyContent(int node, const Value* values, std::size_t count) const;
    bool anyContent(int node, const Row& row) const;
};

}  // namespace

// ---------------------------------------------------------------- impl ----

struct JsonWriter::Impl : JsonState
{
};

void JsonState::plan(const std::vector<std::string>& names, std::size_t columns)
{
    const auto nameAt = [&](std::size_t i) {
        return i < names.size() ? std::string_view(names[i]) : std::string_view();
    };

    bool unchanged = planned && paths.size() == columns;
    for (std::size_t i = 0; unchanged && i < columns; ++i)
        unchanged = std::string_view(paths[i]) == nameAt(i);
    if (unchanged)
        return;

    // Copying into the strings already there recycles their buffers rather
    // than freeing and reallocating one per column.
    paths.resize(columns);
    for (std::size_t i = 0; i < columns; ++i)
        paths[i].assign(nameAt(i));

    for (Node& n : nodes) {
        n.columns.clear();
        n.children.clear();
    }
    nodeCount = 0;
    const auto addNode = [&](std::string_view name) {
        if (nodeCount == nodes.size())
            nodes.emplace_back();
        nodes[nodeCount].name = name;
        return int(nodeCount++);
    };
    addNode({});  // the row object

    property.resize(columns);
    for (std::size_t i = 0; i < columns; ++i) {
        std::string_view rest = paths[i];
        int node = 0;
        unsigned depth = 0;
        for (std::size_t dot = rest.find('.'); dot != std::string_view::npos;
             dot = rest.find('.')) {
            // The renderer recurses once per segment.
            if (++depth > 64)
                throw Error(ErrorCode::InvalidArgument, "JSON property path nests deeper than 64");
            const std::string_view segment = rest.substr(0, dot);
            rest.remove_prefix(dot + 1);
            int child = -1;
            for (const int c : nodes[node].children) {
                if (nodes[std::size_t(c)].name == segment) {
                    child = c;
                    break;
                }
            }
            if (child < 0) {
                child = addNode(segment);
                nodes[std::size_t(node)].children.push_back(child);
            }
            node = child;
        }
        property[i] = rest;
        nodes[std::size_t(node)].columns.push_back(int(i));
    }
    planned = true;
}

bool JsonState::anyContent(int node, const Value* values, std::size_t count) const
{
    const Node& n = nodes[std::size_t(node)];
    for (const int c : n.columns) {
        if (!cell(values, count, c).isNull())
            return true;
    }
    for (const int child : n.children) {
        if (anyContent(child, values, count))
            return true;
    }
    return false;
}

bool JsonState::anyContent(int node, const Row& row) const
{
    return anyContent(node, row.values().begin(), row.values().size());
}

bool JsonState::emitPath(Out& o, int node, const Value* values, std::size_t count) const
{
    const bool includeNulls = options.includesNullValues();
    const Node& n = nodes[std::size_t(node)];

    o.put('{');
    bool member = false;
    for (const int c : n.columns) {
        const Value& v = cell(values, count, c);
        if (v.isNull() && !includeNulls)
            continue;
        if (member)
            o.put(',');
        member = true;
        putKey(o, property[std::size_t(c)]);
        putValue(o, v);
    }
    for (const int child : n.children) {
        // A nested object whose every column is NULL is left out entirely,
        // unless nulls were asked for.
        if (!includeNulls && !anyContent(child, values, count))
            continue;
        if (member)
            o.put(',');
        member = true;
        putKey(o, nodes[std::size_t(child)].name);
        emitPath(o, child, values, count);
    }
    o.put('}');
    return member;
}

bool JsonState::emitPath(Out& o, int node, const Row& row) const
{
    return emitPath(o, node, row.values().begin(), row.values().size());
}

void JsonState::emitAutoRows(Out& o, int node, std::size_t begin, std::size_t end,
                                    const internal::RowStore& r, std::size_t width) const
{
    const bool includeNulls = options.includesNullValues();
    const Node& n = nodes[std::size_t(node)];
    const bool collapse = !n.children.empty();
    std::size_t i = begin;
    bool firstElement = true;
    while (i < end) {
        std::size_t run = i + 1;
        while (collapse && run < end) {
            bool same = true;
            for (const int c : n.columns) {
                if (!(cell(r.row(i), width, c) == cell(r.row(run), width, c))) {
                    same = false;
                    break;
                }
            }
            if (!same)
                break;
            ++run;
        }
        if (!firstElement)
            o.put(',');
        firstElement = false;
        o.put('{');
        bool member = false;
        for (const int c : n.columns) {
            const Value& v = cell(r.row(i), width, c);
            if (v.isNull() && !includeNulls)
                continue;
            if (member)
                o.put(',');
            member = true;
            putKey(o, property[std::size_t(c)]);
            putValue(o, v);
        }
        for (const int child : n.children) {
            if (member)
                o.put(',');
            member = true;
            putKey(o, nodes[std::size_t(child)].name);
            o.put('[');
            emitAutoRows(o, child, i, run, r, width);
            o.put(']');
        }
        o.put('}');
        i = run;
    }
}

void JsonState::emitAuto(Out& o, int node, std::size_t begin, std::size_t end,
                                const Result& r) const
{
    const bool includeNulls = options.includesNullValues();
    const Node& n = nodes[std::size_t(node)];

    // Rows in [begin, end) already agree on every enclosing object, so a run
    // of rows that also agrees on this node's own columns is one element with
    // the children gathered underneath it. A node with nothing nested in it
    // has nothing to gather, and there one row stays one object -- two
    // identical rows are two elements, as they are in a plain result set.
    const bool collapse = !n.children.empty();
    std::size_t i = begin;
    bool firstElement = true;
    while (i < end) {
        std::size_t run = i + 1;
        while (collapse && run < end) {
            bool same = true;
            for (const int c : n.columns) {
                if (!(cell(r[i], c) == cell(r[run], c))) {
                    same = false;
                    break;
                }
            }
            if (!same)
                break;
            ++run;
        }

        if (!firstElement)
            o.put(',');
        firstElement = false;

        o.put('{');
        bool member = false;
        for (const int c : n.columns) {
            const Value& v = cell(r[i], c);
            if (v.isNull() && !includeNulls)
                continue;
            if (member)
                o.put(',');
            member = true;
            putKey(o, property[std::size_t(c)]);
            putValue(o, v);
        }
        for (const int child : n.children) {
            if (member)
                o.put(',');
            member = true;
            putKey(o, nodes[std::size_t(child)].name);
            o.put('[');
            emitAuto(o, child, i, run, r);
            o.put(']');
        }
        o.put('}');

        i = run;
    }
}

void JsonState::emit(Out& o, const Result& result) const
{
    const bool root = options.hasRoot();
    const bool wrap = !options.omitsArrayWrapper();

    if (root)
        o.put('{');
    if (root)
        putKey(o, options.rootName());
    if (wrap)
        o.put('[');

    if (options.mode() == JsonMode::Auto) {
        emitAuto(o, 0, 0, result.size(), result);
    } else {
        for (std::size_t i = 0; i < result.size(); ++i) {
            if (i)
                o.put(',');
            emitPath(o, 0, result[i]);
        }
    }

    if (wrap)
        o.put(']');
    if (root)
        o.put('}');
}

// -------------------------------------------------------------- writer ----

JsonWriter::JsonWriter() : impl_(new Impl) {}
JsonWriter::JsonWriter(JsonOptions options) : impl_(new Impl)
{
    impl_->options = std::move(options);
}
JsonWriter::~JsonWriter() = default;
JsonWriter::JsonWriter(JsonWriter&&) noexcept = default;
JsonWriter& JsonWriter::operator=(JsonWriter&&) noexcept = default;

const JsonOptions& JsonWriter::options() const noexcept
{
    return impl_->options;
}

JsonWriter& JsonWriter::options(JsonOptions options)
{
    impl_->options = std::move(options);
    return *this;
}

std::size_t JsonWriter::measure(const Result& result)
{
    return measure(result, result.columns());
}

std::size_t JsonWriter::measure(const Result& result, const std::vector<std::string>& paths)
{
    if (impl_->options.hasRoot() && impl_->options.omitsArrayWrapper())
        throw Error(ErrorCode::InvalidArgument,
                    "a JSON root and WITHOUT_ARRAY_WRAPPER cannot be combined");
    impl_->plan(paths, result.columns().size());
    Out counter;
    impl_->emit(counter, result);
    return counter.counted();
}

void JsonWriter::appendTo(const Result& result, std::string& out)
{
    appendTo(result, result.columns(), out);
}

void JsonWriter::appendTo(const Result& result, const std::vector<std::string>& paths,
                          std::string& out)
{
    // Measuring first is what keeps this to a single reallocation, and to none
    // at all once the buffer has seen a result of this size before.
    const std::size_t needed = measure(result, paths);
    if (out.capacity() < out.size() + needed)
        out.reserve(out.size() + needed);
    Out sink(out);
    impl_->emit(sink, result);
}

std::string_view JsonWriter::write(const Result& result)
{
    return write(result, result.columns());
}

std::string_view JsonWriter::write(const Result& result, const std::vector<std::string>& paths)
{
    impl_->buffer.clear();
    appendTo(result, paths, impl_->buffer);
    return impl_->buffer;
}

std::string_view JsonWriter::text() const noexcept
{
    return impl_->buffer;
}

std::size_t JsonWriter::capacity() const noexcept
{
    return impl_->buffer.capacity();
}

void JsonWriter::compact()
{
    std::string().swap(impl_->buffer);
}

// ------------------------------------------------------------ one-shot ----

void appendJson(const Result& result, std::string& out, const JsonOptions& options)
{
    JsonWriter(options).appendTo(result, out);
}

std::string toJson(const Result& result, const JsonOptions& options)
{
    std::string out;
    appendJson(result, out, options);
    return out;
}

namespace internal {

void streamForJson(const JsonOptions& options, const std::vector<std::string>& paths,
                   std::size_t columns, std::size_t retainBytes,
                   const std::function<void(RowSink&)>& produce, std::string& out)
{
    if (options.hasRoot() && options.omitsArrayWrapper())
        throw Error(ErrorCode::InvalidArgument,
                    "a JSON root and WITHOUT_ARRAY_WRAPPER cannot be combined");
    thread_local JsonState tlsImpl;
    thread_local bool implBusy = false;
    JsonState localImpl;
    const bool useTls = !implBusy;
    if (useTls)
        implBusy = true;
    struct BusyGuard
    {
        bool& flag;
        bool owned;
        ~BusyGuard()
        {
            if (owned)
                flag = false;
        }
    } implGuard{implBusy, useTls};
    JsonState& impl = useTls ? tlsImpl : localImpl;
    impl.options = options;
    impl.plan(paths, columns);
    const bool root = options.hasRoot();
    const bool wrap = !options.omitsArrayWrapper();
    out.clear();
    if (options.mode() == JsonMode::Path || impl.nodes[0].children.empty()) {
        class StreamSink final : public RowSink
        {
        public:
            StreamSink(const JsonState& w, Out& o) : w_(w), o_(o) {}
            bool row(Ctx&, const Value* v, std::size_t n) override
            {
                if (any_)
                    o_.put(',');
                any_ = true;
                w_.emitPath(o_, 0, v, n);
                return true;
            }
        private:
            const JsonState& w_;
            Out& o_;
            bool any_ = false;
        };
        Out sink(out);
        if (root) {
            sink.put('{');
            putKey(sink, options.rootName());
        }
        if (wrap)
            sink.put('[');
        StreamSink ss(impl, sink);
        produce(ss);
        if (wrap)
            sink.put(']');
        if (root)
            sink.put('}');
        return;
    }
    // Nested FOR JSON AUTO: collect into a flat reusable RowStore (no Result/Row/ColumnNames).
    thread_local RowStore tlsStaged;
    thread_local bool stagedBusy = false;
    RowStore localStaged;
    const bool useTlsStaged = !stagedBusy;
    if (useTlsStaged)
        stagedBusy = true;
    BusyGuard stagedGuard{stagedBusy, useTlsStaged};
    RowStore& staged = useTlsStaged ? tlsStaged : localStaged;
    staged.reset(columns);
    class StageSink final : public RowSink
    {
    public:
        explicit StageSink(RowStore& s) : s_(s) {}
        bool row(Ctx&, const Value* v, std::size_t n) override
        {
            Value* dst = s_.append();
            s_.copyInto(dst, v, n);
            return true;
        }
    private:
        RowStore& s_;
    } ss(staged);
    produce(ss);
    Out counter;
    if (root) {
        counter.put('{');
        putKey(counter, options.rootName());
    }
    if (wrap)
        counter.put('[');
    impl.emitAutoRows(counter, 0, 0, staged.size(), staged, columns);
    if (wrap)
        counter.put(']');
    if (root)
        counter.put('}');
    out.reserve(counter.counted());
    Out sink(out);
    if (root) {
        sink.put('{');
        putKey(sink, options.rootName());
    }
    if (wrap)
        sink.put('[');
    impl.emitAutoRows(sink, 0, 0, staged.size(), staged, columns);
    if (wrap)
        sink.put(']');
    if (root)
        sink.put('}');
    staged.releaseAboveBytes(retainBytes);
}

}  // namespace internal

}  // namespace sql

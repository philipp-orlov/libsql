// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Value serialisation. See encoding.hpp for what each form promises.

#include "internal/encoding.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sql::internal {

namespace {

/// Key tags, ordered to match the cross-class order of compareValues. One tag
/// serves integers and reals alike, so that 1 and 1.0 encode identically, as
/// SQLite says they are equal. A descending component is the bitwise
/// complement of its ascending form, so its tag lies in 0xf9..0xfe.
enum : unsigned char
{
    kKeyNull = 0x01,
    kKeyNumber = 0x02,
    kKeyDatetime = 0x04,
    kKeyText = 0x05,
    kKeyBlob = 0x06,
};

[[noreturn]] void corrupt(const char* what)
{
    throw Error(ErrorCode::Internal, std::string("malformed record: ") + what);
}

void appendBigEndian(std::string& out, std::uint64_t v)
{
    char b[8];
    for (int i = 7; i >= 0; --i) {
        b[i] = char(std::uint8_t(v));
        v >>= 8;
    }
    out.append(b, 8);
}

std::uint64_t readBigEndian(std::string_view& in)
{
    if (in.size() < 8)
        corrupt("truncated fixed-width key field");
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v = (v << 8) | std::uint8_t(in[std::size_t(i)]);
    in.remove_prefix(8);
    return v;
}

/// Flipping the sign bit makes two's-complement integers sort as unsigned.
constexpr std::uint64_t kSignBit = 0x8000000000000000ull;

std::uint64_t sortableFromDouble(double d) noexcept
{
    if (d == 0.0)
        d = 0.0;  // -0.0 and +0.0 are the same key
    std::uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof bits);
    // Negatives run backwards in IEEE-754 order, so invert them whole.
    return (bits & kSignBit) ? ~bits : (bits | kSignBit);
}

double doubleFromSortable(std::uint64_t bits) noexcept
{
    bits = (bits & kSignBit) ? (bits & ~kSignBit) : ~bits;
    double d = 0;
    std::memcpy(&d, &bits, sizeof d);
    return d;
}

/// An integer as (d, tail): d the largest double <= i, tail = i - d, which is
/// below 2048 because doubles near 2^63 are 2048 apart. A real is (r, 0).
/// Comparing (d, tail) pairs orders integers and reals together exactly.
void appendNumber(std::string& out, std::int64_t i)
{
    double d = double(i);
    if (compareIntReal(i, d) < 0)
        d = std::nextafter(d, -1e300);
    const std::uint64_t tail = std::uint64_t(i) - std::uint64_t(std::int64_t(d));
    out.push_back(char(kKeyNumber));
    appendBigEndian(out, sortableFromDouble(d));
    out.push_back(char(std::uint8_t(tail >> 8)));
    out.push_back(char(std::uint8_t(tail)));
}

void appendNumber(std::string& out, double r)
{
    out.push_back(char(kKeyNumber));
    appendBigEndian(out, sortableFromDouble(r));
    out.push_back('\0');
    out.push_back('\0');
}

/// 0x00 is the terminator, so a literal zero byte is escaped as 00 ff and the
/// run ends with 00 00. Order survives because ff outranks every 00-prefixed
/// continuation and 00 is below every ordinary byte.
void appendBytes(std::string& out, const char* data, std::size_t size)
{
    std::size_t run = 0;
    for (std::size_t i = 0; i < size; ++i) {
        if (data[i] == '\0') {
            out.append(data + run, i + 1 - run);
            out.push_back('\xff');
            run = i + 1;
        }
    }
    out.append(data + run, size - run);
    out.push_back('\0');
    out.push_back('\0');
}

void appendText(std::string& out, std::string_view s, Collation c)
{
    if (isCustom(c)) {
        thread_local std::string label;
        customKey(label, s, c);
        appendBytes(out, label.data(), label.size());
        return;
    }
    switch (c) {
        case Collation::Binary: appendBytes(out, s.data(), s.size()); return;
        case Collation::RTrim:
            while (!s.empty() && s.back() == ' ')
                s.remove_suffix(1);
            appendBytes(out, s.data(), s.size());
            return;
        case Collation::NoCase: {
            if (kTextIgnoresTrailingSpaces)
                while (!s.empty() && s.back() == ' ')
                    s.remove_suffix(1);
            const std::size_t at = out.size();
            appendBytes(out, s.data(), s.size());
            for (std::size_t i = at; i < out.size(); ++i)
                out[i] = foldAscii(out[i]);
            return;
        }
    }
}

/// Unescapes a terminated run into `out`, which keeps its buffer.
/// A run with no escaped zero (the usual case) read in place: true and
/// `run` set, `in` advanced past the terminator.
bool plainBytes(std::string_view& in, std::string_view& run)
{
    const void* z = std::memchr(in.data(), 0, in.size());
    if (!z)
        corrupt("unterminated key field");
    const std::size_t i = std::size_t(static_cast<const char*>(z) - in.data());
    if (i + 1 >= in.size())
        corrupt("unterminated key field");
    if (in[i + 1] != '\0')
        return false;
    run = in.substr(0, i);
    in.remove_prefix(i + 2);
    return true;
}

void readBytesInto(std::string_view& in, std::string& out)
{
    out.clear();
    std::string_view run;
    if (plainBytes(in, run)) {
        out.assign(run.data(), run.size());
        return;
    }
    for (std::size_t i = 0;; ++i) {
        if (i >= in.size())
            corrupt("unterminated key field");
        if (in[i] != '\0') {
            out.push_back(in[i]);
            continue;
        }
        if (i + 1 >= in.size())
            corrupt("unterminated key field");
        if (in[i + 1] == '\xff') {
            out.push_back('\0');
            ++i;
            continue;
        }
        if (in[i + 1] != '\0')
            corrupt("bad escape in key field");
        in.remove_prefix(i + 2);
        return;
    }
}

/// A thread's decode scratch keeps an ordinary key's worth, not the largest
/// key the thread ever decoded.
void trimScratch(std::string& scratch)
{
    if (scratch.capacity() > (64u << 10))
        std::string().swap(scratch);
}

void skipBytes(std::string_view& in)
{
    for (std::size_t i = 0;; ++i) {
        const std::size_t z = in.find('\0', i);
        if (z == std::string_view::npos || z + 1 >= in.size())
            corrupt("unterminated key field");
        if (in[z + 1] == '\0') {
            in.remove_prefix(z + 2);
            return;
        }
        i = z + 1;
    }
}

std::uint64_t zigzag(std::int64_t v) noexcept
{
    return (std::uint64_t(v) << 1) ^ std::uint64_t(v >> 63);
}

std::int64_t unzigzag(std::uint64_t v) noexcept
{
    return std::int64_t(v >> 1) ^ -std::int64_t(v & 1);
}

/// Length of the encoded ascending component at the front of `in`.
std::size_t componentLength(std::string_view in)
{
    if (in.empty())
        corrupt("empty key");
    std::string_view rest = in.substr(1);
    switch (static_cast<unsigned char>(in[0])) {
        case kKeyNull: return 1;
        case kKeyNumber:
            if (in.size() < 11)
                corrupt("truncated number key");
            return 11;
        case kKeyDatetime:
            if (in.size() < 9)
                corrupt("truncated datetime key");
            return 9;
        case kKeyText:
        case kKeyBlob: skipBytes(rest); return in.size() - rest.size();
        default: corrupt("unknown key tag");
    }
}

/// The same for a descending (complemented) component.
std::size_t descComponentLength(std::string_view in)
{
    if (in.empty())
        corrupt("empty key");
    const unsigned char tag = static_cast<unsigned char>(~static_cast<unsigned char>(in[0]));
    switch (tag) {
        case kKeyNull: return 1;
        case kKeyNumber:
            if (in.size() < 11)
                corrupt("truncated number key");
            return 11;
        case kKeyDatetime:
            if (in.size() < 9)
                corrupt("truncated datetime key");
            return 9;
        case kKeyText:
        case kKeyBlob:
            // Complemented terminator is ff ff; complemented escape is ff 00.
            for (std::size_t i = 1; i + 1 < in.size(); ++i) {
                if (static_cast<unsigned char>(in[i]) == 0xff) {
                    const unsigned char next = static_cast<unsigned char>(in[i + 1]);
                    if (next == 0xff)
                        return i + 2;
                    if (next != 0x00)
                        corrupt("bad escape in key field");
                    ++i;
                }
            }
            corrupt("unterminated key field");
        default: corrupt("unknown key tag");
    }
}

}  // namespace

// ----------------------------------------------------------------- keys ---

void appendKey(std::string& out, const Value& v, Collation c, bool desc)
{
    const std::size_t at = out.size();
    switch (v.type()) {
        case Type::Null: out.push_back(char(kKeyNull)); break;
        case Type::Integer: appendNumber(out, v.integer()); break;
        case Type::Real: appendNumber(out, v.real()); break;
        case Type::Datetime:
            out.push_back(char(kKeyDatetime));
            appendBigEndian(out, std::uint64_t(v.datetime().usec) ^ kSignBit);
            break;
        case Type::Text:
            out.push_back(char(kKeyText));
            appendText(out, v.text(), c);
            break;
        case Type::Blob: {
            out.push_back(char(kKeyBlob));
            const BlobView b = v.blob();
            appendBytes(out, reinterpret_cast<const char*>(b.data()), b.size());
            break;
        }
    }
    if (desc) {
        for (std::size_t i = at; i < out.size(); ++i)
            out[i] = char(~static_cast<unsigned char>(out[i]));
    }
}

std::string encodeKey(const Value& v)
{
    std::string out;
    appendKey(out, v);
    return out;
}

std::string encodeKey(const std::vector<Value>& values)
{
    std::string out;
    for (const Value& v : values)
        appendKey(out, v);
    return out;
}

void appendRowidKey(std::string& out, std::int64_t rowid)
{
    appendBigEndian(out, std::uint64_t(rowid) ^ kSignBit);
}

void throwTruncatedKey()
{
    corrupt("truncated fixed-width key field");
}

void throwMalformed(const char* what)
{
    corrupt(what);
}

void decodeKeyInto(std::string_view& in, Value& out, bool borrow)
{
    if (in.empty())
        corrupt("empty key");
    const auto tag = static_cast<unsigned char>(in[0]);
    if (tag >= 0xf9) {
        // Descending: undo the complement on a copy, then decode that.
        const std::size_t n = descComponentLength(in);
        thread_local std::string flipped;
        flipped.assign(in.data(), n);
        for (char& ch : flipped)
            ch = char(~static_cast<unsigned char>(ch));
        std::string_view view = flipped;
        in.remove_prefix(n);
        decodeKeyInto(view, out);
        trimScratch(flipped);
        return;
    }
    in.remove_prefix(1);
    switch (tag) {
        case kKeyNull: out.setNull(); return;
        case kKeyNumber: {
            const double d = doubleFromSortable(readBigEndian(in));
            if (in.size() < 2)
                corrupt("truncated number key");
            const unsigned tail = (unsigned(std::uint8_t(in[0])) << 8) | std::uint8_t(in[1]);
            in.remove_prefix(2);
            std::int64_t i = 0;
            if (tail != 0)
                out.setInteger(std::int64_t(d) + std::int64_t(tail));
            else if (realIsExactInt(d, i))
                out.setInteger(i);
            else if (d == -9223372036854775808.0)
                out.setInteger(std::numeric_limits<std::int64_t>::min());
            else
                out.setReal(d);
            return;
        }
        case kKeyDatetime:
            out.setDatetime(Datetime{std::int64_t(readBigEndian(in) ^ kSignBit)});
            return;
        case kKeyText: {
            std::string_view run;
            if (plainBytes(in, run)) {
                if (borrow)
                    out.setTextRef(run);
                else
                    out.setText(run);
                return;
            }
            thread_local std::string buffer;
            readBytesInto(in, buffer);
            out.setText(buffer);
            trimScratch(buffer);
            return;
        }
        case kKeyBlob: {
            std::string_view run;
            if (plainBytes(in, run)) {
                if (borrow)
                    out.setBlobRef(run.data(), run.size());
                else
                    out.setBlob(run.data(), run.size());
                return;
            }
            thread_local std::string buffer;
            readBytesInto(in, buffer);
            out.setBlob(buffer.data(), buffer.size());
            trimScratch(buffer);
            return;
        }
        default: corrupt("unknown key tag");
    }
}

Value decodeKey(std::string_view& in)
{
    Value v;
    decodeKeyInto(in, v);
    return v;
}

void skipKeys(std::string_view& in, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        if (in.empty())
            corrupt("empty key");
        const std::size_t n = static_cast<unsigned char>(in[0]) >= 0xf9 ? descComponentLength(in)
                                                                          : componentLength(in);
        in.remove_prefix(n);
    }
}

std::string_view indexEntryStorageKey(std::string_view entryKey, std::size_t indexParts, const bool* partDesc)
{
    for (std::size_t i = 0; i < indexParts; ++i) {
        const std::size_t n = (partDesc && partDesc[i]) ? descComponentLength(entryKey) : componentLength(entryKey);
        entryKey.remove_prefix(n);
    }
    return entryKey;
}

void successorInto(std::string& out, std::string_view prefix)
{
    out.assign(prefix.data(), prefix.size());
    while (!out.empty()) {
        auto& last = reinterpret_cast<unsigned char&>(out.back());
        if (last != 0xff) {
            ++last;
            return;
        }
        out.pop_back();
    }
}

std::string successor(std::string_view prefix)
{
    std::string out;
    successorInto(out, prefix);
    return out;
}

// ----------------------------------------------------------------- rows ---

void putVarint(std::string& out, std::uint64_t v)
{
    while (v >= 0x80) {
        out.push_back(char(std::uint8_t(v) | 0x80));
        v >>= 7;
    }
    out.push_back(char(std::uint8_t(v)));
}

std::uint64_t getVarint(std::string_view& in)
{
    std::uint64_t v = 0;
    for (unsigned shift = 0; shift <= 63; shift += 7) {
        if (in.empty())
            corrupt("truncated varint");
        const auto byte = static_cast<unsigned char>(in.front());
        in.remove_prefix(1);
        v |= std::uint64_t(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0)
            return v;
    }
    corrupt("overlong varint");
}

void putString(std::string& out, std::string_view s)
{
    putVarint(out, s.size());
    out.append(s);
}

std::string getString(std::string_view& in)
{
    const std::uint64_t n = getVarint(in);
    if (n > in.size())
        corrupt("truncated string");
    std::string out(in.substr(0, std::size_t(n)));
    in.remove_prefix(std::size_t(n));
    return out;
}

void putValue(std::string& out, const Value& v)
{
    out.push_back(char(std::uint8_t(v.type())));
    switch (v.type()) {
        case Type::Null: break;
        case Type::Integer: putVarint(out, zigzag(v.integer())); break;
        case Type::Datetime: putVarint(out, zigzag(v.datetime().usec)); break;
        case Type::Real: {
            const double d = v.real();
            char raw[sizeof d];
            std::memcpy(raw, &d, sizeof d);
            out.append(raw, sizeof raw);
            break;
        }
        case Type::Text: putString(out, v.text()); break;
        case Type::Blob: {
            const BlobView b = v.blob();
            putString(out, std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
            break;
        }
    }
}

Value getValue(std::string_view& in)
{
    if (in.empty())
        corrupt("truncated row");
    const auto tag = static_cast<unsigned char>(in.front());
    in.remove_prefix(1);
    switch (Type(tag)) {
        case Type::Null: return Value();
        case Type::Integer: return Value(unzigzag(getVarint(in)));
        case Type::Datetime: return Value(Datetime{unzigzag(getVarint(in))});
        case Type::Real: {
            if (in.size() < sizeof(double))
                corrupt("truncated real");
            double d = 0;
            std::memcpy(&d, in.data(), sizeof d);
            in.remove_prefix(sizeof d);
            return Value(d);
        }
        case Type::Text: return Value(getString(in));
        case Type::Blob: {
            const std::string bytes = getString(in);
            return Value::blob(bytes.data(), bytes.size());
        }
    }
    corrupt("unknown value tag");
}

void getValueInto(std::string_view& in, Value& out)
{
    if (in.empty())
        corrupt("truncated row");
    const auto tag = static_cast<unsigned char>(in.front());
    in.remove_prefix(1);
    switch (Type(tag)) {
        case Type::Null: out.setNull(); return;
        case Type::Integer: out.setInteger(unzigzag(getVarint(in))); return;
        case Type::Datetime: out.setDatetime(Datetime{unzigzag(getVarint(in))}); return;
        case Type::Real: {
            if (in.size() < sizeof(double))
                corrupt("truncated real");
            double d = 0;
            std::memcpy(&d, in.data(), sizeof d);
            in.remove_prefix(sizeof d);
            out.setReal(d);
            return;
        }
        case Type::Text: {
            const std::uint64_t n = getVarint(in);
            if (n > in.size())
                corrupt("truncated string");
            out.setText(in.substr(0, std::size_t(n)));
            in.remove_prefix(std::size_t(n));
            return;
        }
        case Type::Blob: {
            const std::uint64_t n = getVarint(in);
            if (n > in.size())
                corrupt("truncated string");
            out.setBlob(in.data(), std::size_t(n));
            in.remove_prefix(std::size_t(n));
            return;
        }
    }
    corrupt("unknown value tag");
}

// Row records (docs/design.md §6.5):
//
//   varint count, varint header bytes, count varint type codes, payloads
//
// Type codes: 0 NULL; 1-6 INTEGER in 1, 2, 3, 4, 6 or 8 little-endian bytes;
// 7 REAL (8 bytes); 8 and 9 the integers 0 and 1 (no payload); 10 DATETIME
// (8 bytes of microseconds); even N >= 12 a BLOB of (N - 12) / 2 bytes; odd
// N >= 13 TEXT of (N - 13) / 2 bytes. A reader finds column k by walking the
// codes alone, and knowing where the payloads start lets it walk codes and
// payloads together in one pass.

namespace {

using record::kIntWidth;
using record::payloadSize;
using record::readInt;
using record::decodeCell;
using RecordCursor = record::Cursor;

std::uint64_t typeCode(const Value& v) noexcept
{
    switch (v.type()) {
        case Type::Null: return 0;
        case Type::Integer: {
            const std::int64_t i = v.integer();
            if (i == 0)
                return 8;
            if (i == 1)
                return 9;
            if (i >= -128 && i <= 127)
                return 1;
            if (i >= -32768 && i <= 32767)
                return 2;
            if (i >= -8388608 && i <= 8388607)
                return 3;
            if (i >= INT32_MIN && i <= INT32_MAX)
                return 4;
            if (i >= -(std::int64_t(1) << 47) && i < (std::int64_t(1) << 47))
                return 5;
            return 6;
        }
        case Type::Real: return 7;
        case Type::Datetime: return 10;
        case Type::Text: return 13 + 2 * std::uint64_t(v.text().size());
        case Type::Blob: return 12 + 2 * std::uint64_t(v.blob().size());
    }
    return 0;
}

}  // namespace

std::string encodeRow(const std::vector<Value>& values)
{
    std::string out;
    encodeRowInto(out, values.data(), values.size());
    return out;
}

namespace {

std::size_t varintSize(std::uint64_t v) noexcept
{
    std::size_t n = 1;
    while (v >= 0x80) {
        ++n;
        v >>= 7;
    }
    return n;
}

char* writeVarint(char* p, std::uint64_t v) noexcept
{
    while (v >= 0x80) {
        *p++ = char(std::uint8_t(v) | 0x80);
        v >>= 7;
    }
    *p++ = char(std::uint8_t(v));
    return p;
}

/// The bytes putPayload writes for `code`.
std::size_t payloadBytes(std::uint64_t code) noexcept
{
    if (code >= 1 && code <= 6)
        return kIntWidth[code];
    if (code == 7 || code == 10)
        return 8;
    if (code >= 12)
        return std::size_t((code - 12) / 2);
    return 0;
}

char* writeLittle(char* p, std::uint64_t u, std::size_t n) noexcept
{
    for (std::size_t i = 0; i < n; ++i)
        p[i] = char(std::uint8_t(u >> (8 * i)));
    return p + n;
}

}  // namespace

std::size_t varintBytes(std::uint64_t v) noexcept
{
    return varintSize(v);
}

char* putVarintTo(char* p, std::uint64_t v) noexcept
{
    return writeVarint(p, v);
}

std::size_t encodeRowSize(const Value* values, std::size_t count, const std::uint8_t* asNull,
                          std::uint64_t* codes, std::size_t& hdrOut) noexcept
{
    std::size_t hdr = 0, body = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t c = asNull && asNull[i] ? std::uint64_t(0) : typeCode(values[i]);
        codes[i] = c;
        hdr += varintSize(c);
        body += payloadBytes(c);
    }
    hdrOut = hdr;
    return varintSize(count) + varintSize(hdr) + hdr + body;
}

char* encodeRowTo(char* p, const Value* values, std::size_t count,
                  const std::uint64_t* codes, std::size_t hdr) noexcept
{
    p = writeVarint(p, count);
    p = writeVarint(p, hdr);
    for (std::size_t i = 0; i < count; ++i)
        p = writeVarint(p, codes[i]);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t c = codes[i];
        const Value& v = values[i];
        if (c >= 1 && c <= 6) {
            p = writeLittle(p, std::uint64_t(v.integer()), kIntWidth[c]);
        } else if (c == 7) {
            const double d = v.real();
            std::memcpy(p, &d, 8);
            p += 8;
        } else if (c == 10) {
            p = writeLittle(p, std::uint64_t(v.datetime().usec), 8);
        } else if (c >= 13 && (c & 1)) {
            const std::string_view s = v.text();
            if (!s.empty())
                std::memcpy(p, s.data(), s.size());
            p += s.size();
        } else if (c >= 12) {
            const BlobView b = v.blob();
            if (b.size())
                std::memcpy(p, b.data(), b.size());
            p += b.size();
        }
    }
    return p;
}

void encodeRowInto(std::string& out, const Value* values, std::size_t count, const std::uint8_t* asNull)
{
    constexpr std::size_t kOnStack = 32;
    std::uint64_t onStack[kOnStack];
    std::vector<std::uint64_t> onHeap;
    std::uint64_t* codes = onStack;
    if (count > kOnStack) {
        onHeap.resize(count);
        codes = onHeap.data();
    }
    std::size_t hdr = 0;
    const std::size_t bytes = encodeRowSize(values, count, asNull, codes, hdr);
    const std::size_t at = out.size();
    out.resize(at + bytes);
    (void)encodeRowTo(out.data() + at, values, count, codes, hdr);
}

std::size_t decodeRowInto(std::string_view in, Value* out, std::size_t width, bool borrow)
{
    RecordCursor r(in);
    const std::size_t have = std::min(r.count, width);
    for (std::size_t i = 0; i < have; ++i) {
        const char* p;
        std::size_t size;
        const std::uint64_t c = r.next(p, size);
        decodeCell(c, p, size, out[i], borrow);
    }
    for (std::size_t i = have; i < width; ++i)
        out[i].setNull();
    return have;
}

std::size_t decodeRowInto(std::string_view in, Value* out, std::size_t width,
                          const std::uint8_t* used, bool fillMissing, bool borrow)
{
    return decodeRowUsed(in, out, width, used, fillMissing, borrow);
}

std::size_t rowColumnCount(std::string_view in)
{
    return std::size_t(getVarint(in));
}

int storedNumber(std::string_view in, std::size_t i, std::int64_t& n, double& r)
{
    RecordCursor rec(in);
    if (i >= rec.count)
        return -1;
    const char* p;
    std::size_t size;
    for (std::size_t k = 0; k < i; ++k)
        rec.next(p, size);
    const std::uint64_t c = rec.next(p, size);
    switch (c) {
        case 0: return 0;
        case 7: std::memcpy(&r, p, 8); return 2;
        case 8: n = 0; return 1;
        case 9: n = 1; return 1;
        default:
            if (c > 6)
                return -1;
            n = readInt(p, kIntWidth[c]);
            return 1;
    }
}

std::vector<Value> decodeRow(std::string_view in)
{
    RecordCursor r(in);
    std::vector<Value> out(r.count);
    for (std::size_t i = 0; i < r.count; ++i) {
        const char* p;
        std::size_t size;
        const std::uint64_t c = r.next(p, size);
        decodeCell(c, p, size, out[i], false);
    }
    return out;
}

}  // namespace sql::internal

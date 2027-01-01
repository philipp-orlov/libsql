// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Storage classes, the dynamically typed cell, and the conversions between
// them.

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "base/encoding.hpp"
#include "internal/cnumeric.hpp"
#include "internal/util.hpp"
#include "sql/sql.hpp"

namespace sql {

using internal::equalsNoCase;

const char* toString(ErrorCode c) noexcept
{
    switch (c) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::SyntaxError: return "syntax error";
        case ErrorCode::Unsupported: return "unsupported";
        case ErrorCode::InvalidArgument: return "invalid argument";
        case ErrorCode::NoSuchTable: return "no such table";
        case ErrorCode::TableExists: return "table already exists";
        case ErrorCode::NoSuchColumn: return "no such column";
        case ErrorCode::AmbiguousColumn: return "ambiguous column name";
        case ErrorCode::NoSuchIndex: return "no such index";
        case ErrorCode::IndexExists: return "index already exists";
        case ErrorCode::TypeMismatch: return "type mismatch";
        case ErrorCode::ConstraintViolation: return "constraint violation";
        case ErrorCode::BadTransaction: return "transaction is no longer usable";
        case ErrorCode::ReadOnly: return "database is read-only";
        case ErrorCode::Internal: return "internal error";
        case ErrorCode::Runtime: return "runtime error";
        case ErrorCode::Busy: return "database is locked";
        case ErrorCode::Interrupted: return "interrupted";
        case ErrorCode::Connection: return "connection error";
        case ErrorCode::Protocol: return "protocol error";
        case ErrorCode::PermissionDenied: return "permission denied";
    }
    return "unknown error";
}

const char* toString(Type t) noexcept
{
    switch (t) {
        case Type::Null: return "NULL";
        case Type::Integer: return "INTEGER";
        case Type::Real: return "REAL";
        case Type::Datetime: return "DATETIME";
        case Type::Text: return "TEXT";
        case Type::Blob: return "BLOB";
    }
    return "NULL";
}

namespace {

[[noreturn]] void mismatch(const std::string& what)
{
    throw Error(ErrorCode::TypeMismatch, what);
}

/// Days since 1970-01-01 for a proleptic Gregorian date. Hinnant's algorithm.
std::int64_t daysFromCivil(std::int64_t y, unsigned m, unsigned d) noexcept
{
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + std::int64_t(doe) - 719468;
}

void civilFromDays(std::int64_t z, std::int64_t& y, unsigned& m, unsigned& d) noexcept
{
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y = std::int64_t(yoe) + era * 400 + (m <= 2);
}

/// Floor division, which `/` is not for negative numerators.
std::int64_t floorDiv(std::int64_t a, std::int64_t b) noexcept
{
    const std::int64_t q = a / b;
    return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

bool digitsToInt(std::string_view s, std::int64_t& out) noexcept
{
    if (s.empty())
        return false;
    std::int64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

}  // namespace

std::optional<Type> typeFromName(std::string_view name) noexcept
{
    static const struct
    {
        const char* spelling;
        Type type;
    } kNames[] = {
        {"NULL", Type::Null},         {"INT", Type::Integer},     {"INTEGER", Type::Integer},
        {"BIGINT", Type::Integer},    {"SMALLINT", Type::Integer}, {"REAL", Type::Real},
        {"FLOAT", Type::Real},        {"DOUBLE", Type::Real},     {"NUMERIC", Type::Real},
        {"TEXT", Type::Text},         {"VARCHAR", Type::Text},    {"CHAR", Type::Text},
        {"STRING", Type::Text},       {"DATETIME", Type::Datetime},
        {"TIMESTAMP", Type::Datetime}, {"DATE", Type::Datetime},  {"BLOB", Type::Blob},
        {"BINARY", Type::Blob},
    };
    for (const auto& entry : kNames) {
        if (equalsNoCase(name, entry.spelling))
            return entry.type;
    }
    return std::nullopt;
}

// ------------------------------------------------------------ datetime ----

Datetime parseDatetime(std::string_view text)
{
    while (!text.empty() && text.back() == ' ')
        text.remove_suffix(1);
    while (!text.empty() && text.front() == ' ')
        text.remove_prefix(1);
    if (!text.empty() && (text.back() == 'Z' || text.back() == 'z'))
        text.remove_suffix(1);

    std::int64_t year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, micros = 0;
    const bool dated = text.size() >= 10 && text[4] == '-' && text[7] == '-' &&
                       digitsToInt(text.substr(0, 4), year) &&
                       digitsToInt(text.substr(5, 2), month) &&
                       digitsToInt(text.substr(8, 2), day);
    if (!dated)
        mismatch("'" + std::string(text) + "' is not a datetime");

    std::string_view rest = text.substr(10);
    if (!rest.empty()) {
        if (rest[0] != ' ' && rest[0] != 'T' && rest[0] != 't')
            mismatch("'" + std::string(text) + "' is not a datetime");
        rest.remove_prefix(1);
        if (rest.size() < 5 || rest[2] != ':' || !digitsToInt(rest.substr(0, 2), hour) ||
            !digitsToInt(rest.substr(3, 2), minute))
            mismatch("'" + std::string(text) + "' is not a datetime");
        rest.remove_prefix(5);
        if (!rest.empty() && rest[0] == ':') {
            if (rest.size() < 3 || !digitsToInt(rest.substr(1, 2), second))
                mismatch("'" + std::string(text) + "' is not a datetime");
            rest.remove_prefix(3);
        }
        if (!rest.empty() && rest[0] == '.') {
            rest.remove_prefix(1);
            std::string frac(rest.substr(0, 6));
            if (frac.empty() || !digitsToInt(frac, micros))
                mismatch("'" + std::string(text) + "' is not a datetime");
            for (std::size_t i = frac.size(); i < 6; ++i)
                micros *= 10;
            rest.remove_prefix(std::min<std::size_t>(rest.size(), 6));
        }
        if (!rest.empty())
            mismatch("'" + std::string(text) + "' is not a datetime");
    }

    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60)
        mismatch("'" + std::string(text) + "' is not a valid calendar time");

    const std::int64_t days = daysFromCivil(year, unsigned(month), unsigned(day));
    const std::int64_t secs = days * 86400 + hour * 3600 + minute * 60 + second;
    return Datetime{secs * 1000000 + micros};
}

std::string formatDatetime(Datetime when)
{
    const std::int64_t secs = floorDiv(when.usec, 1000000);
    const std::int64_t micros = when.usec - secs * 1000000;
    const std::int64_t days = floorDiv(secs, 86400);
    const std::int64_t rem = secs - days * 86400;

    std::int64_t year = 0;
    unsigned month = 0, day = 0;
    civilFromDays(days, year, month, day);

    char buf[64];
    int n = std::snprintf(buf, sizeof buf, "%04" PRId64 "-%02u-%02u %02" PRId64 ":%02" PRId64
                                           ":%02" PRId64,
                          year, month, day, rem / 3600, (rem / 60) % 60, rem % 60);
    if (micros != 0)
        n += std::snprintf(buf + n, sizeof buf - std::size_t(n), ".%06" PRId64, micros);
    return std::string(buf, std::size_t(n));
}

std::size_t formatDatetimeIso(Datetime when, char* buf, std::size_t size)
{
    if (size < 32)
        throw Error(ErrorCode::InvalidArgument, "formatDatetimeIso needs a 32-byte buffer");

    const std::int64_t secs = floorDiv(when.usec, 1000000);
    const std::int64_t micros = when.usec - secs * 1000000;
    const std::int64_t days = floorDiv(secs, 86400);
    const std::int64_t rem = secs - days * 86400;

    std::int64_t year = 0;
    unsigned month = 0, day = 0;
    civilFromDays(days, year, month, day);

    // Years outside four digits would push the fraction and the 'Z' past the
    // promised 32 bytes, so they saturate rather than overflow the buffer.
    year = std::min<std::int64_t>(std::max<std::int64_t>(year, -999), 9999);

    char scratch[40];
    int n = std::snprintf(scratch, sizeof scratch,
                          "%04" PRId64 "-%02u-%02uT%02" PRId64 ":%02" PRId64 ":%02" PRId64, year,
                          month, day, rem / 3600, (rem / 60) % 60, rem % 60);
    if (micros != 0)
        n += std::snprintf(scratch + n, sizeof scratch - std::size_t(n), ".%06" PRId64, micros);
    scratch[n++] = 'Z';

    std::memcpy(buf, scratch, std::size_t(n));
    return std::size_t(n);
}

// --------------------------------------------------------------- value ----

void Value::setBytes(Type t, const char* p, std::size_t n)
{
    if (n > 0x7FFFFFFFu)
        throw Error(ErrorCode::Runtime, "string or blob value exceeds maximum size");
    sub_ = 0;
    if (store_ == kHeap) {
        Ext e = readExt();
        if (n <= e.capacity) {
            if (n)
                std::memmove(e.data, p, n);
            e.data[n] = '\0';
            e.size = std::uint32_t(n);
            writeExt(e);
            type_ = t;
            return;
        }
    } else if (n <= kInlineBytes) {
        if (n)
            std::memmove(raw_, p, n);
        raw_[n] = '\0';
        store_ = kInline;
        size_ = std::uint8_t(n);
        type_ = t;
        return;
    }
    // Grows: `p` may lie in the old buffer, so it is freed only after.
    const std::size_t oldCap = store_ == kHeap ? std::size_t(readExt().capacity) : 0;
    const std::size_t cap = std::min<std::size_t>(0x7FFFFFFFu, store_ == kHeap ? std::max(n, oldCap * 2) : n);
    char* fresh = static_cast<char*>(::operator new(cap + 1));
    if (n)
        std::memcpy(fresh, p, n);
    fresh[n] = '\0';
    release();
    store_ = kHeap;
    writeExt(Ext{fresh, std::uint32_t(n), std::uint32_t(cap)});
    type_ = t;
}

char* Value::prepareWrite(Type t, std::size_t n)
{
    if (n > 0x7FFFFFFFu)
        throw Error(ErrorCode::Runtime, "string or blob value exceeds maximum size");
    sub_ = 0;
    if (store_ == kHeap) {
        Ext e = readExt();
        if (n <= e.capacity) {
            e.data[n] = '\0';
            e.size = std::uint32_t(n);
            writeExt(e);
            type_ = t;
            return e.data;
        }
    } else if (n <= kInlineBytes) {
        raw_[n] = '\0';
        store_ = kInline;
        size_ = std::uint8_t(n);
        type_ = t;
        return raw_;
    }
    const std::size_t oldCap = store_ == kHeap ? std::size_t(readExt().capacity) : 0;
    const std::size_t cap = std::min<std::size_t>(0x7FFFFFFFu, store_ == kHeap ? std::max(n, oldCap * 2) : n);
    char* fresh = static_cast<char*>(::operator new(cap + 1));
    fresh[n] = '\0';
    release();
    store_ = kHeap;
    writeExt(Ext{fresh, std::uint32_t(n), std::uint32_t(cap)});
    type_ = t;
    return fresh;
}

char* Value::resetText(std::size_t n)
{
    return prepareWrite(Type::Text, n);
}

std::byte* Value::resetBlob(std::size_t n)
{
    return reinterpret_cast<std::byte*>(prepareWrite(Type::Blob, n));
}

// Out of line and never inlined: GCC cannot tell which member of the union a
// release() sees and warns (-Wfree-nonheap-object) on inline copies.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void Value::freeBytes(char* p) noexcept
{
    ::operator delete(p);
}

void Value::copyFrom(const Value& other)
{
    if (other.type_ == Type::Text || other.type_ == Type::Blob) {
        const std::string_view b = other.bytes();
        setBytes(other.type_, b.data(), b.size());
    } else {
        std::memcpy(raw_, other.raw_, sizeof raw_);
        type_ = other.type_;
    }
    sub_ = other.sub_;
}

void Value::assign(const Value& other)
{
    if (other.type_ == Type::Text || other.type_ == Type::Blob) {
        const std::string_view b = other.bytes();
        setBytes(other.type_, b.data(), b.size());
    } else {
        release();
        std::memcpy(raw_, other.raw_, sizeof raw_);
        type_ = other.type_;
    }
    sub_ = other.sub_;
}

void Value::wrongType(Type wanted) const
{
    mismatch(std::string("value is ") + toString(type()) + ", not " + toString(wanted));
}

std::int64_t Value::toInteger() const
{
    return cast(Type::Integer).integer();
}

double Value::toReal() const
{
    return cast(Type::Real).real();
}

std::string Value::toText() const
{
    switch (type()) {
        case Type::Null: return std::string();
        case Type::Text: return std::string(bytes());
        case Type::Integer: return std::to_string(readInt());
        case Type::Datetime: return formatDatetime(Datetime{readInt()});
        case Type::Real: {
            const double d = readReal();
            // The shortest spelling that reads back as the same double, so
            // exact values stay tidy and inexact ones stay honest.
            char buf[40];
            const int n = internal::formatShortest(buf, sizeof buf, d);
            return std::string(buf, std::size_t(n));
        }
        case Type::Blob: {
            const std::string_view b = bytes();
            return base::hexEncode(b.data(), b.size());
        }
    }
    return std::string();
}

std::string Value::toLiteral() const
{
    switch (type()) {
        case Type::Null: return "NULL";
        case Type::Blob: return "x'" + toText() + "'";
        case Type::Text:
        case Type::Datetime: {
            const std::string raw = toText();
            std::string out = "'";
            for (const char c : raw) {
                if (c == '\'')
                    out += "''";
                else
                    out += c;
            }
            return out + "'";
        }
        default: return toText();
    }
}

bool Value::truthy() const noexcept
{
    switch (type()) {
        case Type::Null: return false;
        case Type::Integer:
        case Type::Datetime: return readInt() != 0;
        case Type::Real: return readReal() != 0.0;
        case Type::Text:
        case Type::Blob: return !bytes().empty();
    }
    return false;
}

Value Value::cast(Type target) const
{
    if (isNull() || target == type() || target == Type::Null)
        return *this;

    switch (target) {
        case Type::Integer:
            switch (type()) {
                case Type::Real: {
                    const double d = readReal();
                    if (!(d >= -9.2233720368547758e18 && d < 9.2233720368547758e18))
                        mismatch("real value is out of INTEGER range");
                    return Value(std::int64_t(d));
                }
                case Type::Datetime: return Value(readInt());
                case Type::Text: {
                    const std::string_view s = bytes();
                    std::size_t i = 0;
                    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' ||
                                            s[i] == '\r' || s[i] == '\f' || s[i] == '\v'))
                        ++i;
                    const bool neg = i < s.size() && s[i] == '-';
                    if (i < s.size() && (s[i] == '-' || s[i] == '+'))
                        ++i;
                    const char* first = s.data() + i;
                    const char* last = s.data() + s.size();
                    std::uint64_t mag = 0;
                    const auto r = std::from_chars(first, last, mag, 10);
                    if (r.ec != std::errc() || r.ptr != last || first == last)
                        mismatch("'" + std::string(s) + "' is not an INTEGER");
                    if (!neg && mag <= std::uint64_t(std::numeric_limits<std::int64_t>::max()))
                        return Value(std::int64_t(mag));
                    if (neg && mag <= (std::uint64_t(1) << 63))
                        return Value(mag == (std::uint64_t(1) << 63)
                                         ? std::numeric_limits<std::int64_t>::min()
                                         : -std::int64_t(mag));
                    mismatch("'" + std::string(s) + "' is not an INTEGER");
                }
                default: break;
            }
            break;

        case Type::Real:
            switch (type()) {
                case Type::Integer:
                case Type::Datetime: return Value(double(readInt()));
                case Type::Text: {
                    const std::string_view s = bytes();
                    std::size_t consumed = 0;
                    const double v = internal::parseDouble(s, &consumed);
                    if (consumed == 0 || consumed != s.size())
                        mismatch("'" + std::string(s) + "' is not a REAL");
                    return Value(v);
                }
                default: break;
            }
            break;

        case Type::Datetime:
            switch (type()) {
                case Type::Integer: return Value(Datetime{readInt()});
                case Type::Text: return Value(parseDatetime(bytes()));
                default: break;
            }
            break;

        case Type::Text:
            if (type() == Type::Blob)
                return Value(bytes());
            return Value(toText());

        case Type::Blob:
            if (type() == Type::Text) {
                const std::string_view s = bytes();
                return Value::blob(s.data(), s.size());
            }
            break;

        case Type::Null: break;
    }
    mismatch(std::string("cannot store ") + toString(type()) + " as " + toString(target));
}

bool operator==(const Value& a, const Value& b) noexcept
{
    if (a.type_ != b.type_)
        return false;
    switch (a.type_) {
        case Type::Null: return true;
        case Type::Integer:
        case Type::Datetime: return a.readInt() == b.readInt();
        case Type::Real: return a.readReal() == b.readReal();
        case Type::Text:
        case Type::Blob: return a.bytes() == b.bytes();
    }
    return false;
}

namespace {

/// Ordering rank: integers and reals share one so they interleave numerically.
int rankOf(Type t) noexcept
{
    switch (t) {
        case Type::Null: return 0;
        case Type::Integer:
        case Type::Real: return 1;
        case Type::Datetime: return 2;
        case Type::Text: return 3;
        case Type::Blob: return 4;
    }
    return 0;
}

template <class T>
int cmp3(const T& a, const T& b) noexcept
{
    return a < b ? -1 : (b < a ? 1 : 0);
}

}  // namespace

int compare(const Value& a, const Value& b) noexcept
{
    const int ra = rankOf(a.type()), rb = rankOf(b.type());
    if (ra != rb)
        return ra < rb ? -1 : 1;

    switch (a.type()) {
        case Type::Null: return 0;
        case Type::Integer:
            if (b.type() == Type::Integer)
                return cmp3(a.readInt(), b.readInt());
            return cmp3(double(a.readInt()), b.readReal());
        case Type::Real:
            if (b.type() == Type::Real)
                return cmp3(a.readReal(), b.readReal());
            return cmp3(a.readReal(), double(b.readInt()));
        case Type::Datetime: return cmp3(a.readInt(), b.readInt());
        case Type::Text:
        case Type::Blob: return cmp3(a.bytes().compare(b.bytes()), 0);
    }
    return 0;
}

}  // namespace sql

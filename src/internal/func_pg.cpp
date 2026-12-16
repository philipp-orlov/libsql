// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The functions of the PostgreSQL dialect (SQL_DIALECT=postgresql) that the SQLite set does not have, and the ones
// that PostgreSQL defines otherwise (the parser gives those the names pg_*).
//
// The engine has four storage classes, so each PostgreSQL type is one of them:
//   integers, BOOLEAN (0/1)               INTEGER
//   REAL, DOUBLE PRECISION, NUMERIC       REAL (NUMERIC without a fraction: INTEGER)
//   TEXT, VARCHAR, UUID, JSON             TEXT
//   DATE 'YYYY-MM-DD', TIME 'HH:MM:SS', TIMESTAMP 'YYYY-MM-DD HH:MM:SS[.ffffff]', TIMESTAMPTZ (the same in UTC
//   with '+00'), INTERVAL as PostgreSQL prints it ('1 year 2 mons 3 days 04:05:06')   TEXT
//   arrays: a JSON array                  TEXT
//   BYTEA                                 BLOB
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <regex>
#include <thread>

#include "base/overflow.hpp"
#include "internal/catalog.hpp"
#include "internal/exec.hpp"
#include "internal/func.hpp"
#include "internal/lexer.hpp"
#include "internal/parser.hpp"
#include "internal/types.hpp"
#include "internal/util.hpp"
#include "sql/sql.hpp"

namespace sql::internal {

namespace {

[[noreturn]] void fail(const std::string& message)
{
    throw Error(ErrorCode::Runtime, message);
}

bool anyNull(int argc, Args argv, Value& out)
{
    for (int i = 0; i < argc; ++i) {
        if (argv[i]->isNull()) {
            out.setNull();
            return true;
        }
    }
    return false;
}

/// Calls a function of the SQLite set.
void builtin(FuncContext& ctx, const char* name, std::initializer_list<const Value*> args, Value& out)
{
    const FunctionDef* def = FunctionRegistry::builtins().find(name, int(args.size()));
    if (!def || !def->scalar) {
        out.setNull();
        return;
    }
    const FunctionDef* saved = ctx.def;
    ctx.def = def;
    def->scalar(ctx, int(args.size()), args.begin(), out);
    ctx.def = saved;
}

std::string_view trimmed(std::string_view s) noexcept
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return s;
}

std::size_t chars(std::string_view s) noexcept
{
    return utf8Length(s);
}

/// The byte offset of character number `count` (0-based), or the size of s.
std::size_t offsetOf(std::string_view s, std::size_t count) noexcept
{
    std::size_t i = 0;
    while (i < s.size() && count > 0) {
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
            ++i;
        --count;
    }
    return i;
}

// -------------------------------------------------------------- casts ----

void fnCastInt(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const int bits = argc > 1 ? int(argv[1]->toInteger()) : 64;
    const char* name = bits == 16 ? "smallint" : bits == 32 ? "integer" : "bigint";
    const std::int64_t lo = bits == 16 ? INT16_MIN : bits == 32 ? INT32_MIN : INT64_MIN;
    const std::int64_t hi = bits == 16 ? INT16_MAX : bits == 32 ? INT32_MAX : INT64_MAX;
    const Value& v = *argv[0];
    std::int64_t i = 0;
    switch (v.type()) {
        case Type::Integer: i = v.integer(); break;
        case Type::Real: {
            const double r = std::round(v.real());
            if (!(r >= -9.2233720368547758e18 && r < 9.2233720368547758e18))
                fail(std::string(name) + " out of range");
            i = std::int64_t(r);
            break;
        }
        default: {
            std::string scratch;
            const std::string_view t = trimmed(textOf(v, scratch));
            double d = 0;
            const NumKind k = parseNumber(t, i, d, true);
            if (k == NumKind::Integer)
                break;
            if (equalsNoCase(t, "true") || equalsNoCase(t, "false")) {
                fail("invalid input syntax for type " + std::string(name) + ": \"" + std::string(t) + "\"");
            }
            fail("invalid input syntax for type " + std::string(name) + ": \"" + std::string(t) + "\"");
        }
    }
    if (i < lo || i > hi)
        fail(std::string(name) + " out of range");
    out.setInteger(i);
}

double textToDouble(std::string_view t, const char* type)
{
    t = trimmed(t);
    if (equalsNoCase(t, "nan"))
        return std::numeric_limits<double>::quiet_NaN();
    if (equalsNoCase(t, "infinity") || equalsNoCase(t, "inf") || equalsNoCase(t, "+infinity"))
        return std::numeric_limits<double>::infinity();
    if (equalsNoCase(t, "-infinity") || equalsNoCase(t, "-inf"))
        return -std::numeric_limits<double>::infinity();
    std::int64_t i = 0;
    double d = 0;
    const NumKind k = parseNumber(t, i, d, true);
    if (k == NumKind::Integer)
        return double(i);
    if (k == NumKind::Real)
        return d;
    fail("invalid input syntax for type " + std::string(type) + ": \"" + std::string(t) + "\"");
}

void fnCastFloat(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const Value& v = *argv[0];
    if (v.type() == Type::Integer) {
        out.setReal(double(v.integer()));
    } else if (v.type() == Type::Real) {
        out.setReal(v.real());
    } else {
        std::string scratch;
        out.setReal(textToDouble(textOf(v, scratch), "double precision"));
    }
}

void fnNumeric(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const Value& v = *argv[0];
    double d;
    bool integral = false;
    std::int64_t i = 0;
    if (v.type() == Type::Integer) {
        i = v.integer();
        d = double(i);
        integral = true;
    } else if (v.type() == Type::Real) {
        d = v.real();
    } else {
        std::string scratch;
        const std::string_view t = trimmed(textOf(v, scratch));
        double r = 0;
        const NumKind k = parseNumber(t, i, r, true);
        if (k == NumKind::Integer) {
            d = double(i);
            integral = true;
        } else if (k == NumKind::Real) {
            d = r;
        } else if (equalsNoCase(t, "nan")) {
            out.setReal(std::numeric_limits<double>::quiet_NaN());
            return;
        } else {
            fail("invalid input syntax for type numeric: \"" + std::string(t) + "\"");
        }
    }
    if (argc > 1 && !argv[1]->isNull()) {
        const std::int64_t scale = argv[1]->toInteger();
        if (integral && scale >= 0) {
            out.setInteger(i);
            return;
        }
        const double f = std::pow(10.0, double(scale));
        const double r = std::round(d * f) / f;
        std::int64_t whole = 0;
        if (scale <= 0 && realIsExactInt(r, whole))
            out.setInteger(whole);
        else
            out.setReal(r);
        return;
    }
    if (integral)
        out.setInteger(i);
    else
        out.setReal(d);
}

void fnText(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const Value& v = *argv[0];
    if (v.type() == Type::Text) {
        out = v;
        return;
    }
    if (v.type() == Type::Blob) {
        // bytea as text: \x and the bytes in hexadecimal.
        static const char kHex[] = "0123456789abcdef";
        const BlobView b = v.blob();
        std::string s = "\\x";
        s.reserve(2 + b.size() * 2);
        for (std::size_t k = 0; k < b.size(); ++k) {
            const unsigned c = unsigned(b.data()[k]);
            s += kHex[c >> 4];
            s += kHex[c & 15];
        }
        out.setText(s);
        return;
    }
    if (v.type() == Type::Real) {
        const double d = v.real();
        if (std::isnan(d))
            out.setText("NaN");
        else if (std::isinf(d))
            out.setText(d > 0 ? "Infinity" : "-Infinity");
        else
            out.setText(realToText(d));
        return;
    }
    out.setText(v.toText());
}

int truthOf(const Value& v)
{
    if (v.type() == Type::Integer)
        return v.integer() != 0;
    if (v.type() == Type::Real)
        return v.real() != 0;
    std::string scratch;
    const std::string_view t = trimmed(textOf(v, scratch));
    static const char* const kTrue[] = {"t", "true", "y", "yes", "on", "1"};
    static const char* const kFalse[] = {"f", "false", "n", "no", "off", "0"};
    for (const char* w : kTrue)
        if (equalsNoCase(t, w))
            return 1;
    for (const char* w : kFalse)
        if (equalsNoCase(t, w))
            return 0;
    fail("invalid input syntax for type boolean: \"" + std::string(t) + "\"");
}

void fnCastBool(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    out.setInteger(truthOf(*argv[0]));
}

// --------------------------------------------------------- date, time ----

constexpr std::int64_t kUsecPerSec = 1000000;
constexpr std::int64_t kUsecPerDay = 86400 * kUsecPerSec;

/// Days since 1970-01-01 (proleptic Gregorian).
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
    y = std::int64_t(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

bool leap(std::int64_t y) noexcept
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

unsigned daysIn(std::int64_t y, unsigned m) noexcept
{
    static const unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && leap(y) ? 29 : kDays[m - 1];
}

std::int64_t floorDiv(std::int64_t a, std::int64_t b) noexcept
{
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)));
}

/// A date and time value: microseconds since 1970-01-01 00:00 UTC, and what the text had.
struct Moment
{
    std::int64_t usec = 0;
    bool hasDate = false, hasTime = false, hasZone = false;
};

int digits(std::string_view s, std::size_t& i, int n)
{
    int v = 0, k = 0;
    while (i < s.size() && k < n && std::isdigit(static_cast<unsigned char>(s[i]))) {
        v = v * 10 + (s[i] - '0');
        ++i;
        ++k;
    }
    return k == 0 ? -1 : v;
}

/// HH:MM[:SS[.ffffff]] at s[i].
bool parseClock(std::string_view s, std::size_t& i, std::int64_t& usec)
{
    const int h = digits(s, i, 2);
    if (h < 0 || i >= s.size() || s[i] != ':')
        return false;
    ++i;
    const int m = digits(s, i, 2);
    if (m < 0 || m > 59)
        return false;
    int sec = 0;
    std::int64_t frac = 0;
    if (i < s.size() && s[i] == ':') {
        ++i;
        sec = digits(s, i, 2);
        if (sec < 0 || sec > 60)
            return false;
        if (i < s.size() && s[i] == '.') {
            ++i;
            std::int64_t scale = 100000;
            bool any = false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                frac += (s[i] - '0') * scale;
                scale /= 10;
                ++i;
                any = true;
            }
            if (!any)
                return false;
        }
    }
    if (h > 24)
        return false;
    usec = ((std::int64_t(h) * 60 + m) * 60 + sec) * kUsecPerSec + frac;
    return true;
}

/// A date, a timestamp, a time or a timestamp with a zone, as PostgreSQL reads them: YYYY-MM-DD, a 'T' or a space,
/// HH:MM:SS.ffffff, Z or +hh[:mm]; and now, today, tomorrow, yesterday, epoch.
bool parseMoment(FuncContext& ctx, std::string_view s, Moment& m)
{
    s = trimmed(s);
    m = Moment();
    if (equalsNoCase(s, "now")) {
        m.usec = ctx.now();
        m.hasDate = m.hasTime = true;
        return true;
    }
    if (equalsNoCase(s, "today") || equalsNoCase(s, "tomorrow") || equalsNoCase(s, "yesterday")) {
        m.usec = floorDiv(ctx.now(), kUsecPerDay) * kUsecPerDay;
        if (equalsNoCase(s, "tomorrow"))
            m.usec += kUsecPerDay;
        else if (equalsNoCase(s, "yesterday"))
            m.usec -= kUsecPerDay;
        m.hasDate = true;
        return true;
    }
    if (equalsNoCase(s, "epoch")) {
        m.hasDate = true;
        return true;
    }
    std::size_t i = 0;
    bool negativeYear = false;
    const std::size_t dash = s.find_first_of("-/");
    if (s.size() >= 8 && std::isdigit(static_cast<unsigned char>(s[0])) && dash != std::string_view::npos &&
        dash >= 4) {
        // YYYY-MM-DD, YYYY-M-D, YYYY/MM/DD.
        const char sep = s[dash];
        const int y = digits(s, i, 6);
        if (y < 0 || i >= s.size() || s[i] != sep)
            return false;
        ++i;
        const int mo = digits(s, i, 2);
        if (mo < 1 || mo > 12 || i >= s.size() || s[i] != sep)
            return false;
        ++i;
        const int d = digits(s, i, 2);
        if (d < 1 || unsigned(d) > daysIn(y, unsigned(mo)))
            return false;
        m.usec = daysFromCivil(negativeYear ? -y : y, unsigned(mo), unsigned(d)) * kUsecPerDay;
        m.hasDate = true;
        if (i < s.size() && (s[i] == 'T' || s[i] == 't' || s[i] == ' ')) {
            ++i;
            while (i < s.size() && s[i] == ' ')
                ++i;
        }
    }
    if (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        std::int64_t clock = 0;
        if (!parseClock(s, i, clock))
            return false;
        m.usec += clock;
        m.hasTime = true;
    }
    while (i < s.size() && s[i] == ' ')
        ++i;
    if (i < s.size()) {
        // Z, UTC, +hh, +hh:mm, +hhmm, -hh...
        if (s[i] == 'Z' || s[i] == 'z') {
            ++i;
            m.hasZone = true;
        } else if (equalsNoCase(s.substr(i), "UTC") || equalsNoCase(s.substr(i), "GMT")) {
            i = s.size();
            m.hasZone = true;
        } else if (s[i] == '+' || s[i] == '-') {
            const bool minus = s[i] == '-';
            ++i;
            const int h = digits(s, i, 2);
            if (h < 0)
                return false;
            int mi = 0;
            if (i < s.size() && s[i] == ':')
                ++i;
            if (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
                mi = digits(s, i, 2);
            const std::int64_t off = (std::int64_t(h) * 60 + mi) * 60 * kUsecPerSec;
            m.usec += minus ? off : -off;
            m.hasZone = true;
        }
        if (i < s.size() && (equalsNoCase(s.substr(i), " BC") || equalsNoCase(s.substr(i), "BC")))
            return false;
        while (i < s.size() && s[i] == ' ')
            ++i;
        if (i != s.size())
            return false;
    }
    return m.hasDate || m.hasTime;
}

Moment momentOf(FuncContext& ctx, const Value& v, const char* type)
{
    Moment m;
    if (v.type() == Type::Datetime) {
        m.usec = v.datetime().usec;
        m.hasDate = m.hasTime = true;
        return m;
    }
    std::string scratch;
    const std::string_view t = textOf(v, scratch);
    if (!parseMoment(ctx, t, m))
        fail("invalid input syntax for type " + std::string(type) + ": \"" + std::string(t) + "\"");
    return m;
}

void appendNumber(std::string& out, std::int64_t v, int width)
{
    char buf[24];
    std::snprintf(buf, sizeof buf, "%0*lld", width, static_cast<long long>(v));
    out += buf;
}

void appendDate(std::string& out, std::int64_t usec)
{
    std::int64_t y;
    unsigned mo, d;
    civilFromDays(floorDiv(usec, kUsecPerDay), y, mo, d);
    appendNumber(out, y, 4);
    out += '-';
    appendNumber(out, mo, 2);
    out += '-';
    appendNumber(out, d, 2);
}

void appendClock(std::string& out, std::int64_t usecOfDay)
{
    const std::int64_t sec = usecOfDay / kUsecPerSec, frac = usecOfDay % kUsecPerSec;
    appendNumber(out, sec / 3600, 2);
    out += ':';
    appendNumber(out, sec / 60 % 60, 2);
    out += ':';
    appendNumber(out, sec % 60, 2);
    if (frac) {
        char buf[16];
        std::snprintf(buf, sizeof buf, ".%06lld", static_cast<long long>(frac));
        std::size_t n = std::strlen(buf);
        while (buf[n - 1] == '0')
            --n;
        out.append(buf, n);
    }
}

std::string timestampText(std::int64_t usec, bool zone)
{
    std::string out;
    out.reserve(32);
    appendDate(out, usec);
    out += ' ';
    appendClock(out, usec - floorDiv(usec, kUsecPerDay) * kUsecPerDay);
    if (zone)
        out += "+00";
    return out;
}

std::string dateText(std::int64_t usec)
{
    std::string out;
    appendDate(out, usec);
    return out;
}

std::string timeText(std::int64_t usec)
{
    std::string out;
    appendClock(out, usec - floorDiv(usec, kUsecPerDay) * kUsecPerDay);
    return out;
}

void fnDate(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const Moment m = momentOf(ctx, *argv[0], "date");
    if (!m.hasDate)
        fail("invalid input syntax for type date: \"" + argv[0]->toText() + "\"");
    out.setText(dateText(m.usec));
}

void fnTimestamp(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const bool zone = argc > 1 && argv[1]->toInteger() != 0;
    if (argv[0]->type() == Type::Integer || argv[0]->type() == Type::Real) {
        // to_timestamp(epoch): seconds since 1970.
        out.setText(timestampText(std::int64_t(std::llround(argv[0]->toReal() * 1e6)), zone));
        return;
    }
    const Moment m = momentOf(ctx, *argv[0], zone ? "timestamp with time zone" : "timestamp without time zone");
    if (!m.hasDate)
        fail("invalid input syntax for type timestamp: \"" + argv[0]->toText() + "\"");
    out.setText(timestampText(m.usec, zone));
}

void fnTime(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const Moment m = momentOf(ctx, *argv[0], "time without time zone");
    out.setText(timeText(m.usec));
}

// ------------------------------------------------------------ interval ----

struct Interval
{
    std::int64_t months = 0, days = 0, usec = 0;
};

bool parseInterval(std::string_view s, Interval& out)
{
    out = Interval();
    s = trimmed(s);
    bool ago = false;
    if (!s.empty() && s[0] == '@')
        s = trimmed(s.substr(1));
    if (s.size() >= 3 && equalsNoCase(s.substr(s.size() - 3), "ago")) {
        ago = true;
        s = trimmed(s.substr(0, s.size() - 3));
    }
    if (s.empty())
        return false;
    // ISO 8601: P1Y2M3DT4H5M6S
    if (s[0] == 'P' || s[0] == 'p') {
        bool time = false;
        std::size_t i = 1;
        while (i < s.size()) {
            if (s[i] == 'T' || s[i] == 't') {
                time = true;
                ++i;
                continue;
            }
            const std::size_t from = i;
            if (s[i] == '-' || s[i] == '+')
                ++i;
            while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.'))
                ++i;
            if (i == from || i >= s.size())
                return false;
            const double v = std::strtod(std::string(s.substr(from, i - from)).c_str(), nullptr);
            switch (std::toupper(static_cast<unsigned char>(s[i]))) {
                case 'Y': out.months += std::int64_t(v * 12); break;
                case 'M':
                    if (time)
                        out.usec += std::int64_t(v * 60 * kUsecPerSec);
                    else
                        out.months += std::int64_t(v);
                    break;
                case 'W': out.days += std::int64_t(v * 7); break;
                case 'D': out.days += std::int64_t(v); break;
                case 'H': out.usec += std::int64_t(v * 3600 * kUsecPerSec); break;
                case 'S': out.usec += std::int64_t(std::llround(v * kUsecPerSec)); break;
                default: return false;
            }
            ++i;
        }
        return true;
    }
    std::size_t i = 0;
    bool any = false;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == ','))
            ++i;
        if (i >= s.size())
            break;
        const std::size_t from = i;
        bool negative = false;
        if (s[i] == '-' || s[i] == '+') {
            negative = s[i] == '-';
            ++i;
        }
        // hh:mm[:ss]
        std::size_t probe = i;
        while (probe < s.size() && std::isdigit(static_cast<unsigned char>(s[probe])))
            ++probe;
        if (probe < s.size() && s[probe] == ':') {
            std::int64_t clock = 0;
            std::size_t k = i;
            // hours may have more than two digits here
            std::int64_t h = 0;
            while (k < s.size() && std::isdigit(static_cast<unsigned char>(s[k])))
                h = h * 10 + (s[k++] - '0');
            std::string rest = "00" + std::string(s.substr(k));
            std::size_t j = 0;
            if (!parseClock(rest, j, clock))
                return false;
            clock += h * 3600 * kUsecPerSec;
            out.usec += negative ? -clock : clock;
            i = k + (j - 2);
            any = true;
            continue;
        }
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.'))
            ++i;
        if (i == from || (i == from + 1 && (s[from] == '-' || s[from] == '+')))
            return false;
        const double v = std::strtod(std::string(s.substr(from, i - from)).c_str(), nullptr);
        while (i < s.size() && s[i] == ' ')
            ++i;
        const std::size_t u = i;
        while (i < s.size() && std::isalpha(static_cast<unsigned char>(s[i])))
            ++i;
        std::string unit = toLower(s.substr(u, i - u));
        if (unit.size() > 1 && unit.back() == 's' && unit != "s" && unit != "ms" && unit != "us")
            unit.pop_back();
        if (unit.empty() || unit == "second" || unit == "sec" || unit == "s") {
            out.usec += std::int64_t(std::llround(v * kUsecPerSec));
        } else if (unit == "minute" || unit == "min" || unit == "m") {
            out.usec += std::int64_t(std::llround(v * 60 * kUsecPerSec));
        } else if (unit == "hour" || unit == "hr" || unit == "h") {
            out.usec += std::int64_t(std::llround(v * 3600 * kUsecPerSec));
        } else if (unit == "day" || unit == "d") {
            out.days += std::int64_t(v);
            out.usec += std::int64_t(std::llround((v - std::trunc(v)) * kUsecPerDay));
        } else if (unit == "week" || unit == "w") {
            out.days += std::int64_t(v * 7);
        } else if (unit == "mon" || unit == "month") {
            out.months += std::int64_t(v);
            out.days += std::int64_t(std::llround((v - std::trunc(v)) * 30));
        } else if (unit == "year" || unit == "yr" || unit == "y") {
            out.months += std::int64_t(std::llround(v * 12));
        } else if (unit == "decade") {
            out.months += std::int64_t(std::llround(v * 120));
        } else if (unit == "century") {
            out.months += std::int64_t(std::llround(v * 1200));
        } else if (unit == "millennium" || unit == "millennia") {
            out.months += std::int64_t(std::llround(v * 12000));
        } else if (unit == "millisecond" || unit == "msec" || unit == "ms") {
            out.usec += std::int64_t(std::llround(v * 1000));
        } else if (unit == "microsecond" || unit == "usec" || unit == "us") {
            out.usec += std::int64_t(std::llround(v));
        } else {
            return false;
        }
        any = true;
    }
    if (ago) {
        out.months = -out.months;
        out.days = -out.days;
        out.usec = -out.usec;
    }
    return any;
}

std::string intervalText(const Interval& v)
{
    std::string out;
    const auto part = [&](std::int64_t n, const char* one, const char* many) {
        if (!n)
            return;
        if (!out.empty())
            out += ' ';
        out += std::to_string(n);
        out += ' ';
        out += n == 1 || n == -1 ? one : many;
    };
    part(v.months / 12, "year", "years");
    part(v.months % 12, "mon", "mons");
    part(v.days, "day", "days");
    if (v.usec || out.empty()) {
        if (!out.empty())
            out += ' ';
        std::int64_t u = v.usec;
        if (u < 0) {
            out += '-';
            u = -u;
        }
        const std::int64_t sec = u / kUsecPerSec, frac = u % kUsecPerSec;
        appendNumber(out, sec / 3600, 2);
        out += ':';
        appendNumber(out, sec / 60 % 60, 2);
        out += ':';
        appendNumber(out, sec % 60, 2);
        if (frac) {
            char buf[16];
            std::snprintf(buf, sizeof buf, ".%06lld", static_cast<long long>(frac));
            std::size_t n = std::strlen(buf);
            while (buf[n - 1] == '0')
                --n;
            out.append(buf, n);
        }
    }
    return out;
}

Interval intervalOf(const Value& v)
{
    Interval i;
    if (v.type() == Type::Integer || v.type() == Type::Real) {
        // A number of seconds.
        i.usec = std::int64_t(std::llround(v.toReal() * kUsecPerSec));
        return i;
    }
    std::string scratch;
    const std::string_view t = textOf(v, scratch);
    if (!parseInterval(t, i))
        fail("invalid input syntax for type interval: \"" + std::string(t) + "\"");
    return i;
}

void fnInterval(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    out.setText(intervalText(intervalOf(*argv[0])));
}

/// t + months, days and microseconds, the months first, as PostgreSQL does it: Jan 31 + 1 month is Feb 28/29.
std::int64_t addInterval(std::int64_t usec, const Interval& v, int sign)
{
    if (v.months) {
        const std::int64_t day = floorDiv(usec, kUsecPerDay);
        const std::int64_t rest = usec - day * kUsecPerDay;
        std::int64_t y;
        unsigned m, d;
        civilFromDays(day, y, m, d);
        std::int64_t total = y * 12 + (m - 1) + sign * v.months;
        y = floorDiv(total, 12);
        m = unsigned(total - y * 12) + 1;
        d = std::min(d, daysIn(y, m));
        usec = daysFromCivil(y, m, d) * kUsecPerDay + rest;
    }
    return usec + sign * (v.days * kUsecPerDay + v.usec);
}

bool looksLikeInterval(const Value& v)
{
    if (v.type() != Type::Text)
        return false;
    const std::string_view t = trimmed(v.text());
    if (t.empty())
        return false;
    // A date starts with YYYY-; a time is hh:mm; anything with a unit word is an interval.
    for (const char c : t)
        if (std::isalpha(static_cast<unsigned char>(c)))
            return !(t.size() >= 10 && t[4] == '-');
    return false;
}

/// pg_date_add(t, v, sign): t + v, t - v. t is a date, a timestamp, a timestamp with a zone or a time; v an
/// interval, or a number of days for a date.
void fnDateAdd(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    const int sign = argv[2]->toInteger() < 0 ? -1 : 1;
    const Value& tv = *argv[0];
    const Value& iv = *argv[1];
    std::string scratch;
    const std::string_view text = textOf(tv, scratch);
    Moment m;
    if (!parseMoment(ctx, text, m))
        fail("invalid input syntax for type timestamp: \"" + std::string(text) + "\"");
    if (iv.type() == Type::Integer || (iv.type() == Type::Real && m.hasDate && !m.hasTime)) {
        if (m.hasTime || !m.hasDate)
            fail("operator does not exist: timestamp + integer");
        out.setText(dateText(m.usec + sign * iv.toInteger() * kUsecPerDay));
        return;
    }
    const Interval v = intervalOf(iv);
    const std::int64_t r = addInterval(m.usec, v, sign);
    if (!m.hasDate)
        out.setText(timeText(r));
    else
        out.setText(timestampText(r, m.hasZone));
}

/// a - b: days between two dates, an interval between two timestamps.
void fnDateDiff(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const Moment a = momentOf(ctx, *argv[0], "timestamp"), b = momentOf(ctx, *argv[1], "timestamp");
    if (a.hasDate && b.hasDate && !a.hasTime && !b.hasTime) {
        out.setInteger((a.usec - b.usec) / kUsecPerDay);
        return;
    }
    Interval v;
    const std::int64_t d = a.usec - b.usec;
    v.days = d / kUsecPerDay;
    v.usec = d % kUsecPerDay;
    out.setText(intervalText(v));
}

void fnIntervalAdd(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    const int sign = argv[2]->toInteger() < 0 ? -1 : 1;
    Interval a = intervalOf(*argv[0]);
    const Interval b = intervalOf(*argv[1]);
    a.months += sign * b.months;
    a.days += sign * b.days;
    a.usec += sign * b.usec;
    out.setText(intervalText(a));
}

/// interval * f (or / f when the third argument is 1): a fraction of a month spills into days of 30, and a fraction
/// of a day into time, as in PostgreSQL.
void fnIntervalMul(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    double f = argv[1]->toReal();
    if (argv[2]->toInteger() != 0) {
        if (f == 0)
            throw Error(ErrorCode::Runtime, "division by zero");
        f = 1.0 / f;
    }
    const Interval a = intervalOf(*argv[0]);
    const double months = double(a.months) * f;
    const double wholeMonths = std::trunc(months);
    const double days = double(a.days) * f + (months - wholeMonths) * 30.0;
    const double wholeDays = std::trunc(days);
    const double usec = double(a.usec) * f + (days - wholeDays) * double(kUsecPerDay);
    if (!std::isfinite(usec) || std::fabs(months) > 2.0e9 || std::fabs(days) > 2.0e9 || std::fabs(usec) > 9.0e18)
        throw Error(ErrorCode::Runtime, "interval out of range");
    Interval r;
    r.months = decltype(r.months)(wholeMonths);
    r.days = decltype(r.days)(wholeDays);
    r.usec = std::int64_t(std::llround(usec));
    out.setText(intervalText(r));
}

/// age(a, b): a - b in years, months and days; age(a): from midnight today.
void fnAge(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const Moment a = argc > 1 ? momentOf(ctx, *argv[0], "timestamp") : Moment{floorDiv(ctx.now(), kUsecPerDay) * kUsecPerDay};
    const Moment b = momentOf(ctx, *argv[argc > 1 ? 1 : 0], "timestamp");
    std::int64_t hi = a.usec, lo = b.usec;
    const bool negative = hi < lo;
    if (negative)
        std::swap(hi, lo);
    std::int64_t y1, y2;
    unsigned m1, m2, d1, d2;
    civilFromDays(floorDiv(hi, kUsecPerDay), y1, m1, d1);
    civilFromDays(floorDiv(lo, kUsecPerDay), y2, m2, d2);
    std::int64_t t1 = hi - floorDiv(hi, kUsecPerDay) * kUsecPerDay, t2 = lo - floorDiv(lo, kUsecPerDay) * kUsecPerDay;
    std::int64_t months = (y1 - y2) * 12 + std::int64_t(m1) - std::int64_t(m2);
    std::int64_t days = std::int64_t(d1) - std::int64_t(d2);
    std::int64_t usec = t1 - t2;
    if (usec < 0) {
        usec += kUsecPerDay;
        --days;
    }
    if (days < 0) {
        // Borrow the days of the month before the later date.
        const unsigned pm = m1 == 1 ? 12 : m1 - 1;
        const std::int64_t py = m1 == 1 ? y1 - 1 : y1;
        days += daysIn(py, pm);
        --months;
    }
    Interval v{months, days, usec};
    if (negative)
        v = Interval{-months, -days, -usec};
    out.setText(intervalText(v));
}

/// The value of a field of a date, a timestamp or an interval.
double extractField(FuncContext& ctx, std::string field, const Value& v)
{
    field = toLower(trimmed(field));
    if (field.size() > 1 && field.back() == 's' && field != "ms" && field != "us")
        field.pop_back();
    if (looksLikeInterval(v)) {
        const Interval i = intervalOf(v);
        if (field == "epoch")
            return double(i.months) * 30 * 86400 + double(i.days) * 86400 + double(i.usec) / 1e6;
        if (field == "year")
            return double(i.months / 12);
        if (field == "month" || field == "mon")
            return double(i.months % 12);
        if (field == "day")
            return double(i.days);
        if (field == "hour")
            return double(i.usec / (3600 * kUsecPerSec));
        if (field == "minute")
            return double(i.usec / (60 * kUsecPerSec) % 60);
        if (field == "second")
            return double(i.usec % (60 * kUsecPerSec)) / 1e6;
        fail("unit \"" + field + "\" not supported for type interval");
    }
    const Moment m = momentOf(ctx, v, "timestamp");
    if (field == "epoch")
        return double(m.usec) / 1e6;
    const std::int64_t day = floorDiv(m.usec, kUsecPerDay);
    const std::int64_t t = m.usec - day * kUsecPerDay;
    std::int64_t y;
    unsigned mo, d;
    civilFromDays(day, y, mo, d);
    if (field == "year")
        return double(y);
    if (field == "month" || field == "mon")
        return mo;
    if (field == "day")
        return d;
    if (field == "hour")
        return double(t / (3600 * kUsecPerSec));
    if (field == "minute" || field == "min")
        return double(t / (60 * kUsecPerSec) % 60);
    if (field == "second" || field == "sec")
        return double(t % (60 * kUsecPerSec)) / 1e6;
    if (field == "millisecond" || field == "ms")
        return double(t % (60 * kUsecPerSec)) / 1e3;
    if (field == "microsecond" || field == "us")
        return double(t % (60 * kUsecPerSec));
    if (field == "dow")
        return double(((day % 7) + 11) % 7);  // 1970-01-01 was a Thursday (4)
    if (field == "isodow") {
        const std::int64_t dow = ((day % 7) + 11) % 7;
        return dow == 0 ? 7 : double(dow);
    }
    if (field == "doy")
        return double(day - daysFromCivil(y, 1, 1) + 1);
    if (field == "quarter")
        return double((mo - 1) / 3 + 1);
    if (field == "week") {
        // ISO week number.
        const std::int64_t isodow = (((day % 7) + 11) % 7 + 6) % 7;  // Monday 0
        const std::int64_t thursday = day - isodow + 3;
        std::int64_t ty;
        unsigned tm, td;
        civilFromDays(thursday, ty, tm, td);
        return double((thursday - daysFromCivil(ty, 1, 1)) / 7 + 1);
    }
    if (field == "decade")
        return double(floorDiv(y, 10));
    if (field == "century")
        return double(y > 0 ? (y + 99) / 100 : -((99 - y) / 100));
    if (field == "millennium")
        return double(y > 0 ? (y + 999) / 1000 : -((999 - y) / 1000));
    if (field == "julian")
        return double(day + 2440588) + double(t) / double(kUsecPerDay);
    if (field == "timezone" || field == "timezone_hour" || field == "timezone_minute")
        return 0;
    fail("unit \"" + field + "\" not recognized");
}

void fnExtract(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const double d = extractField(ctx, argv[0]->toText(), *argv[1]);
    std::int64_t i = 0;
    if (realIsExactInt(d, i))
        out.setInteger(i);
    else
        out.setReal(d);
}

void fnDateTrunc(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string field = toLower(trimmed(argv[0]->toText()));
    if (field.size() > 1 && field.back() == 's')
        field.pop_back();
    if (looksLikeInterval(*argv[1])) {
        Interval i = intervalOf(*argv[1]);
        if (field == "year") {
            i = Interval{i.months / 12 * 12, 0, 0};
        } else if (field == "month") {
            i = Interval{i.months, 0, 0};
        } else if (field == "day") {
            i.usec = 0;
        } else if (field == "hour") {
            i.usec -= i.usec % (3600 * kUsecPerSec);
        } else if (field == "minute") {
            i.usec -= i.usec % (60 * kUsecPerSec);
        } else if (field == "second") {
            i.usec -= i.usec % kUsecPerSec;
        }
        out.setText(intervalText(i));
        return;
    }
    const Moment m = momentOf(ctx, *argv[1], "timestamp");
    const std::int64_t day = floorDiv(m.usec, kUsecPerDay);
    std::int64_t t = m.usec - day * kUsecPerDay;
    std::int64_t y;
    unsigned mo, d;
    civilFromDays(day, y, mo, d);
    std::int64_t r;
    if (field == "millennium") {
        r = daysFromCivil((y - 1) / 1000 * 1000 + 1, 1, 1) * kUsecPerDay;
    } else if (field == "century") {
        r = daysFromCivil((y - 1) / 100 * 100 + 1, 1, 1) * kUsecPerDay;
    } else if (field == "decade") {
        r = daysFromCivil(y / 10 * 10, 1, 1) * kUsecPerDay;
    } else if (field == "year") {
        r = daysFromCivil(y, 1, 1) * kUsecPerDay;
    } else if (field == "quarter") {
        r = daysFromCivil(y, (mo - 1) / 3 * 3 + 1, 1) * kUsecPerDay;
    } else if (field == "month") {
        r = daysFromCivil(y, mo, 1) * kUsecPerDay;
    } else if (field == "week") {
        const std::int64_t isodow = (((day % 7) + 11) % 7 + 6) % 7;
        r = (day - isodow) * kUsecPerDay;
    } else if (field == "day") {
        r = day * kUsecPerDay;
    } else if (field == "hour") {
        r = day * kUsecPerDay + t / (3600 * kUsecPerSec) * 3600 * kUsecPerSec;
    } else if (field == "minute") {
        r = day * kUsecPerDay + t / (60 * kUsecPerSec) * 60 * kUsecPerSec;
    } else if (field == "second") {
        r = day * kUsecPerDay + t / kUsecPerSec * kUsecPerSec;
    } else if (field == "millisecond") {
        r = day * kUsecPerDay + t / 1000 * 1000;
    } else if (field == "microsecond") {
        r = m.usec;
    } else {
        fail("unit \"" + field + "\" not recognized for type timestamp");
    }
    out.setText(timestampText(r, m.hasZone));
}

void fnMakeDate(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const std::int64_t y = argv[0]->toInteger(), mo = argv[1]->toInteger(), d = argv[2]->toInteger();
    if (mo < 1 || mo > 12 || d < 1 || d > std::int64_t(daysIn(y, unsigned(mo))))
        fail("date field value out of range: " + std::to_string(y) + "-" + std::to_string(mo) + "-" + std::to_string(d));
    std::int64_t usec = daysFromCivil(y, unsigned(mo), unsigned(d)) * kUsecPerDay;
    if (argc == 3) {
        out.setText(dateText(usec));
        return;
    }
    const std::int64_t h = argv[3]->toInteger(), mi = argv[4]->toInteger();
    const double s = argv[5]->toReal();
    if (h < 0 || h > 24 || mi < 0 || mi > 59 || s < 0 || s > 60)
        fail("time field value out of range");
    usec += (h * 3600 + mi * 60) * kUsecPerSec + std::int64_t(std::llround(s * 1e6));
    out.setText(timestampText(usec, false));
}

void fnMakeInterval(FuncContext&, int argc, Args argv, Value& out)
{
    Interval v;
    const auto at = [&](int k) { return k < argc && !argv[k]->isNull() ? argv[k]->toReal() : 0.0; };
    v.months = std::int64_t(at(0)) * 12 + std::int64_t(at(1));
    v.days = std::int64_t(at(2)) * 7 + std::int64_t(at(3));
    v.usec = std::int64_t(std::llround((at(4) * 3600 + at(5) * 60 + at(6)) * 1e6));
    out.setText(intervalText(v));
}

void fnNow(FuncContext& ctx, int, Args, Value& out)
{
    out.setText(timestampText(ctx.now(), true));
}

void fnLocalTimestamp(FuncContext& ctx, int, Args, Value& out)
{
    out.setText(timestampText(ctx.now(), false));
}

void fnClock(FuncContext&, int, Args, Value& out)
{
    const std::int64_t usec =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    out.setText(timestampText(usec, true));
}

void fnCurrentTime(FuncContext& ctx, int, Args, Value& out)
{
    out.setText(timeText(ctx.now()) + "+00");
}

void fnLocalTime(FuncContext& ctx, int, Args, Value& out)
{
    out.setText(timeText(ctx.now()));
}

const char* const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                               "July",    "August",   "September", "October", "November", "December"};
const char* const kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

std::string cased(std::string s, int mode)
{
    // 0 as is (Mon), 1 upper (MON), 2 lower (mon)
    for (char& c : s)
        c = mode == 1 ? upperAscii(c) : mode == 2 ? lowerAscii(c) : c;
    return s;
}

/// to_char(number, format): 9 and 0 for the digits, '.', ',', FM, S, MI, PR in their simple forms.
std::string numberChar(double v, std::string_view fmt)
{
    bool fm = false;
    if (fmt.size() >= 2 && equalsNoCase(fmt.substr(0, 2), "FM")) {
        fm = true;
        fmt.remove_prefix(2);
    }
    int intDigits = 0, fracDigits = 0, zeroFrom = -1;
    bool point = false;
    for (std::size_t i = 0; i < fmt.size(); ++i) {
        const char c = fmt[i];
        if (c == '9' || c == '0') {
            if (point) {
                ++fracDigits;
            } else {
                if (c == '0' && zeroFrom < 0)
                    zeroFrom = intDigits;
                ++intDigits;
            }
        } else if (c == '.' || c == 'D' || c == 'd') {
            point = true;
        }
    }
    const bool negative = v < 0;
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", fracDigits, std::fabs(v));
    std::string num = buf;
    std::string whole = num.substr(0, num.find('.'));
    std::string frac = num.find('.') == std::string::npos ? std::string() : num.substr(num.find('.') + 1);
    if (whole == "0" && zeroFrom < 0 && fracDigits > 0)
        whole.clear();
    if (int(whole.size()) > intDigits) {
        // Too many digits: PostgreSQL gives #.
        std::string out(std::size_t(intDigits) + (fracDigits ? std::size_t(fracDigits) + 1 : 0) + 1, '#');
        return out;
    }
    // Lay the digits into the format from the right.
    std::string out;
    int wi = int(whole.size()) - 1;
    int pos = intDigits;
    std::string intPart;
    for (std::size_t i = 0; i < fmt.size() && !(fmt[i] == '.' || fmt[i] == 'D' || fmt[i] == 'd'); ++i) {
        (void)i;
    }
    // Walk the integer part of the format backwards.
    std::size_t end = fmt.find_first_of(".Dd");
    if (end == std::string_view::npos)
        end = fmt.size();
    for (std::size_t k = end; k-- > 0;) {
        const char c = fmt[k];
        if (c == '9' || c == '0') {
            --pos;
            if (wi >= 0)
                intPart.insert(intPart.begin(), whole[std::size_t(wi--)]);
            else if (c == '0' || (zeroFrom >= 0 && pos >= zeroFrom))
                intPart.insert(intPart.begin(), '0');
            else if (!fm)
                intPart.insert(intPart.begin(), ' ');
        } else if (c == ',' || c == 'G' || c == 'g') {
            if (wi >= 0 || (zeroFrom >= 0 && pos > zeroFrom))
                intPart.insert(intPart.begin(), ',');
            else if (!fm)
                intPart.insert(intPart.begin(), ' ');
        }
    }
    out = intPart;
    if (point) {
        out += '.';
        if (fm) {
            // FM drops the trailing zeros of 9 places; a 0 place keeps its digit.
            std::string places;
            const std::size_t at = fmt.find_first_of(".Dd");
            for (std::size_t k = at == std::string_view::npos ? fmt.size() : at + 1; k < fmt.size(); ++k)
                if (fmt[k] == '9' || fmt[k] == '0')
                    places += fmt[k];
            while (!frac.empty() && frac.back() == '0' && frac.size() <= places.size() && places[frac.size() - 1] == '9')
                frac.pop_back();
        }
        out += frac;
    }
    // The sign goes before the first digit.
    std::size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos)
        first = out.size();
    const std::string sign = negative ? "-" : (fm ? "" : " ");
    out.insert(first, sign);
    return out;
}

/// to_char(timestamp, format)
std::string dateChar(std::int64_t usec, std::string_view f)
{
    const std::int64_t day = floorDiv(usec, kUsecPerDay);
    const std::int64_t t = usec - day * kUsecPerDay;
    std::int64_t y;
    unsigned mo, d;
    civilFromDays(day, y, mo, d);
    const int dow = int(((day % 7) + 11) % 7);
    const std::int64_t h = t / (3600 * kUsecPerSec), mi = t / (60 * kUsecPerSec) % 60, s = t / kUsecPerSec % 60;
    std::string out;
    bool fm = false;
    const auto num = [&](std::int64_t v, int width) {
        if (fm)
            out += std::to_string(v);
        else
            appendNumber(out, v, width);
        fm = false;
    };
    const auto name = [&](std::string full, int mode, bool shortForm) {
        if (shortForm)
            full = full.substr(0, 3);
        else if (!fm)
            full.resize(9, ' ');
        out += cased(full, mode);
        fm = false;
    };
    const auto starts = [&](std::size_t i, const char* w) {
        const std::size_t n = std::strlen(w);
        return f.size() - i >= n && f.compare(i, n, w) == 0;
    };
    for (std::size_t i = 0; i < f.size();) {
        if (starts(i, "FM")) {
            fm = true;
            i += 2;
            continue;
        }
        if (f[i] == '"') {
            const std::size_t close = f.find('"', i + 1);
            out.append(f.substr(i + 1, (close == std::string_view::npos ? f.size() : close) - i - 1));
            i = close == std::string_view::npos ? f.size() : close + 1;
            continue;
        }
        if (starts(i, "YYYY")) num(y, 4), i += 4;
        else if (starts(i, "YYY")) num(y % 1000, 3), i += 3;
        else if (starts(i, "YY")) num(y % 100, 2), i += 2;
        else if (starts(i, "HH24")) num(h, 2), i += 4;
        else if (starts(i, "HH12")) num(h % 12 == 0 ? 12 : h % 12, 2), i += 4;
        else if (starts(i, "HH")) num(h % 12 == 0 ? 12 : h % 12, 2), i += 2;
        else if (starts(i, "MI")) num(mi, 2), i += 2;
        else if (starts(i, "SS")) num(s, 2), i += 2;
        else if (starts(i, "MS")) num(t / 1000 % 1000, 3), i += 2;
        else if (starts(i, "US")) num(t % kUsecPerSec, 6), i += 2;
        else if (starts(i, "AM") || starts(i, "PM")) out += h < 12 ? "AM" : "PM", i += 2;
        else if (starts(i, "am") || starts(i, "pm")) out += h < 12 ? "am" : "pm", i += 2;
        else if (starts(i, "A.M.") || starts(i, "P.M.")) out += h < 12 ? "A.M." : "P.M.", i += 4;
        else if (starts(i, "MONTH")) name(kMonths[mo - 1], 1, false), i += 5;
        else if (starts(i, "Month")) name(kMonths[mo - 1], 0, false), i += 5;
        else if (starts(i, "month")) name(kMonths[mo - 1], 2, false), i += 5;
        else if (starts(i, "MON")) name(kMonths[mo - 1], 1, true), i += 3;
        else if (starts(i, "Mon")) name(kMonths[mo - 1], 0, true), i += 3;
        else if (starts(i, "mon")) name(kMonths[mo - 1], 2, true), i += 3;
        else if (starts(i, "MM")) num(mo, 2), i += 2;
        else if (starts(i, "DAY")) name(kDays[dow], 1, false), i += 3;
        else if (starts(i, "Day")) name(kDays[dow], 0, false), i += 3;
        else if (starts(i, "day")) name(kDays[dow], 2, false), i += 3;
        else if (starts(i, "DY")) name(kDays[dow], 1, true), i += 2;
        else if (starts(i, "Dy")) name(kDays[dow], 0, true), i += 2;
        else if (starts(i, "dy")) name(kDays[dow], 2, true), i += 2;
        else if (starts(i, "DDD")) num(day - daysFromCivil(y, 1, 1) + 1, 3), i += 3;
        else if (starts(i, "DD")) num(d, 2), i += 2;
        else if (starts(i, "D")) num(dow + 1, 1), i += 1;
        else if (starts(i, "Q")) num((mo - 1) / 3 + 1, 1), i += 1;
        else if (starts(i, "TZ") || starts(i, "tz")) out += "UTC", i += 2;
        else if (starts(i, "OF")) out += "+00", i += 2;
        else out += f[i++];
    }
    return out;
}

void fnToChar(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string fs;
    const std::string_view fmt = textOf(*argv[1], fs);
    const Value& v = *argv[0];
    if (v.isNumeric()) {
        out.setText(numberChar(v.toReal(), fmt));
        return;
    }
    if (looksLikeInterval(v)) {
        const Interval i = intervalOf(v);
        out.setText(dateChar(i.days * kUsecPerDay + i.usec, fmt));
        return;
    }
    const Moment m = momentOf(ctx, v, "timestamp");
    out.setText(dateChar(m.usec, fmt));
}

/// to_date and to_timestamp with a format: the fields of the format, read from the text.
std::int64_t parseWithFormat(std::string_view s, std::string_view f)
{
    std::int64_t y = 1, mo = 1, d = 1, h = 0, mi = 0, sec = 0, us = 0;
    bool pm = false, ampm = false;
    std::size_t i = 0;
    const auto starts = [&](std::size_t k, const char* w) {
        const std::size_t n = std::strlen(w);
        return f.size() - k >= n && equalsNoCase(f.substr(k, n), w);
    };
    const auto read = [&](int maxDigits) {
        while (i < s.size() && s[i] == ' ')
            ++i;
        std::int64_t v = 0;
        int n = 0;
        bool neg = false;
        if (i < s.size() && s[i] == '-') {
            neg = true;
            ++i;
        }
        while (i < s.size() && n < maxDigits && std::isdigit(static_cast<unsigned char>(s[i]))) {
            v = v * 10 + (s[i++] - '0');
            ++n;
        }
        if (n == 0)
            fail("invalid value \"" + std::string(s.substr(i)) + "\" for the format \"" + std::string(f) + "\"");
        return neg ? -v : v;
    };
    for (std::size_t k = 0; k < f.size();) {
        if (starts(k, "FM")) {
            k += 2;
        } else if (starts(k, "YYYY")) {
            y = read(4), k += 4;
        } else if (starts(k, "YY")) {
            y = 2000 + read(2), k += 2;
        } else if (starts(k, "MM")) {
            mo = read(2), k += 2;
        } else if (starts(k, "MONTH") || starts(k, "MON")) {
            const bool full = starts(k, "MONTH");
            std::size_t best = 0;
            for (int m = 0; m < 12; ++m) {
                const std::string_view name = kMonths[m];
                const std::size_t n = full ? name.size() : 3;
                if (s.size() - i >= n && equalsNoCase(s.substr(i, n), name.substr(0, n)) && n > best) {
                    best = n;
                    mo = m + 1;
                }
            }
            if (!best)
                fail("invalid value for MON");
            i += best;
            k += full ? 5 : 3;
        } else if (starts(k, "DDD")) {
            d = read(3), k += 3;
        } else if (starts(k, "DD")) {
            d = read(2), k += 2;
        } else if (starts(k, "HH24")) {
            h = read(2), k += 4;
        } else if (starts(k, "HH12")) {
            h = read(2), k += 4;
        } else if (starts(k, "HH")) {
            h = read(2), k += 2;
        } else if (starts(k, "MI")) {
            mi = read(2), k += 2;
        } else if (starts(k, "SS")) {
            sec = read(2), k += 2;
        } else if (starts(k, "MS")) {
            us = read(3) * 1000, k += 2;
        } else if (starts(k, "US")) {
            us = read(6), k += 2;
        } else if (starts(k, "AM") || starts(k, "PM")) {
            ampm = true;
            while (i < s.size() && s[i] == ' ')
                ++i;
            pm = s.size() - i >= 2 && equalsNoCase(s.substr(i, 2), "PM");
            i += 2;
            k += 2;
        } else {
            if (i < s.size() && !std::isdigit(static_cast<unsigned char>(s[i])))
                ++i;
            ++k;
        }
    }
    if (ampm) {
        if (h == 12)
            h = 0;
        if (pm)
            h += 12;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > std::int64_t(daysIn(y, unsigned(mo))))
        fail("date/time field value out of range: \"" + std::string(s) + "\"");
    return daysFromCivil(y, unsigned(mo), unsigned(d)) * kUsecPerDay + ((h * 60 + mi) * 60 + sec) * kUsecPerSec + us;
}

void fnToDate(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b;
    out.setText(dateText(parseWithFormat(textOf(*argv[0], a), textOf(*argv[1], b))));
}

void fnToTimestamp(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    if (argc == 1) {
        const Value* args[] = {argv[0], nullptr};
        Value one(std::int64_t(1));
        args[1] = &one;
        fnTimestamp(ctx, 2, args, out);
        return;
    }
    std::string a, b;
    out.setText(timestampText(parseWithFormat(textOf(*argv[0], a), textOf(*argv[1], b)), true));
}

// -------------------------------------------------- regular expressions ----

/// The regular expressions that the thread used last: a pattern is compiled once for its statement.
const std::regex& compiled(std::string_view pattern, bool icase)
{
    struct Entry
    {
        std::string pattern;
        bool icase;
        std::regex re;
    };
    thread_local std::vector<Entry> cache;
    for (std::size_t k = 0; k < cache.size(); ++k) {
        if (cache[k].icase == icase && cache[k].pattern == pattern) {
            if (k)
                std::swap(cache[k], cache[0]);
            return cache[0].re;
        }
    }
    auto flags = std::regex::ECMAScript;
    if (icase)
        flags |= std::regex::icase;
    std::regex re;
    try {
        re.assign(pattern.begin(), pattern.end(), flags);
    } catch (const std::regex_error& e) {
        fail("invalid regular expression: " + std::string(e.what()));
    }
    constexpr std::size_t kKeep = 16;
    if (cache.size() >= kKeep)
        cache.pop_back();
    cache.insert(cache.begin(), Entry{std::string(pattern), icase, std::move(re)});
    return cache[0].re;
}

void fnRegex(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    const bool icase = argc > 2 && argv[2]->toInteger() != 0;
    out.setInteger(std::regex_search(s.begin(), s.end(), compiled(p, icase)));
}

void fnRegexLike(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b, c;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    const bool icase = argc > 2 && !argv[2]->isNull() && textOf(*argv[2], c).find('i') != std::string_view::npos;
    out.setInteger(std::regex_search(s.begin(), s.end(), compiled(p, icase)));
}

/// substring(text FROM pattern): the first group the pattern has, or what it matches.
void fnRegexSubstr(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    std::match_results<std::string_view::const_iterator> m;
    if (!std::regex_search(s.begin(), s.end(), m, compiled(p, false))) {
        out.setNull();
        return;
    }
    const auto& g = m.size() > 1 ? m[1] : m[0];
    if (!g.matched)
        out.setNull();
    else
        out.setText(std::string_view(&*g.first, std::size_t(g.length())));
}

/// regexp_replace(text, pattern, replacement [, flags]): \1 to \9 and \& in the replacement; flag g for every match,
/// i for any case.
void fnRegexReplace(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    std::string a, b, c, d;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b), r = textOf(*argv[2], c);
    const std::string_view flags = argc > 3 && !argv[3]->isNull() ? textOf(*argv[3], d) : std::string_view();
    const bool global = flags.find('g') != std::string_view::npos;
    const bool icase = flags.find('i') != std::string_view::npos;
    std::string format;
    format.reserve(r.size());
    for (std::size_t i = 0; i < r.size(); ++i) {
        if (r[i] == '\\' && i + 1 < r.size()) {
            const char n = r[++i];
            if (n >= '0' && n <= '9')
                format += '$', format += n;
            else if (n == '&')
                format += "$&";
            else
                format += n;
        } else if (r[i] == '$') {
            format += "$$";
        } else {
            format += r[i];
        }
    }
    const auto how = global ? std::regex_constants::format_default : std::regex_constants::format_first_only;
    std::string result;
    std::regex_replace(std::back_inserter(result), s.begin(), s.end(), compiled(p, icase), format, how);
    out.setText(result);
}

/// SIMILAR TO: the SQL pattern as a regular expression that matches the whole text.
void fnSimilar(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b, c;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    char escape = '\\';
    if (argc > 2 && !argv[2]->isNull()) {
        const std::string_view e = textOf(*argv[2], c);
        escape = e.empty() ? '\0' : e[0];
    }
    std::string re = "^(?:";
    for (std::size_t i = 0; i < p.size(); ++i) {
        const char ch = p[i];
        if (escape && ch == escape && i + 1 < p.size()) {
            re += '\\';
            re += p[++i];
        } else if (ch == '%') {
            re += ".*";
        } else if (ch == '_') {
            re += '.';
        } else if (ch == '.' || ch == '^' || ch == '$' || ch == '\\') {
            re += '\\';
            re += ch;
        } else {
            re += ch;
        }
    }
    re += ")$";
    out.setInteger(std::regex_search(s.begin(), s.end(), compiled(re, false)));
}

// ------------------------------------------------------------- strings ----

/// substring and substr: a start before 1 counts characters before the text, as PostgreSQL does it.
void fnSubstr(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::int64_t from = argv[1]->toInteger();
    std::int64_t end = INT64_MAX;
    if (argc > 2) {
        const std::int64_t count = argv[2]->toInteger();
        if (count < 0)
            fail("negative substring length not allowed");
        end = from + count;
    }
    if (from < 1)
        from = 1;
    if (end <= from) {
        out.setText("");
        return;
    }
    if (argv[0]->type() == Type::Blob) {
        const BlobView b = argv[0]->blob();
        const std::size_t lo = std::min<std::size_t>(std::size_t(from - 1), b.size());
        const std::size_t hi = end == INT64_MAX ? b.size() : std::min<std::size_t>(std::size_t(end - 1), b.size());
        out = Value::blob(b.data() + lo, hi - lo);
        return;
    }
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::size_t lo = offsetOf(s, std::size_t(from - 1));
    const std::size_t hi = end == INT64_MAX ? s.size() : offsetOf(s, std::size_t(end - 1));
    out.setText(s.substr(lo, hi - lo));
}

void fnOverlay(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), with = textOf(*argv[1], b);
    const std::int64_t from = std::max<std::int64_t>(1, argv[2]->toInteger());
    const std::int64_t count = argc > 3 ? argv[3]->toInteger() : std::int64_t(chars(with));
    const std::size_t lo = offsetOf(s, std::size_t(from - 1));
    const std::size_t hi = offsetOf(s, std::size_t(std::max<std::int64_t>(from - 1 + count, from - 1)));
    std::string r(s.substr(0, lo));
    r += with;
    r += s.substr(hi);
    out.setText(r);
}

void extreme(FuncContext& ctx, int argc, Args argv, Value& out, int sign)
{
    const Value* best = nullptr;
    for (int i = 0; i < argc; ++i) {
        if (argv[i]->isNull())
            continue;
        if (!best || compareValues(*argv[i], *best, ctx.collation) * sign > 0)
            best = argv[i];
    }
    if (best)
        out = *best;
    else
        out.setNull();
}

void fnGreatest(FuncContext& ctx, int argc, Args argv, Value& out)
{
    extreme(ctx, argc, argv, out, 1);
}

void fnLeast(FuncContext& ctx, int argc, Args argv, Value& out)
{
    extreme(ctx, argc, argv, out, -1);
}

void fnSplitPart(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), sep = textOf(*argv[1], b);
    const std::int64_t n = argv[2]->toInteger();
    if (n == 0)
        fail("field position must not be zero");
    std::vector<std::string_view> parts;
    if (sep.empty()) {
        parts.push_back(s);
    } else {
        std::size_t from = 0;
        for (;;) {
            const std::size_t hit = s.find(sep, from);
            parts.push_back(s.substr(from, hit == std::string_view::npos ? std::string_view::npos : hit - from));
            if (hit == std::string_view::npos)
                break;
            from = hit + sep.size();
        }
    }
    const std::int64_t k = n > 0 ? n - 1 : std::int64_t(parts.size()) + n;
    if (k < 0 || k >= std::int64_t(parts.size()))
        out.setText("");
    else
        out.setText(parts[std::size_t(k)]);
}

void pad(int argc, Args argv, Value& out, bool left)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a);
    const std::int64_t len = argv[1]->toInteger();
    const std::string_view fill = argc > 2 ? textOf(*argv[2], b) : std::string_view(" ");
    if (len <= 0) {
        out.setText("");
        return;
    }
    const std::size_t have = chars(s);
    if (have >= std::size_t(len)) {
        out.setText(s.substr(0, offsetOf(s, std::size_t(len))));
        return;
    }
    if (fill.empty()) {
        out.setText(s);
        return;
    }
    std::string padding;
    const std::size_t need = std::size_t(len) - have;
    const std::size_t fillChars = chars(fill);
    for (std::size_t k = 0; k < need; ++k) {
        const std::size_t c = k % fillChars;
        const std::size_t lo = offsetOf(fill, c), hi = offsetOf(fill, c + 1);
        padding.append(fill.substr(lo, hi - lo));
    }
    out.setText(left ? padding + std::string(s) : std::string(s) + padding);
}

void fnLpad(FuncContext&, int argc, Args argv, Value& out)
{
    pad(argc, argv, out, true);
}

void fnRpad(FuncContext&, int argc, Args argv, Value& out)
{
    pad(argc, argv, out, false);
}

void fnInitcap(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string s = argv[0]->toText();
    bool start = true;
    for (char& c : s) {
        const bool alnum = std::isalnum(static_cast<unsigned char>(c)) || (static_cast<unsigned char>(c) & 0x80);
        if (alnum)
            c = start ? upperAscii(c) : lowerAscii(c);
        start = !alnum;
    }
    out.setText(s);
}

void fnRepeat(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = argv[1]->toInteger();
    if (n <= 0 || s.empty()) {
        out.setText("");
        return;
    }
    if (double(s.size()) * double(n) > 1e9)
        fail("requested length too large");
    std::string r;
    r.reserve(s.size() * std::size_t(n));
    for (std::int64_t k = 0; k < n; ++k)
        r += s;
    out.setText(r);
}

void fnReverse(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    std::string r;
    r.reserve(s.size());
    std::size_t end = s.size();
    while (end > 0) {
        std::size_t begin = end - 1;
        while (begin > 0 && (static_cast<unsigned char>(s[begin]) & 0xC0) == 0x80)
            --begin;
        r.append(s.substr(begin, end - begin));
        end = begin;
    }
    out.setText(r);
}

void fnLeft(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = argv[1]->toInteger();
    const std::int64_t have = std::int64_t(chars(s));
    const std::int64_t take = n >= 0 ? std::min(n, have) : std::max<std::int64_t>(0, have + n);
    out.setText(s.substr(0, offsetOf(s, std::size_t(take))));
}

void fnRight(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = argv[1]->toInteger();
    const std::int64_t have = std::int64_t(chars(s));
    const std::int64_t take = n >= 0 ? std::min(n, have) : std::max<std::int64_t>(0, have + n);
    out.setText(s.substr(offsetOf(s, std::size_t(have - take))));
}

void fnChr(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const std::int64_t c = argv[0]->toInteger();
    if (c <= 0 || c > 0x10FFFF)
        fail(c == 0 ? "null character not permitted" : "requested character too large for encoding: " + std::to_string(c));
    std::string s;
    appendUtf8(s, std::uint32_t(c));
    out.setText(s);
}

void fnAscii(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    std::size_t i = 0;
    out.setInteger(s.empty() ? 0 : std::int64_t(utf8Next(s, i)));
}

/// MD5 (RFC 1321), for md5(text).
std::string md5Hex(std::string_view data)
{
    static const std::uint32_t kK[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int kS[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                               14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                               4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    std::uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    std::string msg(data);
    const std::uint64_t bits = std::uint64_t(data.size()) * 8;
    msg += char(0x80);
    while (msg.size() % 64 != 56)
        msg += char(0);
    for (int k = 0; k < 8; ++k)
        msg += char((bits >> (8 * k)) & 0xff);
    for (std::size_t off = 0; off < msg.size(); off += 64) {
        std::uint32_t w[16];
        for (int k = 0; k < 16; ++k) {
            const auto* p = reinterpret_cast<const unsigned char*>(msg.data() + off + 4 * std::size_t(k));
            w[k] = std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int k = 0; k < 64; ++k) {
            std::uint32_t f;
            int g;
            if (k < 16) {
                f = (b & c) | (~b & d);
                g = k;
            } else if (k < 32) {
                f = (d & b) | (~d & c);
                g = (5 * k + 1) % 16;
            } else if (k < 48) {
                f = b ^ c ^ d;
                g = (3 * k + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * k) % 16;
            }
            const std::uint32_t t = d;
            d = c;
            c = b;
            const std::uint32_t x = a + f + kK[k] + w[g];
            b = b + ((x << kS[k]) | (x >> (32 - kS[k])));
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    for (const std::uint32_t v : h)
        for (int k = 0; k < 4; ++k) {
            const unsigned byte = (v >> (8 * k)) & 0xff;
            out += kHex[byte >> 4];
            out += kHex[byte & 15];
        }
    return out;
}

std::string_view bytesOf(const Value& v, std::string& scratch)
{
    if (v.type() == Type::Blob) {
        const BlobView b = v.blob();
        return std::string_view(reinterpret_cast<const char*>(b.data()), b.size());
    }
    return textOf(v, scratch);
}

void fnMd5(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    out.setText(md5Hex(bytesOf(*argv[0], scratch)));
}

void fnToHex(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    char buf[24];
    std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(argv[0]->toInteger()));
    out.setText(buf);
}

const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void fnEncode(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a;
    const std::string_view data = bytesOf(*argv[0], a);
    const std::string format = toLower(argv[1]->toText());
    std::string r;
    if (format == "hex") {
        static const char kHex[] = "0123456789abcdef";
        for (const char c : data) {
            r += kHex[static_cast<unsigned char>(c) >> 4];
            r += kHex[static_cast<unsigned char>(c) & 15];
        }
    } else if (format == "base64") {
        std::size_t i = 0;
        for (; i + 2 < data.size(); i += 3) {
            const unsigned v = unsigned(static_cast<unsigned char>(data[i])) << 16 |
                               unsigned(static_cast<unsigned char>(data[i + 1])) << 8 | static_cast<unsigned char>(data[i + 2]);
            r += kB64[v >> 18];
            r += kB64[(v >> 12) & 63];
            r += kB64[(v >> 6) & 63];
            r += kB64[v & 63];
        }
        if (i < data.size()) {
            unsigned v = unsigned(static_cast<unsigned char>(data[i])) << 16;
            if (i + 1 < data.size())
                v |= unsigned(static_cast<unsigned char>(data[i + 1])) << 8;
            r += kB64[v >> 18];
            r += kB64[(v >> 12) & 63];
            r += i + 1 < data.size() ? kB64[(v >> 6) & 63] : '=';
            r += '=';
        }
    } else if (format == "escape") {
        for (const char c : data) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u == '\\') {
                r += "\\\\";
            } else if (u < 32 || u > 126) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\%03o", u);
                r += buf;
            } else {
                r += c;
            }
        }
    } else {
        fail("unrecognized encoding: \"" + format + "\"");
    }
    out.setText(r);
}

int hexValue(char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::string decodeHex(std::string_view s)
{
    std::string r;
    r.reserve(s.size() / 2);
    for (std::size_t i = 0; i < s.size();) {
        if (std::isspace(static_cast<unsigned char>(s[i]))) {
            ++i;
            continue;
        }
        const int hi = hexValue(s[i]), lo = i + 1 < s.size() ? hexValue(s[i + 1]) : -1;
        if (hi < 0 || lo < 0)
            fail("invalid hexadecimal data");
        r += char(hi << 4 | lo);
        i += 2;
    }
    return r;
}

void fnDecode(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a;
    const std::string_view s = textOf(*argv[0], a);
    const std::string format = toLower(argv[1]->toText());
    std::string r;
    if (format == "hex") {
        r = decodeHex(s);
    } else if (format == "base64") {
        unsigned v = 0;
        int n = 0;
        for (const char c : s) {
            if (c == '=' || std::isspace(static_cast<unsigned char>(c)))
                continue;
            const char* p = std::strchr(kB64, c);
            if (!p || !c)
                fail("invalid symbol found while decoding base64 sequence");
            v = v << 6 | unsigned(p - kB64);
            if (++n == 4) {
                r += char(v >> 16);
                r += char((v >> 8) & 0xff);
                r += char(v & 0xff);
                v = 0;
                n = 0;
            }
        }
        if (n == 2)
            r += char(v >> 4);
        else if (n == 3)
            r += char(v >> 10), r += char((v >> 2) & 0xff);
    } else if (format == "escape") {
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == '\\') {
                r += '\\';
                ++i;
            } else if (s[i] == '\\' && i + 3 < s.size()) {
                r += char((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
                i += 3;
            } else {
                r += s[i];
            }
        }
    } else {
        fail("unrecognized encoding: \"" + format + "\"");
    }
    out = Value::blob(r.data(), r.size());
}

std::string quoteIdent(std::string_view s)
{
    bool plain = !s.empty() && (std::islower(static_cast<unsigned char>(s[0])) || s[0] == '_');
    for (const char c : s)
        plain = plain && (std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_');
    if (plain)
        return std::string(s);
    std::string r = "\"";
    for (const char c : s) {
        if (c == '"')
            r += '"';
        r += c;
    }
    return r + '"';
}

std::string quoteLiteral(std::string_view s)
{
    std::string r;
    const bool backslash = s.find('\\') != std::string_view::npos;
    if (backslash)
        r += 'E';
    r += '\'';
    for (const char c : s) {
        if (c == '\'' || (backslash && c == '\\'))
            r += c;
        r += c;
    }
    return r + '\'';
}

void fnQuoteIdent(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    out.setText(quoteIdent(textOf(*argv[0], scratch)));
}

void fnQuoteLiteral(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    FuncContext none;
    Value t;
    fnText(none, 1, argv, t);
    out.setText(quoteLiteral(textOf(t, scratch)));
}

void fnQuoteNullable(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setText("NULL");
        return;
    }
    fnQuoteLiteral(ctx, argc, argv, out);
}

/// format(fmt, args...): %s, %I (an identifier), %L (a literal), %%, with an optional position (%2$s).
void fnFormat(FuncContext&, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    std::string scratch;
    const std::string_view f = textOf(*argv[0], scratch);
    std::string r;
    int next = 1;
    for (std::size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') {
            r += f[i];
            continue;
        }
        if (++i >= f.size())
            fail("unterminated format() type specifier");
        if (f[i] == '%') {
            r += '%';
            continue;
        }
        int arg = next;
        std::size_t k = i;
        int pos = 0;
        while (k < f.size() && std::isdigit(static_cast<unsigned char>(f[k])))
            pos = pos * 10 + (f[k++] - '0');
        if (k < f.size() && f[k] == '$' && pos > 0) {
            arg = pos;
            i = k + 1;
        }
        bool leftAlign = false;
        if (i < f.size() && f[i] == '-') {
            leftAlign = true;
            ++i;
        }
        int width = 0;
        while (i < f.size() && std::isdigit(static_cast<unsigned char>(f[i])))
            width = width * 10 + (f[i++] - '0');
        if (i >= f.size())
            fail("unterminated format() type specifier");
        const char type = f[i];
        if (arg >= argc)
            fail("too few arguments for format()");
        next = arg + 1;
        const Value& v = *argv[arg];
        std::string piece;
        std::string s2;
        FuncContext none;
        Value t;
        const Value* one[] = {&v};
        if (type == 's') {
            if (!v.isNull()) {
                fnText(none, 1, one, t);
                piece = std::string(textOf(t, s2));
            }
        } else if (type == 'I') {
            if (v.isNull())
                fail("null values cannot be formatted as an SQL identifier");
            piece = quoteIdent(textOf(v, s2));
        } else if (type == 'L') {
            if (v.isNull()) {
                piece = "NULL";
            } else {
                fnText(none, 1, one, t);
                piece = quoteLiteral(textOf(t, s2));
            }
        } else {
            fail(std::string("unrecognized format() type specifier \"") + type + "\"");
        }
        const std::size_t n = chars(piece);
        if (std::size_t(width) > n) {
            const std::string fill(std::size_t(width) - n, ' ');
            piece = leftAlign ? piece + fill : fill + piece;
        }
        r += piece;
    }
    out.setText(r);
}

void fnStartsWith(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    out.setInteger(s.substr(0, p.size()) == p);
}

void fnTranslate(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    std::string a, b, c;
    const std::string_view s = textOf(*argv[0], a), from = textOf(*argv[1], b), to = textOf(*argv[2], c);
    std::vector<std::uint32_t> fromCp, toCp;
    for (std::size_t i = 0; i < from.size();)
        fromCp.push_back(utf8Next(from, i));
    for (std::size_t i = 0; i < to.size();)
        toCp.push_back(utf8Next(to, i));
    std::string r;
    for (std::size_t i = 0; i < s.size();) {
        const std::uint32_t cp = utf8Next(s, i);
        const auto it = std::find(fromCp.begin(), fromCp.end(), cp);
        if (it == fromCp.end()) {
            appendUtf8(r, cp);
            continue;
        }
        const std::size_t k = std::size_t(it - fromCp.begin());
        if (k < toCp.size())
            appendUtf8(r, toCp[k]);
    }
    out.setText(r);
}

void fnBitLength(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    out.setInteger(std::int64_t(bytesOf(*argv[0], scratch).size()) * 8);
}

void fnBtrim(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (argc == 1)
        builtin(ctx, "trim", {argv[0]}, out);
    else
        builtin(ctx, "trim", {argv[0], argv[1]}, out);
}

// ---------------------------------------------------------------- misc ----

std::mt19937_64& rng()
{
    thread_local std::mt19937_64 g{std::random_device{}()};
    return g;
}

void fnRandom(FuncContext&, int, Args, Value& out)
{
    out.setReal(double(rng()() >> 11) * (1.0 / 9007199254740992.0));
}

void fnUuid(FuncContext&, int, Args, Value& out)
{
    std::uint64_t hi = rng()(), lo = rng()();
    hi = (hi & ~std::uint64_t(0xF000)) | 0x4000;                   // version 4
    lo = (lo & ~(std::uint64_t(0xC) << 60)) | (std::uint64_t(0x8) << 60);  // variant
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08llx-%04llx-%04llx-%04llx-%012llx", static_cast<unsigned long long>(hi >> 32),
                  static_cast<unsigned long long>((hi >> 16) & 0xFFFF), static_cast<unsigned long long>(hi & 0xFFFF),
                  static_cast<unsigned long long>(lo >> 48), static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFull));
    out.setText(buf);
}

void fnCastUuid(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string scratch;
    const std::string_view s = trimmed(textOf(*argv[0], scratch));
    std::string hex;
    for (const char c : s) {
        if (c == '-' || c == '{' || c == '}')
            continue;
        if (hexValue(c) < 0) {
            hex.clear();
            break;
        }
        hex += lowerAscii(c);
    }
    if (hex.size() != 32)
        fail("invalid input syntax for type uuid: \"" + std::string(s) + "\"");
    out.setText(hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" + hex.substr(16, 4) + "-" +
                hex.substr(20));
}

void fnBytea(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    if (argv[0]->type() == Type::Blob) {
        out = *argv[0];
        return;
    }
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    if (s.size() >= 2 && s[0] == '\\' && (s[1] == 'x' || s[1] == 'X')) {
        const std::string r = decodeHex(s.substr(2));
        out = Value::blob(r.data(), r.size());
        return;
    }
    out = Value::blob(s.data(), s.size());
}

void fnJson(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const bool binary = argc > 1 && argv[1]->toInteger() != 0;
    Value valid;
    try {
        builtin(ctx, "json", {argv[0]}, valid);
    } catch (const Error&) {
        fail("invalid input syntax for type json");
    }
    if (binary) {
        out = valid;
        return;
    }
    // json keeps the text as it was written.
    out = *argv[0];
    out.setSubtype(valid.subtype());
}

void fnCbrt(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    out.setReal(std::cbrt(argv[0]->toReal()));
}

void fnDiv(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const double b = argv[1]->toReal();
    if (b == 0)
        fail("division by zero");
    const double q = std::trunc(argv[0]->toReal() / b);
    std::int64_t i = 0;
    if (realIsExactInt(q, i))
        out.setInteger(i);
    else
        out.setReal(q);
}

void fnMod(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    if (argv[0]->type() == Type::Integer && argv[1]->type() == Type::Integer) {
        const std::int64_t b = argv[1]->integer();
        if (b == 0)
            fail("division by zero");
        out.setInteger(b == -1 ? 0 : argv[0]->integer() % b);
        return;
    }
    const double b = argv[1]->toReal();
    if (b == 0)
        fail("division by zero");
    out.setReal(std::fmod(argv[0]->toReal(), b));
}

void fnTrunc(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const std::int64_t n = argc > 1 ? argv[1]->toInteger() : 0;
    if (argv[0]->type() == Type::Integer && n >= 0) {
        out = *argv[0];
        return;
    }
    const double f = std::pow(10.0, double(n));
    const double r = std::trunc(argv[0]->toReal() * f) / f;
    std::int64_t i = 0;
    if (n <= 0 && realIsExactInt(r, i))
        out.setInteger(i);
    else
        out.setReal(r);
}

void fnFactorial(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const std::int64_t n = argv[0]->toInteger();
    if (n < 0)
        fail("factorial of a negative number is undefined");
    if (n > 20)
        fail("value out of range: overflow");
    std::int64_t r = 1;
    for (std::int64_t k = 2; k <= n; ++k)
        r *= k;
    out.setInteger(r);
}

std::int64_t gcd(std::int64_t a, std::int64_t b) noexcept
{
    a = a < 0 ? -a : a;
    b = b < 0 ? -b : b;
    while (b) {
        const std::int64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

void fnGcd(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    out.setInteger(gcd(argv[0]->toInteger(), argv[1]->toInteger()));
}

void fnLcm(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const std::int64_t a = argv[0]->toInteger(), b = argv[1]->toInteger();
    const std::int64_t g = gcd(a, b);
    out.setInteger(g == 0 ? 0 : std::abs(a / g * b));
}

void fnTypeof(FuncContext&, int, Args argv, Value& out)
{
    switch (argv[0]->type()) {
        case Type::Null: out.setText("unknown"); break;
        case Type::Integer: out.setText("integer"); break;
        case Type::Real: out.setText("double precision"); break;
        case Type::Blob: out.setText("bytea"); break;
        case Type::Datetime: out.setText("timestamp without time zone"); break;
        default: out.setText(argv[0]->subtype() ? "json" : "text"); break;
    }
}

void fnVersion(FuncContext&, int, Args, Value& out)
{
    out.setText("PostgreSQL 16.0 (libsql)");
}

void fnCurrentDatabase(FuncContext&, int, Args, Value& out)
{
    out.setText("main");
}

void fnCurrentSchema(FuncContext&, int, Args, Value& out)
{
    out.setText("public");
}

void fnUser(FuncContext&, int, Args, Value& out)
{
    out.setText("libsql");
}

void fnBackendPid(FuncContext&, int, Args, Value& out)
{
    out.setInteger(std::int64_t(std::hash<std::thread::id>()(std::this_thread::get_id()) & 0x3FFFFF));
}

void fnTxid(FuncContext&, int, Args, Value& out)
{
    thread_local std::int64_t next = 1;
    out.setInteger(next++);
}

/// The settings that SHOW and current_setting() read when no SET gave them.
const char* defaultSetting(std::string_view name)
{
    static const char* const kDefaults[][2] = {
        {"server_version", "16.0"},     {"server_version_num", "160000"}, {"server_encoding", "UTF8"},
        {"client_encoding", "UTF8"},    {"timezone", "UTC"},              {"datestyle", "ISO, MDY"},
        {"intervalstyle", "postgres"},  {"standard_conforming_strings", "on"}, {"search_path", "\"$user\", public"},
        {"transaction_isolation", "serializable"}, {"default_transaction_isolation", "serializable"},
        {"application_name", ""},       {"integer_datetimes", "on"},      {"max_identifier_length", "63"},
        {"lc_collate", "C"},            {"lc_ctype", "C"},                {"is_superuser", "on"},
        {"statement_timeout", "0"},     {"lock_timeout", "0"},            {"extra_float_digits", "1"},
    };
    for (const auto& d : kDefaults)
        if (equalsNoCase(name, d[0]))
            return d[1];
    return nullptr;
}

void fnCurrentSetting(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const std::string name = toLower(argv[0]->toText());
    if (ctx.conn) {
        const auto& settings = ctx.conn->tsql.settings;
        const auto it = settings.find(name);
        if (it != settings.end()) {
            out.setText(it->second);
            return;
        }
    }
    if (const char* d = defaultSetting(name)) {
        out.setText(d);
        return;
    }
    if (argc > 1 && argv[1]->truthy()) {
        out.setNull();
        return;
    }
    fail("unrecognized configuration parameter \"" + name + "\"");
}

void fnSetConfig(FuncContext& ctx, int, Args argv, Value& out)
{
    if (argv[0]->isNull())
        fail("SET requires parameter name");
    const std::string name = toLower(argv[0]->toText());
    const std::string value = argv[1]->isNull() ? std::string() : argv[1]->toText();
    if (ctx.conn)
        ctx.conn->tsql.settings[name] = value;
    out.setText(value);
}

void fnResetSetting(FuncContext& ctx, int, Args argv, Value& out)
{
    if (ctx.conn && !argv[0]->isNull()) {
        const std::string name = toLower(argv[0]->toText());
        if (name == "all")
            ctx.conn->tsql.settings.clear();
        else
            ctx.conn->tsql.settings.erase(name);
    }
    out.setNull();
}

/// TRUNCATE ... RESTART IDENTITY: the next key of the table is 1 again. The statement runs after the rows went.
void fnRestartIdentity(FuncContext& ctx, int, Args argv, Value& out)
{
    out.setNull();
    if (!ctx.conn || !ctx.conn->tsql.session || argv[0]->isNull())
        return;
    Session& s = *ctx.conn->tsql.session;
    if (s.stores.empty() || !s.stores[0].catalog)
        return;
    Catalog& cat = s.catalog(0);
    const std::string name = argv[0]->toText();
    if (const Table* t = cat.findTable(name))
        cat.setSequence(*t, 0);
}

// ------------------------------------------------------------ sequences ----
//
// A sequence is a schema object of the main database; its value is a record of its own, written in the transaction
// that calls nextval() (so, unlike PostgreSQL, a rolled-back nextval() gives its value again). A SERIAL or IDENTITY
// column has the implicit sequence <table>_<column>_seq: its value is the table's next key.

Catalog& mainCatalog(FuncContext& ctx)
{
    if (!ctx.conn || !ctx.conn->tsql.session || ctx.conn->tsql.session->stores.empty() ||
        !ctx.conn->tsql.session->stores[0].catalog)
        fail("sequence functions need a database");
    return ctx.conn->tsql.session->catalog(0);
}

/// The name of a sequence as regclass text reads it: 'public.s', '"S"', 's'.
std::string relationName(const Value& v)
{
    const std::string text = v.toText();
    std::string part;
    bool quoted = false, inQuotes = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inQuotes) {
            if (c == '"' && i + 1 < text.size() && text[i + 1] == '"') {
                part += '"';
                ++i;
            } else if (c == '"') {
                inQuotes = false;
            } else {
                part += c;
            }
        } else if (c == '"') {
            inQuotes = quoted = true;
        } else if (c == '.') {
            part.clear();
            quoted = false;
        } else if (c != ' ') {
            part += c;
        }
    }
    return quoted ? part : toLower(part);
}

/// The table and key column of an implicit sequence <table>_<column>_seq.
const Table* implicitSequence(const Catalog& cat, const std::string& name)
{
    if (name.size() < 5 || !equalsNoCase(std::string_view(name).substr(name.size() - 4), "_seq"))
        return nullptr;
    for (const auto& t : cat.schema().tables) {
        if (t->rowidAlias < 0 || !t->autoincrement)
            continue;
        const std::string want = t->name + "_" + t->columns[std::size_t(t->rowidAlias)].name + "_seq";
        if (equalsNoCase(want, name))
            return t.get();
    }
    return nullptr;
}

[[noreturn]] void noSequence(const std::string& name)
{
    throw Error(ErrorCode::NoSuchTable, "relation \"" + name + "\" does not exist");
}

void rememberValue(FuncContext& ctx, const std::string& name, std::int64_t v)
{
    auto& ts = ctx.conn->tsql;
    ts.currval[toLower(name)] = v;
    ts.lastval = v;
    ts.lastvalSet = true;
}

void fnNextval(FuncContext& ctx, int, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    Catalog& cat = mainCatalog(ctx);
    const std::string name = relationName(*argv[0]);
    if (cat.readOnly())
        throw Error(ErrorCode::ReadOnly, "cannot execute nextval() in a read-only transaction");
    std::int64_t v;
    if (const Sequence* q = cat.findSequence(name)) {
        const auto [at, called] = cat.sequenceValue(*q);
        v = at;
        if (called) {
            const bool over = base::addOverflow(at, q->increment, &v);
            if (q->increment > 0 && (over || v > q->maxValue)) {
                if (!q->cycle)
                    fail("nextval: reached maximum value of sequence \"" + q->name + "\" (" +
                         std::to_string(q->maxValue) + ")");
                v = q->minValue;
            } else if (q->increment < 0 && (over || v < q->minValue)) {
                if (!q->cycle)
                    fail("nextval: reached minimum value of sequence \"" + q->name + "\" (" +
                         std::to_string(q->minValue) + ")");
                v = q->maxValue;
            }
        }
        cat.setSequenceValue(*q, v, true);
        rememberValue(ctx, q->name, v);
    } else if (const Table* t = implicitSequence(cat, name)) {
        v = cat.nextRowid(*t);
        cat.setSequence(*t, v);
        rememberValue(ctx, name, v);
    } else {
        noSequence(name);
    }
    out.setInteger(v);
}

void fnCurrval(FuncContext& ctx, int, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    Catalog& cat = mainCatalog(ctx);
    const std::string name = relationName(*argv[0]);
    const Sequence* q = cat.findSequence(name);
    if (!q && !implicitSequence(cat, name))
        noSequence(name);
    const auto& seen = ctx.conn->tsql.currval;
    const auto it = seen.find(toLower(q ? q->name : name));
    if (it == seen.end())
        fail("currval of sequence \"" + (q ? q->name : name) + "\" is not yet defined in this session");
    out.setInteger(it->second);
}

void fnLastval(FuncContext& ctx, int, Args, Value& out)
{
    if (!ctx.conn || !ctx.conn->tsql.lastvalSet)
        fail("lastval is not yet defined in this session");
    out.setInteger(ctx.conn->tsql.lastval);
}

void fnSetval(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull() || argv[1]->isNull() || (argc > 2 && argv[2]->isNull())) {
        out.setNull();
        return;
    }
    Catalog& cat = mainCatalog(ctx);
    const std::string name = relationName(*argv[0]);
    const std::int64_t v = argv[1]->toInteger();
    const bool called = argc < 3 || argv[2]->toInteger() != 0;
    if (cat.readOnly())
        throw Error(ErrorCode::ReadOnly, "cannot execute setval() in a read-only transaction");
    if (const Sequence* q = cat.findSequence(name)) {
        if (v < q->minValue || v > q->maxValue)
            fail("setval: value " + std::to_string(v) + " is out of bounds for sequence \"" + q->name + "\" (" +
                 std::to_string(q->minValue) + ".." + std::to_string(q->maxValue) + ")");
        cat.setSequenceValue(*q, v, called);
        if (called) {
            auto& seen = ctx.conn->tsql.currval;
            seen[toLower(q->name)] = v;
        }
    } else if (const Table* t = implicitSequence(cat, name)) {
        if (v < 1)
            fail("setval: value " + std::to_string(v) + " is out of bounds for sequence \"" + name + "\" (1.." +
                 std::to_string(std::numeric_limits<std::int64_t>::max()) + ")");
        cat.setSequence(*t, called ? v : v - 1);
        if (called)
            ctx.conn->tsql.currval[toLower(name)] = v;
    } else {
        noSequence(name);
    }
    out.setInteger(v);
}

// ------------------------------------------------------- enum types and domains ---

std::string sqlQuoted(std::string_view v)
{
    std::string q = "'";
    for (const char c : v)
        q += c == '\'' ? std::string("''") : std::string(1, c);
    return q + "'";
}

std::string identQuoted(std::string_view v)
{
    std::string q = "\"";
    for (const char c : v)
        q += c == '"' ? std::string("\"\"") : std::string(1, c);
    return q + "\"";
}

[[noreturn]] void noType(const std::string& name)
{
    throw Error(ErrorCode::NoSuchTable, "type \"" + name + "\" does not exist");
}

/// The columns of the tables of `cat` whose type is `t`.
std::vector<std::pair<const Table*, const Column*>> typeUsers(const Catalog& cat, const UserType& t)
{
    std::vector<std::pair<const Table*, const Column*>> out;
    for (const auto& tb : cat.schema().tables)
        for (const Column& c : tb->columns)
            if (c.userType == &t || (!c.userType && equalsNoCase(c.declType, t.name)))
                out.emplace_back(tb.get(), &c);
    return out;
}

/// Tokens of the text that pg_type_ddl reads, with the words it looks for.
struct DdlReader
{
    const std::string& text;
    std::vector<Token> toks;
    std::size_t at = 0;

    explicit DdlReader(const std::string& t) : text(t), toks(tokenize(t)) {}
    bool end() const { return at >= toks.size() || toks[at].kind == Tok::End; }
    const Token& cur() const { return toks[std::min(at, toks.size() - 1)]; }
    bool word(std::string_view w)
    {
        if (!end() && toks[at].isKeyword(w)) {
            ++at;
            return true;
        }
        return false;
    }
    bool punct(std::string_view p)
    {
        if (!end() && toks[at].kind == Tok::Punct && toks[at].text == p) {
            ++at;
            return true;
        }
        return false;
    }
    [[noreturn]] void bad() const
    {
        std::string near = end() ? "end of input" : cur().text.empty() ? cur().value.toText() : cur().text;
        throw Error(ErrorCode::SyntaxError, "syntax error at or near \"" + near + "\"");
    }
    void expect(std::string_view w)
    {
        if (!word(w))
            bad();
    }
    std::string string()
    {
        if (end() || toks[at].kind != Tok::String)
            bad();
        return toks[at++].value.toText();
    }
    std::string ident()
    {
        if (end() || toks[at].kind != Tok::Identifier)
            bad();
        return toks[at++].text;
    }
    /// The text of a balanced parenthesized expression; the parentheses are read.
    std::string parenthesized()
    {
        if (!punct("("))
            bad();
        const std::uint32_t from = end() ? std::uint32_t(text.size()) : cur().offset;
        int depth = 1;
        std::uint32_t to = from;
        while (!end()) {
            if (cur().kind == Tok::Punct && cur().text == "(")
                ++depth;
            else if (cur().kind == Tok::Punct && cur().text == ")" && --depth == 0) {
                to = cur().offset;
                ++at;
                return text.substr(from, to - from);
            }
            ++at;
        }
        bad();
    }
    /// The text up to one of `stops` (a word at depth 0), or the end.
    std::string until(std::initializer_list<std::string_view> stops)
    {
        const std::uint32_t from = end() ? std::uint32_t(text.size()) : cur().offset;
        std::uint32_t to = from;
        int depth = 0;
        while (!end()) {
            if (depth == 0) {
                bool stop = false;
                for (const std::string_view s : stops)
                    stop = stop || cur().isKeyword(s);
                if (stop)
                    break;
            }
            if (cur().kind == Tok::Punct && cur().text == "(")
                ++depth;
            else if (cur().kind == Tok::Punct && cur().text == ")")
                --depth;
            to = cur().offset + cur().length;
            ++at;
        }
        return text.substr(from, to - from);
    }
};

/// An expression must parse: CHECK (...) and DEFAULT.
void checkExpression(const std::string& sql)
{
    (void)parseOne("SELECT " + sql);
}

/// The name of a domain's next unnamed CHECK: d_check, d_check1, ...
std::string domainCheckName(const UserType& d)
{
    const std::string stem = d.name + "_check";
    for (int n = 0;; ++n) {
        const std::string name = n ? stem + std::to_string(n) : stem;
        bool taken = false;
        for (const Check& c : d.checks)
            taken = taken || equalsNoCase(c.name, name);
        if (!taken)
            return name;
    }
}

/// A DO block that fails when a row of a column of domain `d` meets `cond(column name)`, and then calls
/// pg_type_ddl(action, name, 2, text) to make the change.
template <class Cond>
std::string validated(const Catalog& cat, const UserType& d, Cond cond, const std::string& message,
                      const std::string& action, const std::string& text)
{
    std::string body = "BEGIN ";
    for (const auto& [t, c] : typeUsers(cat, d)) {
        std::string escaped;
        for (const char ch : "column \"" + c->name + "\" of table \"" + t->name + "\" " + message)
            escaped += ch == '%' ? std::string("%%") : std::string(1, ch);
        body += "IF EXISTS (SELECT 1 FROM " + identQuoted(t->name) + " WHERE " + cond(c->name) +
                ") THEN RAISE EXCEPTION " + sqlQuoted(escaped) + "; END IF; ";
    }
    body += "PERFORM pg_type_ddl(" + sqlQuoted(action) + ", " + sqlQuoted(d.name) + ", 2, " + sqlQuoted(text) +
            "); END";
    std::string tag = "$pgt$";
    while (body.find(tag) != std::string::npos)
        tag.insert(tag.size() - 1, "x");
    return "DO " + tag + body + tag;
}

/// CREATE TYPE ... AS ENUM, CREATE DOMAIN, ALTER and DROP of them. The parser hands over the rest of the statement as
/// text. The value is SQL to run after, which checks the rows a new rule of a domain is for, or NULL.
void fnTypeDdl(FuncContext& ctx, int, Args argv, Value& out)
{
    out.setNull();
    Catalog& cat = mainCatalog(ctx);
    const std::string action = argv[0]->toText();
    const std::string name = argv[1]->toText();
    const std::int64_t flag = argv[2]->toInteger();
    const std::string text = argv[3]->toText();
    DdlReader in(text);
    if (cat.readOnly())
        throw Error(ErrorCode::ReadOnly, "cannot execute " + action + " in a read-only transaction");
    const auto exists = [&](const std::string& n) {
        if (cat.findType(n))
            throw Error(ErrorCode::TableExists, "type \"" + n + "\" already exists");
    };
    if (action == "type" || action == "domain") {
        exists(name);
        UserType t;
        t.name = name;
        t.id = cat.newId();
        if (action == "type") {
            if (!in.word("AS"))
                throw Error(ErrorCode::Unsupported, "a shell type (CREATE TYPE with no definition) is not supported");
            if (in.word("RANGE"))
                throw Error(ErrorCode::Unsupported, "range types are not supported");
            if (!in.word("ENUM"))
                throw Error(ErrorCode::Unsupported, "composite types are not supported; CREATE TYPE ... AS ENUM is");
            if (!in.punct("("))
                in.bad();
            if (!in.punct(")")) {
                do {
                    std::string label = in.string();
                    if (label.size() > 63)
                        fail("invalid enum label \"" + label + "\"");
                    if (t.labelIndex(label) >= 0)
                        fail("enum labels must be unique");
                    t.labels.push_back(std::move(label));
                } while (in.punct(","));
                if (!in.punct(")"))
                    in.bad();
            }
        } else {
            t.isEnum = false;
            in.word("AS");
            t.baseType = in.until({"DEFAULT", "CONSTRAINT", "NOT", "NULL", "CHECK", "COLLATE"});
            if (t.baseType.empty())
                in.bad();
            if (cat.findType(t.baseType))
                throw Error(ErrorCode::Unsupported, "a domain over an enum type or another domain is not supported");
            t.base = pgStoreTypeOf(t.baseType);
            while (!in.end()) {
                std::string cname;
                if (in.word("CONSTRAINT"))
                    cname = in.ident();
                if (in.word("COLLATE")) {
                    in.ident();
                } else if (in.word("DEFAULT")) {
                    t.defaultSql = in.until({"CONSTRAINT", "NOT", "NULL", "CHECK", "COLLATE"});
                    checkExpression(t.defaultSql);
                } else if (in.word("NOT")) {
                    in.expect("NULL");
                    t.notNull = true;
                } else if (in.word("NULL")) {
                    t.notNull = false;
                } else if (in.word("CHECK")) {
                    Check c;
                    c.sql = in.parenthesized();
                    checkExpression(c.sql);
                    c.name = cname.empty() ? domainCheckName(t) : cname;
                    t.checks.push_back(std::move(c));
                } else {
                    in.bad();
                }
            }
        }
        if (!in.end())
            in.bad();
        cat.addType(std::move(t));
        return;
    }
    if (action == "drop type" || action == "drop domain") {
        const bool cascade = in.word("CASCADE");
        if (!cascade)
            in.word("RESTRICT");
        std::vector<std::string> names;
        for (std::size_t from = 0; from <= name.size();) {
            const std::size_t nl = std::min(name.find('\n', from), name.size());
            names.push_back(name.substr(from, nl - from));
            from = nl + 1;
        }
        for (const std::string& n : names) {
            const UserType* t = cat.findType(n);
            if (!t) {
                if (flag)
                    continue;
                noType(n);
            }
            if (action == "drop domain" && t->isEnum)
                fail("\"" + t->name + "\" is not a domain");
            const auto users = typeUsers(cat, *t);
            if (!users.empty()) {
                if (cascade)
                    throw Error(ErrorCode::Unsupported, "DROP ... CASCADE of a type that columns use is not supported");
                throw Error(ErrorCode::ConstraintViolation,
                            "cannot drop type " + t->name + " because other objects depend on it");
            }
        }
        for (const std::string& n : names)
            if (cat.findType(n))
                cat.dropType(n);
        return;
    }
    const UserType* existing = cat.findType(name);
    if (!existing)
        noType(name);
    if (action == "alter domain" && existing->isEnum)
        fail("\"" + existing->name + "\" is not a domain");
    UserType t = *existing;
    if (in.word("RENAME")) {
        if (in.word("TO")) {
            const std::string to = in.ident();
            exists(to);
            if (!typeUsers(cat, *existing).empty())
                throw Error(ErrorCode::Unsupported, "renaming a type that columns use is not supported");
            t.name = to;
        } else if (in.word("VALUE")) {
            throw Error(ErrorCode::Unsupported, "ALTER TYPE ... RENAME VALUE is not supported");
        } else {
            in.bad();
        }
    } else if (t.isEnum) {
        if (!in.word("ADD"))
            throw Error(ErrorCode::Unsupported, "this ALTER TYPE is not supported");
        in.expect("VALUE");
        bool ifNotExists = false;
        if (in.word("IF")) {
            in.expect("NOT");
            in.expect("EXISTS");
            ifNotExists = true;
        }
        std::string label = in.string();
        if (label.size() > 63)
            fail("invalid enum label \"" + label + "\"");
        if (t.labelIndex(label) >= 0) {
            if (ifNotExists)
                return;
            fail("enum label \"" + label + "\" already exists");
        }
        std::size_t pos = t.labels.size();
        const bool before = in.word("BEFORE");
        const bool after = !before && in.word("AFTER");
        if (before || after) {
            const std::string other = in.string();
            const int k = t.labelIndex(other);
            if (k < 0)
                fail("\"" + other + "\" is not an existing enum label");
            pos = std::size_t(k) + (after ? 1 : 0);
        }
        t.labels.insert(t.labels.begin() + std::ptrdiff_t(pos), std::move(label));
    } else if (in.word("SET")) {
        if (in.word("DEFAULT")) {
            t.defaultSql = in.until({});
            checkExpression(t.defaultSql);
        } else {
            in.expect("NOT");
            in.expect("NULL");
            if (flag != 2 && !t.notNull) {
                out.setText(validated(cat, *existing, [](const std::string& c) { return identQuoted(c) + " IS NULL"; }, "contains null values", action, text));
                return;
            }
            t.notNull = true;
        }
    } else if (in.word("DROP")) {
        if (in.word("DEFAULT")) {
            t.defaultSql.clear();
        } else if (in.word("NOT")) {
            in.expect("NULL");
            t.notNull = false;
        } else {
            in.expect("CONSTRAINT");
            bool ifExists = false;
            if (in.word("IF")) {
                in.expect("EXISTS");
                ifExists = true;
            }
            const std::string cname = in.ident();
            auto it = std::find_if(t.checks.begin(), t.checks.end(),
                                   [&](const Check& c) { return equalsNoCase(c.name, cname); });
            if (it == t.checks.end()) {
                if (ifExists)
                    return;
                fail("constraint \"" + cname + "\" of domain \"" + t.name + "\" does not exist");
            }
            t.checks.erase(it);
            in.word("CASCADE") || in.word("RESTRICT");
        }
    } else if (in.word("ADD")) {
        std::string cname;
        if (in.word("CONSTRAINT"))
            cname = in.ident();
        if (in.word("NOT")) {
            in.expect("NULL");
            if (flag != 2 && !t.notNull) {
                out.setText(validated(cat, *existing, [](const std::string& c) { return identQuoted(c) + " IS NULL"; }, "contains null values", action, text));
                return;
            }
            t.notNull = true;
        } else {
            in.expect("CHECK");
            Check c;
            c.sql = in.parenthesized();
            checkExpression(c.sql);
            c.name = cname.empty() ? domainCheckName(t) : cname;
            for (const Check& k : t.checks)
                if (equalsNoCase(k.name, c.name))
                    fail("constraint \"" + c.name + "\" for domain \"" + t.name + "\" already exists");
            const bool notValid = in.word("NOT") && (in.expect("VALID"), true);
            if (flag != 2 && !notValid) {
                const std::string check = c.sql;
                out.setText(validated(
                    cat, *existing, [&](const std::string& col) { return "NOT (" + pgDomainCheckOn(check, col) + ")"; },
                    "contains values that violate the new constraint", action, text));
                return;
            }
            t.checks.push_back(std::move(c));
        }
    } else {
        throw Error(ErrorCode::Unsupported, "this ALTER DOMAIN is not supported");
    }
    if (!in.end())
        in.bad();
    cat.replaceType(name, std::move(t));
}

/// pg_enum_pos(v, labels, type): the position of v among the labels (each followed by a newline), which is how enum
/// values compare and order.
void fnEnumPos(FuncContext&, int, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    const std::string_view labels = argv[1]->text();
    std::string own;
    std::string_view v;
    if (argv[0]->type() == Type::Text) {
        v = argv[0]->text();
    } else {
        own = argv[0]->toText();
        v = own;
    }
    std::int64_t k = 0;
    for (std::size_t from = 0; from < labels.size(); ++k) {
        const std::size_t nl = labels.find('\n', from);
        if (labels.substr(from, nl - from) == v) {
            out.setInteger(k);
            return;
        }
        from = nl + 1;
    }
    throw Error(ErrorCode::TypeMismatch,
                "invalid input value for enum " + argv[2]->toText() + ": \"" + std::string(v) + "\"");
}

const UserType& needType(FuncContext& ctx, const Value& name)
{
    const std::string n = name.toText();
    const UserType* t = mainCatalog(ctx).findType(n);
    if (!t)
        noType(n);
    return *t;
}

/// pg_user_cast(x, type): x as an enum (one of its labels) or a domain (its base type, and NOT NULL).
void fnUserCast(FuncContext& ctx, int, Args argv, Value& out)
{
    const UserType& t = needType(ctx, *argv[1]);
    out = *argv[0];
    if (out.isNull()) {
        if (!t.isEnum && t.notNull)
            throw Error(ErrorCode::ConstraintViolation, "domain " + t.name + " does not allow null values");
        return;
    }
    if (t.isEnum) {
        if (out.type() != Type::Text)
            out = Value(out.toText());
        if (t.labelIndex(out.text()) < 0)
            throw Error(ErrorCode::TypeMismatch,
                        "invalid input value for enum " + t.name + ": \"" + std::string(out.text()) + "\"");
        return;
    }
    pgStoreConvert(t.base, out, ctx);
}

const UserType& needEnum(FuncContext& ctx, const Value& name)
{
    const UserType& t = needType(ctx, name);
    if (!t.isEnum)
        fail(t.name + " is not an enum");
    return t;
}

void fnEnumFirst(FuncContext& ctx, int, Args argv, Value& out)
{
    const UserType& t = needEnum(ctx, *argv[0]);
    if (t.labels.empty())
        out.setNull();
    else
        out.setText(t.labels.front());
}

void fnEnumLast(FuncContext& ctx, int, Args argv, Value& out)
{
    const UserType& t = needEnum(ctx, *argv[0]);
    if (t.labels.empty())
        out.setNull();
    else
        out.setText(t.labels.back());
}

void setArray(Value& out, const std::vector<Value>& items);

/// pg_enum_min(x, labels) and pg_enum_max: by the position of the label.
template <bool Max>
class EnumExtremeState final : public AggregateState
{
public:
    void step(FuncContext&, int, Args argv) override
    {
        if (argv[0]->isNull())
            return;
        const std::string v = argv[0]->toText();
        const std::string_view labels = argv[1]->text();
        int k = 0;
        for (std::size_t from = 0; from < labels.size(); ++k) {
            const std::size_t nl = labels.find('\n', from);
            if (labels.substr(from, nl - from) == v)
                break;
            from = nl + 1;
        }
        if (best_ < 0 || (Max ? k > best_ : k < best_)) {
            best_ = k;
            label_ = v;
        }
    }
    void value(FuncContext&, Value& out) override
    {
        if (best_ < 0)
            out.setNull();
        else
            out.setText(label_);
    }
    void reset() override { best_ = -1; }

private:
    int best_ = -1;
    std::string label_;
};

template <bool Max>
std::unique_ptr<AggregateState> makeEnumExtreme()
{
    return std::make_unique<EnumExtremeState<Max>>();
}

/// pg_enum_range(type [, from, to]): the labels in order, from `from` to `to` (NULL: the first or the last).
void fnEnumRange(FuncContext& ctx, int argc, Args argv, Value& out)
{
    const UserType& t = needEnum(ctx, *argv[0]);
    std::size_t lo = 0, hi = t.labels.size();
    const auto at = [&](const Value& v) {
        const int k = t.labelIndex(v.toText());
        if (k < 0)
            throw Error(ErrorCode::TypeMismatch, "invalid input value for enum " + t.name + ": \"" + v.toText() + "\"");
        return std::size_t(k);
    };
    if (argc > 1 && !argv[1]->isNull())
        lo = at(*argv[1]);
    if (argc > 2 && !argv[2]->isNull())
        hi = at(*argv[2]) + 1;
    std::vector<Value> items;
    for (std::size_t k = lo; k < hi; ++k)
        items.emplace_back(t.labels[k]);
    setArray(out, items);
}

/// pg_get_serial_sequence(table, column): the sequence the column takes its values from, or NULL.
void fnSerialSequence(FuncContext& ctx, int, Args argv, Value& out)
{
    out.setNull();
    if (argv[0]->isNull() || argv[1]->isNull())
        return;
    Catalog& cat = mainCatalog(ctx);
    const std::string table = relationName(*argv[0]);
    const std::string column = argv[1]->toText();
    const Table* t = cat.findTable(table);
    if (!t)
        noSequence(table);
    const int col = t->find(column);
    if (col < 0 || col >= int(t->columns.size()))
        throw Error(ErrorCode::NoSuchColumn,
                    "column \"" + column + "\" of relation \"" + table + "\" does not exist");
    for (const auto& q : cat.schema().sequences) {
        if (equalsNoCase(q->ownerTable, t->name) && equalsNoCase(q->ownerColumn, t->columns[std::size_t(col)].name)) {
            out.setText("public." + q->name);
            return;
        }
    }
    if (col == t->rowidAlias && t->autoincrement)
        out.setText("public." + t->name + "_" + t->columns[std::size_t(col)].name + "_seq");
}

/// The range of AS smallint/integer/bigint.
std::int64_t typeMax(int bits)
{
    return bits == 16 ? 32767 : bits == 32 ? 2147483647 : std::numeric_limits<std::int64_t>::max();
}
std::int64_t typeMin(int bits)
{
    return -typeMax(bits) - 1;
}

/// CREATE, ALTER and DROP SEQUENCE: the parser hands the options over as text.
void fnSequenceDdl(FuncContext& ctx, int, Args argv, Value& out)
{
    out.setNull();
    Catalog& cat = mainCatalog(ctx);
    const std::string action = argv[0]->toText();
    const std::string name = argv[1]->toText();
    const bool ifFlag = argv[2]->toInteger() != 0;
    if (action == "drop") {
        // The names, one a line: all must be there before any goes.
        std::vector<std::string> names;
        for (std::size_t from = 0; from <= name.size();) {
            const std::size_t nl = std::min(name.find('\n', from), name.size());
            names.push_back(name.substr(from, nl - from));
            from = nl + 1;
        }
        for (const std::string& n : names) {
            if (!cat.findSequence(n) && !ifFlag)
                throw Error(ErrorCode::NoSuchTable, "sequence \"" + n + "\" does not exist");
        }
        for (const std::string& n : names) {
            if (cat.findSequence(n))
                cat.dropSequence(n);
        }
        return;
    }
    const Sequence* existing = cat.findSequence(name);
    if (action == "create") {
        if (existing || cat.findTable(name) || cat.findView(name) || cat.findIndex(name)) {
            if (ifFlag)
                return;
            throw Error(ErrorCode::TableExists, "relation \"" + name + "\" already exists");
        }
    } else if (!existing) {
        if (ifFlag)
            return;
        noSequence(name);
    }
    Sequence q = existing ? *existing : Sequence();
    if (!existing)
        q.name = name;
    const int oldBits = q.bits;
    bool hasMin = false, hasMax = false, hasStart = false, noMin = false, noMax = false, hasInc = false;
    bool restart = false, restartAt = false;
    std::int64_t restartValue = 0;
    std::string rename;
    const std::vector<Token> toks = tokenize(argv[3]->toText());
    std::size_t at = 0;
    const auto word = [&](std::string_view w) {
        if (at < toks.size() && toks[at].isKeyword(w)) {
            ++at;
            return true;
        }
        return false;
    };
    const auto bad = [&]() -> void {
        const std::string near = at < toks.size() ? toks[at].text.empty() ? toks[at].value.toText() : toks[at].text : "";
        throw Error(ErrorCode::SyntaxError, "syntax error at or near \"" + near + "\"");
    };
    const auto number = [&]() {
        bool negative = false;
        if (at < toks.size() && toks[at].kind == Tok::Punct && (toks[at].text == "-" || toks[at].text == "+")) {
            negative = toks[at].text == "-";
            ++at;
        }
        if (at >= toks.size() || toks[at].kind != Tok::Number || toks[at].value.type() != sql::Type::Integer) {
            if (at < toks.size() && toks[at].kind == Tok::Number && toks[at].minInt && negative) {
                ++at;
                return std::numeric_limits<std::int64_t>::min();
            }
            bad();
        }
        const std::int64_t v = toks[at++].value.toInteger();
        return negative ? -v : v;
    };
    const auto ident = [&]() {
        if (at >= toks.size() || toks[at].kind != Tok::Identifier)
            bad();
        return toks[at++].text;
    };
    while (at < toks.size() && toks[at].kind != Tok::End) {
        if (word("AS")) {
            const std::string type = toLower(ident());
            if (type == "smallint" || type == "int2")
                q.bits = 16;
            else if (type == "integer" || type == "int" || type == "int4")
                q.bits = 32;
            else if (type == "bigint" || type == "int8")
                q.bits = 64;
            else
                fail("sequence type must be smallint, integer, or bigint");
        } else if (word("INCREMENT")) {
            word("BY");
            q.increment = number();
            hasInc = true;
            if (q.increment == 0)
                fail("INCREMENT must not be zero");
        } else if (word("MINVALUE")) {
            q.minValue = number();
            hasMin = true;
        } else if (word("MAXVALUE")) {
            q.maxValue = number();
            hasMax = true;
        } else if (word("NO")) {
            if (word("MINVALUE"))
                noMin = true;
            else if (word("MAXVALUE"))
                noMax = true;
            else if (word("CYCLE"))
                q.cycle = false;
            else
                bad();
        } else if (word("START")) {
            word("WITH");
            q.start = number();
            hasStart = true;
        } else if (word("RESTART")) {
            restart = true;
            if (word("WITH") || (at < toks.size() && (toks[at].kind == Tok::Number || toks[at].kind == Tok::Punct))) {
                restartValue = number();
                restartAt = true;
            }
        } else if (word("CACHE")) {
            q.cache = number();
            if (q.cache < 1)
                fail("CACHE (" + std::to_string(q.cache) + ") must be greater than zero");
        } else if (word("CYCLE")) {
            q.cycle = true;
        } else if (word("OWNED")) {
            if (!word("BY"))
                bad();
            if (word("NONE")) {
                q.ownerTable.clear();
                q.ownerColumn.clear();
            } else {
                std::vector<std::string> parts{ident()};
                while (at < toks.size() && toks[at].kind == Tok::Punct && toks[at].text == ".") {
                    ++at;
                    parts.push_back(ident());
                }
                if (parts.size() < 2)
                    fail("invalid OWNED BY option");
                const Table* t = cat.findTable(parts[parts.size() - 2]);
                if (!t)
                    noSequence(parts[parts.size() - 2]);
                const int col = t->find(parts.back());
                if (col < 0 || col >= int(t->columns.size()))
                    throw Error(ErrorCode::NoSuchColumn, "column \"" + parts.back() + "\" of relation \"" + t->name +
                                                             "\" does not exist");
                q.ownerTable = t->name;
                q.ownerColumn = t->columns[std::size_t(col)].name;
            }
        } else if (action == "alter" && word("RENAME")) {
            if (!word("TO"))
                bad();
            rename = ident();
        } else if (action == "alter" && (word("OWNER") || word("SET"))) {
            // OWNER TO role, SET SCHEMA s, SET LOGGED | UNLOGGED: of no effect here.
            while (at < toks.size() && toks[at].kind != Tok::End)
                ++at;
        } else if (word("NOT") || word("LOGGED") || word("UNLOGGED")) {
        } else {
            bad();
        }
        if (at < toks.size() && toks[at].kind == Tok::Punct && toks[at].text == ",")
            bad();
    }
    if (!rename.empty()) {
        if (cat.findSequence(rename) || cat.findTable(rename) || cat.findView(rename) || cat.findIndex(rename))
            throw Error(ErrorCode::TableExists, "relation \"" + rename + "\" already exists");
        Sequence renamed = q;
        renamed.name = rename;
        cat.replaceSequence(name, std::move(renamed));
        auto& seen = ctx.conn->tsql.currval;
        const auto it = seen.find(toLower(name));
        if (it != seen.end()) {
            const std::int64_t v = it->second;
            seen.erase(it);
            seen[toLower(rename)] = v;
        }
        return;
    }
    // The bounds that were not given follow the direction and the type, as PostgreSQL's do.
    const bool ascending = q.increment > 0;
    if (!hasMin && (!existing || noMin || (oldBits != q.bits && q.minValue == (ascending ? 1 : typeMin(oldBits)))))
        q.minValue = ascending ? 1 : typeMin(q.bits);
    if (noMin)
        q.minValue = ascending ? 1 : typeMin(q.bits);
    if (!hasMax && (!existing || noMax || (oldBits != q.bits && q.maxValue == (ascending ? typeMax(oldBits) : -1))))
        q.maxValue = ascending ? typeMax(q.bits) : -1;
    if (noMax)
        q.maxValue = ascending ? typeMax(q.bits) : -1;
    if (existing && hasInc && !hasMin && !hasMax && !noMin && !noMax && (existing->increment > 0) != ascending) {
        q.minValue = ascending ? 1 : typeMin(q.bits);
        q.maxValue = ascending ? typeMax(q.bits) : -1;
    }
    const auto typeName = [](int bits) { return bits == 16 ? "smallint" : bits == 32 ? "integer" : "bigint"; };
    if (q.minValue < typeMin(q.bits) || q.minValue > typeMax(q.bits))
        fail("MINVALUE (" + std::to_string(q.minValue) + ") is out of range for sequence data type " + typeName(q.bits));
    if (q.maxValue < typeMin(q.bits) || q.maxValue > typeMax(q.bits))
        fail("MAXVALUE (" + std::to_string(q.maxValue) + ") is out of range for sequence data type " + typeName(q.bits));
    if (q.minValue >= q.maxValue)
        fail("MINVALUE (" + std::to_string(q.minValue) + ") must be less than MAXVALUE (" + std::to_string(q.maxValue) +
             ")");
    if (!hasStart && !existing)
        q.start = ascending ? q.minValue : q.maxValue;
    if (q.start < q.minValue)
        fail("START value (" + std::to_string(q.start) + ") cannot be less than MINVALUE (" +
             std::to_string(q.minValue) + ")");
    if (q.start > q.maxValue)
        fail("START value (" + std::to_string(q.start) + ") cannot be greater than MAXVALUE (" +
             std::to_string(q.maxValue) + ")");
    if (restart && !restartAt)
        restartValue = q.start;
    if (restart && (restartValue < q.minValue || restartValue > q.maxValue))
        fail("RESTART value (" + std::to_string(restartValue) + ") cannot be " +
             (restartValue < q.minValue ? "less than MINVALUE (" + std::to_string(q.minValue)
                                        : "greater than MAXVALUE (" + std::to_string(q.maxValue)) +
             ")");
    if (existing) {
        cat.replaceSequence(name, q);
        if (restart)
            cat.setSequenceValue(*cat.findSequence(name), restartValue, false);
    } else {
        q.id = cat.newId();
        cat.addSequence(std::move(q));
    }
}

/// MERGE: a row of the target that two rows of the source would change.
[[noreturn]] void fnMergeTwice(FuncContext&, int, Args, Value&)
{
    fail("MERGE command cannot affect row a second time");
}

void fnSleep(FuncContext&, int, Args argv, Value& out)
{
    const double s = argv[0]->isNull() ? 0 : argv[0]->toReal();
    if (s > 0)
        std::this_thread::sleep_for(std::chrono::microseconds(std::int64_t(std::min(s, 3600.0) * 1e6)));
    out.setNull();
}

// --------------------------------------------------------------- arrays ----
//
// An array is a JSON array. A text in PostgreSQL's form ('{1,2,"a b"}') is read as one too.

/// The elements of an array as values: numbers, texts, NULL; a nested array or object as its JSON text.
bool arrayElements(const Value& v, std::vector<Value>& out)
{
    out.clear();
    std::string scratch;
    const std::string_view s = trimmed(textOf(v, scratch));
    if (s.size() < 2)
        return false;
    if (s.front() == '{' && s.back() == '}') {
        // {a,b,"c d",NULL}
        std::size_t i = 1;
        const std::size_t end = s.size() - 1;
        if (trimmed(s.substr(1, end - 1)).empty())
            return true;
        while (i <= end) {
            while (i < end && s[i] == ' ')
                ++i;
            std::string item;
            bool quoted = false;
            if (i < end && s[i] == '"') {
                quoted = true;
                ++i;
                while (i < end && s[i] != '"') {
                    if (s[i] == '\\' && i + 1 < end)
                        ++i;
                    item += s[i++];
                }
                ++i;
            } else {
                while (i < end && s[i] != ',')
                    item += s[i++];
                while (!item.empty() && item.back() == ' ')
                    item.pop_back();
            }
            if (!quoted && equalsNoCase(item, "NULL")) {
                out.emplace_back();
            } else {
                std::int64_t n = 0;
                double d = 0;
                const NumKind k = quoted ? NumKind::None : parseNumber(item, n, d, true);
                if (k == NumKind::Integer)
                    out.emplace_back(n);
                else if (k == NumKind::Real)
                    out.emplace_back(d);
                else
                    out.emplace_back(Value(item));
            }
            while (i < end && s[i] == ' ')
                ++i;
            if (i >= end)
                break;
            if (s[i] != ',')
                return false;
            ++i;
        }
        return true;
    }
    if (s.front() != '[' || s.back() != ']')
        return false;
    std::size_t i = 1;
    const auto skip = [&] {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
            ++i;
    };
    skip();
    if (i < s.size() && s[i] == ']')
        return true;
    while (i < s.size()) {
        skip();
        if (i >= s.size())
            return false;
        const char c = s[i];
        if (c == '"') {
            std::string item;
            ++i;
            while (i < s.size() && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    const char e = s[++i];
                    switch (e) {
                        case 'n': item += '\n'; break;
                        case 't': item += '\t'; break;
                        case 'r': item += '\r'; break;
                        case 'b': item += '\b'; break;
                        case 'f': item += '\f'; break;
                        case 'u': {
                            std::uint32_t cp = 0;
                            for (int k = 1; k <= 4 && i + std::size_t(k) < s.size(); ++k)
                                cp = cp * 16 + std::uint32_t(std::max(0, hexValue(s[i + std::size_t(k)])));
                            i += 4;
                            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < s.size() && s[i + 1] == '\\' && s[i + 2] == 'u') {
                                std::uint32_t lo = 0;
                                for (int k = 3; k <= 6; ++k)
                                    lo = lo * 16 + std::uint32_t(std::max(0, hexValue(s[i + std::size_t(k)])));
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                i += 6;
                            }
                            appendUtf8(item, cp);
                            break;
                        }
                        default: item += e; break;
                    }
                    ++i;
                    continue;
                }
                item += s[i++];
            }
            ++i;
            out.emplace_back(Value(item));
        } else if (c == '[' || c == '{') {
            const std::size_t from = i;
            int depth = 0;
            bool inString = false;
            for (; i < s.size(); ++i) {
                const char ch = s[i];
                if (inString) {
                    if (ch == '\\')
                        ++i;
                    else if (ch == '"')
                        inString = false;
                } else if (ch == '"') {
                    inString = true;
                } else if (ch == '[' || ch == '{') {
                    ++depth;
                } else if (ch == ']' || ch == '}') {
                    if (--depth == 0) {
                        ++i;
                        break;
                    }
                }
            }
            out.emplace_back(Value(s.substr(from, i - from)));
        } else {
            const std::size_t from = i;
            while (i < s.size() && s[i] != ',' && s[i] != ']' && !std::isspace(static_cast<unsigned char>(s[i])))
                ++i;
            const std::string_view word = s.substr(from, i - from);
            if (word == "null") {
                out.emplace_back();
            } else if (word == "true") {
                out.emplace_back(std::int64_t(1));
            } else if (word == "false") {
                out.emplace_back(std::int64_t(0));
            } else {
                std::int64_t n = 0;
                double d = 0;
                const NumKind k = parseNumber(word, n, d, true);
                if (k == NumKind::Integer)
                    out.emplace_back(n);
                else if (k == NumKind::Real)
                    out.emplace_back(d);
                else
                    return false;
            }
        }
        skip();
        if (i < s.size() && s[i] == ',') {
            ++i;
            continue;
        }
        if (i < s.size() && s[i] == ']')
            return true;
        return false;
    }
    return false;
}

std::vector<Value> elementsOf(const Value& v)
{
    std::vector<Value> items;
    if (!arrayElements(v, items))
        fail("malformed array literal: \"" + v.toText() + "\"");
    return items;
}

void appendJson(std::string& out, const Value& v)
{
    switch (v.type()) {
        case Type::Null: out += "null"; break;
        case Type::Integer: out += std::to_string(v.integer()); break;
        case Type::Real: out += realToText(v.real()); break;
        default: {
            std::string scratch;
            const std::string_view s = textOf(v, scratch);
            if (v.subtype() || (!s.empty() && (s.front() == '[' || s.front() == '{') && (s.back() == ']' || s.back() == '}'))) {
                // A nested array, or a JSON value.
                std::vector<Value> probe;
                if (s.front() == '[' && arrayElements(v, probe)) {
                    out += s;
                    break;
                }
                if (v.subtype()) {
                    out += s;
                    break;
                }
            }
            out += '"';
            for (const char c : s) {
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n"; break;
                    case '\t': out += "\\t"; break;
                    case '\r': out += "\\r"; break;
                    default:
                        if (static_cast<unsigned char>(c) < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof buf, "\\u%04x", unsigned(static_cast<unsigned char>(c)));
                            out += buf;
                        } else {
                            out += c;
                        }
                }
            }
            out += '"';
        }
    }
}

void setArray(Value& out, const std::vector<Value>& items)
{
    std::string s = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i)
            s += ',';
        appendJson(s, items[i]);
    }
    s += ']';
    out.setText(s);
    out.setSubtype(kJsonSubtype);
}

void fnArray(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    setArray(out, elementsOf(*argv[0]));
}

void fnArrayGet(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::vector<Value> items;
    if (!arrayElements(*argv[0], items)) {
        out.setNull();
        return;
    }
    const std::int64_t k = argv[1]->toInteger();
    if (k < 1 || k > std::int64_t(items.size()))
        out.setNull();
    else
        out = std::move(items[std::size_t(k - 1)]);
}

void fnArrayLength(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const std::vector<Value> items = elementsOf(*argv[0]);
    if ((argc > 1 && argv[1]->toInteger() != 1) || items.empty())
        out.setNull();
    else
        out.setInteger(std::int64_t(items.size()));
}

void fnCardinality(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    out.setInteger(std::int64_t(elementsOf(*argv[0]).size()));
}

void fnArrayToString(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view sep = textOf(*argv[1], a);
    const bool nullText = argc > 2 && !argv[2]->isNull();
    const std::string_view nullAs = nullText ? textOf(*argv[2], b) : std::string_view();
    std::string r;
    bool first = true;
    FuncContext none;
    for (const Value& v : elementsOf(*argv[0])) {
        if (v.isNull() && !nullText)
            continue;
        if (!first)
            r += sep;
        first = false;
        if (v.isNull()) {
            r += nullAs;
        } else {
            const Value* one[] = {&v};
            Value t;
            fnText(none, 1, one, t);
            r += t.text();
        }
    }
    out.setText(r);
}

void fnStringToArray(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string a, b, c;
    const std::string_view s = textOf(*argv[0], a);
    std::vector<Value> items;
    const bool nullText = argc > 2 && !argv[2]->isNull();
    const std::string_view nullAs = nullText ? textOf(*argv[2], c) : std::string_view();
    const auto push = [&](std::string_view part) {
        if (nullText && part == nullAs)
            items.emplace_back();
        else
            items.emplace_back(Value(part));
    };
    if (argv[1]->isNull()) {
        for (std::size_t i = 0; i < s.size();) {
            const std::size_t from = i;
            utf8Next(s, i);
            push(s.substr(from, i - from));
        }
    } else if (!s.empty()) {
        const std::string_view sep = textOf(*argv[1], b);
        if (sep.empty()) {
            push(s);
        } else {
            std::size_t from = 0;
            for (;;) {
                const std::size_t hit = s.find(sep, from);
                push(s.substr(from, hit == std::string_view::npos ? std::string_view::npos : hit - from));
                if (hit == std::string_view::npos)
                    break;
                from = hit + sep.size();
            }
        }
    }
    setArray(out, items);
}

void fnArrayAppend(FuncContext&, int, Args argv, Value& out)
{
    std::vector<Value> items = argv[0]->isNull() ? std::vector<Value>() : elementsOf(*argv[0]);
    items.push_back(*argv[1]);
    setArray(out, items);
}

void fnArrayPrepend(FuncContext&, int, Args argv, Value& out)
{
    std::vector<Value> items = argv[1]->isNull() ? std::vector<Value>() : elementsOf(*argv[1]);
    items.insert(items.begin(), *argv[0]);
    setArray(out, items);
}

void fnArrayCat(FuncContext&, int, Args argv, Value& out)
{
    if (argv[0]->isNull() && argv[1]->isNull()) {
        out.setNull();
        return;
    }
    std::vector<Value> items = argv[0]->isNull() ? std::vector<Value>() : elementsOf(*argv[0]);
    if (!argv[1]->isNull())
        for (Value& v : elementsOf(*argv[1]))
            items.push_back(std::move(v));
    setArray(out, items);
}

void fnArrayPosition(FuncContext&, int, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    const std::vector<Value> items = elementsOf(*argv[0]);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const bool same = items[i].isNull() ? argv[1]->isNull()
                                            : !argv[1]->isNull() && compareValues(items[i], *argv[1]) == 0;
        if (same) {
            out.setInteger(std::int64_t(i) + 1);
            return;
        }
    }
    out.setNull();
}

/// Whether an element of the array equals the value; NULL elements match nothing, as in PostgreSQL.
bool arrayHolds(const std::vector<Value>& items, const Value& v)
{
    if (v.isNull())
        return false;
    for (const Value& item : items)
        if (!item.isNull() && compareValues(item, v) == 0)
            return true;
    return false;
}

/// a @> b: every element of b is in a.
/// Text that is a JSON object: jsonb, not an array ('{a,b}' is not JSON).
bool jsonObjectText(const Value& v)
{
    if (v.type() != Type::Text)
        return false;
    const std::string_view t = trimmed(v.text());
    return t.size() >= 2 && t.front() == '{' && t.back() == '}' && (t.size() == 2 || t.find(':') != std::string_view::npos);
}

void fnArrayContains(FuncContext& ctx, int, Args argv, Value& out)
{
    if (argv[0]->isNull() || argv[1]->isNull()) {
        out.setNull();
        return;
    }
    if (jsonObjectText(*argv[0]) || jsonObjectText(*argv[1]) ||
        (argv[0]->subtype() == kJsonSubtype && argv[1]->subtype() == kJsonSubtype)) {
        builtin(ctx, "pg_jsonb_contains", {argv[0], argv[1]}, out);
        return;
    }
    const std::vector<Value> haystack = elementsOf(*argv[0]);
    for (const Value& v : elementsOf(*argv[1]))
        if (!arrayHolds(haystack, v)) {
            out.setInteger(0);
            return;
        }
    out.setInteger(1);
}

/// a && b: the arrays have an element in common.
void fnArrayOverlap(FuncContext&, int, Args argv, Value& out)
{
    if (argv[0]->isNull() || argv[1]->isNull()) {
        out.setNull();
        return;
    }
    const std::vector<Value> haystack = elementsOf(*argv[0]);
    for (const Value& v : elementsOf(*argv[1]))
        if (arrayHolds(haystack, v)) {
            out.setInteger(1);
            return;
        }
    out.setInteger(0);
}

void fnArrayRemove(FuncContext&, int, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    std::vector<Value> items = elementsOf(*argv[0]);
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Value& v) {
                                   return v.isNull() ? argv[1]->isNull()
                                                     : !argv[1]->isNull() && compareValues(v, *argv[1]) == 0;
                               }),
                items.end());
    setArray(out, items);
}

// ----------------------------------------------------------------- JSON ----

void fnJsonTypeof(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    Value t;
    builtin(ctx, "json_type", {argv[0]}, t);
    if (t.isNull()) {
        out.setNull();
        return;
    }
    const std::string type(t.text());
    if (type == "integer" || type == "real")
        out.setText("number");
    else if (type == "true" || type == "false")
        out.setText("boolean");
    else if (type == "text")
        out.setText("string");
    else
        out.setText(type);
}

void fnToJson(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    std::string s;
    appendJson(s, *argv[0]);
    out.setText(s);
    out.setSubtype(kJsonSubtype);
}

/// '{a,b,0}' as a JSON path: $."a"."b"[0].
std::string jsonPath(const Value& path)
{
    std::vector<Value> keys = elementsOf(path);
    std::string p = "$";
    for (const Value& k : keys) {
        if (k.type() == Type::Integer) {
            p += "[" + std::to_string(k.integer()) + "]";
        } else {
            p += ".\"";
            p += k.toText();
            p += '"';
        }
    }
    return p;
}

void fnJsonbSet(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    const Value path(jsonPath(*argv[1]));
    Value value;
    builtin(ctx, "json", {argv[2]}, value);
    const bool create = argc < 4 || argv[3]->truthy();
    builtin(ctx, create ? "json_set" : "json_replace", {argv[0], &path, &value}, out);
}

void jsonPathCall(FuncContext& ctx, int argc, Args argv, Value& out, bool asText)
{
    if (anyNull(1, argv, out))
        return;
    std::string p = "$";
    for (int i = 1; i < argc; ++i) {
        if (argv[i]->isNull()) {
            out.setNull();
            return;
        }
        const std::string k = argv[i]->toText();
        std::int64_t n = 0;
        double d = 0;
        if (parseNumber(k, n, d, true) == NumKind::Integer)
            p += "[" + k + "]";
        else
            p += ".\"" + k + "\"";
    }
    const Value path(p);
    builtin(ctx, asText ? "->>" : "->", {argv[0], &path}, out);
}

/// The SQLite path of a PostgreSQL path array: '{a,0,b}' is $."a"[0]."b".
std::string sqlitePath(const std::vector<Value>& keys)
{
    std::string p = "$";
    for (const Value& key : keys) {
        const std::string k = key.toText();
        std::int64_t n = 0;
        double d = 0;
        if (parseNumber(k, n, d, true) == NumKind::Integer)
            p += "[" + k + "]";
        else
            p += ".\"" + k + "\"";
    }
    return p;
}

/// jsonb #> path, jsonb #>> path.
template <bool Text>
void fnJsonPathArray(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const Value path(sqlitePath(elementsOf(*argv[1])));
    builtin(ctx, Text ? "->>" : "->", {argv[0], &path}, out);
}

/// jsonb #- path.
void fnJsonbDeletePath(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    const Value path(sqlitePath(elementsOf(*argv[1])));
    builtin(ctx, "json_remove", {argv[0], &path}, out);
}

/// jsonb ?| keys, jsonb ?& keys.
template <bool All>
void fnJsonbExistsSome(FuncContext& ctx, int, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    for (const Value& key : elementsOf(*argv[1])) {
        Value hit;
        builtin(ctx, "pg_jsonb_exists", {argv[0], &key}, hit);
        if (hit.truthy() != All) {
            out.setInteger(All ? 0 : 1);
            return;
        }
    }
    out.setInteger(All ? 1 : 0);
}

void fnJsonPath(FuncContext& ctx, int argc, Args argv, Value& out)
{
    jsonPathCall(ctx, argc, argv, out, false);
}

void fnJsonPathText(FuncContext& ctx, int argc, Args argv, Value& out)
{
    jsonPathCall(ctx, argc, argv, out, true);
}

// ----------------------------------------------------------- aggregates ----

/// stddev_samp, stddev_pop, var_samp, var_pop (Welford).
template <bool Sample, bool Root>
class VarianceState final : public AggregateState
{
public:
    void step(FuncContext&, int, Args argv) override
    {
        if (argv[0]->isNull())
            return;
        const double x = argv[0]->toReal();
        ++n_;
        const double delta = x - mean_;
        mean_ += delta / double(n_);
        m2_ += delta * (x - mean_);
    }
    void value(FuncContext&, Value& out) override
    {
        if (n_ == 0 || (Sample && n_ < 2)) {
            out.setNull();
            return;
        }
        double v = m2_ / double(Sample ? n_ - 1 : n_);
        if (Root)
            v = std::sqrt(v);
        out.setReal(v);
    }
    void reset() override
    {
        n_ = 0;
        mean_ = m2_ = 0;
    }

private:
    std::int64_t n_ = 0;
    double mean_ = 0, m2_ = 0;
};

template <bool Sample, bool Root>
std::unique_ptr<AggregateState> makeVariance()
{
    return std::make_unique<VarianceState<Sample, Root>>();
}

// ------------------------------------------------------ table functions ----

/// generate_series(start, stop [, step]): integers, or timestamps with an interval step.
class SeriesCursor final : public TableFunctionCursor
{
public:
    void open(FuncContext& ctx, int argc, Args argv) override
    {
        done_ = true;
        k_ = 0;
        if (argc < 2 || argv[0]->isNull() || argv[1]->isNull() || (argc > 2 && argv[2]->isNull()))
            return;
        time_ = argv[0]->type() == Type::Text || argv[0]->type() == Type::Datetime;
        if (time_) {
            const Moment a = momentOf(ctx, *argv[0], "timestamp"), b = momentOf(ctx, *argv[1], "timestamp");
            if (argc < 3)
                fail("function generate_series(timestamp, timestamp) does not exist");
            step_ = intervalOf(*argv[2]);
            zone_ = a.hasZone;
            start_ = a.usec;
            stop_ = b.usec;
            const std::int64_t probe = addInterval(start_, step_, 1);
            if (probe == start_)
                fail("step size cannot equal zero");
            up_ = probe > start_;
            cur_ = start_;
            done_ = up_ ? cur_ > stop_ : cur_ < stop_;
            return;
        }
        real_ = argv[0]->type() == Type::Real || argv[1]->type() == Type::Real || (argc > 2 && argv[2]->type() == Type::Real);
        if (real_) {
            rstart_ = argv[0]->toReal();
            rstop_ = argv[1]->toReal();
            rstep_ = argc > 2 ? argv[2]->toReal() : 1;
            if (rstep_ == 0)
                fail("step size cannot equal zero");
            rcur_ = rstart_;
            done_ = rstep_ > 0 ? rcur_ > rstop_ : rcur_ < rstop_;
            return;
        }
        istop_ = argv[1]->toInteger();
        istep_ = argc > 2 ? argv[2]->toInteger() : 1;
        if (istep_ == 0)
            fail("step size cannot equal zero");
        icur_ = argv[0]->toInteger();
        done_ = istep_ > 0 ? icur_ > istop_ : icur_ < istop_;
    }
    bool eof() const override { return done_; }
    void next(FuncContext&) override
    {
        ++k_;
        if (time_) {
            cur_ = addInterval(start_, Interval{step_.months * k_, step_.days * k_, step_.usec * k_}, 1);
            done_ = up_ ? cur_ > stop_ : cur_ < stop_;
        } else if (real_) {
            rcur_ = rstart_ + rstep_ * double(k_);
            done_ = rstep_ > 0 ? rcur_ > rstop_ : rcur_ < rstop_;
        } else {
            if (base::addOverflow(icur_, istep_, &icur_)) {
                done_ = true;
                return;
            }
            done_ = istep_ > 0 ? icur_ > istop_ : icur_ < istop_;
        }
    }
    void column(FuncContext&, int i, Value& out) override
    {
        if (i != 0)
            out.setNull();
        else if (time_)
            out.setText(timestampText(cur_, zone_));
        else if (real_)
            out.setReal(rcur_);
        else
            out.setInteger(icur_);
    }
    std::int64_t rowid() const override { return k_ + 1; }

private:
    bool done_ = true, time_ = false, real_ = false, zone_ = false, up_ = true;
    std::int64_t k_ = 0;
    std::int64_t icur_ = 0, istop_ = 0, istep_ = 1;
    double rcur_ = 0, rstart_ = 0, rstop_ = 0, rstep_ = 1;
    std::int64_t cur_ = 0, start_ = 0, stop_ = 0;
    Interval step_;
};

// --------------------------------------------- regular expressions: rows ----

bool regexFlagIcase(int argc, Args argv, int at)
{
    if (argc <= at || argv[at]->isNull())
        return false;
    std::string scratch;
    return textOf(*argv[at], scratch).find('i') != std::string_view::npos;
}

using SvMatch = std::match_results<std::string_view::const_iterator>;

/// The groups of a match, or the whole match when the pattern has none; a group that took no part is NULL.
std::vector<Value> matchGroups(const SvMatch& m)
{
    std::vector<Value> out;
    if (m.size() <= 1) {
        out.emplace_back(m.str(0));
        return out;
    }
    for (std::size_t g = 1; g < m.size(); ++g) {
        if (m[g].matched)
            out.emplace_back(m.str(g));
        else
            out.emplace_back();
    }
    return out;
}

/// regexp_match(text, pattern [, flags]): the groups of the first match as an array, or NULL.
void fnRegexpMatch(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    SvMatch m;
    if (!std::regex_search(s.begin(), s.end(), m, compiled(p, regexFlagIcase(argc, argv, 2)))) {
        out.setNull();
        return;
    }
    setArray(out, matchGroups(m));
}

/// regexp_count(text, pattern [, start [, flags]]): how many times the pattern matches.
void fnRegexpCount(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    std::size_t from = 0;
    if (argc > 2 && !argv[2]->isNull()) {
        const std::int64_t start = argv[2]->toInteger();
        if (start < 1)
            fail("invalid value for parameter \"start\": " + std::to_string(start));
        from = offsetOf(s, std::size_t(start - 1));
    }
    const std::regex& re = compiled(p, regexFlagIcase(argc, argv, 3));
    std::int64_t n = 0;
    for (auto it = std::regex_iterator<std::string_view::const_iterator>(s.begin() + std::ptrdiff_t(from), s.end(), re);
         it != std::regex_iterator<std::string_view::const_iterator>(); ++it)
        ++n;
    out.setInteger(n);
}

/// The pieces of `s` between the matches of `re`, as regexp_split_to_array cuts them.
std::vector<Value> splitPieces(std::string_view s, const std::regex& re)
{
    std::vector<Value> pieces;
    std::size_t start = 0, from = 0;
    SvMatch m;
    while (from <= s.size()) {
        const auto flags = from > 0 ? std::regex_constants::match_prev_avail : std::regex_constants::match_default;
        if (!std::regex_search(s.begin() + std::ptrdiff_t(from), s.end(), m, re, flags))
            break;
        const std::size_t at = from + std::size_t(m.position(0)), length = std::size_t(m.length(0));
        if (length == 0) {
            // An empty match splits between characters, not before the first or after the last.
            if (at >= s.size())
                break;
            std::size_t next = at + 1;
            while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xC0) == 0x80)
                ++next;
            if (at > start) {
                pieces.emplace_back(std::string(s.substr(start, at - start)));
                start = at;
            }
            from = next;
            continue;
        }
        pieces.emplace_back(std::string(s.substr(start, at - start)));
        start = from = at + length;
    }
    pieces.emplace_back(std::string(s.substr(start)));
    return pieces;
}

void fnRegexpSplitToArray(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
    setArray(out, splitPieces(s, compiled(p, regexFlagIcase(argc, argv, 2))));
}

/// regexp_matches(text, pattern [, flags]): a row for the first match, or for each with g; regexp_split_to_table:
/// a row for each piece.
class RegexRowsCursor final : public TableFunctionCursor
{
public:
    explicit RegexRowsCursor(bool split) : split_(split) {}
    void open(FuncContext&, int argc, Args argv) override
    {
        rows_.clear();
        at_ = 0;
        if (argc < 2 || argv[0]->isNull() || argv[1]->isNull())
            return;
        std::string a, b, c;
        const std::string_view s = textOf(*argv[0], a), p = textOf(*argv[1], b);
        const std::string_view flags = argc > 2 && !argv[2]->isNull() ? textOf(*argv[2], c) : std::string_view();
        const std::regex& re = compiled(p, flags.find('i') != std::string_view::npos);
        if (split_) {
            rows_ = splitPieces(s, re);
            return;
        }
        const bool global = flags.find('g') != std::string_view::npos;
        for (auto it = std::regex_iterator<std::string_view::const_iterator>(s.begin(), s.end(), re);
             it != std::regex_iterator<std::string_view::const_iterator>(); ++it) {
            Value row;
            setArray(row, matchGroups(*it));
            rows_.push_back(std::move(row));
            if (!global)
                break;
        }
    }
    bool eof() const override { return at_ >= rows_.size(); }
    void next(FuncContext&) override { ++at_; }
    void column(FuncContext&, int i, Value& out) override
    {
        if (i == 0)
            out = rows_[at_];
        else
            out.setNull();
    }
    std::int64_t rowid() const override { return std::int64_t(at_) + 1; }

private:
    bool split_;
    std::vector<Value> rows_;
    std::size_t at_ = 0;
};

// ------------------------------------------------- ordered-set aggregates ----

/// percentile_cont, percentile_disc and mode, with WITHIN GROUP (ORDER BY x [DESC]): the values, sorted at the end.
/// Arguments: x, the fraction (not for mode), and 1 for DESC.
template <int Kind>  // 0 percentile_cont, 1 percentile_disc, 2 mode
class OrderedSetState final : public AggregateState
{
public:
    void step(FuncContext&, int argc, Args argv) override
    {
        if (Kind != 2 && fraction_.isNull() && !argv[1]->isNull())
            fraction_ = *argv[1];
        desc_ = argv[argc - 1]->toInteger() != 0;
        if (argv[0]->isNull())
            return;
        if (Kind == 0)
            reals_.push_back(argv[0]->toReal());
        else
            values_.push_back(*argv[0]);
    }
    void value(FuncContext&, Value& out) override
    {
        out.setNull();
        if (Kind != 2) {
            if (fraction_.isNull())
                return;
            const double f = fraction_.toReal();
            if (!(f >= 0 && f <= 1))
                fail("percentile value " + realToText(f) + " is not between 0 and 1");
            if (Kind == 0) {
                if (reals_.empty())
                    return;
                std::sort(reals_.begin(), reals_.end());
                if (desc_)
                    std::reverse(reals_.begin(), reals_.end());
                const double pos = f * double(reals_.size() - 1);
                const std::size_t lo = std::size_t(std::floor(pos)), hi = std::size_t(std::ceil(pos));
                out.setReal(reals_[lo] + (reals_[hi] - reals_[lo]) * (pos - double(lo)));
                return;
            }
            if (values_.empty())
                return;
            sortValues();
            const double rank = std::ceil(f * double(values_.size()));
            const std::size_t at = rank < 1 ? 0 : std::min(values_.size() - 1, std::size_t(rank) - 1);
            out = values_[at];
            return;
        }
        if (values_.empty())
            return;
        sortValues();
        std::size_t best = 0, bestCount = 0;
        for (std::size_t i = 0; i < values_.size();) {
            std::size_t j = i + 1;
            while (j < values_.size() && compareValues(values_[i], values_[j]) == 0)
                ++j;
            if (j - i > bestCount) {
                best = i;
                bestCount = j - i;
            }
            i = j;
        }
        out = values_[best];
    }
    void reset() override
    {
        // Keep a modest buffer for the next group; give back a large one.
        constexpr std::size_t kKeep = 4096;
        reals_.clear();
        values_.clear();
        if (reals_.capacity() > kKeep)
            std::vector<double>().swap(reals_);
        if (values_.capacity() > kKeep)
            std::vector<Value>().swap(values_);
        fraction_.setNull();
    }

private:
    void sortValues()
    {
        std::stable_sort(values_.begin(), values_.end(), [this](const Value& a, const Value& b) {
            const int c = compareValues(a, b);
            return desc_ ? c > 0 : c < 0;
        });
    }
    std::vector<double> reals_;
    std::vector<Value> values_;
    Value fraction_;
    bool desc_ = false;
};

template <int Kind>
std::unique_ptr<AggregateState> makeOrderedSet()
{
    return std::make_unique<OrderedSetState<Kind>>();
}

// ----------------------------------------------------- odds and ends ----

/// x BETWEEN SYMMETRIC a AND b.
void fnBetweenSymmetric(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(3, argv, out))
        return;
    const Value* lo = argv[1];
    const Value* hi = argv[2];
    if (compareValues(*lo, *hi) > 0)
        std::swap(lo, hi);
    out.setInteger(compareValues(*argv[0], *lo) >= 0 && compareValues(*argv[0], *hi) <= 0 ? 1 : 0);
}

/// justify_hours: 24 hours are a day; justify_days: 30 days are a month; justify_interval: both, with one sign.
template <int Which>  // 0 hours, 1 days, 2 both
void fnJustify(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    Interval v = intervalOf(*argv[0]);
    if (Which != 1) {
        v.days += v.usec / kUsecPerDay;
        v.usec %= kUsecPerDay;
    }
    if (Which != 0) {
        v.months += v.days / 30;
        v.days %= 30;
    }
    if (Which == 2) {
        // One sign throughout: borrow from the larger unit.
        if (v.months > 0 && (v.days < 0 || (v.days == 0 && v.usec < 0))) {
            --v.months;
            v.days += 30;
        } else if (v.months < 0 && (v.days > 0 || (v.days == 0 && v.usec > 0))) {
            ++v.months;
            v.days -= 30;
        }
        if (v.days > 0 && v.usec < 0) {
            --v.days;
            v.usec += kUsecPerDay;
        } else if (v.days < 0 && v.usec > 0) {
            ++v.days;
            v.usec -= kUsecPerDay;
        }
    }
    out.setText(intervalText(v));
}

/// unnest(array): one row for each element, in the column unnest.
class UnnestCursor final : public TableFunctionCursor
{
public:
    void open(FuncContext&, int argc, Args argv) override
    {
        items_.clear();
        at_ = 0;
        if (argc < 1 || argv[0]->isNull())
            return;
        items_ = elementsOf(*argv[0]);
    }
    bool eof() const override { return at_ >= items_.size(); }
    void next(FuncContext&) override { ++at_; }
    void column(FuncContext&, int i, Value& out) override
    {
        if (i == 0)
            out = items_[at_];
        else
            out.setNull();
    }
    std::int64_t rowid() const override { return std::int64_t(at_) + 1; }

private:
    std::vector<Value> items_;
    std::size_t at_ = 0;
};

// ---------------------------------------------------------- PL/pgSQL ----

ConnectionState::Tsql* tsqlOf(FuncContext& ctx)
{
    return ctx.conn ? &ctx.conn->tsql : nullptr;
}

void fnFound(FuncContext& ctx, int, Args, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    out.setInteger(ts && ts->rowCount > 0);
}

void fnRowCount(FuncContext& ctx, int, Args, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    out.setInteger(ts ? ts->rowCount : 0);
}

void fnFetchOk(FuncContext& ctx, int, Args, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    out.setInteger(ts && ts->fetchStatus == 0);
}

void fnSqlerrm(FuncContext& ctx, int, Args, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    if (!ts || ts->handling.empty())
        out.setNull();
    else
        out.setText(ts->handling.back().message);
}

void fnSqlstate(FuncContext& ctx, int, Args, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    if (!ts || ts->handling.empty())
        out.setNull();
    else
        out.setText(ts->handling.back().sqlstate.empty() ? "P0001" : ts->handling.back().sqlstate);
}

struct Condition
{
    const char* name;
    const char* state;
};

const Condition kConditions[] = {
    {"warning", "01000"},
    {"no_data", "02000"},
    {"connection_exception", "08000"},
    {"triggered_action_exception", "09000"},
    {"feature_not_supported", "0A000"},
    {"case_not_found", "20000"},
    {"cardinality_violation", "21000"},
    {"data_exception", "22000"},
    {"string_data_right_truncation", "22001"},
    {"numeric_value_out_of_range", "22003"},
    {"null_value_not_allowed", "22004"},
    {"invalid_datetime_format", "22007"},
    {"datetime_field_overflow", "22008"},
    {"division_by_zero", "22012"},
    {"interval_field_overflow", "22015"},
    {"invalid_escape_character", "22019"},
    {"character_not_in_repertoire", "22021"},
    {"invalid_parameter_value", "22023"},
    {"invalid_escape_sequence", "22025"},
    {"string_data_length_mismatch", "22026"},
    {"invalid_regular_expression", "2201B"},
    {"invalid_argument_for_logarithm", "2201E"},
    {"invalid_argument_for_power_function", "2201F"},
    {"array_subscript_error", "2202E"},
    {"zero_length_character_string", "2200F"},
    {"floating_point_exception", "22P01"},
    {"invalid_text_representation", "22P02"},
    {"invalid_binary_representation", "22P03"},
    {"untranslatable_character", "22P05"},
    {"integrity_constraint_violation", "23000"},
    {"restrict_violation", "23001"},
    {"not_null_violation", "23502"},
    {"foreign_key_violation", "23503"},
    {"unique_violation", "23505"},
    {"check_violation", "23514"},
    {"exclusion_violation", "23P01"},
    {"invalid_cursor_state", "24000"},
    {"invalid_transaction_state", "25000"},
    {"active_sql_transaction", "25001"},
    {"read_only_sql_transaction", "25006"},
    {"in_failed_sql_transaction", "25P02"},
    {"invalid_sql_statement_name", "26000"},
    {"invalid_authorization_specification", "28000"},
    {"sql_routine_exception", "2F000"},
    {"function_executed_no_return_statement", "2F005"},
    {"invalid_cursor_name", "34000"},
    {"transaction_rollback", "40000"},
    {"serialization_failure", "40001"},
    {"deadlock_detected", "40P01"},
    {"syntax_error_or_access_rule_violation", "42000"},
    {"insufficient_privilege", "42501"},
    {"syntax_error", "42601"},
    {"invalid_name", "42602"},
    {"duplicate_column", "42701"},
    {"ambiguous_column", "42702"},
    {"undefined_column", "42703"},
    {"undefined_object", "42704"},
    {"duplicate_object", "42710"},
    {"duplicate_function", "42723"},
    {"datatype_mismatch", "42804"},
    {"wrong_object_type", "42809"},
    {"undefined_function", "42883"},
    {"undefined_table", "42P01"},
    {"undefined_parameter", "42P02"},
    {"duplicate_table", "42P07"},
    {"invalid_column_reference", "42P10"},
    {"program_limit_exceeded", "54000"},
    {"statement_too_complex", "54001"},
    {"too_many_columns", "54011"},
    {"object_in_use", "55006"},
    {"lock_not_available", "55P03"},
    {"query_canceled", "57014"},
    {"disk_full", "53100"},
    {"out_of_memory", "53200"},
    {"io_error", "58030"},
    {"plpgsql_error", "P0000"},
    {"raise_exception", "P0001"},
    {"no_data_found", "P0002"},
    {"too_many_rows", "P0003"},
    {"assert_failure", "P0004"},
    {"internal_error", "XX000"},
    {"data_corrupted", "XX001"},
};

const char* conditionState(std::string_view name)
{
    for (const Condition& c : kConditions)
        if (equalsNoCase(name, c.name))
            return c.state;
    return nullptr;
}

const char* conditionName(std::string_view state)
{
    for (const Condition& c : kConditions)
        if (state == c.state)
            return c.name;
    return nullptr;
}

/// A condition of WHEN takes the error's SQLSTATE: the same code, or the class of a code that ends in 000.
bool stateMatches(std::string_view condition, std::string_view state)
{
    if (condition.size() != 5 || state.size() != 5)
        return false;
    if (condition == state)
        return true;
    return condition.substr(2) == "000" && condition.substr(0, 2) == state.substr(0, 2);
}

/// pg_exception_matches('a,b,sqlstate:22012'): does a condition of the list take the error of the handler?
void fnExceptionMatches(FuncContext& ctx, int, Args argv, Value& out)
{
    const auto* ts = tsqlOf(ctx);
    if (!ts || ts->handling.empty()) {
        out.setInteger(0);
        return;
    }
    const std::string state = ts->handling.back().sqlstate.empty() ? "P0001" : ts->handling.back().sqlstate;
    std::string scratch;
    const std::string_view list = textOf(*argv[0], scratch);
    std::size_t from = 0;
    while (from <= list.size()) {
        const std::size_t comma = std::min(list.find(',', from), list.size());
        const std::string_view one = list.substr(from, comma - from);
        from = comma + 1;
        if (one == "others") {
            if (state != "57014") {
                out.setInteger(1);
                return;
            }
        } else if (one.rfind("sqlstate:", 0) == 0) {
            if (stateMatches(one.substr(9), state)) {
                out.setInteger(1);
                return;
            }
        } else if (const char* s = conditionState(one)) {
            if (stateMatches(s, state)) {
                out.setInteger(1);
                return;
            }
        } else {
            fail("unrecognized exception condition \"" + std::string(one) + "\"");
        }
    }
    out.setInteger(0);
}

/// RAISE's message: each % takes the next argument, %% is a %.
void fnRaiseFormat(FuncContext&, int argc, Args argv, Value& out)
{
    std::string scratch;
    const std::string_view f = argv[0]->isNull() ? std::string_view() : textOf(*argv[0], scratch);
    std::string r;
    int arg = 1;
    FuncContext none;
    for (std::size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') {
            r += f[i];
            continue;
        }
        if (i + 1 < f.size() && f[i + 1] == '%') {
            r += '%';
            ++i;
            continue;
        }
        if (arg >= argc)
            fail("too few parameters specified for RAISE");
        const Value& v = *argv[arg++];
        if (v.isNull()) {
            r += "<NULL>";
        } else {
            const Value* one[] = {&v};
            Value t;
            fnText(none, 1, one, t);
            r += t.text();
        }
    }
    if (arg < argc)
        fail("too many parameters specified for RAISE");
    out.setText(r);
}

/// The SQLSTATE of a condition name, or a code of five characters as it is.
void fnErrcode(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const std::string s = argv[0]->toText();
    if (const char* state = conditionState(s)) {
        out.setText(state);
        return;
    }
    bool code = s.size() == 5;
    for (const char c : s)
        code = code && (std::isdigit(static_cast<unsigned char>(c)) || std::isupper(static_cast<unsigned char>(c)));
    if (!code)
        fail("unrecognized exception condition \"" + s + "\"");
    out.setText(s);
}

void fnErrcodeText(FuncContext&, int, Args argv, Value& out)
{
    if (anyNull(1, argv, out))
        return;
    const std::string s = argv[0]->toText();
    const char* name = conditionName(s);
    out.setText(name ? name : s);
}

void add(FunctionRegistry& r, const char* name, int minArgs, int maxArgs, ScalarFn fn, unsigned flags = kDeterministic)
{
    FunctionDef d;
    d.name = name;
    d.minArgs = minArgs;
    d.maxArgs = maxArgs;
    d.flags = flags;
    d.scalar = fn;
    r.add(std::move(d));
}

void addAggregate(FunctionRegistry& r, const char* name, AggregateFactory make, int argc = 1)
{
    FunctionDef d;
    d.name = name;
    d.minArgs = d.maxArgs = argc;
    d.aggregate = make;
    r.add(std::move(d));
}

}  // namespace

std::string pgSqlState(const Error& e)
{
    const std::string_view m = e.what();
    switch (e.code()) {
        case ErrorCode::ConstraintViolation:
            switch (e.constraint()) {
                case Constraint::NotNull: return "23502";
                case Constraint::PrimaryKey:
                case Constraint::Unique: return "23505";
                case Constraint::ForeignKey: return "23503";
                case Constraint::Check: return "23514";
                default: return "23000";
            }
        case ErrorCode::NoSuchTable: return "42P01";
        case ErrorCode::TableExists: return "42P07";
        case ErrorCode::NoSuchColumn: return "42703";
        case ErrorCode::AmbiguousColumn: return "42702";
        case ErrorCode::NoSuchIndex: return "42704";
        case ErrorCode::IndexExists: return "42P07";
        case ErrorCode::SyntaxError: return "42601";
        case ErrorCode::TypeMismatch: return "42804";
        case ErrorCode::Unsupported:
            return m.rfind("no such function", 0) == 0 ? "42883" : "0A000";
        case ErrorCode::ReadOnly: return "25006";
        case ErrorCode::BadTransaction: return "25000";
        case ErrorCode::Interrupted: return "57014";
        case ErrorCode::Busy: return "55P03";
        case ErrorCode::PermissionDenied: return "42501";
        case ErrorCode::Connection: return "08000";
        default: break;
    }
    if (m.find("division by zero") != std::string_view::npos || m.find("Divide by zero") != std::string_view::npos)
        return "22012";
    if (m.find("out of range") != std::string_view::npos || m.find("integer overflow") != std::string_view::npos)
        return "22003";
    if (m.rfind("invalid input syntax", 0) == 0 || m.rfind("malformed array literal", 0) == 0)
        return "22P02";
    if (m.find("reached maximum value of sequence") != std::string_view::npos ||
        m.find("reached minimum value of sequence") != std::string_view::npos)
        return "2200H";
    if (m.find("is out of bounds for sequence") != std::string_view::npos)
        return "22003";
    if (m.find("is not yet defined in this session") != std::string_view::npos)
        return "55000";
    if (m.rfind("value too long for type", 0) == 0)
        return "22001";
    if (m.find("is in a primary key") != std::string_view::npos)
        return "42P16";
    if (m.find("is a generated column") != std::string_view::npos || m.find("is an identity column") != std::string_view::npos)
        return "42809";
    if (m.rfind("no such function", 0) == 0 || m.find("does not exist") != std::string_view::npos)
        return "42883";
    if (m.rfind("query returned no rows", 0) == 0)
        return "P0002";
    if (m.rfind("query returned more than one row", 0) == 0)
        return "P0003";
    if (m.rfind("invalid regular expression", 0) == 0)
        return "2201B";
    if (m.rfind("malformed JSON", 0) == 0 || m.rfind("invalid input syntax for type json", 0) == 0)
        return "22P02";
    return "XX000";
}

void registerPgFunctions(FunctionRegistry& r)
{
    // casts
    add(r, "pg_cast_int", 1, 2, fnCastInt);
    add(r, "pg_cast_float", 1, 1, fnCastFloat);
    add(r, "pg_cast_bool", 1, 1, fnCastBool);
    add(r, "pg_numeric", 1, 2, fnNumeric);
    add(r, "pg_text", 1, 1, fnText);
    add(r, "pg_date", 1, 1, fnDate, 0);
    add(r, "pg_timestamp", 1, 2, fnTimestamp, 0);
    add(r, "pg_time", 1, 1, fnTime, 0);
    add(r, "pg_interval", 1, 1, fnInterval);
    add(r, "pg_uuid", 1, 1, fnCastUuid);
    add(r, "pg_json", 1, 2, fnJson, kDeterministic | kSubtypeAware);
    add(r, "pg_bytea", 1, 1, fnBytea);
    add(r, "pg_array", 1, 1, fnArray, kDeterministic | kSubtypeAware);
    add(r, "pg_array_get", 2, 2, fnArrayGet);

    // dates and times
    add(r, "pg_extract", 2, 2, fnExtract, 0);
    add(r, "date_part", 2, 2, fnExtract, 0);
    add(r, "pg_date_add", 3, 3, fnDateAdd, 0);
    add(r, "pg_date_diff", 2, 2, fnDateDiff, 0);
    add(r, "pg_interval_add", 3, 3, fnIntervalAdd);
    add(r, "pg_interval_mul", 3, 3, fnIntervalMul);
    add(r, "date_trunc", 2, 3, fnDateTrunc, 0);
    add(r, "age", 1, 2, fnAge, 0);
    add(r, "to_char", 2, 2, fnToChar, 0);
    add(r, "to_date", 2, 2, fnToDate);
    add(r, "to_timestamp", 1, 2, fnToTimestamp);
    add(r, "make_date", 3, 3, fnMakeDate);
    add(r, "make_timestamp", 6, 6, fnMakeDate);
    add(r, "make_interval", 0, 7, fnMakeInterval);
    add(r, "pg_now", 0, 0, fnNow, 0);
    add(r, "transaction_timestamp", 0, 0, fnNow, 0);
    add(r, "statement_timestamp", 0, 0, fnNow, 0);
    add(r, "clock_timestamp", 0, 0, fnClock, 0);
    add(r, "pg_localtimestamp", 0, 0, fnLocalTimestamp, 0);
    add(r, "pg_current_time", 0, 0, fnCurrentTime, 0);
    add(r, "pg_localtime", 0, 0, fnLocalTime, 0);

    // regular expressions
    add(r, "pg_regex", 2, 3, fnRegex);
    add(r, "regexp_like", 2, 3, fnRegexLike);
    add(r, "pg_regex_substr", 2, 2, fnRegexSubstr);
    add(r, "regexp_substr", 2, 2, fnRegexSubstr);
    add(r, "regexp_replace", 3, 4, fnRegexReplace);
    add(r, "pg_similar", 2, 3, fnSimilar);

    // strings
    add(r, "pg_substr", 2, 3, fnSubstr);
    add(r, "pg_overlay", 3, 4, fnOverlay);
    add(r, "pg_greatest", 1, -1, fnGreatest, kDeterministic | kNeedsCollation);
    add(r, "pg_least", 1, -1, fnLeast, kDeterministic | kNeedsCollation);
    add(r, "split_part", 3, 3, fnSplitPart);
    add(r, "lpad", 2, 3, fnLpad);
    add(r, "rpad", 2, 3, fnRpad);
    add(r, "btrim", 1, 2, fnBtrim);
    add(r, "initcap", 1, 1, fnInitcap);
    add(r, "repeat", 2, 2, fnRepeat);
    add(r, "reverse", 1, 1, fnReverse);
    add(r, "left", 2, 2, fnLeft);
    add(r, "right", 2, 2, fnRight);
    add(r, "chr", 1, 1, fnChr);
    add(r, "ascii", 1, 1, fnAscii);
    add(r, "md5", 1, 1, fnMd5);
    add(r, "to_hex", 1, 1, fnToHex);
    add(r, "encode", 2, 2, fnEncode);
    add(r, "decode", 2, 2, fnDecode);
    add(r, "quote_ident", 1, 1, fnQuoteIdent);
    add(r, "quote_literal", 1, 1, fnQuoteLiteral);
    add(r, "quote_nullable", 1, 1, fnQuoteNullable);
    add(r, "pg_format", 1, -1, fnFormat);
    add(r, "starts_with", 2, 2, fnStartsWith);
    add(r, "translate", 3, 3, fnTranslate);
    add(r, "bit_length", 1, 1, fnBitLength);

    // numbers
    add(r, "pg_random", 0, 0, fnRandom, 0);
    add(r, "cbrt", 1, 1, fnCbrt);
    add(r, "pg_div", 2, 2, fnDiv);
    add(r, "pg_mod", 2, 2, fnMod);
    add(r, "pg_trunc", 1, 2, fnTrunc);
    add(r, "factorial", 1, 1, fnFactorial);
    add(r, "gcd", 2, 2, fnGcd);
    add(r, "lcm", 2, 2, fnLcm);

    // system
    add(r, "gen_random_uuid", 0, 0, fnUuid, 0);
    add(r, "pg_typeof", 1, 1, fnTypeof, kDeterministic | kSubtypeAware);
    add(r, "version", 0, 0, fnVersion);
    add(r, "current_database", 0, 0, fnCurrentDatabase);
    add(r, "current_schema", 0, 0, fnCurrentSchema);
    add(r, "pg_user", 0, 0, fnUser);
    add(r, "current_setting", 1, 2, fnCurrentSetting, 0);
    add(r, "set_config", 3, 3, fnSetConfig, 0);
    add(r, "pg_reset_setting", 1, 1, fnResetSetting, 0);
    add(r, "pg_backend_pid", 0, 0, fnBackendPid, 0);
    add(r, "txid_current", 0, 0, fnTxid, 0);
    add(r, "pg_sleep", 1, 1, fnSleep, 0);
    add(r, "pg_restart_identity", 1, 1, fnRestartIdentity, 0);
    add(r, "pg_sequence_ddl", 4, 4, fnSequenceDdl, 0);
    add(r, "pg_type_ddl", 4, 4, fnTypeDdl, 0);
    add(r, "sql_merge_twice", 0, 0, fnMergeTwice, 0);
    add(r, "pg_enum_pos", 3, 3, fnEnumPos);
    add(r, "pg_user_cast", 2, 2, fnUserCast, 0);
    add(r, "pg_enum_first", 1, 1, fnEnumFirst, 0);
    add(r, "pg_enum_last", 1, 1, fnEnumLast, 0);
    add(r, "pg_enum_range", 1, 3, fnEnumRange, 0);
    add(r, "nextval", 1, 1, fnNextval, 0);
    add(r, "currval", 1, 1, fnCurrval, 0);
    add(r, "lastval", 0, 0, fnLastval, 0);
    add(r, "setval", 2, 3, fnSetval, 0);
    add(r, "pg_get_serial_sequence", 2, 2, fnSerialSequence, 0);

    // arrays
    add(r, "array_length", 2, 2, fnArrayLength);
    add(r, "cardinality", 1, 1, fnCardinality);
    add(r, "array_to_string", 2, 3, fnArrayToString);
    add(r, "string_to_array", 2, 3, fnStringToArray, kDeterministic | kSubtypeAware);
    add(r, "array_append", 2, 2, fnArrayAppend, kDeterministic | kSubtypeAware);
    add(r, "array_prepend", 2, 2, fnArrayPrepend, kDeterministic | kSubtypeAware);
    add(r, "array_cat", 2, 2, fnArrayCat, kDeterministic | kSubtypeAware);
    add(r, "array_position", 2, 2, fnArrayPosition);
    add(r, "pg_array_contains", 2, 2, fnArrayContains, kDeterministic | kSubtypeAware);
    add(r, "pg_array_overlap", 2, 2, fnArrayOverlap);
    add(r, "array_remove", 2, 2, fnArrayRemove, kDeterministic | kSubtypeAware);

    // JSON
    add(r, "pg_json_typeof", 1, 1, fnJsonTypeof, kDeterministic | kSubtypeAware);
    add(r, "pg_to_json", 1, 1, fnToJson, kDeterministic | kSubtypeAware);
    add(r, "pg_jsonb_set", 3, 4, fnJsonbSet, kDeterministic | kSubtypeAware);
    add(r, "pg_json_path", 1, -1, fnJsonPath, kDeterministic | kSubtypeAware);
    add(r, "pg_json_path_text", 1, -1, fnJsonPathText, kDeterministic | kSubtypeAware);
    add(r, "pg_json_path_array", 2, 2, fnJsonPathArray<false>, kDeterministic | kSubtypeAware);
    add(r, "pg_json_path_array_text", 2, 2, fnJsonPathArray<true>, kDeterministic | kSubtypeAware);
    add(r, "pg_jsonb_delete_path", 2, 2, fnJsonbDeletePath, kDeterministic | kSubtypeAware);
    add(r, "pg_jsonb_exists_any", 2, 2, fnJsonbExistsSome<false>, kDeterministic | kSubtypeAware);
    add(r, "pg_jsonb_exists_all", 2, 2, fnJsonbExistsSome<true>, kDeterministic | kSubtypeAware);

    // aggregates
    addAggregate(r, "stddev_samp", makeVariance<true, true>);
    addAggregate(r, "stddev_pop", makeVariance<false, true>);
    addAggregate(r, "var_samp", makeVariance<true, false>);
    addAggregate(r, "var_pop", makeVariance<false, false>);

    // PL/pgSQL
    add(r, "pg_found", 0, 0, fnFound, 0);
    add(r, "pg_row_count", 0, 0, fnRowCount, 0);
    add(r, "pg_fetch_ok", 0, 0, fnFetchOk, 0);
    add(r, "pg_sqlerrm", 0, 0, fnSqlerrm, 0);
    add(r, "pg_sqlstate", 0, 0, fnSqlstate, 0);
    add(r, "pg_exception_matches", 1, 1, fnExceptionMatches, 0);
    add(r, "pg_raise_format", 1, -1, fnRaiseFormat, 0);
    add(r, "pg_errcode", 1, 1, fnErrcode);
    add(r, "pg_errcode_text", 1, 1, fnErrcodeText);

    TableFunctionDef series;
    series.name = "generate_series";
    series.columns = {"generate_series", "start", "stop", "step"};
    series.hiddenStart = 1;
    series.minArgs = 2;
    series.maxArgs = 3;
    series.make = [] { return std::unique_ptr<TableFunctionCursor>(new SeriesCursor()); };
    r.addTable(std::move(series));
    add(r, "regexp_match", 2, 3, fnRegexpMatch);
    add(r, "regexp_count", 2, 4, fnRegexpCount);
    add(r, "regexp_split_to_array", 2, 3, fnRegexpSplitToArray);
    add(r, "pg_between_symmetric", 3, 3, fnBetweenSymmetric);
    add(r, "justify_hours", 1, 1, fnJustify<0>);
    add(r, "justify_days", 1, 1, fnJustify<1>);
    add(r, "justify_interval", 1, 1, fnJustify<2>);
    addAggregate(r, "pg_percentile_cont", makeOrderedSet<0>, 3);
    addAggregate(r, "pg_percentile_disc", makeOrderedSet<1>, 3);
    addAggregate(r, "pg_mode", makeOrderedSet<2>, 2);
    addAggregate(r, "pg_enum_min", makeEnumExtreme<false>, 2);
    addAggregate(r, "pg_enum_max", makeEnumExtreme<true>, 2);
    TableFunctionDef matches;
    matches.name = "regexp_matches";
    matches.columns = {"regexp_matches", "string", "pattern", "flags"};
    matches.hiddenStart = 1;
    matches.minArgs = 2;
    matches.maxArgs = 3;
    matches.make = [] { return std::unique_ptr<TableFunctionCursor>(new RegexRowsCursor(false)); };
    r.addTable(std::move(matches));
    TableFunctionDef split;
    split.name = "regexp_split_to_table";
    split.columns = {"regexp_split_to_table", "string", "pattern", "flags"};
    split.hiddenStart = 1;
    split.minArgs = 2;
    split.maxArgs = 3;
    split.make = [] { return std::unique_ptr<TableFunctionCursor>(new RegexRowsCursor(true)); };
    r.addTable(std::move(split));
    TableFunctionDef unnest;
    unnest.name = "unnest";
    unnest.columns = {"unnest", "array"};
    unnest.hiddenStart = 1;
    unnest.minArgs = unnest.maxArgs = 1;
    unnest.make = [] { return std::unique_ptr<TableFunctionCursor>(new UnnestCursor()); };
    r.addTable(std::move(unnest));
}

PgStoreType pgStoreTypeOf(std::string_view declType)
{
    PgStoreType t;
    std::string u;
    u.reserve(declType.size());
    for (const char c : declType)
        u += char(c >= 'a' && c <= 'z' ? c - 32 : c);
    auto trim = [](std::string& x) {
        while (!x.empty() && std::isspace(static_cast<unsigned char>(x.back())))
            x.pop_back();
        std::size_t k = 0;
        while (k < x.size() && std::isspace(static_cast<unsigned char>(x[k])))
            ++k;
        x.erase(0, k);
    };
    trim(u);
    if (u.empty())
        return t;
    if (u.find('[') != std::string::npos || (u.size() > 6 && u.compare(u.size() - 6, 6, " ARRAY") == 0)) {
        t.kind = PgStoreType::Array;
        return t;
    }
    // The numbers in parentheses: varchar(n), numeric(p, s), timestamp(3) with time zone.
    std::int32_t nums[2] = {-1, -1};
    int count = 0;
    const std::size_t open = u.find('(');
    if (open != std::string::npos) {
        const std::size_t close = u.find(')', open);
        if (close == std::string::npos)
            return t;
        std::string inner = u.substr(open + 1, close - open - 1);
        std::size_t k = 0;
        while (k < inner.size() && count < 2) {
            while (k < inner.size() && !std::isdigit(static_cast<unsigned char>(inner[k])) && inner[k] != '-')
                ++k;
            if (k >= inner.size())
                break;
            nums[count++] = std::int32_t(std::strtol(inner.c_str() + k, nullptr, 10));
            while (k < inner.size() && inner[k] != ',')
                ++k;
        }
        u = u.substr(0, open) + u.substr(close + 1);
    }
    // One space between words.
    std::string b;
    for (const char c : u) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!b.empty() && b.back() != ' ')
                b += ' ';
        } else {
            b += c;
        }
    }
    trim(b);
    auto is = [&](std::initializer_list<const char*> names) {
        for (const char* n : names)
            if (b == n)
                return true;
        return false;
    };
    if (is({"SMALLINT", "INT2", "SMALLSERIAL", "SERIAL2"}))
        t.kind = PgStoreType::Int16;
    else if (is({"INTEGER", "INT", "INT4", "SERIAL", "SERIAL4"}))
        t.kind = PgStoreType::Int32;
    else if (is({"BIGINT", "INT8", "BIGSERIAL", "SERIAL8"}))
        t.kind = PgStoreType::Int64;
    else if (is({"NUMERIC", "DECIMAL", "DEC"})) {
        t.kind = PgStoreType::Numeric;
        t.precision = nums[0];
        t.scale = count > 1 ? nums[1] : (count == 1 ? 0 : -1);
    } else if (is({"MONEY"})) {
        t.kind = PgStoreType::Numeric;
        t.scale = 2;
    } else if (is({"REAL", "FLOAT4", "FLOAT8", "FLOAT", "DOUBLE PRECISION", "DOUBLE"}))
        t.kind = PgStoreType::Float;
    else if (is({"VARCHAR", "CHARACTER VARYING", "CHAR VARYING", "NVARCHAR"})) {
        t.kind = PgStoreType::Text;
        t.n = nums[0];
    } else if (is({"CHAR", "CHARACTER", "BPCHAR", "NCHAR"})) {
        t.kind = PgStoreType::Text;
        t.fixed = true;
        t.n = count ? nums[0] : (b == "BPCHAR" ? -1 : 1);
    } else if (is({"TEXT", "NAME", "CITEXT"}))
        t.kind = PgStoreType::Text;
    else if (is({"BOOLEAN", "BOOL"}))
        t.kind = PgStoreType::Bool;
    else if (is({"DATE"}))
        t.kind = PgStoreType::Date;
    else if (is({"TIMESTAMP", "TIMESTAMP WITHOUT TIME ZONE"}))
        t.kind = PgStoreType::Timestamp;
    else if (is({"TIMESTAMPTZ", "TIMESTAMP WITH TIME ZONE"}))
        t.kind = PgStoreType::Timestamptz;
    else if (is({"TIME", "TIME WITHOUT TIME ZONE", "TIMETZ", "TIME WITH TIME ZONE"}))
        t.kind = PgStoreType::Time;
    else if (b.rfind("INTERVAL", 0) == 0)
        t.kind = PgStoreType::Interval;
    else if (is({"UUID"}))
        t.kind = PgStoreType::Uuid;
    else if (is({"JSON"}))
        t.kind = PgStoreType::Json;
    else if (is({"JSONB"}))
        t.kind = PgStoreType::Jsonb;
    else if (is({"BYTEA"}))
        t.kind = PgStoreType::Bytea;
    return t;
}

void pgStoreConvert(const PgStoreType& t, Value& v, FuncContext& ctx)
{
    if (v.isNull())
        return;
    const Value* argv[2] = {&v, nullptr};
    Value arg, out;
    auto call = [&](void (*fn)(FuncContext&, int, Args, Value&), int argc) {
        fn(ctx, argc, argv, out);
        v = std::move(out);
    };
    switch (t.kind) {
        case PgStoreType::None:
        case PgStoreType::Enum: return;
        case PgStoreType::Int16:
        case PgStoreType::Int32:
        case PgStoreType::Int64: {
            const int bits = t.kind == PgStoreType::Int16 ? 16 : t.kind == PgStoreType::Int32 ? 32 : 64;
            if (v.type() == Type::Integer) {
                const std::int64_t i = v.integer();
                if (bits == 64 || (bits == 32 && i >= INT32_MIN && i <= INT32_MAX) ||
                    (bits == 16 && i >= INT16_MIN && i <= INT16_MAX))
                    return;
            }
            arg.setInteger(bits);
            argv[1] = &arg;
            call(fnCastInt, 2);
            return;
        }
        case PgStoreType::Numeric: {
            if (t.scale >= 0) {
                arg.setInteger(t.scale);
                argv[1] = &arg;
                call(fnNumeric, 2);
            } else if (v.type() != Type::Integer && v.type() != Type::Real) {
                call(fnNumeric, 1);
            }
            if (t.precision > 0) {
                const double limit = std::pow(10.0, double(t.precision - std::max(t.scale, 0)));
                const double x = std::fabs(v.toReal());
                if (!(x < limit) && !std::isnan(x))
                    fail("numeric field overflow");
            }
            return;
        }
        case PgStoreType::Float:
            if (v.type() == Type::Real)
                return;
            call(fnCastFloat, 1);
            return;
        case PgStoreType::Text: {
            if (v.type() != Type::Text) {
                if (v.type() == Type::Blob)
                    return;
                call(fnText, 1);
            }
            if (t.n < 0)
                return;
            const std::string_view s = v.text();
            const std::size_t length = chars(s);
            if (length <= std::size_t(t.n))
                return;
            // Spaces past the length are cut; anything else is an error.
            const std::size_t cut = offsetOf(s, std::size_t(t.n));
            for (std::size_t k = cut; k < s.size(); ++k)
                if (s[k] != ' ')
                    fail("value too long for type " + std::string(t.fixed ? "character" : "character varying") + "(" +
                         std::to_string(t.n) + ")");
            v.setText(std::string(s.substr(0, cut)));
            return;
        }
        case PgStoreType::Bool:
            if (v.type() == Type::Integer && (v.integer() == 0 || v.integer() == 1))
                return;
            call(fnCastBool, 1);
            return;
        case PgStoreType::Date:
            if (v.type() == Type::Integer || v.type() == Type::Real)
                fail("column is of type date but expression is of type " +
                     std::string(v.type() == Type::Integer ? "integer" : "numeric"));
            call(fnDate, 1);
            return;
        case PgStoreType::Timestamp:
        case PgStoreType::Timestamptz:
            if (v.type() == Type::Integer || v.type() == Type::Real)
                fail(std::string("column is of type ") +
                     (t.kind == PgStoreType::Timestamp ? "timestamp without time zone" : "timestamp with time zone") +
                     " but expression is of type " + (v.type() == Type::Integer ? "integer" : "numeric"));
            arg.setInteger(t.kind == PgStoreType::Timestamptz);
            argv[1] = &arg;
            call(fnTimestamp, 2);
            return;
        case PgStoreType::Time: call(fnTime, 1); return;
        case PgStoreType::Interval: call(fnInterval, 1); return;
        case PgStoreType::Uuid: call(fnCastUuid, 1); return;
        case PgStoreType::Json:
        case PgStoreType::Jsonb:
            if (v.type() != Type::Text || v.subtype() == kJsonSubtype)
                return;
            arg.setInteger(t.kind == PgStoreType::Jsonb);
            argv[1] = &arg;
            call(fnJson, 2);
            return;
        case PgStoreType::Bytea:
            if (v.type() == Type::Text)
                call(fnBytea, 1);
            return;
        case PgStoreType::Array: {
            if (v.type() != Type::Text)
                return;
            const std::string_view x = v.text();
            if (x.empty() || x[0] != '{')
                return;
            call(fnArray, 1);
            return;
        }
    }
}

}  // namespace sql::internal

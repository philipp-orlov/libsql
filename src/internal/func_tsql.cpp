// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The functions of the Transact-SQL dialect (SQL_DIALECT=mssql) that the SQLite set does not have. The date
// functions use the date functions of the SQLite set, so both read the same date texts.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "internal/catalog.hpp"
#include "internal/cnumeric.hpp"
#include "internal/exec.hpp"
#include "internal/func.hpp"
#include "internal/types.hpp"
#include "internal/util.hpp"
#include "sql/sql.hpp"

namespace sql::internal {

namespace {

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

std::size_t chars(std::string_view s) noexcept
{
    std::size_t n = 0;
    for (const char c : s)
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

/// The byte offset of character number count (0-based), or the size of s.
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

/// Calls a function of the SQLite set.
bool builtin(FuncContext& ctx, const char* name, std::initializer_list<const Value*> args, Value& out)
{
    const FunctionDef* def = FunctionRegistry::builtins().find(name, int(args.size()));
    if (!def || !def->scalar) {
        out.setNull();
        return false;
    }
    const FunctionDef* saved = ctx.def;
    ctx.def = def;
    def->scalar(ctx, int(args.size()), args.begin(), out);
    ctx.def = saved;
    return !out.isNull();
}

// ------------------------------------------------------------ strings ----

void fnLen(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    std::string_view s = textOf(*argv[0], scratch);
    while (!s.empty() && s.back() == ' ')
        s.remove_suffix(1);
    out.setInteger(std::int64_t(chars(s)));
}

void fnDatalength(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const Value& v = *argv[0];
    if (v.type() == Type::Text)
        out.setInteger(std::int64_t(v.text().size()));
    else if (v.type() == Type::Blob)
        out.setInteger(std::int64_t(v.blob().size()));
    else
        out.setInteger(8);
}

void fnCharindex(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b;
    const std::string_view find = textOf(*argv[0], a), s = textOf(*argv[1], b);
    std::size_t from = 0;
    if (argc > 2 && toInt64(*argv[2]) > 1)
        from = offsetOf(s, std::size_t(toInt64(*argv[2]) - 1));
    std::size_t at = std::string_view::npos;
    if (kTextIgnoresCase) {
        std::string x(find), y(s);
        for (char& ch : x)
            ch = foldAscii(ch);
        for (char& ch : y)
            ch = foldAscii(ch);
        at = y.find(x, from);
    } else {
        at = s.find(find, from);
    }
    out.setInteger(at == std::string_view::npos ? 0 : std::int64_t(chars(s.substr(0, at)) + 1));
}

void fnLeft(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = toInt64(*argv[1]);
    const std::string cut(s.substr(0, offsetOf(s, n < 0 ? 0 : std::size_t(n))));
    out.setText(cut);
}

void fnRight(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = toInt64(*argv[1]);
    const std::size_t total = chars(s);
    const std::size_t keep = n < 0 ? 0 : std::min<std::size_t>(std::size_t(n), total);
    const std::string cut(s.substr(offsetOf(s, total - keep)));
    out.setText(cut);
}

void fnReplicate(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    const std::int64_t n = toInt64(*argv[1]);
    if (n < 0) {
        out.setNull();
        return;
    }
    if (s.size() * std::uint64_t(n) > kMaxValueBytes)
        ctx.tooBig();
    std::string r;
    r.reserve(s.size() * std::size_t(n));
    for (std::int64_t i = 0; i < n; ++i)
        r += s;
    out.setText(r);
}

void fnSpace(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const std::int64_t n = toInt64(*argv[0]);
    if (n < 0) {
        out.setNull();
        return;
    }
    if (std::uint64_t(n) > kMaxValueBytes)
        ctx.tooBig();
    out.setText(std::string(std::size_t(n), ' '));
}

void fnStuff(FuncContext&, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull() || argv[1]->isNull() || argv[2]->isNull()) {
        out.setNull();
        return;
    }
    (void)argc;
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a);
    const std::string_view with = argv[3]->isNull() ? std::string_view() : textOf(*argv[3], b);
    const std::int64_t start = toInt64(*argv[1]), length = toInt64(*argv[2]);
    const std::size_t total = chars(s);
    if (start < 1 || length < 0 || std::size_t(start) > total) {
        out.setNull();
        return;
    }
    const std::size_t from = offsetOf(s, std::size_t(start - 1));
    const std::size_t to = from + offsetOf(s.substr(from), std::size_t(length));
    std::string r(s.substr(0, from));
    r += with;
    r += s.substr(to);
    out.setText(r);
}

void fnReverse(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    std::string r;
    r.reserve(s.size());
    for (std::size_t end = s.size(); end > 0;) {
        std::size_t begin = end - 1;
        while (begin > 0 && (static_cast<unsigned char>(s[begin]) & 0xC0) == 0x80)
            --begin;
        r.append(s.data() + begin, end - begin);
        end = begin;
    }
    out.setText(r);
}

void fnQuotename(FuncContext&, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    std::string a, b;
    const std::string_view s = textOf(*argv[0], a);
    char open = '[', close = ']';
    if (argc > 1 && !argv[1]->isNull()) {
        const std::string_view q = textOf(*argv[1], b);
        if (!q.empty() && (q[0] == '\'' || q[0] == '"'))
            open = close = q[0];
        else if (!q.empty() && q[0] == '(')
            open = '(', close = ')';
    }
    std::string r(1, open);
    for (const char c : s) {
        r += c;
        if (c == close)
            r += c;
    }
    r += close;
    out.setText(r);
}

void fnAscii(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string scratch;
    const std::string_view s = textOf(*argv[0], scratch);
    if (s.empty())
        out.setNull();
    else
        out.setInteger(static_cast<unsigned char>(s[0]));
}

void fnIsnumeric(FuncContext&, int, Args argv, Value& out)
{
    const Value& v = *argv[0];
    if (v.isNumeric()) {
        out.setInteger(1);
        return;
    }
    if (v.type() != Type::Text) {
        out.setInteger(0);
        return;
    }
    const std::string_view s = v.text();
    std::size_t consumed = 0;
    (void)parseDouble(s, &consumed);
    std::size_t end = consumed;
    while (end < s.size() && s[end] == ' ')
        ++end;
    out.setInteger(!s.empty() && consumed > 0 && end == s.size());
}

void fnSquare(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    const double x = toDouble(*argv[0]);
    out.setReal(x * x);
}

void fnChoose(FuncContext&, int argc, Args argv, Value& out)
{
    const std::int64_t i = argv[0]->isNull() ? 0 : toInt64(*argv[0]);
    if (i < 1 || i >= argc)
        out.setNull();
    else
        out = *argv[i];
}

void fnNewid(FuncContext&, int, Args, Value& out)
{
    static thread_local std::mt19937_64 gen{std::random_device{}()};
    const std::uint64_t a = gen(), b = gen();
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08X-%04X-4%03X-%04X-%012llX", unsigned(a >> 32), unsigned((a >> 16) & 0xFFFF),
                  unsigned(a & 0xFFF), unsigned(0x8000 | ((b >> 48) & 0x3FFF)),
                  static_cast<unsigned long long>(b & 0xFFFFFFFFFFFFull));
    out.setText(std::string_view(buf, 36));
}

void fnRand(FuncContext&, int, Args, Value& out)
{
    static thread_local std::mt19937_64 gen{std::random_device{}()};
    out.setReal(std::uniform_real_distribution<double>(0.0, 1.0)(gen));
}

// -------------------------------------------------------------- dates ----

std::int64_t floorDiv(std::int64_t a, std::int64_t b) noexcept
{
    return a / b - ((a % b != 0) && ((a < 0) != (b < 0)));
}

struct Parts
{
    std::int64_t year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, milli = 0;
    std::int64_t dayOfYear = 0, weekday = 0;  ///< weekday: 0 is Sunday
    std::int64_t unix = 0;                    ///< seconds since 1970
    std::string clock;                        ///< HH:MM:SS.fff
};

/// A date text in a form of SQL Server's that the SQLite functions do not read, as ISO text: 20240704 and
/// 07/04/2024, each with or without a time. dayFirst: 03/04/2024 is the third of April. False: no such form.
bool isoDate(std::string_view s, bool dayFirst, std::string& out)
{
    while (!s.empty() && s.front() == ' ')
        s.remove_prefix(1);
    const auto digit = [&](std::size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9'; };
    std::size_t n = 0;
    while (digit(n))
        ++n;
    char buf[16];
    if (n == 8 && (s.size() == 8 || s[8] == ' ' || s[8] == 'T')) {
        std::snprintf(buf, sizeof buf, "%.4s-%.2s-%.2s", s.data(), s.data() + 4, s.data() + 6);
        out = buf;
        out += s.substr(8);
        return true;
    }
    if (n < 1 || n > 2 || n >= s.size() || (s[n] != '/' && s[n] != '.' && s[n] != '-'))
        return false;
    const char sep = s[n];
    std::size_t m = n + 1;
    while (digit(m))
        ++m;
    if (m == n + 1 || m > n + 3 || m >= s.size() || s[m] != sep)
        return false;
    std::size_t y = m + 1;
    while (digit(y))
        ++y;
    if (y != m + 5 || (y < s.size() && s[y] != ' '))
        return false;
    const int a = std::atoi(std::string(s.substr(0, n)).c_str()), b = std::atoi(std::string(s.substr(n + 1, m - n - 1)).c_str());
    std::snprintf(buf, sizeof buf, "%.4s-%02d-%02d", s.data() + m + 1, dayFirst ? b : a, dayFirst ? a : b);
    out = buf;
    out += s.substr(y);
    return true;
}

/// The parts of a date value; false when it is no date.
bool partsOf(FuncContext& ctx, const Value& v, Parts& p)
{
    Value text;
    const Value format(std::string_view("%Y %m %d %H %M %f %j %w %s"));
    std::string iso;
    if (v.type() == Type::Text && isoDate(v.text(), false, iso)) {
        const Value date{std::string_view(iso)};
        if (!builtin(ctx, "strftime", {&format, &date}, text))
            return false;
    } else if (v.isNull() || !builtin(ctx, "strftime", {&format, &v}, text)) {
        return false;
    }
    if (text.isNull())
        return false;
    const std::string s(text.text());
    double seconds = 0;
    long long year = 0, month = 0, day = 0, hour = 0, minute = 0, doy = 0, wd = 0, unix = 0;
    if (std::sscanf(s.c_str(), "%lld %lld %lld %lld %lld %lf %lld %lld %lld", &year, &month, &day, &hour, &minute, &seconds,
                    &doy, &wd, &unix) != 9)
        return false;
    p.year = year;
    p.month = month;
    p.day = day;
    p.hour = hour;
    p.minute = minute;
    p.second = std::int64_t(seconds);
    p.milli = std::int64_t(std::llround((seconds - double(p.second)) * 1000.0));
    if (p.milli > 999)
        p.milli = 999;
    p.dayOfYear = doy;
    p.weekday = wd;
    p.unix = unix;
    char clock[24];
    std::snprintf(clock, sizeof clock, "%02d:%02d:%02d.%03d", int(hour), int(minute), int(p.second), int(p.milli));
    p.clock = clock;
    return true;
}

enum class Part { Year, Quarter, Month, DayOfYear, Day, Week, Weekday, Hour, Minute, Second, Millisecond, Unknown };

Part partOf(std::string_view w) noexcept
{
    const auto is = [&](std::initializer_list<const char*> names) {
        for (const char* n : names)
            if (w == n)
                return true;
        return false;
    };
    if (is({"year", "yy", "yyyy"}))
        return Part::Year;
    if (is({"quarter", "qq", "q"}))
        return Part::Quarter;
    if (is({"month", "mm", "m"}))
        return Part::Month;
    if (is({"dayofyear", "dy", "y"}))
        return Part::DayOfYear;
    if (is({"day", "dd", "d"}))
        return Part::Day;
    if (is({"week", "wk", "ww"}))
        return Part::Week;
    if (is({"weekday", "dw", "w"}))
        return Part::Weekday;
    if (is({"hour", "hh"}))
        return Part::Hour;
    if (is({"minute", "mi", "n"}))
        return Part::Minute;
    if (is({"second", "ss", "s"}))
        return Part::Second;
    if (is({"millisecond", "ms"}))
        return Part::Millisecond;
    return Part::Unknown;
}

Part partArg(FuncContext& ctx, const Value& v)
{
    std::string scratch;
    const Part p = v.isNull() ? Part::Unknown : partOf(toLower(textOf(v, scratch)));
    if (p == Part::Unknown)
        ctx.error("the date part is not known");
    return p;
}

std::int64_t datepart(Part part, const Parts& p)
{
    switch (part) {
        case Part::Year: return p.year;
        case Part::Quarter: return (p.month - 1) / 3 + 1;
        case Part::Month: return p.month;
        case Part::DayOfYear: return p.dayOfYear;
        case Part::Day: return p.day;
        // The week that has January 1 is week 1; a week starts on Sunday.
        case Part::Week: return (p.dayOfYear - 1 + ((p.weekday - (p.dayOfYear - 1)) % 7 + 7) % 7) / 7 + 1;
        case Part::Weekday: return p.weekday + 1;
        case Part::Hour: return p.hour;
        case Part::Minute: return p.minute;
        case Part::Second: return p.second;
        default: return p.milli;
    }
}

void fnDatepart(FuncContext& ctx, int, Args argv, Value& out)
{
    const Part part = partArg(ctx, *argv[0]);
    Parts p;
    if (!partsOf(ctx, *argv[1], p)) {
        out.setNull();
        return;
    }
    out.setInteger(datepart(part, p));
}

void fnDatename(FuncContext& ctx, int, Args argv, Value& out)
{
    static const char* const kMonths[] = {"January", "February", "March", "April", "May", "June", "July",
                                          "August", "September", "October", "November", "December"};
    static const char* const kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    const Part part = partArg(ctx, *argv[0]);
    Parts p;
    if (!partsOf(ctx, *argv[1], p)) {
        out.setNull();
        return;
    }
    if (part == Part::Month)
        out.setText(kMonths[p.month - 1]);
    else if (part == Part::Weekday)
        out.setText(kDays[p.weekday]);
    else
        out.setText(std::to_string(datepart(part, p)));
}

template <Part kPart>
void fnPartOf(FuncContext& ctx, int, Args argv, Value& out)
{
    Parts p;
    if (!partsOf(ctx, *argv[0], p)) {
        out.setNull();
        return;
    }
    out.setInteger(datepart(kPart, p));
}

int daysIn(std::int64_t year, std::int64_t month) noexcept
{
    static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return month == 2 && leap ? 29 : kDays[month - 1];
}

/// A date text keeps its form: a date with no time stays a date when only days and larger parts change.
bool dateOnly(const Value& v) noexcept
{
    return v.type() == Type::Text && (v.text().size() == 10 || v.text().size() == 8);
}

void fnDateadd(FuncContext& ctx, int, Args argv, Value& out)
{
    const Part part = partArg(ctx, *argv[0]);
    Parts p;
    if (argv[1]->isNull() || !partsOf(ctx, *argv[2], p)) {
        out.setNull();
        return;
    }
    const std::int64_t n = toInt64(*argv[1]);
    const bool wholeDays = part != Part::Hour && part != Part::Minute && part != Part::Second && part != Part::Millisecond;
    const bool asDate = dateOnly(*argv[2]) && wholeDays;
    char buf[64];
    if (part == Part::Year || part == Part::Quarter || part == Part::Month) {
        // The day stays, or becomes the last day of a shorter month.
        const std::int64_t months = p.year * 12 + (p.month - 1) + (part == Part::Year ? n * 12 : part == Part::Quarter ? n * 3 : n);
        const std::int64_t year = floorDiv(months, 12), month = months - year * 12 + 1;
        const int day = std::min<int>(int(p.day), daysIn(year, month));
        if (asDate)
            std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", int(year), int(month), day);
        else
            std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %s", int(year), int(month), day, p.clock.c_str());
        out.setText(buf);
        return;
    }
    switch (part) {
        case Part::Week: std::snprintf(buf, sizeof buf, "%+lld days", static_cast<long long>(n * 7)); break;
        case Part::Hour: std::snprintf(buf, sizeof buf, "%+lld hours", static_cast<long long>(n)); break;
        case Part::Minute: std::snprintf(buf, sizeof buf, "%+lld minutes", static_cast<long long>(n)); break;
        case Part::Second: std::snprintf(buf, sizeof buf, "%+lld seconds", static_cast<long long>(n)); break;
        case Part::Millisecond: std::snprintf(buf, sizeof buf, "%+.3f seconds", double(n) / 1000.0); break;
        default: std::snprintf(buf, sizeof buf, "%+lld days", static_cast<long long>(n)); break;
    }
    const Value format(std::string_view(asDate ? "%Y-%m-%d" : "%Y-%m-%d %H:%M:%f"));
    const Value modifier{std::string_view(buf)};
    // The parts again as ISO text: the date can be in a form that strftime does not read.
    char iso[48];
    std::snprintf(iso, sizeof iso, "%04d-%02d-%02d %s", int(p.year), int(p.month), int(p.day), p.clock.c_str());
    const Value date{std::string_view(iso)};
    builtin(ctx, "strftime", {&format, &date, &modifier}, out);
}

void fnDatediff(FuncContext& ctx, int, Args argv, Value& out)
{
    const Part part = partArg(ctx, *argv[0]);
    Parts a, b;
    if (!partsOf(ctx, *argv[1], a) || !partsOf(ctx, *argv[2], b)) {
        out.setNull();
        return;
    }
    // The count of boundaries of the part between the two dates.
    const auto day = [](const Parts& p) { return floorDiv(p.unix, 86400); };
    switch (part) {
        case Part::Year: out.setInteger(b.year - a.year); break;
        case Part::Quarter: out.setInteger((b.year * 4 + (b.month - 1) / 3) - (a.year * 4 + (a.month - 1) / 3)); break;
        case Part::Month: out.setInteger((b.year * 12 + b.month) - (a.year * 12 + a.month)); break;
        // 1970-01-01 is a Thursday: day + 4 is a count of days from a Sunday.
        case Part::Week: out.setInteger(floorDiv(day(b) + 4, 7) - floorDiv(day(a) + 4, 7)); break;
        case Part::Hour: out.setInteger(floorDiv(b.unix, 3600) - floorDiv(a.unix, 3600)); break;
        case Part::Minute: out.setInteger(floorDiv(b.unix, 60) - floorDiv(a.unix, 60)); break;
        case Part::Second: out.setInteger(b.unix - a.unix); break;
        case Part::Millisecond: out.setInteger((b.unix - a.unix) * 1000 + (b.milli - a.milli)); break;
        default: out.setInteger(day(b) - day(a)); break;
    }
}

template <bool kLocal>
void fnNow(FuncContext& ctx, int, Args, Value& out)
{
    const Value format(std::string_view("%Y-%m-%d %H:%M:%f")), now(std::string_view("now")), local(std::string_view("localtime"));
    if (kLocal)
        builtin(ctx, "strftime", {&format, &now, &local}, out);
    else
        builtin(ctx, "strftime", {&format, &now}, out);
}

void fnEomonth(FuncContext& ctx, int argc, Args argv, Value& out)
{
    // An omitted offset is zero; an offset given as NULL makes the result NULL, as in T-SQL.
    Parts p;
    if ((argc > 1 && argv[1]->isNull()) || !partsOf(ctx, *argv[0], p)) {
        out.setNull();
        return;
    }
    const std::int64_t months = p.year * 12 + (p.month - 1) + (argc > 1 ? toInt64(*argv[1]) : 0);
    const std::int64_t year = floorDiv(months, 12), month = months - year * 12 + 1;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", int(year), int(month), daysIn(year, month));
    out.setText(buf);
}

// ------------------------------------------------- the connection's state --

ConnectionState::Tsql* stateOf(FuncContext& ctx) noexcept
{
    return ctx.conn ? &ctx.conn->tsql : nullptr;
}

void fnRowcount(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn ? ctx.conn->tsql.rowCount : 0);
}
void fnTrancount(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn ? ctx.conn->tsql.tranCount : 0);
}
void fnXactState(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn && ctx.conn->tsql.tranCount > 0 ? 1 : 0);
}
/// UPDATE(column) in a trigger.
void fnUpdated(FuncContext& ctx, int, Args argv, Value& out)
{
    bool hit = false;
    if (ctx.conn && !ctx.conn->tsql.updated.empty() && argv[0]->type() == Type::Text) {
        const std::string_view name = argv[0]->text();
        for (const std::string& column : ctx.conn->tsql.updated.back())
            hit = hit || column == name;
    }
    out.setInteger(hit ? 1 : 0);
}
void fnNestlevel(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn ? ctx.conn->tsql.nestLevel : 0);
}
void fnLastError(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn ? ctx.conn->tsql.lastError : 0);
}
void fnIdentity(FuncContext& ctx, int, Args, Value& out)
{
    const std::int64_t id = ctx.conn ? ctx.conn->lastInsertRowid.load(std::memory_order_relaxed) : 0;
    if (id == 0)
        out.setNull();
    else
        out.setInteger(id);
}
void fnFetchStatus(FuncContext& ctx, int, Args, Value& out)
{
    out.setInteger(ctx.conn ? ctx.conn->tsql.fetchStatus : -1);
}
void fnSpid(FuncContext&, int, Args, Value& out)
{
    out.setInteger(1);
}
void fnVersion(FuncContext&, int, Args, Value& out)
{
    out.setText(std::string("libsql ") + version() + " (Transact-SQL dialect)");
}
void fnDbName(FuncContext&, int, Args, Value& out)
{
    out.setText("main");
}
void fnUserName(FuncContext&, int, Args, Value& out)
{
    out.setText("dbo");
}

template <int kField>
void fnErrorField(FuncContext& ctx, int, Args, Value& out)
{
    const ConnectionState::Tsql* ts = stateOf(ctx);
    if (!ts || ts->handling.empty()) {
        out.setNull();
        return;
    }
    const ConnectionState::TsqlError& e = ts->handling.back();
    switch (kField) {
        case 0: out.setInteger(e.number); break;
        case 1: out.setText(e.message); break;
        case 2: out.setInteger(e.severity); break;
        case 3: out.setInteger(e.state); break;
        default: out.setNull(); break;  // ERROR_LINE, ERROR_PROCEDURE
    }
}

/// OBJECT_ID('name'): the id of a table, view, procedure, function or trigger; NULL when there is none.
void fnObjectId(FuncContext& ctx, int, Args argv, Value& out)
{
    out.setNull();
    const ConnectionState::Tsql* ts = stateOf(ctx);
    if (argv[0]->isNull() || !ts || !ts->session)
        return;
    std::string scratch;
    std::string_view full = textOf(*argv[0], scratch);
    // The last part of [db].[schema].[name], without its brackets.
    std::string name;
    for (std::size_t i = 0; i < full.size(); ++i) {
        const char c = full[i];
        if (c == '.') {
            name.clear();
        } else if (c == '[') {
            const std::size_t close = full.find(']', i);
            if (close == std::string_view::npos)
                return;
            name.assign(full.substr(i + 1, close - i - 1));
            i = close;
        } else {
            name += c;
        }
    }
    Session& s = *ts->session;
    for (std::size_t i = 0; i < s.stores.size(); ++i) {
        if (!s.stores[i].catalog)
            continue;
        const Catalog& cat = s.catalog(i);
        std::uint64_t id = 0;
        if (const Table* t = cat.findTable(name))
            id = t->id;
        else if (const View* v = cat.findView(name))
            id = v->id;
        else if (const Routine* r = cat.findRoutine(name))
            id = r->id;
        else if (const Trigger* g = cat.findTrigger(name))
            id = g->id;
        else
            continue;
        out.setInteger(std::int64_t(id));
        return;
    }
}

// ------------------------------------------------------ more functions ----

/// tsql_date(text [, style]): a date text of SQL Server's as ISO text; any other value as it is.
void fnIsoDate(FuncContext&, int argc, Args argv, Value& out)
{
    const std::int64_t style = argc > 1 && !argv[1]->isNull() ? toInt64(*argv[1]) % 100 : 0;
    std::string iso;
    if (argv[0]->type() == Type::Text && isoDate(argv[0]->text(), style == 3 || style == 4 || style == 5, iso))
        out.setText(iso);
    else
        out = *argv[0];
}

const char* const kMonthNames[] = {"January", "February", "March",     "April",   "May",      "June",
                                   "July",    "August",   "September", "October", "November", "December"};
const char* const kDayNames[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

/// A date as a .NET custom format gives it (yyyy, MM, dd, HH, mm, ss, fff, tt, MMMM, dddd, ...).
std::string dateFormat(const Parts& p, std::string_view f)
{
    std::string out;
    char buf[16];
    const auto put = [&](const char* fmt, std::int64_t v) {
        std::snprintf(buf, sizeof buf, fmt, int(v));
        out += buf;
    };
    const std::int64_t hour12 = p.hour % 12 == 0 ? 12 : p.hour % 12;
    for (std::size_t i = 0; i < f.size();) {
        const char c = f[i];
        std::size_t n = 1;
        while (i + n < f.size() && f[i + n] == c)
            ++n;
        switch (c) {
            case 'y': n >= 3 ? put("%04d", p.year) : put("%02d", p.year % 100); break;
            case 'M':
                if (n >= 4)
                    out += kMonthNames[p.month - 1];
                else if (n == 3)
                    out.append(kMonthNames[p.month - 1], 3);
                else
                    put(n == 2 ? "%02d" : "%d", p.month);
                break;
            case 'd':
                if (n >= 4)
                    out += kDayNames[p.weekday];
                else if (n == 3)
                    out.append(kDayNames[p.weekday], 3);
                else
                    put(n == 2 ? "%02d" : "%d", p.day);
                break;
            case 'H': put(n >= 2 ? "%02d" : "%d", p.hour); break;
            case 'h': put(n >= 2 ? "%02d" : "%d", hour12); break;
            case 'm': put(n >= 2 ? "%02d" : "%d", p.minute); break;
            case 's': put(n >= 2 ? "%02d" : "%d", p.second); break;
            case 'f':
                std::snprintf(buf, sizeof buf, "%03d", int(p.milli));
                out.append(buf, n < 3 ? n : 3);
                break;
            case 't': out += n >= 2 ? (p.hour < 12 ? "AM" : "PM") : (p.hour < 12 ? "A" : "P"); break;
            case '\'':
            case '"': {
                const std::size_t close = f.find(c, i + 1);
                out += f.substr(i + 1, close == std::string_view::npos ? std::string_view::npos : close - i - 1);
                n = close == std::string_view::npos ? f.size() - i : close - i + 1;
                break;
            }
            case '\\':
                if (i + 1 < f.size())
                    out += f[i + 1];
                n = 2;
                break;
            default: out.append(n, c); break;
        }
        i += n;
    }
    return out;
}

/// The digits of a number with separators between the thousands.
std::string grouped(std::string digits)
{
    const std::size_t dot = digits.find('.');
    std::size_t at = dot == std::string::npos ? digits.size() : dot;
    const std::size_t first = !digits.empty() && digits[0] == '-' ? 1 : 0;
    while (at > first + 3) {
        at -= 3;
        digits.insert(at, ",");
    }
    return digits;
}

std::string fixed(double v, int decimals)
{
    char buf[400];
    std::snprintf(buf, sizeof buf, "%.*f", decimals < 0 ? 0 : decimals > 30 ? 30 : decimals, v);
    return buf;
}

/// A number as a .NET format gives it: N2, F1, C, D5, P, X, and patterns such as #,##0.00.
std::string numberFormat(const Value& v, std::string_view f)
{
    const double x = toDouble(v);
    if (!f.empty() && std::isalpha(static_cast<unsigned char>(f[0])) &&
        f.find_first_not_of("0123456789", 1) == std::string_view::npos) {
        const int digits = f.size() > 1 ? std::atoi(std::string(f.substr(1)).c_str()) : -1;
        switch (f[0]) {
            case 'N':
            case 'n': return grouped(fixed(x, digits < 0 ? 2 : digits));
            case 'F':
            case 'f': return fixed(x, digits < 0 ? 2 : digits);
            case 'C':
            case 'c': return (x < 0 ? "-$" : "$") + grouped(fixed(std::fabs(x), digits < 0 ? 2 : digits));
            case 'P':
            case 'p': return grouped(fixed(x * 100, digits < 0 ? 2 : digits)) + "%";
            case 'D':
            case 'd': {
                char buf[64];
                std::snprintf(buf, sizeof buf, "%0*lld", (digits < 0 ? 0 : digits > 40 ? 40 : digits) + (x < 0 ? 1 : 0),
                              static_cast<long long>(toInt64(v)));
                return buf;
            }
            case 'X':
            case 'x': {
                char buf[64];
                std::snprintf(buf, sizeof buf, f[0] == 'X' ? "%0*llX" : "%0*llx", digits < 0 ? 0 : digits > 40 ? 40 : digits,
                              static_cast<unsigned long long>(toInt64(v)));
                return buf;
            }
            default: break;
        }
    }
    // A pattern: 0 is a digit that always shows, # one that shows when there is a digit.
    const std::size_t dot = f.find('.');
    const std::string_view whole = f.substr(0, dot), part = dot == std::string_view::npos ? std::string_view() : f.substr(dot + 1);
    int most = 0, least = 0, lead = 0;
    for (const char c : part) {
        most += c == '0' || c == '#';
        if (c == '0')
            least = most;
    }
    for (const char c : whole)
        lead += c == '0';
    std::string s = fixed(std::fabs(x), most);
    if (most > 0) {
        std::size_t keep = s.size();
        while (keep > s.size() - std::size_t(most - least) && s[keep - 1] == '0')
            --keep;
        s.resize(keep);
        if (!s.empty() && s.back() == '.')
            s.pop_back();
    }
    std::size_t intDigits = s.find('.');
    if (intDigits == std::string::npos)
        intDigits = s.size();
    if (lead == 0 && intDigits == 1 && s[0] == '0' && s.size() > 1)
        s.erase(0, 1);
    else if (intDigits < std::size_t(lead))
        s.insert(0, std::size_t(lead) - intDigits, '0');
    if (whole.find(',') != std::string_view::npos)
        s = grouped(std::move(s));
    return x < 0 ? "-" + s : s;
}

void fnFormat(FuncContext& ctx, int argc, Args argv, Value& out)
{
    if (anyNull(2, argv, out))
        return;
    (void)argc;  // the culture has no effect
    std::string scratch;
    std::string_view f = textOf(*argv[1], scratch);
    if (argv[0]->type() != Type::Text) {
        out.setText(numberFormat(*argv[0], f));
        return;
    }
    Parts p;
    if (!partsOf(ctx, *argv[0], p)) {
        out.setNull();
        return;
    }
    if (f.size() == 1) {
        switch (f[0]) {
            case 'd': f = "M/d/yyyy"; break;
            case 'D': f = "dddd, MMMM d, yyyy"; break;
            case 't': f = "h:mm tt"; break;
            case 'T': f = "h:mm:ss tt"; break;
            case 'g': f = "M/d/yyyy h:mm tt"; break;
            case 'G': f = "M/d/yyyy h:mm:ss tt"; break;
            case 's': f = "yyyy-MM-ddTHH:mm:ss"; break;
            default: break;
        }
    }
    out.setText(dateFormat(p, f));
}

/// tsql_style(value, style): the text of a date in a style of CONVERT; a value that is no date as it is.
void fnStyle(FuncContext& ctx, int, Args argv, Value& out)
{
    Parts p;
    if (argv[1]->isNull() || argv[0]->type() != Type::Text || !partsOf(ctx, *argv[0], p)) {
        out = *argv[0];
        return;
    }
    const std::int64_t style = toInt64(*argv[1]);
    const bool century = style >= 100 || style == 20 || style == 21 || style == 23 || style == 25;
    const char* f = nullptr;
    switch (style % 100) {
        case 0: f = "MMM d yyyy h:mmtt"; break;
        case 1: f = century ? "MM/dd/yyyy" : "MM/dd/yy"; break;
        case 2: f = century ? "yyyy.MM.dd" : "yy.MM.dd"; break;
        case 3: f = century ? "dd/MM/yyyy" : "dd/MM/yy"; break;
        case 4: f = century ? "dd.MM.yyyy" : "dd.MM.yy"; break;
        case 5: f = century ? "dd-MM-yyyy" : "dd-MM-yy"; break;
        case 6: f = century ? "dd MMM yyyy" : "dd MMM yy"; break;
        case 7: f = century ? "MMM dd, yyyy" : "MMM dd, yy"; break;
        case 8: f = "HH:mm:ss"; break;
        case 10: f = century ? "MM-dd-yyyy" : "MM-dd-yy"; break;
        case 11: f = century ? "yyyy/MM/dd" : "yy/MM/dd"; break;
        case 12: f = century ? "yyyyMMdd" : "yyMMdd"; break;
        case 14: f = "HH:mm:ss:fff"; break;
        case 20: f = "yyyy-MM-dd HH:mm:ss"; break;
        case 21:
        case 25: f = "yyyy-MM-dd HH:mm:ss.fff"; break;
        case 23: f = "yyyy-MM-dd"; break;
        case 26:
        case 27: f = "yyyy-MM-ddTHH:mm:ss.fff"; break;
        default: break;
    }
    if (!f)
        out = *argv[0];
    else
        out.setText(dateFormat(p, f));
}

void fnIsdate(FuncContext& ctx, int, Args argv, Value& out)
{
    Parts p;
    out.setInteger(argv[0]->type() == Type::Text && partsOf(ctx, *argv[0], p) ? 1 : 0);
}

void fnDatefromparts(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::int64_t v[7] = {0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < argc && i < 7; ++i)
        v[i] = toInt64(*argv[i]);
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > daysIn(v[0], v[1]) || v[0] < 1 || v[0] > 9999 || v[3] < 0 || v[3] > 23 ||
        v[4] < 0 || v[4] > 59 || v[5] < 0 || v[5] > 59 || v[6] < 0 || v[6] > 999)
        throw Error(ErrorCode::Runtime, "Cannot construct data type date, some of the arguments have values which are not valid.");
    char buf[40];
    if (argc <= 3)
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", int(v[0]), int(v[1]), int(v[2]));
    else
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02d %02d:%02d:%02d.%03d", int(v[0]), int(v[1]), int(v[2]), int(v[3]),
                      int(v[4]), int(v[5]), int(v[6]));
    out.setText(buf);
}

/// One character of a LIKE pattern at p against the character at s: the length of the pattern item, or 0 for no match.
std::size_t likeItem(std::string_view p, char c) noexcept
{
    if (p[0] == '_')
        return 1;
    if (p[0] != '[')
        return foldAscii(p[0]) == foldAscii(c) ? 1 : 0;
    const std::size_t close = p.find(']', 2);
    if (close == std::string_view::npos)
        return p[0] == c ? 1 : 0;
    std::size_t i = 1;
    const bool negate = p[i] == '^';
    i += negate;
    bool hit = false;
    const char x = foldAscii(c);
    for (; i < close; ++i) {
        if (i + 2 < close && p[i + 1] == '-') {
            hit = hit || (foldAscii(p[i]) <= x && x <= foldAscii(p[i + 2]));
            i += 2;
        } else {
            hit = hit || foldAscii(p[i]) == x;
        }
    }
    return hit != negate ? close + 1 : 0;
}

/// True when the pattern matches a prefix of s (whole: all of s).
bool likeHere(std::string_view p, std::string_view s, bool whole) noexcept
{
    while (!p.empty()) {
        if (p[0] == '%') {
            p.remove_prefix(1);
            if (p.empty())
                return true;
            for (std::size_t i = 0; i <= s.size(); ++i)
                if (likeHere(p, s.substr(i), whole))
                    return true;
            return false;
        }
        if (s.empty())
            return false;
        const std::size_t n = likeItem(p, s[0]);
        if (n == 0)
            return false;
        p.remove_prefix(n);
        s.remove_prefix(1);
    }
    return !whole || s.empty();
}

void fnPatindex(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b;
    std::string_view p = textOf(*argv[0], a);
    const std::string_view s = textOf(*argv[1], b);
    const bool anywhere = !p.empty() && p[0] == '%';
    if (anywhere)
        p.remove_prefix(1);
    const bool open = !p.empty() && p.back() == '%';
    for (std::size_t i = 0; i <= s.size(); ++i) {
        if (likeHere(p, s.substr(i), !open)) {
            out.setInteger(std::int64_t(chars(s.substr(0, i)) + 1));
            return;
        }
        if (!anywhere)
            break;
    }
    out.setInteger(0);
}

void fnStr(FuncContext&, int argc, Args argv, Value& out)
{
    if (argv[0]->isNull()) {
        out.setNull();
        return;
    }
    const std::int64_t length = argc > 1 && !argv[1]->isNull() ? toInt64(*argv[1]) : 10;
    const std::int64_t decimals = argc > 2 && !argv[2]->isNull() ? toInt64(*argv[2]) : 0;
    std::string s = fixed(toDouble(*argv[0]), int(decimals > 16 ? 16 : decimals));
    if (length < 0 || length > 8000) {
        out.setNull();
        return;
    }
    if (s.size() > std::size_t(length))
        s.assign(std::size_t(length), '*');
    else
        s.insert(0, std::size_t(length) - s.size(), ' ');
    out.setText(s);
}

void fnTranslate(FuncContext&, int argc, Args argv, Value& out)
{
    if (anyNull(argc, argv, out))
        return;
    std::string a, b, c;
    const std::string_view s = textOf(*argv[0], a), from = textOf(*argv[1], b), to = textOf(*argv[2], c);
    if (from.size() != to.size())
        throw Error(ErrorCode::Runtime, "The second and third arguments of the TRANSLATE built-in function must contain an "
                                        "equal number of characters.");
    std::string r(s);
    for (char& ch : r) {
        const std::size_t at = from.find(ch);
        if (at != std::string_view::npos)
            ch = to[at];
    }
    out.setText(r);
}

void fnConstText(FuncContext&, int, Args, Value& out)
{
    out.setText("libsql");
}

/// STRING_SPLIT(text, separator): one row for each part, in the column value.
class SplitCursor final : public TableFunctionCursor
{
public:
    void open(FuncContext&, int argc, Args argv) override
    {
        parts_.clear();
        at_ = 0;
        if (argc < 2 || argv[0]->isNull() || argv[1]->isNull())
            return;
        std::string a, b;
        const std::string_view s = textOf(*argv[0], a), sep = textOf(*argv[1], b);
        if (sep.empty())
            throw Error(ErrorCode::Runtime, "Procedure expects parameter 'separator' of type 'nchar(1)/nvarchar(1)'.");
        std::size_t from = 0;
        for (;;) {
            const std::size_t hit = s.find(sep, from);
            parts_.emplace_back(s.substr(from, hit == std::string_view::npos ? std::string_view::npos : hit - from));
            if (hit == std::string_view::npos)
                break;
            from = hit + sep.size();
        }
    }
    bool eof() const override { return at_ >= parts_.size(); }
    void next(FuncContext&) override { ++at_; }
    void column(FuncContext&, int i, Value& out) override
    {
        if (i == 0)
            out.setText(parts_[at_]);
        else
            out.setInteger(std::int64_t(at_) + 1);
    }
    std::int64_t rowid() const override { return std::int64_t(at_) + 1; }

private:
    std::vector<std::string> parts_;
    std::size_t at_ = 0;
};

/// tsql_rows(k): the rows of a table that the batch that runs now has in memory (a table variable of a function, or
/// the table that the function returns for k = 0). The columns are c0 to c63.
class MemRowsCursor final : public TableFunctionCursor
{
public:
    void open(FuncContext& ctx, int argc, Args argv) override
    {
        rows_.clear();
        at_ = 0;
        if (argc < 1 || !ctx.conn || ctx.conn->tsql.memFrames.empty())
            return;
        const auto& frame = ctx.conn->tsql.memFrames.back();
        const std::int64_t k = argv[0]->toInteger();
        if (k == 0)
            rows_ = *frame.returned;
        else if (std::size_t(k) <= frame.tables->size())
            rows_ = (*frame.tables)[std::size_t(k) - 1];
    }
    bool eof() const override { return at_ >= rows_.size(); }
    void next(FuncContext&) override { ++at_; }
    void column(FuncContext&, int i, Value& out) override
    {
        if (i >= 0 && std::size_t(i) < rows_[at_].size())
            out = rows_[at_][std::size_t(i)];
        else
            out.setNull();
    }
    std::int64_t rowid() const override { return std::int64_t(at_) + 1; }

private:
    std::vector<std::vector<Value>> rows_;
    std::size_t at_ = 0;
};

/// MERGE: a row of the target that two rows of the source would change.
[[noreturn]] void fnMergeTwice(FuncContext&, int, Args, Value&)
{
    throw Error(ErrorCode::Runtime,
                "The MERGE statement attempted to UPDATE or DELETE the same row more than once. This happens when a "
                "target row matches more than one source row. A MERGE statement cannot UPDATE/DELETE the same row of "
                "the target table multiple times. Refine the ON clause to ensure a target row matches at most one "
                "source row, or use the GROUP BY clause to group the source rows.");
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

}  // namespace

void registerTsqlFunctions(FunctionRegistry& r)
{
    add(r, "len", 1, 1, fnLen);
    add(r, "sql_merge_twice", 0, 0, fnMergeTwice, 0);
    add(r, "datalength", 1, 1, fnDatalength);
    add(r, "charindex", 2, 3, fnCharindex);
    add(r, "left", 2, 2, fnLeft);
    add(r, "right", 2, 2, fnRight);
    add(r, "replicate", 2, 2, fnReplicate);
    add(r, "space", 1, 1, fnSpace);
    add(r, "stuff", 4, 4, fnStuff);
    add(r, "reverse", 1, 1, fnReverse);
    add(r, "quotename", 1, 2, fnQuotename);
    add(r, "ascii", 1, 1, fnAscii);
    add(r, "isnumeric", 1, 1, fnIsnumeric);
    add(r, "square", 1, 1, fnSquare);
    add(r, "choose", 2, -1, fnChoose);
    add(r, "newid", 0, 0, fnNewid, 0);
    add(r, "rand", 0, 1, fnRand, 0);

    TableFunctionDef split;
    split.name = "string_split";
    split.columns = {"value", "ordinal"};
    split.hiddenStart = 2;
    split.minArgs = 2;
    split.maxArgs = 3;
    split.make = [] { return std::unique_ptr<TableFunctionCursor>(new SplitCursor()); };
    r.addTable(std::move(split));
    TableFunctionDef rows;
    rows.name = "tsql_rows";
    for (int i = 0; i < 64; ++i)
        rows.columns.push_back("c" + std::to_string(i));
    rows.columns.push_back("k");
    rows.hiddenStart = 64;
    rows.minArgs = rows.maxArgs = 1;
    rows.make = [] { return std::unique_ptr<TableFunctionCursor>(new MemRowsCursor()); };
    r.addTable(std::move(rows));
    add(r, "patindex", 2, 2, fnPatindex);
    add(r, "str", 1, 3, fnStr);
    add(r, "translate", 3, 3, fnTranslate);
    add(r, "tsql_format", 2, 3, fnFormat);  // the SQLite set has a format of its own (printf)
    add(r, "tsql_date", 1, 2, fnIsoDate);
    add(r, "tsql_style", 2, 2, fnStyle);
    add(r, "isdate", 1, 1, fnIsdate);
    add(r, "datefromparts", 3, 3, fnDatefromparts);
    add(r, "datetimefromparts", 7, 7, fnDatefromparts);
    add(r, "datetime2fromparts", 7, 8, fnDatefromparts);
    add(r, "host_name", 0, 0, fnConstText, 0);
    add(r, "app_name", 0, 0, fnConstText, 0);
    add(r, "@@servername", 0, 0, fnConstText, 0);

    add(r, "datepart", 2, 2, fnDatepart);
    add(r, "datename", 2, 2, fnDatename);
    add(r, "dateadd", 3, 3, fnDateadd);
    add(r, "datediff", 3, 3, fnDatediff);
    add(r, "year", 1, 1, fnPartOf<Part::Year>);
    add(r, "month", 1, 1, fnPartOf<Part::Month>);
    add(r, "day", 1, 1, fnPartOf<Part::Day>);
    add(r, "eomonth", 1, 2, fnEomonth);
    add(r, "getdate", 0, 0, fnNow<true>, 0);
    add(r, "sysdatetime", 0, 0, fnNow<true>, 0);
    add(r, "getutcdate", 0, 0, fnNow<false>, 0);
    add(r, "sysutcdatetime", 0, 0, fnNow<false>, 0);

    add(r, "@@rowcount", 0, 0, fnRowcount, 0);
    add(r, "rowcount_big", 0, 0, fnRowcount, 0);
    add(r, "@@trancount", 0, 0, fnTrancount, 0);
    add(r, "xact_state", 0, 0, fnXactState, 0);
    add(r, "@@nestlevel", 0, 0, fnNestlevel, 0);
    add(r, "tsql_updated", 1, 1, fnUpdated, 0);
    add(r, "@@error", 0, 0, fnLastError, 0);
    add(r, "@@identity", 0, 0, fnIdentity, 0);
    add(r, "scope_identity", 0, 0, fnIdentity, 0);
    add(r, "@@fetch_status", 0, 0, fnFetchStatus, 0);
    add(r, "@@spid", 0, 0, fnSpid, 0);
    add(r, "@@version", 0, 0, fnVersion, 0);
    add(r, "db_name", 0, 0, fnDbName, 0);
    add(r, "user_name", 0, 0, fnUserName, 0);
    add(r, "suser_sname", 0, 0, fnUserName, 0);
    add(r, "schema_name", 0, 0, fnUserName, 0);
    add(r, "error_number", 0, 0, fnErrorField<0>, 0);
    add(r, "error_message", 0, 0, fnErrorField<1>, 0);
    add(r, "error_severity", 0, 0, fnErrorField<2>, 0);
    add(r, "error_state", 0, 0, fnErrorField<3>, 0);
    add(r, "error_line", 0, 0, fnErrorField<4>, 0);
    add(r, "error_procedure", 0, 0, fnErrorField<4>, 0);
    add(r, "object_id", 1, 2, fnObjectId, 0);
}

}  // namespace sql::internal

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
    const std::size_t at = s.find(find, from);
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
    const std::string s(v.text());
    char* end = nullptr;
    (void)std::strtod(s.c_str(), &end);
    while (end && *end == ' ')
        ++end;
    out.setInteger(!s.empty() && end && *end == '\0' && end != s.c_str());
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

/// The parts of a date value; false when it is no date.
bool partsOf(FuncContext& ctx, const Value& v, Parts& p)
{
    Value text;
    const Value format(std::string_view("%Y %m %d %H %M %f %j %w %s"));
    if (v.isNull() || !builtin(ctx, "strftime", {&format, &v}, text))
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
    return v.type() == Type::Text && v.text().size() == 10;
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
    builtin(ctx, "strftime", {&format, argv[2], &modifier}, out);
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
    Parts p;
    if (!partsOf(ctx, *argv[0], p)) {
        out.setNull();
        return;
    }
    const std::int64_t months = p.year * 12 + (p.month - 1) + (argc > 1 && !argv[1]->isNull() ? toInt64(*argv[1]) : 0);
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
void fnFetchStatus(FuncContext&, int, Args, Value& out)
{
    out.setInteger(-1);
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

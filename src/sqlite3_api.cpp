// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The C interface of SQLite (compat/sqlite3/sqlite3.h) on libsql: a connection is a sql::Database, a statement a
// sql::Statement. A statement runs whole at its first sqlite3_step and keeps its rows; the steps after it walk them.
#include "sqlite3.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "internal/catalog.hpp"
#include "internal/cnumeric.hpp"
#include "mem/size_class_pool.hpp"
#include "nosql/nosql.hpp"
#include "sql/sql.hpp"
#include "sys/proc.hpp"

struct sqlite3_value
{
    const sql::Value* v = nullptr;
    sql::Value own;    ///< sqlite3_value_dup: the copy that v points to
    std::string text;  ///< the value as text, ended by a zero; made when asked for
    bool made = false;
    std::u16string text16;  ///< the value as UTF-16; cached so text16() + bytes16() never frees the buffer
    bool made16 = false;
    int order16 = 0;
};

struct sqlite3_context
{
    sqlite3* db = nullptr;
    void* app = nullptr;
    sql::Value* out = nullptr;
    struct Aggregation* aggregation = nullptr;  ///< set while an aggregate runs
    bool failed = false;
    int code = SQLITE_ERROR;
    std::string message;
};

namespace {

/// The rows of one run. The cells are kept between runs, each with its buffer, so a statement that runs again
/// allocates nothing once they have grown to its result.
struct Rows final : sql::ResultConsumer
{
    std::vector<sql::Value> cells;
    std::vector<std::string> names, declTypes;
    std::size_t columns = 0, count = 0;
    std::size_t heapBytes = 0;

    void begin(const sql::ResultShape& shape) override
    {
        names = shape.names;
        declTypes = shape.declTypes;
        columns = names.size();
    }
    bool row(const sql::RowView& r) override
    {
        const std::size_t at = count * columns;
        if (cells.size() < at + columns)
            cells.resize(std::max(at + columns, cells.size() * 2));
        for (std::size_t i = 0; i < columns; ++i) {
            cells[at + i] = r[i];  // a copy that owns its bytes
            if (cells[at + i].type() == sql::Type::Text) {
                const std::size_t n = cells[at + i].text().size();
                if (n > sql::Value::kInlineBytes)
                    heapBytes += n;
            } else if (cells[at + i].type() == sql::Type::Blob) {
                const std::size_t n = cells[at + i].blob().size();
                if (n > sql::Value::kInlineBytes)
                    heapBytes += n;
            }
        }
        ++count;
        return true;
    }
    void end(std::uint64_t, std::int64_t) override {}
};

/// Cells kept for the next run of a statement; a larger result gives its memory back at the reset.
constexpr std::size_t kCellsKept = 4096;

}  // namespace

struct sqlite3
{
    sql::Database db;
    std::recursive_mutex mtx;
    std::string filename;
    std::string errMsg;
    int errCode = SQLITE_OK;  ///< the extended code
    bool extended = false;
    bool readOnly = false;
    bool zombie = false;  ///< sqlite3_close_v2 with statements left: closes with the last of them
    std::vector<sqlite3_stmt*> stmts;
    int callbackCode = 0;  ///< the code a callback asked for: it replaces the code of the error that follows
    std::u16string errMsg16;
    std::string errMsg16Source;
    void (*updateHook)(void*, int, char const*, char const*, sqlite3_int64) = nullptr;
    void* updateArg = nullptr;
    int (*commitHook)(void*) = nullptr;
    void* commitArg = nullptr;
    void (*rollbackHook)(void*) = nullptr;
    void* rollbackArg = nullptr;
    int (*busyHandler)(void*, int) = nullptr;
    void* busyArg = nullptr;
    unsigned traceMask = 0;
    int (*trace)(unsigned, void*, void*, void*) = nullptr;
    void* traceArg = nullptr;
    void (*traceText)(void*, const char*) = nullptr;  ///< sqlite3_trace
    void* traceTextArg = nullptr;
    void (*profile)(void*, const char*, sqlite3_uint64) = nullptr;  ///< sqlite3_profile
    void* profileArg = nullptr;
    int limits[12] = {1000000000, 1000000000, 2000, 1000, 500, 250000000, 127, 10, 50000, 32766, 1000, 0};
    std::vector<std::string> collations;  ///< the names this connection registered, in lower case
    std::string metaType, metaCollation;  ///< what sqlite3_table_column_metadata last returned
};

struct sqlite3_stmt
{
    sqlite3* db = nullptr;
    sql::Statement stmt;
    std::string sql;
    Rows rows;
    std::vector<std::string> names;       ///< before the first run: from the plan
    std::vector<std::string> paramNames;
    std::vector<sqlite3_value> cols;
    enum { Ready, Running, Done } state = Ready;
    std::size_t row = 0;  ///< Running: 1 + the index of the current row
    int lastRc = SQLITE_OK;  ///< the extended code of the last run
    std::vector<std::u16string> names16, declTypes16;
    std::vector<std::uint8_t> names16Made, declTypes16Made;
};

namespace {

using Lock = std::lock_guard<std::recursive_mutex>;

int constraintCode(sql::Constraint c)
{
    switch (c) {
    case sql::Constraint::PrimaryKey: return SQLITE_CONSTRAINT_PRIMARYKEY;
    case sql::Constraint::Unique: return SQLITE_CONSTRAINT_UNIQUE;
    case sql::Constraint::NotNull: return SQLITE_CONSTRAINT_NOTNULL;
    case sql::Constraint::Check: return SQLITE_CONSTRAINT_CHECK;
    case sql::Constraint::ForeignKey: return SQLITE_CONSTRAINT_FOREIGNKEY;
    case sql::Constraint::Trigger: return SQLITE_CONSTRAINT_TRIGGER;
    case sql::Constraint::Datatype: return SQLITE_CONSTRAINT_DATATYPE;
    case sql::Constraint::None: break;
    }
    return SQLITE_CONSTRAINT;
}

int codeOf(const sql::Error& e)
{
    switch (e.code()) {
    case sql::ErrorCode::Ok: return SQLITE_OK;
    case sql::ErrorCode::ConstraintViolation: return constraintCode(e.constraint());
    case sql::ErrorCode::TypeMismatch: return SQLITE_MISMATCH;
    case sql::ErrorCode::ReadOnly: return SQLITE_READONLY;
    case sql::ErrorCode::Internal: return SQLITE_INTERNAL;
    case sql::ErrorCode::Busy: return SQLITE_BUSY;
    case sql::ErrorCode::Interrupted: return SQLITE_INTERRUPT;
    case sql::ErrorCode::PermissionDenied: return SQLITE_AUTH;
    case sql::ErrorCode::Connection:
    case sql::ErrorCode::Protocol: return SQLITE_IOERR;
    default: return SQLITE_ERROR;
    }
}

int codeOf(const nosql::Error& e)
{
    switch (e.code()) {
    case nosql::ErrorCode::Corrupted: return SQLITE_CORRUPT;
    case nosql::ErrorCode::MapFull: return SQLITE_FULL;
    case nosql::ErrorCode::ReadOnly: return SQLITE_READONLY;
    case nosql::ErrorCode::Busy: return SQLITE_BUSY;
    case nosql::ErrorCode::IoError: return SQLITE_IOERR;
    case nosql::ErrorCode::OutOfMemory: return SQLITE_NOMEM;
    case nosql::ErrorCode::KeyTooLarge:
    case nosql::ErrorCode::ValueTooLarge: return SQLITE_TOOBIG;
    default: return SQLITE_ERROR;
    }
}

int note(sqlite3* db, int code, const char* message)
{
    db->errCode = code;
    try {
        db->errMsg = message;
    } catch (...) {
        db->errMsg.clear();
    }
    return db->extended ? code : code & 0xff;
}

int ok(sqlite3* db)
{
    db->errCode = SQLITE_OK;
    return SQLITE_OK;
}

/// Runs fn; an exception becomes the connection's error and its code.
template <class F>
int guarded(sqlite3* db, F&& fn) noexcept
{
    db->callbackCode = 0;
    try {
        fn();
        return ok(db);
    } catch (const sql::Error& e) {
        return note(db, db->callbackCode ? db->callbackCode : codeOf(e), e.what());
    } catch (const nosql::Error& e) {
        return note(db, codeOf(e), e.what());
    } catch (const std::bad_alloc&) {
        return note(db, SQLITE_NOMEM, "out of memory");
    } catch (const std::exception& e) {
        return note(db, SQLITE_ERROR, e.what());
    } catch (...) {
        return note(db, SQLITE_INTERNAL, "unknown error");
    }
}

char* copyOf(const std::string& s)
{
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (p)
        std::memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

// ------------------------------------------------------------ values ----

int typeOf(const sql::Value* v)
{
    if (!v)
        return SQLITE_NULL;
    switch (v->type()) {
    case sql::Type::Null: return SQLITE_NULL;
    case sql::Type::Integer: return SQLITE_INTEGER;
    case sql::Type::Real: return SQLITE_FLOAT;
    case sql::Type::Blob: return SQLITE_BLOB;
    case sql::Type::Text:
    case sql::Type::Datetime: return SQLITE_TEXT;
    }
    return SQLITE_NULL;
}

const std::string& textOf(sqlite3_value& c)
{
    if (!c.made) {
        c.text.clear();
        if (c.v) {
            switch (c.v->type()) {
            case sql::Type::Null: break;
            case sql::Type::Text: {
                const std::string_view t = c.v->text();
                c.text.assign(t.data(), t.size());
                break;
            }
            case sql::Type::Blob: {
                const sql::BlobView b = c.v->blob();
                c.text.assign(reinterpret_cast<const char*>(b.data()), b.size());
                break;
            }
            case sql::Type::Real:
                // As SQLite renders a real: never as a bare integer.
                c.text = c.v->toText();
                if (c.text.find_first_not_of("-0123456789") == std::string::npos)
                    c.text += ".0";
                break;
            default: c.text = c.v->toText(); break;
            }
        }
        c.made = true;
    }
    return c.text;
}

sqlite3_int64 fromReal(double d)
{
    if (std::isnan(d))
        return 0;
    if (d >= 9223372036854775807.0)
        return std::numeric_limits<sqlite3_int64>::max();
    if (d <= -9223372036854775808.0)
        return std::numeric_limits<sqlite3_int64>::min();
    return static_cast<sqlite3_int64>(d);
}

/// The number that text starts with, as SQLite reads it: blanks, a sign, digits; the rest is ignored.
sqlite3_int64 integerPrefix(const std::string& s)
{
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r')))
        ++i;
    bool negative = false;
    if (i < s.size() && (s[i] == '-' || s[i] == '+'))
        negative = s[i++] == '-';
    std::uint64_t n = 0;
    bool over = false;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
        const std::uint64_t d = std::uint64_t(s[i] - '0');
        if (n > (std::numeric_limits<std::uint64_t>::max() - d) / 10)
            over = true;
        else
            n = n * 10 + d;
    }
    const std::uint64_t top = std::uint64_t(std::numeric_limits<sqlite3_int64>::max());
    if (negative)
        return over || n > top + 1 ? std::numeric_limits<sqlite3_int64>::min() : sqlite3_int64(0 - n);
    return over || n > top ? std::numeric_limits<sqlite3_int64>::max() : sqlite3_int64(n);
}

/// The real that text starts with: only the characters of a decimal number reach strtod, so a text that starts
/// with "inf", "nan" or "0x" is 0 as in SQLite.
double realPrefix(const std::string& s)
{
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r')))
        ++i;
    std::size_t j = i;
    if (j < s.size() && (s[j] == '-' || s[j] == '+'))
        ++j;
    const std::size_t digits = j;
    while (j < s.size() && s[j] >= '0' && s[j] <= '9')
        ++j;
    if (j < s.size() && s[j] == '.') {
        ++j;
        while (j < s.size() && s[j] >= '0' && s[j] <= '9')
            ++j;
    }
    if (j == digits || (j == digits + 1 && s[digits] == '.'))
        return 0.0;
    if (j < s.size() && (s[j] == 'e' || s[j] == 'E')) {
        std::size_t k = j + 1;
        if (k < s.size() && (s[k] == '-' || s[k] == '+'))
            ++k;
        if (k < s.size() && s[k] >= '0' && s[k] <= '9') {
            while (k < s.size() && s[k] >= '0' && s[k] <= '9')
                ++k;
            j = k;
        }
    }
    return sql::internal::parseDouble(s.substr(i, j - i));
}

sqlite3_int64 int64Of(sqlite3_value& c)
{
    if (!c.v)
        return 0;
    switch (c.v->type()) {
    case sql::Type::Null: return 0;
    case sql::Type::Integer: return c.v->integer();
    case sql::Type::Real: return fromReal(c.v->real());
    default: return integerPrefix(textOf(c));
    }
}

double doubleOf(sqlite3_value& c)
{
    if (!c.v)
        return 0.0;
    switch (c.v->type()) {
    case sql::Type::Null: return 0.0;
    case sql::Type::Integer: return double(c.v->integer());
    case sql::Type::Real: return c.v->real();
    default: return realPrefix(textOf(c));
    }
}

const void* blobOf(sqlite3_value& c)
{
    if (!c.v || c.v->isNull())
        return nullptr;
    if (c.v->type() == sql::Type::Blob) {
        const sql::BlobView b = c.v->blob();
        return b.size() ? b.data() : nullptr;
    }
    const std::string& t = textOf(c);
    return t.empty() ? nullptr : t.data();
}

int bytesOf(sqlite3_value& c)
{
    if (!c.v || c.v->isNull())
        return 0;
    if (c.v->type() == sql::Type::Blob)
        return int(c.v->blob().size());
    if (c.v->type() == sql::Type::Text)
        return int(c.v->text().size());
    return int(textOf(c).size());
}

// -------------------------------------------------------- statements ----

sqlite3_value* cell(sqlite3_stmt* s, int column)
{
    if (!s || s->state != sqlite3_stmt::Running || s->row == 0 || column < 0 ||
        std::size_t(column) >= s->rows.columns)
        return nullptr;
    return &s->cols[std::size_t(column)];
}

void pointAtRow(sqlite3_stmt* s)
{
    const std::size_t n = s->rows.columns;
    if (s->cols.size() < n)
        s->cols.resize(n);
    const sql::Value* first = s->rows.cells.data() + (s->row - 1) * n;
    for (std::size_t i = 0; i < n; ++i) {
        s->cols[i].v = first + i;
        s->cols[i].made = false;
        s->cols[i].made16 = false;
    }
}

void rewind(sqlite3_stmt* s)
{
    s->state = sqlite3_stmt::Ready;
    s->row = 0;
    s->rows.count = 0;
    if (s->rows.cells.size() > kCellsKept || s->rows.heapBytes > (256u << 10)) {
        std::vector<sql::Value>().swap(s->rows.cells);
        s->rows.heapBytes = 0;
    }
    s->names16Made.clear();
    s->declTypes16Made.clear();
}

bool blank(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

/// Past blanks and comments.
std::size_t skipBlank(std::string_view t, std::size_t i)
{
    for (;;) {
        while (i < t.size() && blank(t[i]))
            ++i;
        if (i + 1 < t.size() && t[i] == '-' && t[i + 1] == '-') {
            while (i < t.size() && t[i] != '\n')
                ++i;
        } else if (i + 1 < t.size() && t[i] == '/' && t[i + 1] == '*') {
            const std::size_t end = t.find("*/", i + 2);
            i = end == std::string_view::npos ? t.size() : end + 2;
        } else {
            return i;
        }
    }
}

/// The end of the first statement of the text: past the ';' that completes it, or the end of the text.
std::size_t statementEnd(std::string_view t)
{
    for (std::size_t at = t.find(';'); at != std::string_view::npos; at = t.find(';', at + 1))
        if (sql::complete(t.substr(0, at + 1)))
            return at + 1;
    return t.size();
}

int prepare(sqlite3* db, const char* text, int bytes, sqlite3_stmt** out, const char** tail)
{
    if (out)
        *out = nullptr;
    if (!db || !text || !out)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    std::size_t n = 0;
    if (bytes < 0)
        n = std::strlen(text);
    else
        while (n < std::size_t(bytes) && text[n])
            ++n;
    const std::string_view all(text, n);
    // Past blanks, comments and empty statements: SQLite takes them with the statement that follows.
    std::size_t begin = skipBlank(all, 0);
    while (begin < all.size() && all[begin] == ';')
        begin = skipBlank(all, begin + 1);
    const std::size_t end = begin + statementEnd(all.substr(begin));
    if (tail)
        *tail = text + end;
    // Nothing more: no statement, and no error.
    if (begin == all.size())
        return ok(db);
    sqlite3_stmt* s = nullptr;
    const int rc = guarded(db, [&] {
        s = new sqlite3_stmt;
        s->db = db;
        s->sql.assign(all.data() + begin, end - begin);
        s->stmt = db->db.prepare(s->sql);
        // The plan now, so that a missing table or column is an error of the prepare, as in SQLite.
        s->names = s->stmt.columnNames();
        const std::size_t params = s->stmt.parameters();
        s->paramNames.resize(params);
        for (std::size_t i = 0; i < params; ++i)
            s->paramNames[i] = s->stmt.parameterName(i + 1);
        db->stmts.push_back(s);
    });
    if (rc != SQLITE_OK) {
        delete s;
        return rc;
    }
    *out = s;
    return SQLITE_OK;
}

sql::Value* parameter(sqlite3_stmt* s, int index, int& rc)
{
    // As in SQLite: a statement that ran takes new values only after its reset.
    if (s->state != sqlite3_stmt::Ready) {
        rc = note(s->db, SQLITE_MISUSE, "bind on a busy prepared statement");
        return nullptr;
    }
    if (index < 1 || std::size_t(index) > s->paramNames.size()) {
        rc = note(s->db, SQLITE_RANGE, "column index out of range");
        return nullptr;
    }
    sql::Value* v = nullptr;
    rc = guarded(s->db, [&] { v = &s->stmt.parameter(std::size_t(index)); });
    return v;
}

int bindBytes(sqlite3_stmt* s, int index, const void* data, std::uint64_t bytes, bool text, bool measure,
              sqlite3_destructor_type destructor)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    sql::Value* v = parameter(s, index, rc);
    if (v) {
        rc = guarded(s->db, [&] {
            if (!data) {
                v->setNull();
                return;
            }
            const std::size_t n = measure ? std::strlen(static_cast<const char*>(data)) : std::size_t(bytes);
            if (destructor == SQLITE_STATIC) {
                // The caller keeps the bytes until the statement is bound again or finalized: no copy.
                if (text)
                    v->setTextRef(std::string_view(static_cast<const char*>(data), n));
                else
                    v->setBlobRef(data, n);
            } else if (text) {
                v->setText(std::string_view(static_cast<const char*>(data), n));
            } else {
                v->setBlob(data, n);
            }
        });
    }
    if (data && destructor != SQLITE_STATIC && destructor != SQLITE_TRANSIENT)
        destructor(const_cast<void*>(data));
    return rc;
}

void traceStart(sqlite3_stmt* s)
{
    sqlite3* db = s->db;
    if (db->trace && (db->traceMask & SQLITE_TRACE_STMT))
        db->trace(SQLITE_TRACE_STMT, db->traceArg, s, const_cast<char*>(s->sql.c_str()));
    if (db->traceText)
        db->traceText(db->traceTextArg, s->sql.c_str());
}

void traceEnd(sqlite3_stmt* s, std::chrono::steady_clock::duration took)
{
    sqlite3* db = s->db;
    sqlite3_int64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
    if (db->trace && (db->traceMask & SQLITE_TRACE_PROFILE))
        db->trace(SQLITE_TRACE_PROFILE, db->traceArg, s, &ns);
    if (db->profile)
        db->profile(db->profileArg, s->sql.c_str(), sqlite3_uint64(ns));
}

void dropCollations(sqlite3* db);

/// The connections of this process that have a file open, by the file's canonical path. libnosql gives a file to
/// one opener, so the next connection to the same file becomes a handle on the store of the one before.
struct OpenFiles
{
    std::mutex mtx;
    std::vector<std::pair<std::string, sqlite3*>> list;
};

OpenFiles& openFiles()
{
    static OpenFiles* f = new OpenFiles;  // never destroyed: connections may close while the process ends
    return *f;
}

sql::Database openFile(sqlite3* db, const std::string& path, bool readOnly, bool create)
{
    std::error_code ec;
    std::string key = std::filesystem::weakly_canonical(path, ec).string();
    if (ec)
        key = path;
    OpenFiles& f = openFiles();
    std::lock_guard<std::mutex> lock(f.mtx);
    for (const auto& entry : f.list) {
        if (entry.first == key && (readOnly || !entry.second->readOnly)) {
            sql::Database handle = readOnly ? entry.second->db.openReader() : entry.second->db.openHandle();
            f.list.emplace_back(key, db);
            return handle;
        }
    }
    sql::Database opened = sql::Database::configure().readOnly(readOnly).createIfMissing(create).open(path);
    f.list.emplace_back(key, db);
    return opened;
}

void destroy(sqlite3* db)
{
    if (db->trace && (db->traceMask & SQLITE_TRACE_CLOSE))
        db->trace(SQLITE_TRACE_CLOSE, db->traceArg, db, nullptr);
    dropCollations(db);
    {
        OpenFiles& f = openFiles();
        std::lock_guard<std::mutex> lock(f.mtx);
        f.list.erase(std::remove_if(f.list.begin(), f.list.end(), [db](const auto& entry) { return entry.second == db; }),
                     f.list.end());
    }
    try {
        db->db.close();  // the functions of the connection go here, and their destructors run
    } catch (...) {
    }
    delete db;
}

/// One conversion of a C format: its flags, width and precision as text, and what it reads.
struct Spec
{
    std::string head;  ///< '%', flags, width, precision
    char length[3] = {0, 0, 0};
    char conversion = 0;
};

void quoted(std::string& out, const char* s, char quote, bool wrap, bool nullWord)
{
    if (!s) {
        out += nullWord ? "NULL" : (wrap ? "" : "(NULL)");
        return;
    }
    if (wrap)
        out += quote;
    for (; *s; ++s) {
        out += *s;
        if (*s == quote)
            out += quote;
    }
    if (wrap)
        out += quote;
}

std::string format(const char* f, va_list ap)
{
    std::string out;
    char buf[512];
    while (*f) {
        if (*f != '%') {
            out += *f++;
            continue;
        }
        Spec sp;
        sp.head = '%';
        ++f;
        while (*f && std::strchr("-+ #0!,", *f)) {
            if (*f != '!' && *f != ',')  // SQLite's own flags: no meaning to C's printf
                sp.head += *f;
            ++f;
        }
        for (int part = 0; part < 2; ++part) {
            if (part == 1) {
                if (*f != '.')
                    break;
                sp.head += *f++;
            }
            if (*f == '*') {
                sp.head += std::to_string(va_arg(ap, int));
                ++f;
            } else {
                while (*f >= '0' && *f <= '9')
                    sp.head += *f++;
            }
        }
        int lengths = 0;
        while (*f && std::strchr("hljtL", *f) && lengths < 2)
            sp.length[lengths++] = *f++;
        // 'z' is C's size_t length before an integer conversion, and SQLite's own conversion otherwise.
        if (*f == 'z' && f[1] && std::strchr("diuxXo", f[1]) && lengths == 0)
            sp.length[lengths++] = *f++;
        sp.conversion = *f ? *f++ : 0;
        const std::string whole = sp.head + sp.length + sp.conversion;
        int n = -1;
        switch (sp.conversion) {
        case '%': out += '%'; continue;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'c':
            if (sp.length[0] == 'l' && sp.length[1] == 'l')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, long long));
            else if (sp.length[0] == 'l')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, long));
            else if (sp.length[0] == 'z')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, std::size_t));
            else if (sp.length[0] == 'j')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, std::intmax_t));
            else if (sp.length[0] == 't')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, std::ptrdiff_t));
            else
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, int));
            break;
        case 'e':
        case 'E':
        case 'f':
        case 'F':
        case 'g':
        case 'G':
        case 'a':
        case 'A':
            if (sp.length[0] == 'L')
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, long double));
            else
                n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, double));
            break;
        case 'p': n = std::snprintf(buf, sizeof buf, whole.c_str(), va_arg(ap, void*)); break;
        case 's':
        case 'z': {
            char* s = va_arg(ap, char*);
            const std::string spec = sp.head + 's';
            const char* shown = s ? s : "";
            const int need = std::snprintf(nullptr, 0, spec.c_str(), shown);
            if (need > 0) {
                const std::size_t at = out.size();
                out.resize(at + std::size_t(need) + 1);
                std::snprintf(&out[at], std::size_t(need) + 1, spec.c_str(), shown);
                out.resize(at + std::size_t(need));
            }
            if (sp.conversion == 'z')
                std::free(s);
            continue;
        }
        case 'q': quoted(out, va_arg(ap, const char*), '\'', false, false); continue;
        case 'Q': quoted(out, va_arg(ap, const char*), '\'', true, true); continue;
        case 'w': quoted(out, va_arg(ap, const char*), '"', false, false); continue;
        default: out += whole; continue;
        }
        if (n > 0)
            out.append(buf, std::min<std::size_t>(std::size_t(n), sizeof buf - 1));
    }
    return out;
}

}  // namespace

namespace {

// ------------------------------------------------------------ UTF-16 ----

void appendUtf8(std::string& out, std::uint32_t c)
{
    if (c < 0x80) {
        out.push_back(char(c));
    } else if (c < 0x800) {
        out.push_back(char(0xc0 | (c >> 6)));
        out.push_back(char(0x80 | (c & 0x3f)));
    } else if (c < 0x10000) {
        out.push_back(char(0xe0 | (c >> 12)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
        out.push_back(char(0x80 | (c & 0x3f)));
    } else {
        out.push_back(char(0xf0 | (c >> 18)));
        out.push_back(char(0x80 | ((c >> 12) & 0x3f)));
        out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
        out.push_back(char(0x80 | (c & 0x3f)));
    }
}

/// A unit that is half of a pair without its other half becomes U+FFFD.
std::string toUtf8(const std::u16string& s)
{
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        std::uint32_t c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (std::uint32_t(s[++i]) - 0xdc00);
        else if (c >= 0xd800 && c < 0xe000)
            c = 0xfffd;
        appendUtf8(out, c);
    }
    return out;
}

/// A byte that is not UTF-8 becomes U+FFFD.
std::u16string toUtf16(std::string_view s)
{
    std::u16string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        const std::size_t more = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : 4;
        std::uint32_t c = more == 0 ? b : more == 1 ? b & 0x1f : more == 2 ? b & 0x0f : b & 0x07;
        bool good = more < 4 && i + more < s.size();
        for (std::size_t k = 1; good && k <= more; ++k) {
            const unsigned char t = static_cast<unsigned char>(s[i + k]);
            if ((t & 0xc0) != 0x80)
                good = false;
            c = c << 6 | (t & 0x3f);
        }
        if (!good) {
            out.push_back(u'\xfffd');
            ++i;
            continue;
        }
        i += more + 1;
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(char16_t(0xd800 + (c >> 10)));
            out.push_back(char16_t(0xdc00 + (c & 0x3ff)));
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}

bool hostIsLittleEndian()
{
    const std::uint16_t one = 1;
    unsigned char first;
    std::memcpy(&first, &one, 1);
    return first == 1;
}

void swapBytes(std::u16string& s)
{
    for (char16_t& c : s)
        c = char16_t((c << 8) | (c >> 8));
}

/// The 16-bit units at p, which need not be aligned: bytes / 2 of them, or those before the first zero unit when
/// bytes is negative.
std::u16string unitsAt(const void* p, int bytes)
{
    std::u16string out;
    if (!p)
        return out;
    const unsigned char* at = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; bytes < 0 || i + 2 <= std::size_t(bytes); i += 2) {
        char16_t c;
        std::memcpy(&c, at + i, 2);
        if (bytes < 0 && c == 0)
            break;
        out.push_back(c);
    }
    return out;
}

/// order: SQLITE_UTF16 (the machine's), SQLITE_UTF16LE or SQLITE_UTF16BE.
bool foreignOrder(int order)
{
    return (order == SQLITE_UTF16LE && !hostIsLittleEndian()) || (order == SQLITE_UTF16BE && hostIsLittleEndian());
}

const void* text16Of(sqlite3_value* value, int order)
{
    try {
        if (!value || !value->v || value->v->isNull())
            return nullptr;
        if (value->made16 && value->order16 == order)
            return value->text16.c_str();
        value->text16 = toUtf16(textOf(*value));
        if (foreignOrder(order))
            swapBytes(value->text16);
        value->made16 = true;
        value->order16 = order;
        return value->text16.c_str();
    } catch (...) {
        return nullptr;
    }
}

std::string lowered(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c + 32);
    return out;
}

std::string quoteName(std::string_view name)
{
    std::string out = "\"";
    for (const char c : name) {
        if (c == '"')
            out += '"';
        out += c;
    }
    return out + '"';
}

// --------------------------------------------------------- functions ----

struct Callbacks
{
    sqlite3* db = nullptr;
    void* app = nullptr;
    void (*func)(sqlite3_context*, int, sqlite3_value**) = nullptr;
    void (*step)(sqlite3_context*, int, sqlite3_value**) = nullptr;
    void (*final)(sqlite3_context*) = nullptr;
    void (*value)(sqlite3_context*) = nullptr;
    void (*inverse)(sqlite3_context*, int, sqlite3_value**) = nullptr;
    void (*destroy)(void*) = nullptr;
    ~Callbacks()
    {
        if (destroy)
            destroy(app);
    }
};

/// The arguments of one call as sqlite3_value. Eight fit without an allocation.
struct Arguments
{
    Arguments(const sql::Value* const* args, int count)
    {
        sqlite3_value* values = few;
        argv = fewPointers;
        if (count > 8) {
            many.resize(std::size_t(count));
            manyPointers.resize(std::size_t(count));
            values = many.data();
            argv = manyPointers.data();
        }
        for (int i = 0; i < count; ++i) {
            values[i].v = args[i];
            argv[i] = &values[i];
        }
    }
    sqlite3_value few[8];
    sqlite3_value* fewPointers[8];
    std::vector<sqlite3_value> many;
    std::vector<sqlite3_value*> manyPointers;
    sqlite3_value** argv = nullptr;
};

/// Turns what the callback reported with sqlite3_result_error into the statement's failure.
void finish(sqlite3_context& c)
{
    if (!c.failed)
        return;
    if (c.code == SQLITE_NOMEM)
        throw std::bad_alloc();
    c.db->callbackCode = c.code;
    throw sql::Error(sql::ErrorCode::Runtime, c.message.empty() ? sqlite3_errstr(c.code) : c.message);
}

}  // namespace

struct Aggregation final : sql::Aggregate
{
    explicit Aggregation(std::shared_ptr<Callbacks> c) : cb(std::move(c)) {}
    ~Aggregation() override
    {
        // SQLite ends every aggregate it started with xFinal, so that the callback can free what it holds.
        if (touched && !finished) {
            sql::Value scratch;
            sqlite3_context c{cb->db, cb->app, &scratch, this};
            cb->final(&c);
        }
        std::free(memory);
    }
    void step(const sql::Value* const* args, int count) override
    {
        touched = true;
        Arguments a(args, count);
        sqlite3_context c{cb->db, cb->app, nullptr, this};
        cb->step(&c, count, a.argv);
        finish(c);
    }
    void inverse(const sql::Value* const* args, int count) override
    {
        Arguments a(args, count);
        sqlite3_context c{cb->db, cb->app, nullptr, this};
        cb->inverse(&c, count, a.argv);
        finish(c);
    }
    void result(sql::Value& out) override
    {
        touched = true;
        sqlite3_context c{cb->db, cb->app, &out, this};
        if (cb->value) {
            cb->value(&c);
        } else {
            finished = true;
            cb->final(&c);
        }
        finish(c);
    }

    std::shared_ptr<Callbacks> cb;
    void* memory = nullptr;  ///< sqlite3_aggregate_context
    bool touched = false, finished = false;
};

namespace {

int createFunction(sqlite3* db, const char* name, int argCount, int textRep, std::shared_ptr<Callbacks> cb)
{
    if (!db || !name)
        return SQLITE_MISUSE;
    const bool scalar = cb->func && !cb->step && !cb->final;
    const bool aggregate = !cb->func && cb->step && cb->final && bool(cb->value) == bool(cb->inverse);
    const bool remove = !cb->func && !cb->step && !cb->final;
    Lock lock(db->mtx);
    if (argCount < -1 || argCount > 127 || !(scalar || aggregate || remove))
        return note(db, SQLITE_MISUSE, "bad parameter or other API misuse");
    sql::FunctionOptions options;
    options.deterministic = (textRep & SQLITE_DETERMINISTIC) != 0;
    options.window = cb->value != nullptr;
    options.directOnly = (textRep & SQLITE_DIRECTONLY) != 0;
    return guarded(db, [&] {
        if (remove) {
            db->db.removeFunction(name, argCount);
        } else if (scalar) {
            db->db.createFunction(name, argCount, [cb](const sql::Value* const* args, int count, sql::Value& out) {
                Arguments a(args, count);
                sqlite3_context c{cb->db, cb->app, &out};
                cb->func(&c, count, a.argv);
                finish(c);
            }, options);
        } else {
            db->db.createAggregate(name, argCount, [cb] { return std::make_unique<Aggregation>(cb); }, options);
        }
    });
}

void setText(sqlite3_context* c, const char* text, std::uint64_t bytes, bool measure, void (*destroy)(void*))
{
    if (c && c->out) {
        try {
            if (!text)
                c->out->setNull();
            else
                c->out->setText(std::string_view(text, measure ? std::strlen(text) : std::size_t(bytes)));
        } catch (...) {
            c->failed = true;
            c->code = SQLITE_NOMEM;
        }
    }
    if (text && destroy != SQLITE_STATIC && destroy != SQLITE_TRANSIENT)
        destroy(const_cast<char*>(text));
}

void setText16(sqlite3_context* c, const void* text, int bytes, void (*destroy)(void*), int order)
{
    if (c && c->out) {
        try {
            if (!text) {
                c->out->setNull();
            } else {
                std::u16string units = unitsAt(text, bytes);
                if (foreignOrder(order))
                    swapBytes(units);
                c->out->setText(toUtf8(units));
            }
        } catch (...) {
            c->failed = true;
            c->code = SQLITE_NOMEM;
        }
    }
    if (text && destroy != SQLITE_STATIC && destroy != SQLITE_TRANSIENT)
        destroy(const_cast<void*>(text));
}

void setBlob(sqlite3_context* c, const void* data, std::uint64_t bytes, void (*destroy)(void*))
{
    if (c && c->out) {
        try {
            if (!data)
                c->out->setNull();
            else
                c->out->setBlob(data, std::size_t(bytes));
        } catch (...) {
            c->failed = true;
            c->code = SQLITE_NOMEM;
        }
    }
    if (data && destroy != SQLITE_STATIC && destroy != SQLITE_TRANSIENT)
        destroy(const_cast<void*>(data));
}

void fail(sqlite3_context* c, int code, std::string message)
{
    if (!c)
        return;
    c->failed = true;
    c->code = code;
    c->message = std::move(message);
}

// -------------------------------------------------------- collations ----

struct Collating
{
    void* arg = nullptr;
    int (*compare)(void*, int, const void*, int, const void*) = nullptr;
    void (*destroy)(void*) = nullptr;
    int textRep = SQLITE_UTF8;
    ~Collating()
    {
        if (destroy)
            destroy(arg);
    }
};

/// Which connection made the registration that is in use now, by name in lower case.
struct Owners
{
    std::mutex mtx;
    std::vector<std::pair<std::string, sqlite3*>> list;
};

Owners& owners()
{
    static Owners* o = new Owners;  // never destroyed: connections may close while the process ends
    return *o;
}

void setOwner(const std::string& name, sqlite3* db)
{
    Owners& o = owners();
    std::lock_guard<std::mutex> lock(o.mtx);
    for (auto it = o.list.begin(); it != o.list.end(); ++it) {
        if (it->first == name) {
            o.list.erase(it);
            break;
        }
    }
    if (db)
        o.list.emplace_back(name, db);
}

bool ownedBy(const std::string& name, sqlite3* db)
{
    Owners& o = owners();
    std::lock_guard<std::mutex> lock(o.mtx);
    for (const auto& entry : o.list)
        if (entry.first == name)
            return entry.second == db;
    return false;
}

/// Takes away the collations this connection registered, unless another connection has replaced them since.
void dropCollations(sqlite3* db)
{
    for (const std::string& name : db->collations) {
        if (ownedBy(name, db)) {
            setOwner(name, nullptr);
            sql::Database::removeCollation(name);
        }
    }
    db->collations.clear();
}

int createCollation(sqlite3* db, const char* name, int textRep, void* arg,
                    int (*compare)(void*, int, const void*, int, const void*), void (*destroy)(void*))
{
    if (!db || !name)
        return SQLITE_MISUSE;
    const int rep = textRep & 0x0f;
    Lock lock(db->mtx);
    if (rep != SQLITE_UTF8 && rep != SQLITE_UTF16 && rep != SQLITE_UTF16LE && rep != SQLITE_UTF16BE &&
        rep != SQLITE_UTF16_ALIGNED)
        return note(db, SQLITE_MISUSE, "bad parameter or other API misuse");
    const std::string key = lowered(name);
    if (!compare) {
        return guarded(db, [&] {
            if (ownedBy(key, db)) {
                setOwner(key, nullptr);
                sql::Database::removeCollation(key);
            }
        });
    }
    auto held = std::make_shared<Collating>();
    held->arg = arg;
    held->compare = compare;
    held->textRep = rep == SQLITE_UTF16_ALIGNED ? SQLITE_UTF16 : rep;
    const int rc = guarded(db, [&] {
        sql::Database::createCollation(name, [held](std::string_view a, std::string_view b) {
            if (held->textRep == SQLITE_UTF8)
                return held->compare(held->arg, int(a.size()), a.data(), int(b.size()), b.data());
            std::u16string x = toUtf16(a), y = toUtf16(b);
            if (foreignOrder(held->textRep)) {
                swapBytes(x);
                swapBytes(y);
            }
            return held->compare(held->arg, int(x.size() * 2), x.data(), int(y.size() * 2), y.data());
        });
        setOwner(key, db);
        if (std::find(db->collations.begin(), db->collations.end(), key) == db->collations.end())
            db->collations.push_back(key);
    });
    // As in SQLite: the destructor runs when the collation goes, and not when the registration fails.
    if (rc == SQLITE_OK)
        held->destroy = destroy;
    return rc;
}

// ------------------------------------------------------ expanded SQL ----

void appendLiteral(std::string& out, const sql::Value& v)
{
    switch (v.type()) {
    case sql::Type::Null: out += "NULL"; break;
    case sql::Type::Integer: out += std::to_string(v.integer()); break;
    case sql::Type::Real: {
        char buffer[40];
        std::snprintf(buffer, sizeof buffer, "%.15g", v.real());
        out += buffer;
        if (!std::strpbrk(buffer, ".eEni"))
            out += ".0";
        break;
    }
    case sql::Type::Blob: {
        const sql::BlobView b = v.blob();
        out += "x'";
        for (std::size_t i = 0; i < b.size(); ++i) {
            const unsigned byte = static_cast<unsigned char>(b.data()[i]);
            out += "0123456789abcdef"[byte >> 4];
            out += "0123456789abcdef"[byte & 15];
        }
        out += '\'';
        break;
    }
    default: {
        out += '\'';
        for (const char c : v.toText()) {
            if (c == '\'')
                out += '\'';
            out += c;
        }
        out += '\'';
        break;
    }
    }
}

/// The statement's text with each parameter replaced by the literal bound to it.
std::string expanded(sqlite3_stmt* s)
{
    const std::string& t = s->sql;
    const std::size_t count = s->stmt.parameters();
    std::string out;
    std::size_t next = 0;  // the number the next plain '?' takes
    for (std::size_t i = 0; i < t.size();) {
        const char c = t[i];
        if (c == '\'' || c == '"' || c == '\x60' || c == '[') {
            const char close = c == '[' ? ']' : c;
            std::size_t j = i + 1;
            while (j < t.size() && (t[j] != close || (c != '[' && j + 1 < t.size() && t[j + 1] == close)))
                j += t[j] == close ? 2 : 1;
            j = std::min(j + 1, t.size());
            out.append(t, i, j - i);
            i = j;
        } else if (c == '-' && i + 1 < t.size() && t[i + 1] == '-') {
            const std::size_t j = std::min(t.find('\n', i), t.size());
            out.append(t, i, j - i);
            i = j;
        } else if (c == '/' && i + 1 < t.size() && t[i + 1] == '*') {
            const std::size_t end = t.find("*/", i + 2);
            const std::size_t j = end == std::string::npos ? t.size() : end + 2;
            out.append(t, i, j - i);
            i = j;
        } else if (c == '?' || c == ':' || c == '@' || c == '$') {
            std::size_t j = i + 1;
            while (j < t.size() && (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '_'))
                ++j;
            std::size_t index = 0;
            if (c == '?' && j == i + 1) {
                index = ++next;
            } else if (c == '?') {
                index = std::size_t(std::strtoull(t.c_str() + i + 1, nullptr, 10));
                next = std::max(next, index);
            } else if (j > i + 1) {
                index = s->stmt.parameterIndex(std::string_view(t).substr(i, j - i));
                next = std::max(next, index);
            }
            if (index >= 1 && index <= count)
                appendLiteral(out, s->stmt.parameter(index));
            else
                out.append(t, i, j - i);
            i = j;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

// ------------------------------------------------------------ backup ----

/// Writes each row it gets through a prepared INSERT.
struct RowCopy final : sql::ResultConsumer
{
    explicit RowCopy(sql::Statement& insert) : insert_(insert) {}
    void begin(const sql::ResultShape&) override {}
    bool row(const sql::RowView& r) override
    {
        for (std::size_t i = 0; i < r.size(); ++i)
            insert_.parameter(i + 1) = r[i];
        insert_.exec();
        return true;
    }
    void end(std::uint64_t, std::int64_t) override {}
    sql::Statement& insert_;
};

using Sequences = std::vector<std::pair<std::string, std::int64_t>>;

/// The AUTOINCREMENT counters. libsql keeps them in its catalog, not in rows, so SQL cannot write them.
Sequences readSequences(sql::Database& from)
{
    Sequences out;
    if (from.exec("SELECT count(*) FROM sqlite_schema WHERE type = 'table' AND sql LIKE '%AUTOINCREMENT%'")[0][0].integer() == 0)
        return out;
    for (const sql::Row& row : from.exec("SELECT name, seq FROM sqlite_sequence"))
        out.emplace_back(row[0].toText(), row[1].integer());
    return out;
}

void writeSequences(sql::Database& to, const Sequences& sequences)
{
    if (sequences.empty())
        return;
    sql::Transaction txn = to.begin();
    sql::internal::SchemaCache cache;
    sql::internal::Catalog catalog(txn.txn(), cache);
    for (const auto& entry : sequences) {
        const sql::internal::Table* t = catalog.findTable(entry.first);
        if (t && t->autoincrement && entry.second > catalog.sequence(*t))
            catalog.setSequence(*t, entry.second);
    }
    catalog.flush();
    catalog.close();
    txn.commit();
}

void copyObjects(sql::Database& from, sql::Database& to)
{
    for (const char* type : {"view", "table"}) {
        const sql::Result old = to.exec(std::string("SELECT name FROM sqlite_schema WHERE type = '") + type +
                                        "' AND name NOT LIKE 'sqlite_%'");
        for (const sql::Row& row : old)
            to.exec(std::string("DROP ") + type + " IF EXISTS " + quoteName(row[0].toText()));
    }
    const sql::Result tables = from.exec("SELECT name, sql FROM sqlite_schema WHERE type = 'table' AND sql IS NOT NULL "
                                         "AND name NOT LIKE 'sqlite_%'");
    for (const sql::Row& table : tables) {
        const std::string name = table[0].toText();
        to.exec(table[1].toText());
        const sql::TableInfo info = from.table(name);
        // A table with an implicit key keeps its rowids.
        std::string columns = !info.withoutRowid && info.primaryKey.empty() ? "rowid" : "";
        std::string marks = columns.empty() ? "" : "?";
        for (const sql::ColumnInfo& c : info.columns) {
            if (c.generated)
                continue;
            columns += (columns.empty() ? "" : ", ") + quoteName(c.name);
            marks += marks.empty() ? "?" : ", ?";
        }
        sql::Statement select = from.prepare("SELECT " + columns + " FROM " + quoteName(name));
        sql::Statement insert = to.prepare("INSERT INTO " + quoteName(name) + "(" + columns + ") VALUES (" + marks + ")");
        RowCopy copy(insert);
        select.exec(copy);
    }
    const sql::Result rest = from.exec("SELECT sql FROM sqlite_schema WHERE type <> 'table' AND sql IS NOT NULL "
                                       "ORDER BY CASE type WHEN 'index' THEN 0 WHEN 'view' THEN 1 ELSE 2 END");
    for (const sql::Row& row : rest)
        to.exec(row[0].toText());
    for (const char* pragma : {"user_version", "application_id"})
        to.exec(std::string("PRAGMA ") + pragma + " = " + from.exec(std::string("PRAGMA ") + pragma)[0][0].toText());
}

/// Makes the second database hold what the first holds, in one transaction of the second.
void copyDatabase(sql::Database& from, sql::Database& to)
{
    if (to.inTransaction())
        throw sql::Error(sql::ErrorCode::Busy, "destination database is in use");
    const bool foreignKeys = to.exec("PRAGMA foreign_keys")[0][0].integer() != 0;
    const bool ownRead = !from.inTransaction();
    if (foreignKeys)
        to.exec("PRAGMA foreign_keys = OFF");  // the rows arrive table by table
    struct Restore
    {
        sql::Database& from;
        sql::Database& to;
        bool foreignKeys, ownRead;
        ~Restore()
        {
            try {
                if (to.inTransaction())
                    to.exec("ROLLBACK");
                if (ownRead && from.inTransaction())
                    from.exec("ROLLBACK");
                if (foreignKeys)
                    to.exec("PRAGMA foreign_keys = ON");
            } catch (...) {
            }
        }
    } restore{from, to, foreignKeys, ownRead};
    if (ownRead)
        from.exec("BEGIN");  // one snapshot for the whole copy
    to.exec("BEGIN");
    copyObjects(from, to);
    const Sequences sequences = readSequences(from);
    to.exec("COMMIT");
    writeSequences(to, sequences);
}

}  // namespace

struct sqlite3_blob
{
    sqlite3* db = nullptr;
    std::string select, update;
    bool writable = false;
    bool text = false;  ///< the value is text: it is stored as text again
    bool open = false;  ///< false after a reopen that failed
    sqlite3_int64 rowid = 0;
    std::string bytes;
};

struct sqlite3_backup
{
    sqlite3* dest = nullptr;
    sqlite3* source = nullptr;
    bool done = false;
    int rc = SQLITE_OK;
};

namespace {

void loadBlob(sqlite3_blob* b, sqlite3_int64 rowid)
{
    b->open = false;
    const sql::Result r = b->db->db.prepare(b->select).exec(sql::Params{sql::Value(std::int64_t(rowid))});
    if (r.size() == 0)
        throw sql::Error(sql::ErrorCode::Runtime, "no such rowid: " + std::to_string(rowid));
    const sql::Value& v = r[0][0];
    if (v.type() == sql::Type::Blob) {
        const sql::BlobView view = v.blob();
        b->bytes.assign(reinterpret_cast<const char*>(view.data()), view.size());
        b->text = false;
    } else if (v.type() == sql::Type::Text) {
        b->bytes = std::string(v.text());
        b->text = true;
    } else {
        throw sql::Error(sql::ErrorCode::Runtime, std::string("cannot open value of type ") +
                                                      (v.isNull() ? "null" : v.type() == sql::Type::Integer ? "integer" : "real"));
    }
    b->rowid = rowid;
    b->open = true;
}

}  // namespace

extern "C" {

// ----------------------------------------------------------- library ----

const char* sqlite3_libversion(void) { return SQLITE_VERSION; }
int sqlite3_libversion_number(void) { return SQLITE_VERSION_NUMBER; }
const char* sqlite3_sourceid(void)
{
    static const std::string id = std::string("libsql ") + sql::version();
    return id.c_str();
}
int sqlite3_threadsafe(void) { return 1; }
int sqlite3_initialize(void) { return SQLITE_OK; }
int sqlite3_shutdown(void) { return SQLITE_OK; }
int sqlite3_config(int op, ...)
{
    // Every connection has its own lock, whatever the mode asked for.
    return op == SQLITE_CONFIG_SINGLETHREAD || op == SQLITE_CONFIG_MULTITHREAD || op == SQLITE_CONFIG_SERIALIZED
               ? SQLITE_OK
               : SQLITE_ERROR;
}
int sqlite3_complete(const char* text)
{
    try {
        return text && sql::complete(text) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
int sqlite3_sleep(int ms)
{
    if (ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return ms > 0 ? ms : 0;
}
int sqlite3_enable_shared_cache(int) { return SQLITE_OK; }

// ------------------------------------------------------- connections ----

int sqlite3_open_v2(const char* filename, sqlite3** out, int flags, const char*)
{
    if (!out)
        return SQLITE_MISUSE;
    *out = nullptr;
    sqlite3* db = new (std::nothrow) sqlite3;
    if (!db)
        return SQLITE_NOMEM;
    // As in SQLite, a connection comes back even when the open fails: it holds the message, and the caller
    // closes it.
    *out = db;
    db->extended = (flags & SQLITE_OPEN_EXRESCODE) != 0;
    const int rc = guarded(db, [&] {
        std::string path = filename ? filename : "";
        bool readOnly = (flags & SQLITE_OPEN_READONLY) != 0;
        bool create = (flags & SQLITE_OPEN_CREATE) != 0;
        if (path.compare(0, 5, "file:") == 0) {
            // The path and the mode of a URI; its other parameters have no meaning here.
            std::string query;
            const std::size_t q = path.find('?');
            if (q != std::string::npos) {
                query = path.substr(q + 1);
                path.erase(q);
            }
            path.erase(0, 5);
            if (path.compare(0, 2, "//") == 0) {
                const std::size_t slash = path.find('/', 2);
                path.erase(0, slash == std::string::npos ? path.size() : slash);
            }
            if (query.find("mode=ro") != std::string::npos && query.find("mode=rw") == std::string::npos)
                readOnly = true, create = false;
            else if (query.find("mode=rwc") != std::string::npos)
                readOnly = false, create = true;
            else if (query.find("mode=rw") != std::string::npos)
                readOnly = false, create = false;
            else if (query.find("mode=memory") != std::string::npos)
                path = ":memory:";
        }
        if (flags & SQLITE_OPEN_MEMORY)
            path = ":memory:";
        const bool scratch = path.empty() || path == ":memory:";
        db->filename = scratch ? "" : path;
        db->readOnly = readOnly;
        if (scratch)
            db->db = sql::Database::configure().createIfMissing(true).open(path);
        else
            db->db = openFile(db, path, readOnly, create);
    });
    if (rc != SQLITE_OK && (db->errCode & 0xff) == SQLITE_ERROR)
        return note(db, SQLITE_CANTOPEN, std::string(db->errMsg).c_str());
    // A file of another kind, SQLite's own included: refused, with SQLite's code for it.
    if (rc != SQLITE_OK && db->errMsg.find("not a libnosql store") != std::string::npos)
        return note(db, SQLITE_NOTADB, "file is not a database");
    return rc;
}

int sqlite3_open(const char* filename, sqlite3** out)
{
    return sqlite3_open_v2(filename, out, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
}

int sqlite3_close(sqlite3* db)
{
    if (!db)
        return SQLITE_OK;
    {
        Lock lock(db->mtx);
        if (!db->stmts.empty())
            return note(db, SQLITE_BUSY, "unable to close due to unfinalized statements or unfinished backups");
    }
    destroy(db);
    return SQLITE_OK;
}

int sqlite3_close_v2(sqlite3* db)
{
    if (!db)
        return SQLITE_OK;
    {
        Lock lock(db->mtx);
        if (!db->stmts.empty()) {
            db->zombie = true;
            return SQLITE_OK;
        }
    }
    destroy(db);
    return SQLITE_OK;
}

int sqlite3_exec(sqlite3* db, const char* text, sqlite3_callback callback, void* arg, char** errmsg)
{
    if (errmsg)
        *errmsg = nullptr;
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    int rc = SQLITE_OK;
    std::vector<char*> values, names;
    const char* at = text ? text : "";
    while (rc == SQLITE_OK && *at) {
        sqlite3_stmt* s = nullptr;
        rc = sqlite3_prepare_v2(db, at, -1, &s, &at);
        if (rc != SQLITE_OK || !s)
            continue;
        bool named = false;
        for (;;) {
            rc = sqlite3_step(s);
            if (rc != SQLITE_ROW)
                break;
            if (!callback)
                continue;
            const int n = sqlite3_column_count(s);
            try {
                values.resize(std::size_t(n) + 1);
                if (!named) {
                    names.resize(std::size_t(n) + 1);
                    for (int i = 0; i < n; ++i)
                        names[std::size_t(i)] = const_cast<char*>(sqlite3_column_name(s, i));
                    named = true;
                }
            } catch (...) {
                rc = note(db, SQLITE_NOMEM, "out of memory");
                break;
            }
            for (int i = 0; i < n; ++i)
                values[std::size_t(i)] = const_cast<char*>(reinterpret_cast<const char*>(sqlite3_column_text(s, i)));
            if (callback(arg, n, values.data(), names.data())) {
                rc = SQLITE_ABORT;
                break;
            }
        }
        if (rc == SQLITE_DONE)
            rc = SQLITE_OK;
        if (rc == SQLITE_ABORT) {
            sqlite3_finalize(s);
            rc = note(db, SQLITE_ABORT, "query aborted");
        } else {
            const int code = db->errCode;
            const std::string message = db->errMsg;
            sqlite3_finalize(s);
            if (rc != SQLITE_OK)
                rc = note(db, code, message.c_str());
        }
    }
    if (rc != SQLITE_OK && errmsg)
        *errmsg = copyOf(db->errMsg);
    return rc;
}

int sqlite3_get_table(sqlite3* db, const char* text, char*** result, int* rows, int* columns, char** errmsg)
{
    if (errmsg)
        *errmsg = nullptr;
    if (!db || !result)
        return SQLITE_MISUSE;
    *result = nullptr;
    struct Table
    {
        std::vector<char*> cells;
        int columns = 0, rows = 0;
        bool failed = false;
    } table;
    const auto add = [](void* arg, int n, char** values, char** names) -> int {
        Table& t = *static_cast<Table*>(arg);
        try {
            if (t.cells.empty()) {
                t.columns = n;
                for (int i = 0; i < n; ++i)
                    t.cells.push_back(copyOf(names[i]));
            } else if (n != t.columns) {
                t.failed = true;
                return 1;
            }
            for (int i = 0; i < n; ++i)
                t.cells.push_back(values[i] ? copyOf(values[i]) : nullptr);
            ++t.rows;
        } catch (...) {
            t.failed = true;
            return 1;
        }
        return 0;
    };
    Lock lock(db->mtx);
    int rc = sqlite3_exec(db, text, add, &table, errmsg);
    char** block = nullptr;
    if (rc == SQLITE_OK) {
        // One slot before the cells holds their count, for sqlite3_free_table.
        block = static_cast<char**>(std::malloc((table.cells.size() + 2) * sizeof(char*)));
        if (!block)
            rc = note(db, SQLITE_NOMEM, "out of memory");
    } else if (table.failed && errmsg && *errmsg) {
        std::free(*errmsg);
        *errmsg = copyOf("sqlite3_get_table() called with two or more incompatible queries");
        rc = note(db, SQLITE_ERROR, *errmsg ? *errmsg : "");
    }
    if (!block) {
        for (char* c : table.cells)
            std::free(c);
        return rc;
    }
    block[0] = reinterpret_cast<char*>(static_cast<std::uintptr_t>(table.cells.size()));
    std::copy(table.cells.begin(), table.cells.end(), block + 1);
    block[table.cells.size() + 1] = nullptr;
    *result = block + 1;
    if (rows)
        *rows = table.rows;
    if (columns)
        *columns = table.columns;
    return SQLITE_OK;
}

void sqlite3_free_table(char** result)
{
    if (!result)
        return;
    char** block = result - 1;
    const std::size_t n = std::size_t(reinterpret_cast<std::uintptr_t>(block[0]));
    for (std::size_t i = 0; i < n; ++i)
        std::free(result[i]);
    std::free(block);
}

int sqlite3_errcode(sqlite3* db)
{
    if (!db)
        return SQLITE_NOMEM;
    Lock lock(db->mtx);
    return db->extended ? db->errCode : db->errCode & 0xff;
}
int sqlite3_extended_errcode(sqlite3* db)
{
    if (!db)
        return SQLITE_NOMEM;
    Lock lock(db->mtx);
    return db->errCode;
}
const char* sqlite3_errmsg(sqlite3* db)
{
    if (!db)
        return "out of memory";
    Lock lock(db->mtx);
    return db->errCode == SQLITE_OK ? "not an error" : db->errMsg.c_str();
}
const char* sqlite3_errstr(int code)
{
    switch (code & 0xff) {
    case SQLITE_OK: return "not an error";
    case SQLITE_ERROR: return "SQL logic error";
    case SQLITE_INTERNAL: return "internal error";
    case SQLITE_PERM: return "access permission denied";
    case SQLITE_ABORT: return "query aborted";
    case SQLITE_BUSY: return "database is locked";
    case SQLITE_LOCKED: return "database table is locked";
    case SQLITE_NOMEM: return "out of memory";
    case SQLITE_READONLY: return "attempt to write a readonly database";
    case SQLITE_INTERRUPT: return "interrupted";
    case SQLITE_IOERR: return "disk I/O error";
    case SQLITE_CORRUPT: return "database disk image is malformed";
    case SQLITE_NOTFOUND: return "unknown operation";
    case SQLITE_FULL: return "database or disk is full";
    case SQLITE_CANTOPEN: return "unable to open database file";
    case SQLITE_PROTOCOL: return "locking protocol";
    case SQLITE_SCHEMA: return "database schema has changed";
    case SQLITE_TOOBIG: return "string or blob too big";
    case SQLITE_CONSTRAINT: return "constraint failed";
    case SQLITE_MISMATCH: return "datatype mismatch";
    case SQLITE_MISUSE: return "bad parameter or other API misuse";
    case SQLITE_AUTH: return "authorization denied";
    case SQLITE_RANGE: return "column index out of range";
    case SQLITE_NOTADB: return "file is not a database";
    case SQLITE_ROW: return "another row available";
    case SQLITE_DONE: return "no more rows available";
    default: return "unknown error";
    }
}
int sqlite3_extended_result_codes(sqlite3* db, int on)
{
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    db->extended = on != 0;
    return SQLITE_OK;
}

sqlite3_int64 sqlite3_changes64(sqlite3* db)
{
    if (!db)
        return 0;
    Lock lock(db->mtx);
    try {
        return db->db.changes();
    } catch (...) {
        return 0;
    }
}
int sqlite3_changes(sqlite3* db) { return int(sqlite3_changes64(db)); }
sqlite3_int64 sqlite3_total_changes64(sqlite3* db)
{
    if (!db)
        return 0;
    Lock lock(db->mtx);
    try {
        return db->db.totalChanges();
    } catch (...) {
        return 0;
    }
}
int sqlite3_total_changes(sqlite3* db) { return int(sqlite3_total_changes64(db)); }
sqlite3_int64 sqlite3_last_insert_rowid(sqlite3* db)
{
    if (!db)
        return 0;
    Lock lock(db->mtx);
    try {
        return db->db.lastInsertRowid();
    } catch (...) {
        return 0;
    }
}
int sqlite3_get_autocommit(sqlite3* db)
{
    if (!db)
        return 0;
    Lock lock(db->mtx);
    try {
        return db->db.inTransaction() ? 0 : 1;
    } catch (...) {
        return 1;
    }
}
void sqlite3_interrupt(sqlite3* db)
{
    // No lock: this is the call that another thread makes while a statement runs.
    if (!db)
        return;
    try {
        db->db.interrupt();
    } catch (...) {
    }
}
int sqlite3_busy_timeout(sqlite3* db, int ms)
{
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    db->busyHandler = nullptr;
    return guarded(db, [&] { db->db.setBusyTimeout(std::chrono::milliseconds(ms > 0 ? ms : 0)); });
}
const char* sqlite3_db_filename(sqlite3* db, const char* name)
{
    if (!db || (name && std::strcmp(name, "main") != 0))
        return nullptr;
    return db->filename.c_str();
}
int sqlite3_db_readonly(sqlite3* db, const char* name)
{
    if (!db || (name && std::strcmp(name, "main") != 0))
        return -1;
    return db->readOnly ? 1 : 0;
}
sqlite3_stmt* sqlite3_next_stmt(sqlite3* db, sqlite3_stmt* stmt)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    if (!stmt)
        return db->stmts.empty() ? nullptr : db->stmts.front();
    const auto at = std::find(db->stmts.begin(), db->stmts.end(), stmt);
    return at == db->stmts.end() || at + 1 == db->stmts.end() ? nullptr : *(at + 1);
}
int sqlite3_wal_checkpoint(sqlite3* db, const char*) { return db ? SQLITE_OK : SQLITE_MISUSE; }
int sqlite3_wal_checkpoint_v2(sqlite3* db, const char*, int, int* logFrames, int* checkpointed)
{
    if (logFrames)
        *logFrames = 0;
    if (checkpointed)
        *checkpointed = 0;
    return db ? SQLITE_OK : SQLITE_MISUSE;
}
int sqlite3_wal_autocheckpoint(sqlite3* db, int) { return db ? SQLITE_OK : SQLITE_MISUSE; }

// -------------------------------------------------------- statements ----

int sqlite3_prepare_v2(sqlite3* db, const char* text, int bytes, sqlite3_stmt** out, const char** tail)
{
    return prepare(db, text, bytes, out, tail);
}
int sqlite3_prepare(sqlite3* db, const char* text, int bytes, sqlite3_stmt** out, const char** tail)
{
    return prepare(db, text, bytes, out, tail);
}
int sqlite3_prepare_v3(sqlite3* db, const char* text, int bytes, unsigned int, sqlite3_stmt** out, const char** tail)
{
    return prepare(db, text, bytes, out, tail);
}

int sqlite3_step(sqlite3_stmt* s)
{
    if (!s)
        return SQLITE_MISUSE;
    sqlite3* db = s->db;
    Lock lock(db->mtx);
    if (s->state == sqlite3_stmt::Done)
        rewind(s);  // a step after the last one runs the statement again, as in SQLite
    if (s->state == sqlite3_stmt::Ready) {
        traceStart(s);
        const auto started = std::chrono::steady_clock::now();
        int rc;
        for (int tries = 0;; ++tries) {
            s->rows.count = 0;
            s->rows.columns = 0;
            rc = guarded(db, [&] { s->stmt.exec(s->rows); });
            // The handler is asked only where a new try can succeed: a transaction that is open keeps its
            // snapshot, and a writer that came between stays ahead of it.
            if (rc == SQLITE_OK || (db->errCode & 0xff) != SQLITE_BUSY || !db->busyHandler || db->db.inTransaction() ||
                !db->busyHandler(db->busyArg, tries))
                break;
        }
        traceEnd(s, std::chrono::steady_clock::now() - started);
        s->lastRc = db->errCode;
        if (rc != SQLITE_OK)
            return rc;
        s->state = sqlite3_stmt::Running;
        s->row = 0;
    }
    if (s->row < s->rows.count) {
        ++s->row;
        pointAtRow(s);
        ok(db);
        if (db->trace && (db->traceMask & SQLITE_TRACE_ROW))
            db->trace(SQLITE_TRACE_ROW, db->traceArg, s, nullptr);
        return SQLITE_ROW;
    }
    s->state = sqlite3_stmt::Done;
    s->row = 0;
    ok(db);
    return SQLITE_DONE;
}

int sqlite3_reset(sqlite3_stmt* s)
{
    if (!s)
        return SQLITE_OK;
    Lock lock(s->db->mtx);
    rewind(s);
    const int rc = s->lastRc;
    s->lastRc = SQLITE_OK;
    return s->db->extended ? rc : rc & 0xff;
}

int sqlite3_finalize(sqlite3_stmt* s)
{
    if (!s)
        return SQLITE_OK;
    sqlite3* db = s->db;
    int rc;
    bool last;
    {
        Lock lock(db->mtx);
        rc = db->extended ? s->lastRc : s->lastRc & 0xff;
        db->stmts.erase(std::remove(db->stmts.begin(), db->stmts.end(), s), db->stmts.end());
        delete s;
        last = db->zombie && db->stmts.empty();
    }
    if (last)
        destroy(db);
    return rc;
}

int sqlite3_clear_bindings(sqlite3_stmt* s)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    return guarded(s->db, [&] { s->stmt.clear(); });
}

const char* sqlite3_sql(sqlite3_stmt* s) { return s ? s->sql.c_str() : nullptr; }
sqlite3* sqlite3_db_handle(sqlite3_stmt* s) { return s ? s->db : nullptr; }
int sqlite3_stmt_readonly(sqlite3_stmt* s)
{
    if (!s)
        return 1;
    Lock lock(s->db->mtx);
    try {
        return s->stmt.writes() ? 0 : 1;
    } catch (...) {
        return 0;
    }
}
int sqlite3_stmt_busy(sqlite3_stmt* s)
{
    if (!s)
        return 0;
    Lock lock(s->db->mtx);
    return s->state == sqlite3_stmt::Running ? 1 : 0;
}

// -------------------------------------------------------- parameters ----

int sqlite3_bind_parameter_count(sqlite3_stmt* s) { return s ? int(s->paramNames.size()) : 0; }
int sqlite3_bind_parameter_index(sqlite3_stmt* s, const char* name)
{
    if (!s || !name)
        return 0;
    for (std::size_t i = 0; i < s->paramNames.size(); ++i)
        if (s->paramNames[i] == name)
            return int(i + 1);
    return 0;
}
const char* sqlite3_bind_parameter_name(sqlite3_stmt* s, int index)
{
    if (!s || index < 1 || std::size_t(index) > s->paramNames.size() || s->paramNames[std::size_t(index) - 1].empty())
        return nullptr;
    return s->paramNames[std::size_t(index) - 1].c_str();
}

int sqlite3_bind_null(sqlite3_stmt* s, int index)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    if (sql::Value* v = parameter(s, index, rc))
        v->setNull();
    return rc;
}
int sqlite3_bind_int64(sqlite3_stmt* s, int index, sqlite3_int64 value)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    if (sql::Value* v = parameter(s, index, rc))
        v->setInteger(value);
    return rc;
}
int sqlite3_bind_int(sqlite3_stmt* s, int index, int value) { return sqlite3_bind_int64(s, index, value); }
int sqlite3_bind_double(sqlite3_stmt* s, int index, double value)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    if (sql::Value* v = parameter(s, index, rc)) {
        // A NaN is NULL, as in SQLite.
        if (std::isnan(value))
            v->setNull();
        else
            v->setReal(value);
    }
    return rc;
}
int sqlite3_bind_text(sqlite3_stmt* s, int index, const char* text, int bytes, sqlite3_destructor_type destructor)
{
    return bindBytes(s, index, text, bytes < 0 ? 0 : std::uint64_t(bytes), true, bytes < 0, destructor);
}
int sqlite3_bind_text64(sqlite3_stmt* s, int index, const char* text, sqlite3_uint64 bytes,
                        sqlite3_destructor_type destructor, unsigned char)
{
    return bindBytes(s, index, text, bytes, true, false, destructor);
}
int sqlite3_bind_blob(sqlite3_stmt* s, int index, const void* data, int bytes, sqlite3_destructor_type destructor)
{
    return bindBytes(s, index, data, bytes < 0 ? 0 : std::uint64_t(bytes), false, false, destructor);
}
int sqlite3_bind_blob64(sqlite3_stmt* s, int index, const void* data, sqlite3_uint64 bytes,
                        sqlite3_destructor_type destructor)
{
    return bindBytes(s, index, data, bytes, false, false, destructor);
}
int sqlite3_bind_zeroblob(sqlite3_stmt* s, int index, int bytes)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    if (sql::Value* v = parameter(s, index, rc))
        rc = guarded(s->db, [&] {
            const std::string zeros(std::size_t(bytes > 0 ? bytes : 0), '\0');
            v->setBlob(zeros.data(), zeros.size());
        });
    return rc;
}
int sqlite3_bind_value(sqlite3_stmt* s, int index, const sqlite3_value* value)
{
    if (!s)
        return SQLITE_MISUSE;
    Lock lock(s->db->mtx);
    int rc = SQLITE_OK;
    if (sql::Value* v = parameter(s, index, rc))
        rc = guarded(s->db, [&] {
            if (value && value->v)
                *v = *value->v;
            else
                v->setNull();
        });
    return rc;
}

// ------------------------------------------------------------ columns ----

int sqlite3_column_count(sqlite3_stmt* s)
{
    if (!s)
        return 0;
    Lock lock(s->db->mtx);
    return int(s->state == sqlite3_stmt::Ready ? s->names.size() : s->rows.columns);
}
int sqlite3_data_count(sqlite3_stmt* s)
{
    if (!s)
        return 0;
    Lock lock(s->db->mtx);
    return s->state == sqlite3_stmt::Running && s->row ? int(s->rows.columns) : 0;
}
const char* sqlite3_column_name(sqlite3_stmt* s, int column)
{
    if (!s || column < 0)
        return nullptr;
    Lock lock(s->db->mtx);
    const std::vector<std::string>& names = s->state == sqlite3_stmt::Ready ? s->names : s->rows.names;
    return std::size_t(column) < names.size() ? names[std::size_t(column)].c_str() : nullptr;
}
const char* sqlite3_column_decltype(sqlite3_stmt* s, int column)
{
    if (!s || column < 0)
        return nullptr;
    Lock lock(s->db->mtx);
    const std::vector<std::string>& types = s->rows.declTypes;
    return std::size_t(column) < types.size() && !types[std::size_t(column)].empty()
               ? types[std::size_t(column)].c_str()
               : nullptr;
}
sqlite3_value* sqlite3_column_value(sqlite3_stmt* s, int column)
{
    if (!s)
        return nullptr;
    Lock lock(s->db->mtx);
    return cell(s, column);
}
int sqlite3_column_type(sqlite3_stmt* s, int column) { return sqlite3_value_type(sqlite3_column_value(s, column)); }
int sqlite3_column_int(sqlite3_stmt* s, int column) { return sqlite3_value_int(sqlite3_column_value(s, column)); }
sqlite3_int64 sqlite3_column_int64(sqlite3_stmt* s, int column)
{
    return sqlite3_value_int64(sqlite3_column_value(s, column));
}
double sqlite3_column_double(sqlite3_stmt* s, int column)
{
    return sqlite3_value_double(sqlite3_column_value(s, column));
}
const unsigned char* sqlite3_column_text(sqlite3_stmt* s, int column)
{
    return sqlite3_value_text(sqlite3_column_value(s, column));
}
const void* sqlite3_column_blob(sqlite3_stmt* s, int column)
{
    return sqlite3_value_blob(sqlite3_column_value(s, column));
}
int sqlite3_column_bytes(sqlite3_stmt* s, int column) { return sqlite3_value_bytes(sqlite3_column_value(s, column)); }

// ------------------------------------------------------------- values ----

int sqlite3_value_type(sqlite3_value* value) { return typeOf(value ? value->v : nullptr); }
sqlite3_int64 sqlite3_value_int64(sqlite3_value* value)
{
    try {
        return value ? int64Of(*value) : 0;
    } catch (...) {
        return 0;
    }
}
int sqlite3_value_int(sqlite3_value* value) { return int(sqlite3_value_int64(value)); }
double sqlite3_value_double(sqlite3_value* value)
{
    try {
        return value ? doubleOf(*value) : 0.0;
    } catch (...) {
        return 0.0;
    }
}
const unsigned char* sqlite3_value_text(sqlite3_value* value)
{
    try {
        if (!value || !value->v || value->v->isNull())
            return nullptr;
        if (value->v->type() == sql::Type::Text && value->v->nulTerminated())
            return reinterpret_cast<const unsigned char*>(value->v->text().data());
        return reinterpret_cast<const unsigned char*>(textOf(*value).c_str());
    } catch (...) {
        return nullptr;
    }
}
const void* sqlite3_value_blob(sqlite3_value* value)
{
    try {
        return value ? blobOf(*value) : nullptr;
    } catch (...) {
        return nullptr;
    }
}
int sqlite3_value_bytes(sqlite3_value* value)
{
    try {
        return value ? bytesOf(*value) : 0;
    } catch (...) {
        return 0;
    }
}
sqlite3_value* sqlite3_value_dup(const sqlite3_value* value)
{
    if (!value)
        return nullptr;
    try {
        sqlite3_value* copy = new sqlite3_value;
        if (value->v)
            copy->own = *value->v;
        copy->v = &copy->own;
        return copy;
    } catch (...) {
        return nullptr;
    }
}
void sqlite3_value_free(sqlite3_value* value) { delete value; }

// ---------------------------------------------------- memory and text ----

void* sqlite3_malloc64(sqlite3_uint64 bytes) { return bytes ? std::malloc(std::size_t(bytes)) : nullptr; }
void* sqlite3_malloc(int bytes) { return bytes > 0 ? std::malloc(std::size_t(bytes)) : nullptr; }
void* sqlite3_realloc64(void* p, sqlite3_uint64 bytes)
{
    if (!bytes) {
        std::free(p);
        return nullptr;
    }
    return std::realloc(p, std::size_t(bytes));
}
void* sqlite3_realloc(void* p, int bytes) { return sqlite3_realloc64(p, bytes > 0 ? sqlite3_uint64(bytes) : 0); }
void sqlite3_free(void* p) { std::free(p); }

char* sqlite3_vmprintf(const char* fmt, va_list args)
{
    try {
        return copyOf(format(fmt ? fmt : "", args));
    } catch (...) {
        return nullptr;
    }
}
char* sqlite3_mprintf(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char* out = sqlite3_vmprintf(fmt, args);
    va_end(args);
    return out;
}
char* sqlite3_vsnprintf(int size, char* buffer, const char* fmt, va_list args)
{
    if (size <= 0 || !buffer)
        return buffer;
    try {
        const std::string text = format(fmt ? fmt : "", args);
        const std::size_t n = std::min<std::size_t>(text.size(), std::size_t(size) - 1);
        std::memcpy(buffer, text.data(), n);
        buffer[n] = 0;
    } catch (...) {
        buffer[0] = 0;
    }
    return buffer;
}
char* sqlite3_snprintf(int size, char* buffer, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char* out = sqlite3_vsnprintf(size, buffer, fmt, args);
    va_end(args);
    return out;
}

// --------------------------------------- functions of the caller's ----

int sqlite3_create_function_v2(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                               void (*func)(sqlite3_context*, int, sqlite3_value**),
                               void (*step)(sqlite3_context*, int, sqlite3_value**), void (*final)(sqlite3_context*),
                               void (*destroy)(void*))
{
    std::shared_ptr<Callbacks> cb;
    try {
        cb = std::make_shared<Callbacks>();
    } catch (...) {
        if (destroy)
            destroy(app);
        return SQLITE_NOMEM;
    }
    cb->db = db;
    cb->app = app;
    cb->func = func;
    cb->step = step;
    cb->final = final;
    cb->destroy = destroy;  // runs when the function goes, and also when this call fails, as in SQLite
    return createFunction(db, name, arg_count, text_rep, std::move(cb));
}

int sqlite3_create_function(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                            void (*func)(sqlite3_context*, int, sqlite3_value**),
                            void (*step)(sqlite3_context*, int, sqlite3_value**), void (*final)(sqlite3_context*))
{
    return sqlite3_create_function_v2(db, name, arg_count, text_rep, app, func, step, final, nullptr);
}

int sqlite3_create_function16(sqlite3* db, const void* name, int arg_count, int text_rep, void* app,
                              void (*func)(sqlite3_context*, int, sqlite3_value**),
                              void (*step)(sqlite3_context*, int, sqlite3_value**), void (*final)(sqlite3_context*))
{
    try {
        const std::string name8 = toUtf8(unitsAt(name, -1));
        return sqlite3_create_function_v2(db, name ? name8.c_str() : nullptr, arg_count, text_rep, app, func, step, final,
                                          nullptr);
    } catch (...) {
        return SQLITE_NOMEM;
    }
}

int sqlite3_create_window_function(sqlite3* db, const char* name, int arg_count, int text_rep, void* app,
                                   void (*step)(sqlite3_context*, int, sqlite3_value**), void (*final)(sqlite3_context*),
                                   void (*value)(sqlite3_context*), void (*inverse)(sqlite3_context*, int, sqlite3_value**),
                                   void (*destroy)(void*))
{
    std::shared_ptr<Callbacks> cb;
    try {
        cb = std::make_shared<Callbacks>();
    } catch (...) {
        if (destroy)
            destroy(app);
        return SQLITE_NOMEM;
    }
    cb->db = db;
    cb->app = app;
    cb->step = step;
    cb->final = final;
    cb->value = value;
    cb->inverse = inverse;
    cb->destroy = destroy;
    if (step && (!value || !inverse)) {
        if (db) {
            Lock lock(db->mtx);
            return note(db, SQLITE_MISUSE, "bad parameter or other API misuse");
        }
        return SQLITE_MISUSE;
    }
    return createFunction(db, name, arg_count, text_rep, std::move(cb));
}

void* sqlite3_user_data(sqlite3_context* context) { return context ? context->app : nullptr; }
sqlite3* sqlite3_context_db_handle(sqlite3_context* context) { return context ? context->db : nullptr; }
void* sqlite3_aggregate_context(sqlite3_context* context, int bytes)
{
    if (!context || !context->aggregation)
        return nullptr;
    Aggregation& a = *context->aggregation;
    if (!a.memory && bytes > 0) {
        a.memory = std::calloc(1, std::size_t(bytes));
        a.touched = true;
    }
    return a.memory;
}
void* sqlite3_get_auxdata(sqlite3_context*, int) { return nullptr; }
void sqlite3_set_auxdata(sqlite3_context*, int, void* data, void (*destroy)(void*))
{
    if (destroy)
        destroy(data);
}

void sqlite3_result_null(sqlite3_context* c)
{
    if (c && c->out)
        c->out->setNull();
}
void sqlite3_result_int64(sqlite3_context* c, sqlite3_int64 value)
{
    if (c && c->out)
        c->out->setInteger(value);
}
void sqlite3_result_int(sqlite3_context* c, int value) { sqlite3_result_int64(c, value); }
void sqlite3_result_double(sqlite3_context* c, double value)
{
    if (!c || !c->out)
        return;
    if (std::isnan(value))
        c->out->setNull();  // as in SQLite: NaN is stored as NULL
    else
        c->out->setReal(value);
}
void sqlite3_result_text(sqlite3_context* c, const char* text, int bytes, void (*destroy)(void*))
{
    setText(c, text, bytes < 0 ? 0 : std::uint64_t(bytes), bytes < 0, destroy);
}
void sqlite3_result_text64(sqlite3_context* c, const char* text, sqlite3_uint64 bytes, void (*destroy)(void*),
                           unsigned char encoding)
{
    if (encoding == SQLITE_UTF8)
        setText(c, text, bytes, false, destroy);
    else
        setText16(c, text, int(bytes), destroy, encoding);
}
void sqlite3_result_text16(sqlite3_context* c, const void* text, int bytes, void (*destroy)(void*))
{
    setText16(c, text, bytes, destroy, SQLITE_UTF16);
}
void sqlite3_result_text16le(sqlite3_context* c, const void* text, int bytes, void (*destroy)(void*))
{
    setText16(c, text, bytes, destroy, SQLITE_UTF16LE);
}
void sqlite3_result_text16be(sqlite3_context* c, const void* text, int bytes, void (*destroy)(void*))
{
    setText16(c, text, bytes, destroy, SQLITE_UTF16BE);
}
void sqlite3_result_blob(sqlite3_context* c, const void* data, int bytes, void (*destroy)(void*))
{
    setBlob(c, data, bytes < 0 ? 0 : std::uint64_t(bytes), destroy);
}
void sqlite3_result_blob64(sqlite3_context* c, const void* data, sqlite3_uint64 bytes, void (*destroy)(void*))
{
    setBlob(c, data, bytes, destroy);
}
int sqlite3_result_zeroblob64(sqlite3_context* c, sqlite3_uint64 bytes)
{
    if (!c || !c->out)
        return SQLITE_MISUSE;
    if (bytes > 1000000000) {
        sqlite3_result_error_toobig(c);
        return SQLITE_TOOBIG;
    }
    try {
        const std::string zeros(std::size_t(bytes), '\0');
        c->out->setBlob(zeros.data(), zeros.size());
        return SQLITE_OK;
    } catch (...) {
        sqlite3_result_error_nomem(c);
        return SQLITE_NOMEM;
    }
}
void sqlite3_result_zeroblob(sqlite3_context* c, int bytes) { sqlite3_result_zeroblob64(c, bytes > 0 ? sqlite3_uint64(bytes) : 0); }
void sqlite3_result_value(sqlite3_context* c, sqlite3_value* value)
{
    if (!c || !c->out)
        return;
    try {
        if (value && value->v)
            *c->out = *value->v;
        else
            c->out->setNull();
    } catch (...) {
        sqlite3_result_error_nomem(c);
    }
}
void sqlite3_result_error(sqlite3_context* c, const char* message, int bytes)
{
    try {
        fail(c, SQLITE_ERROR, !message ? std::string() : bytes < 0 ? std::string(message) : std::string(message, std::size_t(bytes)));
    } catch (...) {
        sqlite3_result_error_nomem(c);
    }
}
void sqlite3_result_error16(sqlite3_context* c, const void* message, int bytes)
{
    try {
        fail(c, SQLITE_ERROR, toUtf8(unitsAt(message, bytes)));
    } catch (...) {
        sqlite3_result_error_nomem(c);
    }
}
void sqlite3_result_error_code(sqlite3_context* c, int code)
{
    if (!c)
        return;
    c->failed = true;
    c->code = code;  // the message of an earlier sqlite3_result_error stays
}
void sqlite3_result_error_nomem(sqlite3_context* c)
{
    if (!c)
        return;
    c->failed = true;
    c->code = SQLITE_NOMEM;
}
void sqlite3_result_error_toobig(sqlite3_context* c)
{
    if (!c)
        return;
    c->failed = true;
    c->code = SQLITE_TOOBIG;
    c->message.clear();
}

int sqlite3_value_numeric_type(sqlite3_value* value)
{
    const int type = sqlite3_value_type(value);
    if (type != SQLITE_TEXT)
        return type;
    try {
        // Text that is a whole number, as SQLite's numeric affinity reads it.
        const std::string& t = textOf(*value);
        char* end = nullptr;
        errno = 0;
        (void)std::strtoll(t.c_str(), &end, 10);
        if (!t.empty() && errno == 0 && end == t.c_str() + t.size())
            return SQLITE_INTEGER;
        (void)std::strtod(t.c_str(), &end);
        if (!t.empty() && end == t.c_str() + t.size() && realPrefix(t) == std::strtod(t.c_str(), nullptr) &&
            !std::strpbrk(t.c_str(), "xXnN"))
            return SQLITE_FLOAT;
    } catch (...) {
    }
    return SQLITE_TEXT;
}
int sqlite3_value_nochange(sqlite3_value*) { return 0; }
int sqlite3_value_frombind(sqlite3_value*) { return 0; }

// -------------------------------------------------------- collations ----

int sqlite3_create_collation_v2(sqlite3* db, const char* name, int text_rep, void* arg,
                                int (*compare)(void*, int, const void*, int, const void*), void (*destroy)(void*))
{
    try {
        return createCollation(db, name, text_rep, arg, compare, destroy);
    } catch (...) {
        return SQLITE_NOMEM;
    }
}
int sqlite3_create_collation(sqlite3* db, const char* name, int text_rep, void* arg,
                             int (*compare)(void*, int, const void*, int, const void*))
{
    return sqlite3_create_collation_v2(db, name, text_rep, arg, compare, nullptr);
}
int sqlite3_create_collation16(sqlite3* db, const void* name, int text_rep, void* arg,
                               int (*compare)(void*, int, const void*, int, const void*))
{
    try {
        const std::string name8 = toUtf8(unitsAt(name, -1));
        return createCollation(db, name ? name8.c_str() : nullptr, text_rep, arg, compare, nullptr);
    } catch (...) {
        return SQLITE_NOMEM;
    }
}

// ----------------------------- hooks, tracing and the busy handler ----

void* sqlite3_update_hook(sqlite3* db, void (*hook)(void*, int, char const*, char const*, sqlite3_int64), void* arg)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    void* before = db->updateArg;
    db->updateHook = hook;
    db->updateArg = arg;
    guarded(db, [&] {
        if (!hook) {
            db->db.setUpdateHook(nullptr);
            return;
        }
        db->db.setUpdateHook([db](sql::RowChange change, std::string_view schema, std::string_view table, std::int64_t rowid) {
            static const int codes[] = {SQLITE_INSERT, SQLITE_UPDATE, SQLITE_DELETE};
            const std::string schemaText(schema), tableText(table);  // the callback wants them ended by a zero
            db->updateHook(db->updateArg, codes[int(change)], schemaText.c_str(), tableText.c_str(), rowid);
        });
    });
    return before;
}

void* sqlite3_commit_hook(sqlite3* db, int (*hook)(void*), void* arg)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    void* before = db->commitArg;
    db->commitHook = hook;
    db->commitArg = arg;
    guarded(db, [&] {
        if (!hook) {
            db->db.setCommitHook(nullptr);
            return;
        }
        db->db.setCommitHook([db] {
            if (db->commitHook(db->commitArg) == 0)
                return true;
            db->callbackCode = SQLITE_CONSTRAINT_COMMITHOOK;
            return false;
        });
    });
    return before;
}

void* sqlite3_rollback_hook(sqlite3* db, void (*hook)(void*), void* arg)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    void* before = db->rollbackArg;
    db->rollbackHook = hook;
    db->rollbackArg = arg;
    guarded(db, [&] {
        if (!hook)
            db->db.setRollbackHook(nullptr);
        else
            db->db.setRollbackHook([db] { db->rollbackHook(db->rollbackArg); });
    });
    return before;
}

int sqlite3_trace_v2(sqlite3* db, unsigned mask, int (*callback)(unsigned, void*, void*, void*), void* arg)
{
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    db->traceMask = callback ? mask : 0;
    db->trace = mask ? callback : nullptr;
    db->traceArg = arg;
    return SQLITE_OK;
}

void* sqlite3_trace(sqlite3* db, void (*callback)(void*, const char*), void* arg)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    void* before = db->traceTextArg;
    db->traceText = callback;
    db->traceTextArg = arg;
    return before;
}

void* sqlite3_profile(sqlite3* db, void (*callback)(void*, const char*, sqlite3_uint64), void* arg)
{
    if (!db)
        return nullptr;
    Lock lock(db->mtx);
    void* before = db->profileArg;
    db->profile = callback;
    db->profileArg = arg;
    return before;
}

char* sqlite3_expanded_sql(sqlite3_stmt* s)
{
    if (!s)
        return nullptr;
    Lock lock(s->db->mtx);
    try {
        return copyOf(expanded(s));
    } catch (...) {
        return nullptr;
    }
}

int sqlite3_busy_handler(sqlite3* db, int (*handler)(void*, int), void* arg)
{
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    db->busyHandler = handler;
    db->busyArg = arg;
    // With a handler a writer gives up at once and the handler decides; libsql's shortest wait is 1 ms.
    return guarded(db, [&] { db->db.setBusyTimeout(std::chrono::milliseconds(handler ? 1 : 0)); });
}

// ------------------------------------------------------------ UTF-16 ----

int sqlite3_open16(const void* filename, sqlite3** out)
{
    try {
        const std::string name = toUtf8(unitsAt(filename, -1));
        return sqlite3_open(name.c_str(), out);
    } catch (...) {
        if (out)
            *out = nullptr;
        return SQLITE_NOMEM;
    }
}

int sqlite3_prepare16_v3(sqlite3* db, const void* text, int bytes, unsigned int, sqlite3_stmt** out, const void** tail)
{
    if (out)
        *out = nullptr;
    if (!db || !text || !out)
        return SQLITE_MISUSE;
    try {
        std::u16string units = unitsAt(text, bytes);
        units.resize(std::char_traits<char16_t>::length(units.c_str()));  // the text ends at a zero unit, as in SQLite
        const std::string text8 = toUtf8(units);
        const char* tail8 = nullptr;
        const int rc = prepare(db, text8.c_str(), int(text8.size()), out, &tail8);
        if (tail) {
            const std::size_t used = tail8 ? std::size_t(tail8 - text8.c_str()) : text8.size();
            *tail = static_cast<const char*>(text) + 2 * toUtf16(std::string_view(text8).substr(0, used)).size();
        }
        return rc;
    } catch (...) {
        Lock lock(db->mtx);
        return note(db, SQLITE_NOMEM, "out of memory");
    }
}
int sqlite3_prepare16_v2(sqlite3* db, const void* text, int bytes, sqlite3_stmt** out, const void** tail)
{
    return sqlite3_prepare16_v3(db, text, bytes, 0, out, tail);
}
int sqlite3_prepare16(sqlite3* db, const void* text, int bytes, sqlite3_stmt** out, const void** tail)
{
    return sqlite3_prepare16_v3(db, text, bytes, 0, out, tail);
}

int sqlite3_complete16(const void* text)
{
    try {
        return text ? sqlite3_complete(toUtf8(unitsAt(text, -1)).c_str()) : 0;
    } catch (...) {
        return SQLITE_NOMEM;
    }
}

const void* sqlite3_errmsg16(sqlite3* db)
{
    static const char16_t kNoMemory[] = u"out of memory";
    if (!db)
        return kNoMemory;
    Lock lock(db->mtx);
    try {
        const char* msg = sqlite3_errmsg(db);
        if (db->errMsg16Source != msg) {
            db->errMsg16Source = msg;
            db->errMsg16 = toUtf16(msg);
        }
        return db->errMsg16.c_str();
    } catch (...) {
        return kNoMemory;
    }
}

int sqlite3_bind_text16(sqlite3_stmt* s, int index, const void* text, int bytes, void (*destroy)(void*))
{
    int rc;
    try {
        const std::string text8 = toUtf8(unitsAt(text, bytes));
        rc = bindBytes(s, index, text ? text8.data() : nullptr, text8.size(), true, false, SQLITE_TRANSIENT);
    } catch (...) {
        rc = SQLITE_NOMEM;
    }
    if (text && destroy != SQLITE_STATIC && destroy != SQLITE_TRANSIENT)
        destroy(const_cast<void*>(text));
    return rc;
}

const void* sqlite3_column_name16(sqlite3_stmt* s, int column)
{
    const char* name = sqlite3_column_name(s, column);
    if (!name)
        return nullptr;
    Lock lock(s->db->mtx);
    try {
        const std::size_t colCount = std::max(std::size_t(sqlite3_column_count(s)), std::size_t(column) + 1);
        if (s->names16.size() < colCount) {
            s->names16.resize(colCount);
            s->names16Made.resize(colCount, 0);
        }
        const std::size_t i = std::size_t(column);
        if (!s->names16Made[i]) {
            s->names16[i] = toUtf16(name);
            s->names16Made[i] = 1;
        }
        return s->names16[i].c_str();
    } catch (...) {
        return nullptr;
    }
}
const void* sqlite3_column_decltype16(sqlite3_stmt* s, int column)
{
    const char* type = sqlite3_column_decltype(s, column);
    if (!type)
        return nullptr;
    Lock lock(s->db->mtx);
    try {
        const std::size_t colCount = std::max(std::size_t(sqlite3_column_count(s)), std::size_t(column) + 1);
        if (s->declTypes16.size() < colCount) {
            s->declTypes16.resize(colCount);
            s->declTypes16Made.resize(colCount, 0);
        }
        const std::size_t i = std::size_t(column);
        if (!s->declTypes16Made[i]) {
            s->declTypes16[i] = toUtf16(type);
            s->declTypes16Made[i] = 1;
        }
        return s->declTypes16[i].c_str();
    } catch (...) {
        return nullptr;
    }
}
const void* sqlite3_value_text16(sqlite3_value* value) { return text16Of(value, SQLITE_UTF16); }
const void* sqlite3_value_text16le(sqlite3_value* value) { return text16Of(value, SQLITE_UTF16LE); }
const void* sqlite3_value_text16be(sqlite3_value* value) { return text16Of(value, SQLITE_UTF16BE); }
int sqlite3_value_bytes16(sqlite3_value* value)
{
    return text16Of(value, SQLITE_UTF16) ? int(value->text16.size() * 2) : 0;
}
const void* sqlite3_column_text16(sqlite3_stmt* s, int column) { return sqlite3_value_text16(sqlite3_column_value(s, column)); }
int sqlite3_column_bytes16(sqlite3_stmt* s, int column) { return sqlite3_value_bytes16(sqlite3_column_value(s, column)); }

// ---------------------------------------------------------- blob I/O ----

int sqlite3_blob_open(sqlite3* db, const char* schema, const char* table, const char* column, sqlite3_int64 rowid,
                      int flags, sqlite3_blob** out)
{
    if (out)
        *out = nullptr;
    if (!db || !table || !column || !out)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    sqlite3_blob* b = nullptr;
    const int rc = guarded(db, [&] {
        b = new sqlite3_blob;
        b->db = db;
        b->writable = flags != 0;
        const std::string target = (schema ? quoteName(schema) + "." : std::string()) + quoteName(table);
        b->select = "SELECT " + quoteName(column) + " FROM " + target + " WHERE rowid = ?";
        b->update = "UPDATE " + target + " SET " + quoteName(column) + " = ? WHERE rowid = ?";
        loadBlob(b, rowid);
    });
    if (rc != SQLITE_OK) {
        delete b;
        return rc;
    }
    *out = b;
    return SQLITE_OK;
}

int sqlite3_blob_reopen(sqlite3_blob* b, sqlite3_int64 rowid)
{
    if (!b)
        return SQLITE_MISUSE;
    Lock lock(b->db->mtx);
    return guarded(b->db, [&] { loadBlob(b, rowid); });
}

int sqlite3_blob_close(sqlite3_blob* b)
{
    delete b;
    return SQLITE_OK;
}

int sqlite3_blob_bytes(sqlite3_blob* b) { return b && b->open ? int(b->bytes.size()) : 0; }

int sqlite3_blob_read(sqlite3_blob* b, void* out, int bytes, int offset)
{
    if (!b)
        return SQLITE_MISUSE;
    Lock lock(b->db->mtx);
    if (!b->open)
        return note(b->db, SQLITE_ABORT, "query aborted");
    if (bytes < 0 || offset < 0 || std::size_t(bytes) + std::size_t(offset) > b->bytes.size())
        return note(b->db, SQLITE_ERROR, "SQL logic error");
    std::memcpy(out, b->bytes.data() + offset, std::size_t(bytes));
    return ok(b->db);
}

int sqlite3_blob_write(sqlite3_blob* b, const void* data, int bytes, int offset)
{
    if (!b)
        return SQLITE_MISUSE;
    Lock lock(b->db->mtx);
    if (!b->open)
        return note(b->db, SQLITE_ABORT, "query aborted");
    if (!b->writable)
        return note(b->db, SQLITE_READONLY, "attempt to write a readonly database");
    if (bytes < 0 || offset < 0 || std::size_t(bytes) + std::size_t(offset) > b->bytes.size())
        return note(b->db, SQLITE_ERROR, "SQL logic error");
    return guarded(b->db, [&] {
        std::string changed = b->bytes;
        std::memcpy(&changed[std::size_t(offset)], data, std::size_t(bytes));
        sql::Statement update = b->db->db.prepare(b->update);
        if (b->text)
            update.parameter(1).setTextRef(changed);
        else
            update.parameter(1).setBlobRef(changed.data(), changed.size());
        update.parameter(2).setInteger(b->rowid);
        update.exec();
        b->bytes.swap(changed);
    });
}

// ------------------------------------------------------------ backup ----

sqlite3_backup* sqlite3_backup_init(sqlite3* dest, const char* dest_name, sqlite3* source, const char* source_name)
{
    if (!dest || !source)
        return nullptr;
    Lock lock(dest->mtx);
    if (dest == source) {
        note(dest, SQLITE_ERROR, "source and destination must be distinct");
        return nullptr;
    }
    if (!dest_name || !source_name || sqlite3_stricmp(dest_name, "main") != 0 || sqlite3_stricmp(source_name, "main") != 0) {
        note(dest, SQLITE_ERROR, "unknown database: only main can be copied");
        return nullptr;
    }
    sqlite3_backup* b = new (std::nothrow) sqlite3_backup;
    if (!b) {
        note(dest, SQLITE_NOMEM, "out of memory");
        return nullptr;
    }
    b->dest = dest;
    b->source = source;
    ok(dest);
    return b;
}

int sqlite3_backup_step(sqlite3_backup* b, int)
{
    if (!b)
        return SQLITE_MISUSE;
    if (b->done)
        return SQLITE_DONE;
    std::scoped_lock lock(b->source->mtx, b->dest->mtx);
    b->rc = guarded(b->dest, [&] { copyDatabase(b->source->db, b->dest->db); });
    if (b->rc != SQLITE_OK)
        return b->rc;
    b->done = true;
    return SQLITE_DONE;
}

int sqlite3_backup_finish(sqlite3_backup* b)
{
    if (!b)
        return SQLITE_OK;
    const int rc = b->rc;
    delete b;
    return rc;
}

int sqlite3_backup_remaining(sqlite3_backup* b) { return b && !b->done ? 1 : 0; }
int sqlite3_backup_pagecount(sqlite3_backup* b) { return b ? 1 : 0; }

// ---------------------------------------------------------- the rest ----

int sqlite3_limit(sqlite3* db, int id, int value)
{
    static const int kMost[12] = {1000000000, 1000000000, 2000, 1000, 500, 250000000, 127, 10, 50000, 32766, 1000, 8};
    if (!db || id < 0 || id >= 12)
        return -1;
    Lock lock(db->mtx);
    const int before = db->limits[id];
    if (value >= 0)
        db->limits[id] = std::min(value, kMost[id]);
    return before;
}

int sqlite3_db_config(sqlite3* db, int op, ...)
{
    if (!db)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    va_list args;
    va_start(args, op);
    int rc = SQLITE_OK;
    if (op == SQLITE_DBCONFIG_MAINDBNAME) {
        (void)va_arg(args, const char*);
    } else if (op == SQLITE_DBCONFIG_LOOKASIDE) {
        (void)va_arg(args, void*);
        (void)va_arg(args, int);
        (void)va_arg(args, int);
    } else if (op >= SQLITE_DBCONFIG_ENABLE_FKEY && op <= SQLITE_DBCONFIG_REVERSE_SCANORDER) {
        const int want = va_arg(args, int);
        int* now = va_arg(args, int*);
        int value = op == SQLITE_DBCONFIG_ENABLE_TRIGGER || op == SQLITE_DBCONFIG_ENABLE_VIEW ? 1 : 0;
        if (op == SQLITE_DBCONFIG_ENABLE_FKEY) {
            rc = guarded(db, [&] {
                if (want >= 0)
                    db->db.exec(want ? "PRAGMA foreign_keys = ON" : "PRAGMA foreign_keys = OFF");
                value = db->db.exec("PRAGMA foreign_keys")[0][0].integer() != 0;
            });
        }
        if (now)
            *now = value;
    } else {
        rc = note(db, SQLITE_ERROR, "unknown operation");
    }
    va_end(args);
    return rc;
}

int sqlite3_table_column_metadata(sqlite3* db, const char* schema, const char* table, const char* column,
                                  char const** data_type, char const** collation, int* not_null, int* primary_key,
                                  int* autoincrement)
{
    if (!db || !table)
        return SQLITE_MISUSE;
    Lock lock(db->mtx);
    if (schema && sqlite3_stricmp(schema, "main") != 0)
        return note(db, SQLITE_ERROR, (std::string("no such table column: ") + schema + "." + table).c_str());
    return guarded(db, [&] {
        const std::string missing = std::string("no such table column: ") + table + "." + (column ? column : "");
        if (db->db.exec("SELECT count(*) FROM sqlite_schema WHERE type = 'table' AND name = ?1 COLLATE NOCASE",
                        sql::Params{sql::Value(table)})[0][0].integer() == 0)
            throw sql::Error(sql::ErrorCode::Runtime, missing);
        const sql::TableInfo info = db->db.table(table);
        db->metaType = "INTEGER";
        db->metaCollation = "BINARY";
        bool notNull = false, key = false, autoinc = false;
        if (column) {
            const sql::ColumnInfo* found = nullptr;
            for (const sql::ColumnInfo& c : info.columns)
                if (sqlite3_stricmp(c.name.c_str(), column) == 0)
                    found = &c;
            const bool rowid = !found && !info.withoutRowid &&
                               (!sqlite3_stricmp(column, "rowid") || !sqlite3_stricmp(column, "oid") || !sqlite3_stricmp(column, "_rowid_"));
            if (!found && !rowid)
                throw sql::Error(sql::ErrorCode::Runtime, missing);
            if (found) {
                db->metaType = found->declaredType;
                db->metaCollation = found->collation;
                notNull = found->notNull;
                key = found->primaryKey;
                autoinc = key && lowered(info.sql).find("autoincrement") != std::string::npos;
            } else {
                key = true;
            }
        }
        if (data_type)
            *data_type = column ? db->metaType.c_str() : nullptr;
        if (collation)
            *collation = column ? db->metaCollation.c_str() : nullptr;
        if (not_null)
            *not_null = notNull;
        if (primary_key)
            *primary_key = key;
        if (autoincrement)
            *autoincrement = autoinc;
    });
}

int sqlite3_txn_state(sqlite3* db, const char* schema)
{
    if (!db || (schema && sqlite3_stricmp(schema, "main") != 0 && sqlite3_stricmp(schema, "temp") != 0))
        return -1;
    Lock lock(db->mtx);
    try {
        return db->db.inTransaction() ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE;
    } catch (...) {
        return SQLITE_TXN_NONE;
    }
}
int sqlite3_error_offset(sqlite3*) { return -1; }
int sqlite3_system_errno(sqlite3*) { return 0; }
int sqlite3_strnicmp(const char* a, const char* b, int n)
{
    if (!a || !b)
        return a ? 1 : b ? -1 : 0;
    for (int i = 0; i < n; ++i) {
        const int x = std::tolower(static_cast<unsigned char>(a[i])), y = std::tolower(static_cast<unsigned char>(b[i]));
        if (x != y || !x)
            return x - y;
    }
    return 0;
}
int sqlite3_stricmp(const char* a, const char* b) { return sqlite3_strnicmp(a, b, std::numeric_limits<int>::max()); }
void sqlite3_randomness(int bytes, void* out)
{
    if (bytes <= 0 || !out)
        return;
    static std::mutex mtx;
    static std::mt19937_64 engine{std::random_device{}()};
    std::lock_guard<std::mutex> lock(mtx);
    unsigned char* at = static_cast<unsigned char*>(out);
    for (int i = 0; i < bytes; ++i)
        at[i] = static_cast<unsigned char>(engine());
}
int sqlite3_release_memory(int)
{
    mem::SizeClassPool::global().trim(true);
    sys::trimHeap();
    return 0;
}
int sqlite3_db_release_memory(sqlite3* db)
{
    if (!db)
        return SQLITE_OK;
    Lock lock(db->mtx);
    for (sqlite3_stmt* s : db->stmts) {
        if (s->state != sqlite3_stmt::Running) {
            std::vector<sql::Value>().swap(s->rows.cells);
            s->rows.heapBytes = 0;
            for (sqlite3_value& v : s->cols) {
                std::string().swap(v.text);
                std::u16string().swap(v.text16);
                v.made = false;
                v.made16 = false;
            }
            s->names16.clear();
            s->names16Made.clear();
            s->declTypes16.clear();
            s->declTypes16Made.clear();
        }
    }
    db->db.releaseMemory();
    return SQLITE_OK;
}
sqlite3_int64 sqlite3_memory_used(void) { return 0; }
sqlite3_int64 sqlite3_memory_highwater(int) { return 0; }
sqlite3_int64 sqlite3_soft_heap_limit64(sqlite3_int64) { return 0; }

}  // extern "C"

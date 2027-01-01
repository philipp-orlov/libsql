// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "sqlite_file.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string_view>
#include <variant>

#include "internal/catalog.hpp"
#include "internal/parser.hpp"
#include "internal/schema.hpp"
#include "internal/util.hpp"

namespace sqlitefile {

namespace {

using namespace sql;
using internal::Collation;
using internal::Table;

constexpr char kMagic[16] = "SQLite format 3";

// ------------------------------------------------------------- bytes ----

std::uint32_t be16(const std::uint8_t* p)
{
    return std::uint32_t(p[0]) << 8 | p[1];
}

std::uint32_t be32(const std::uint8_t* p)
{
    return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3];
}

void put16(std::uint8_t* p, std::uint32_t v)
{
    p[0] = std::uint8_t(v >> 8);
    p[1] = std::uint8_t(v);
}

void put32(std::uint8_t* p, std::uint32_t v)
{
    put16(p, v >> 16);
    put16(p + 2, v);
}

void putVarint(std::string& out, std::uint64_t v)
{
    char b[9];
    if (v >> 56) {
        // Nine bytes: the last one holds eight bits.
        b[8] = char(v);
        v >>= 8;
        for (int i = 7; i >= 0; --i) {
            b[i] = char((v & 0x7f) | 0x80);
            v >>= 7;
        }
        out.append(b, 9);
        return;
    }
    int n = 0;
    do {
        b[n++] = char(v & 0x7f);
        v >>= 7;
    } while (v);
    while (n-- > 0)
        out += char(b[n] | (n ? 0x80 : 0));
}

/// Reads a varint at p. Returns the bytes it takes; fails when it does not end before end.
std::size_t getVarint(const std::uint8_t* p, const std::uint8_t* end, std::uint64_t& v)
{
    v = 0;
    for (std::size_t i = 0; i < 9 && p + i < end; ++i) {
        if (i == 8) {
            v = v << 8 | p[i];
            return 9;
        }
        v = v << 7 | (p[i] & 0x7f);
        if (!(p[i] & 0x80))
            return i + 1;
    }
    throw FileError("a number runs past the end of its page or record");
}

std::string quoteName(const std::string& name)
{
    std::string out = "\"";
    for (const char c : name) {
        if (c == '"')
            out += '"';
        out += c;
    }
    return out + "\"";
}

/// A name that reads the rowid of t: one that no column of t has. Empty when
/// the columns take all three.
std::string rowidName(const Table& t)
{
    for (const char* name : {"rowid", "_rowid_", "oid"}) {
        bool taken = false;
        for (const internal::Column& c : t.columns)
            taken = taken || internal::equalsNoCase(c.name, name);
        if (!taken)
            return name;
    }
    return {};
}

std::string utf8(const std::uint8_t* p, std::size_t size, bool bigEndian)
{
    auto unit = [&](std::size_t i) {
        return bigEndian ? be16(p + i) : std::uint32_t(p[i + 1]) << 8 | p[i];
    };
    std::string out;
    for (std::size_t i = 0; i + 1 < size; i += 2) {
        std::uint32_t c = unit(i);
        if (c >= 0xd800 && c < 0xdc00 && i + 3 < size) {
            const std::uint32_t low = unit(i + 2);
            if (low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                i += 2;
            }
        }
        if (c >= 0xd800 && c < 0xe000)
            c = 0xfffd;  // a surrogate without its pair
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xc0 | c >> 6);
            out += char(0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out += char(0xe0 | c >> 12);
            out += char(0x80 | (c >> 6 & 0x3f));
            out += char(0x80 | (c & 0x3f));
        } else {
            out += char(0xf0 | c >> 18);
            out += char(0x80 | (c >> 12 & 0x3f));
            out += char(0x80 | (c >> 6 & 0x3f));
            out += char(0x80 | (c & 0x3f));
        }
    }
    return out;
}

/// The bytes of a payload of size bytes that a cell keeps on its own page.
/// The rest goes to overflow pages. usable is the page size less the reserved bytes.
std::size_t localSize(std::uint64_t size, bool index, std::uint32_t usable)
{
    const std::uint32_t most = index ? (usable - 12) * 64 / 255 - 23 : usable - 35;
    if (size <= most)
        return std::size_t(size);
    const std::uint32_t least = (usable - 12) * 32 / 255 - 23;
    const std::uint32_t k = least + std::uint32_t((size - least) % (usable - 4));
    return k <= most ? k : least;
}

}  // namespace

// ------------------------------------------------------------ reader ----

void Reader::damaged(const std::string& what) const
{
    throw FileError(path_ + " is damaged: " + what);
}

Reader::Reader(const std::string& path) : path_(path), in_(path, std::ios::binary)
{
    namespace fs = std::filesystem;
    if (!in_)
        throw FileError("cannot open " + path);
    std::uint8_t h[100];
    in_.read(reinterpret_cast<char*>(h), sizeof h);
    if (in_.gcount() != sizeof h || std::memcmp(h, kMagic, sizeof kMagic) != 0)
        throw FileError(path + " is not a SQLite 3 database");
    if (h[18] > 2 || h[19] > 2)
        throw FileError(path + " has file format version " +
                        std::to_string(std::max(h[18], h[19])) +
                        "; this tool reads versions 1 and 2 (SQLite 3.x)");
    pageSize_ = be16(h + 16) == 1 ? 65536 : be16(h + 16);
    if (pageSize_ < 512 || (pageSize_ & (pageSize_ - 1)) != 0)
        damaged("the page size is " + std::to_string(pageSize_));
    usable_ = pageSize_ - h[20];
    if (usable_ < 480)
        damaged("a page has " + std::to_string(usable_) + " usable bytes");
    if (be32(h + 44) > 4)
        throw FileError(path + " has schema format " + std::to_string(be32(h + 44)) +
                        "; this tool reads formats 1 to 4");
    encoding_ = be32(h + 56) == 0 ? 1 : int(be32(h + 56));
    if (encoding_ < 1 || encoding_ > 3)
        damaged("the text encoding is " + std::to_string(encoding_));
    userVersion_ = std::int32_t(be32(h + 60));
    applicationId_ = std::int32_t(be32(h + 68));

    std::error_code ec;
    const std::uintmax_t wal = fs::file_size(path + "-wal", ec);
    if (!ec && wal > 32)
        throw FileError(path + " has changes in a write-ahead log (" + path +
                        "-wal). Checkpoint or close the database with SQLite first.");
    std::ifstream journal(path + "-journal", std::ios::binary);
    if (journal && journal.get() > 0)
        throw FileError(
            path + " has a rollback journal (" + path +
            "-journal): a transaction is open or was interrupted. Close the database, or open it "
            "with SQLite, first.");

    const std::uintmax_t bytes = fs::file_size(path, ec);
    if (ec)
        throw FileError("cannot read " + path);
    pages_ = std::uint32_t(std::min<std::uintmax_t>(bytes / pageSize_, 0xfffffffeu));
    // The page count of the header is valid when SQLite 3.7.0 or later wrote the file last.
    if (pages_ == 0 || (be32(h + 24) == be32(h + 92) && be32(h + 28) > pages_))
        damaged("the file is truncated");
    seen_.assign(std::size_t(pages_) + 1, false);

    readTable(1, [&](std::int64_t, std::vector<Value>& r) {
        if (r.size() < 5 || r[0].type() != Type::Text || r[1].type() != Type::Text ||
            r[2].type() != Type::Text || r[3].type() != Type::Integer || r[3].integer() < 0 ||
            r[3].integer() > 0xffffffffll || (r[4].type() != Type::Text && !r[4].isNull()))
            damaged("sqlite_schema has a row that is not a schema row");
        SchemaRow row;
        row.type = r[0].text();
        row.name = r[1].text();
        row.table = r[2].text();
        row.rootPage = std::uint32_t(r[3].integer());
        if (!r[4].isNull())
            row.sql = r[4].text();
        schema_.push_back(std::move(row));
    });
}

void Reader::readPage(std::uint32_t number, std::vector<std::uint8_t>& page)
{
    if (number == 0 || number > pages_)
        damaged("page " + std::to_string(number) + " is not in the file");
    if (seen_[number])
        damaged("page " + std::to_string(number) + " is used twice");
    seen_[number] = true;
    page.resize(pageSize_);
    in_.clear();
    in_.seekg(std::streamoff(number - 1) * std::streamoff(pageSize_));
    in_.read(reinterpret_cast<char*>(page.data()), pageSize_);
    if (std::size_t(in_.gcount()) != pageSize_)
        throw FileError("cannot read " + path_);
}

void Reader::walk(std::uint32_t number, bool index, int depth, const RowFn& fn)
{
    // SQLite itself allows 20 levels.
    if (depth > 20)
        damaged("a b-tree is deeper than 20 pages");
    if (pageStack_.size() <= std::size_t(depth))
        pageStack_.resize(std::size_t(depth) + 1);
    std::vector<std::uint8_t>& page = pageStack_[std::size_t(depth)];
    readPage(number, page);
    const std::size_t header = number == 1 ? 100 : 0;
    const std::uint8_t type = page[header];
    const bool leaf = type == (index ? 0x0a : 0x0d);
    if (!leaf && type != (index ? 0x02 : 0x05))
        damaged("page " + std::to_string(number) + " has type " + std::to_string(type));
    const std::size_t cells = be16(&page[header + 3]);
    const std::size_t pointers = header + (leaf ? 8 : 12);
    if (pointers + 2 * cells > usable_)
        damaged("page " + std::to_string(number) + " has too many cells");
    const std::uint8_t* end = page.data() + usable_;
    try {
        for (std::size_t i = 0; i < cells; ++i) {
            const std::size_t at = be16(&page[pointers + 2 * i]);
            if (at < pointers + 2 * cells || at + 4 > usable_)
                damaged("a cell is outside its page");
            const std::uint8_t* p = page.data() + at;
            if (!leaf) {
                walk(be32(p), index, depth + 1, fn);
                p += 4;
                if (!index)
                    continue;  // the rest of the cell is the key that divides the children
            }
            std::uint64_t size = 0, rowid = 0;
            p += getVarint(p, end, size);
            if (!index)
                p += getVarint(p, end, rowid);
            readPayload(p, end, size, index);
            decode();
            fn(std::int64_t(rowid), record_);
        }
    } catch (const FileError& e) {
        if (std::string_view(e.what()).rfind(path_, 0) == 0)
            throw;
        damaged("page " + std::to_string(number) + ": " + e.what());
    }
    if (!leaf)
        walk(be32(&page[header + 8]), index, depth + 1, fn);
}

/// Collects into payload_ the size bytes of the payload that starts at p: the
/// part on the page, then the overflow chain.
void Reader::readPayload(const std::uint8_t* p, const std::uint8_t* end, std::uint64_t size,
                         bool index)
{
    if (size > std::uint64_t(pages_) * usable_)
        damaged("a record is larger than the file");
    const std::size_t local = localSize(size, index, usable_);
    if (std::size_t(end - p) < local + (local < size ? 4 : 0))
        damaged("a cell is outside its page");
    payload_.assign(reinterpret_cast<const char*>(p), local);
    if (local == size)
        return;
    std::uint32_t next = be32(p + local);
    while (payload_.size() < size) {
        readPage(next, overflowPage_);
        next = be32(overflowPage_.data());
        payload_.append(reinterpret_cast<const char*>(overflowPage_.data()) + 4,
                        std::size_t(std::min<std::uint64_t>(size - payload_.size(), usable_ - 4)));
    }
}

/// Decodes the record in payload_ into record_.
void Reader::decode()
{
    const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(payload_.data());
    const std::uint8_t* end = p + payload_.size();
    std::uint64_t headerSize = 0;
    const std::size_t n = getVarint(p, end, headerSize);
    if (headerSize < n || headerSize > payload_.size())
        damaged("a record header is larger than its record");
    const std::uint8_t* body = p + headerSize;
    const std::uint8_t* types = p + n;
    const std::uint8_t* const typesEnd = body;
    record_.clear();
    while (types < typesEnd) {
        std::uint64_t type = 0;
        types += getVarint(types, typesEnd, type);
        static const std::uint8_t kIntegerBytes[] = {0, 1, 2, 3, 4, 6, 8, 8, 0, 0};
        const std::uint64_t size = type < 10 ? kIntegerBytes[type] : (type - 12) / 2;
        if (type == 10 || type == 11)
            damaged("a record has the reserved type " + std::to_string(type));
        if (std::uint64_t(end - body) < size)
            damaged("a field is outside its record");
        if (type == 0) {
            record_.emplace_back();
        } else if (type == 8 || type == 9) {
            record_.emplace_back(std::int64_t(type - 8));
        } else if (type <= 7) {
            // Big-endian; an integer has its sign in the first byte.
            std::uint64_t u = type != 7 && (body[0] & 0x80) ? ~std::uint64_t(0) : 0;
            for (std::size_t i = 0; i < size; ++i)
                u = u << 8 | body[i];
            if (type == 7) {
                double d;
                std::memcpy(&d, &u, sizeof d);
                record_.emplace_back(d);
            } else {
                record_.emplace_back(std::int64_t(u));
            }
        } else if (type & 1) {
            if (encoding_ == 1)
                record_.push_back(Value::textRef(
                    std::string_view(reinterpret_cast<const char*>(body), std::size_t(size))));
            else
                record_.emplace_back(utf8(body, std::size_t(size), encoding_ == 3));
        } else {
            record_.push_back(Value::blobRef(body, std::size_t(size)));
        }
        body += size;
    }
}

// ------------------------------------------------------------ import ----

namespace {

bool startsWithNoCase(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() &&
           internal::equalsNoCase(text.substr(0, prefix.size()), prefix);
}

/// The schema as db holds it now.
std::shared_ptr<const internal::Schema> schemaOf(Database& db)
{
    Transaction read = db.beginRead();
    return internal::loadSchema(read.txn());
}

/// Runs the SQL of a schema row. The text comes from the file, so it runs only when it is
/// one CREATE statement of the type the row has.
void create(Database& db, const SchemaRow& row)
{
    const internal::ParsedBatch batch = internal::parse(row.sql);
    bool expected = batch.statements.size() == 1;
    if (expected) {
        const internal::StatementBody& body = batch.statements[0].body;
        if (row.type == "table")
            expected = std::holds_alternative<internal::CreateTableStmt>(body) &&
                       !std::get<internal::CreateTableStmt>(body).asSelect;
        else if (row.type == "index")
            expected = std::holds_alternative<internal::CreateIndexStmt>(body);
        else if (row.type == "view")
            expected = std::holds_alternative<internal::CreateViewStmt>(body);
        else
            expected = std::holds_alternative<internal::CreateTriggerStmt>(body);
    }
    if (!expected)
        throw FileError("its SQL in sqlite_schema is not one CREATE statement of its type");
    db.exec(row.sql);
}

/// Loads the rows of the b-tree at root into t, which libsql made from the same CREATE TABLE.
void loadRows(Database& db, Reader& file, std::uint32_t root, const Table& t)
{
    // The columns of a record in the order SQLite stores them: a WITHOUT ROWID table has
    // its key first, and a VIRTUAL column is not stored.
    std::vector<int> stored;
    if (t.withoutRowid) {
        for (const int c : t.primaryKey) {
            if (std::find(stored.begin(), stored.end(), c) == stored.end())
                stored.push_back(c);
        }
    }
    for (int c = 0; c < int(t.columns.size()); ++c) {
        if (t.columns[std::size_t(c)].generated != 1 &&
            std::find(stored.begin(), stored.end(), c) == stored.end())
            stored.push_back(c);
    }
    // SQLite stores NULL in an INTEGER PRIMARY KEY column: the rowid is its value.
    const std::string rowid = t.withoutRowid ? std::string()
                              : t.rowidAlias >= 0
                                  ? quoteName(t.columns[std::size_t(t.rowidAlias)].name)
                                  : rowidName(t);
    auto insertable = [&](std::size_t field) {
        return t.columns[std::size_t(stored[field])].generated == 0 &&
               stored[field] != t.rowidAlias;
    };
    // A record written before ALTER TABLE ADD COLUMN is short. Its INSERT leaves the
    // missing columns out, so that they take their defaults.
    auto insertSql = [&](std::size_t fields) {
        std::string columns = rowid, values = rowid.empty() ? "" : "?";
        for (std::size_t i = 0; i < fields; ++i) {
            if (!insertable(i))
                continue;
            columns +=
                (columns.empty() ? "" : ",") + quoteName(t.columns[std::size_t(stored[i])].name);
            values += values.empty() ? "?" : ",?";
        }
        if (columns.empty())
            return "INSERT INTO " + quoteName(t.name) + " DEFAULT VALUES";
        return "INSERT INTO " + quoteName(t.name) + "(" + columns + ") VALUES(" + values + ")";
    };

    // One transaction takes 10000 rows or 32 MiB of text and blobs: libsql limits the pages a transaction changes.
    constexpr std::size_t kBatchRows = 10000, kBatchBytes = 32u << 20;
    std::map<std::size_t, Statement> inserts;  // by the number of fields in the record
    Transaction txn = db.begin();
    std::size_t rows = 0, bytes = 0;
    const RowFn add = [&](std::int64_t id, std::vector<Value>& record) {
        const std::size_t fields = std::min(record.size(), stored.size());
        auto it = inserts.find(fields);
        if (it == inserts.end())
            it = inserts.emplace(fields, db.prepare(insertSql(fields))).first;
        Statement& insert = it->second;
        std::size_t parameter = 0;
        if (!rowid.empty())
            insert.bind(++parameter, Value(id));
        for (std::size_t i = 0; i < fields; ++i) {
            if (!insertable(i))
                continue;
            if (record[i].type() == Type::Text)
                bytes += record[i].text().size();
            else if (record[i].type() == Type::Blob)
                bytes += record[i].blob().size();
            insert.bind(++parameter, std::move(record[i]));
        }
        insert.exec(txn);
        if (++rows >= kBatchRows || bytes >= kBatchBytes) {
            txn.commit();
            txn = db.begin();
            rows = bytes = 0;
        }
    };
    if (t.withoutRowid)
        file.readIndex(root, add);
    else
        file.readTable(root, add);
    txn.commit();
}

/// Sets the AUTOINCREMENT counters from the rows of sqlite_sequence. libsql does not let SQL write them.
void loadSequences(Database& db, Reader& file, std::uint32_t root)
{
    Transaction txn = db.begin();
    internal::SchemaCache cache;
    internal::Catalog catalog(txn.txn(), cache);
    file.readTable(root, [&](std::int64_t, std::vector<Value>& r) {
        if (r.size() < 2 || r[0].type() != Type::Text || r[1].type() != Type::Integer)
            return;
        const Table* t = catalog.findTable(r[0].text());
        if (t && t->autoincrement && r[1].integer() > catalog.sequence(*t))
            catalog.setSequence(*t, r[1].integer());
    });
    catalog.flush();
    catalog.close();
    txn.commit();
}

}  // namespace

void importFile(Database& db, const std::string& path, const Warn& warn)
{
    Reader file(path);

    // Tables that are not loaded: virtual tables have no module in libsql, and their
    // shadow tables (named <virtual table>_<suffix>) mean nothing without them.
    std::vector<std::string> virtualTables, skipped;
    for (const SchemaRow& row : file.schema()) {
        if (row.type == "table" && row.rootPage == 0)
            virtualTables.push_back(row.name);
    }
    auto isSkipped = [&](const std::string& table) {
        for (const std::string& name : skipped) {
            if (internal::equalsNoCase(name, table))
                return true;
        }
        return false;
    };

    struct ForeignKeysOff
    {
        Database& db;
        bool on;
        explicit ForeignKeysOff(Database& d)
            : db(d), on(d.exec("PRAGMA foreign_keys")[0][0].integer() != 0)
        {
            db.exec("PRAGMA foreign_keys = OFF");
        }
        ~ForeignKeysOff()
        {
            try {
                if (on)
                    db.exec("PRAGMA foreign_keys = ON");
            } catch (...) {}
        }
    } foreignKeysOff(db);  // rows arrive in the order of the file, a child before its parent

    std::vector<const SchemaRow*> tables;
    const SchemaRow* sequences = nullptr;
    for (const SchemaRow& row : file.schema()) {
        if (row.type != "table")
            continue;
        if (startsWithNoCase(row.name, "sqlite_")) {
            // sqlite_stat1 and the like are left out: ANALYZE makes them again.
            if (internal::equalsNoCase(row.name, "sqlite_sequence"))
                sequences = &row;
            continue;
        }
        if (row.rootPage == 0) {
            warn("skipped the virtual table " + row.name);
            skipped.push_back(row.name);
            continue;
        }
        bool shadow = false;
        for (const std::string& v : virtualTables)
            shadow = shadow || startsWithNoCase(row.name, v + "_");
        if (shadow) {
            warn("skipped " + row.name + ", a shadow table of a virtual table");
            skipped.push_back(row.name);
            continue;
        }
        try {
            create(db, row);
        } catch (const std::exception& e) {
            throw FileError("cannot create the table " + row.name + ": " + e.what());
        }
        tables.push_back(&row);
    }

    const std::shared_ptr<const internal::Schema> schema = schemaOf(db);
    for (const SchemaRow* row : tables) {
        const Table* t = schema->findTable(row->name);
        if (!t)
            throw FileError("the table " + row->name + " is missing after its CREATE TABLE");
        try {
            loadRows(db, file, row->rootPage, *t);
        } catch (const FileError&) {
            throw;
        } catch (const std::exception& e) {
            throw FileError("cannot load the rows of the table " + row->name + ": " + e.what());
        }
    }
    if (sequences)
        loadSequences(db, file, sequences->rootPage);

    // Indexes after the rows, so each is built once; triggers last, so none fires during the load.
    for (const char* type : {"index", "view", "trigger"}) {
        for (const SchemaRow& row : file.schema()) {
            if (row.type != type || row.sql.empty())
                continue;
            if (isSkipped(row.table)) {
                warn("skipped the " + row.type + " " + row.name + " on the skipped table " +
                     row.table);
                continue;
            }
            // The rows are in. What libsql refuses now (an index key above its size limit, say) is left out.
            try {
                create(db, row);
            } catch (const std::exception& e) {
                warn("skipped the " + row.type + " " + row.name + ": " + e.what());
            }
        }
    }
    if (file.userVersion() != 0)
        db.exec("PRAGMA user_version = " + std::to_string(file.userVersion()));
    if (file.applicationId() != 0)
        db.exec("PRAGMA application_id = " + std::to_string(file.applicationId()));
}

// ------------------------------------------------------------ export ----

namespace {

constexpr std::uint32_t kPageSize = 4096;
/// SQLite keeps its file locks in the page at 1 GiB and stores nothing there.
constexpr std::uint32_t kLockPage = 0x40000000 / kPageSize + 1;

/// The pages of the file being written.
class Pages
{
public:
    explicit Pages(const std::string& path)
        : path_(path), out_(path, std::ios::binary | std::ios::trunc)
    {
        if (!out_)
            throw FileError("cannot write " + path);
    }

    /// The number of a new page. Page 1 is never given out: it holds sqlite_schema.
    std::uint32_t allocate()
    {
        if (++last_ == kLockPage)
            ++last_;
        if (last_ >= 0xfffffffeu)
            throw FileError("the database needs more pages than a SQLite file can have");
        return last_;
    }

    void write(std::uint32_t number, const std::uint8_t* page)
    {
        out_.seekp(std::streamoff(number - 1) * std::streamoff(kPageSize));
        out_.write(reinterpret_cast<const char*>(page), kPageSize);
    }

    /// Writes the file header into page 1, which must be written already, and closes the file.
    void finish(std::int64_t userVersion, std::int64_t applicationId)
    {
        std::uint8_t h[100] = {};
        std::memcpy(h, kMagic, sizeof kMagic);
        put16(h + 16, kPageSize);
        h[18] = h[19] = 1;  // rollback journal, not WAL
        h[21] = 64;         // the payload fractions: fixed values
        h[22] = h[23] = 32;
        put32(h + 24, 1);      // file change counter
        put32(h + 28, last_);  // pages in the file
        put32(h + 40, 1);      // schema cookie
        put32(h + 44, 4);      // schema format
        put32(h + 56, 1);      // UTF-8
        put32(h + 60, std::uint32_t(userVersion));
        put32(h + 68, std::uint32_t(applicationId));
        put32(h + 92, 1);        // the change counter for which the page count is valid
        put32(h + 96, 3045001);  // the SQLite version whose format this is
        out_.seekp(0);
        out_.write(reinterpret_cast<const char*>(h), sizeof h);
        out_.close();
        if (!out_)
            throw FileError("cannot write " + path_);
    }

private:
    std::string path_;
    std::ofstream out_;
    std::uint32_t last_ = 1;
};

/// Builds one b-tree bottom-up from entries that arrive in key order. A level
/// holds the page that is being filled at that height; a full page is written
/// and its number goes to the level above.
class Tree
{
public:
    /// index: an index b-tree (records are keys) or a table b-tree (rowid keys).
    /// schema: the tree of sqlite_schema, whose root is page 1.
    Tree(Pages& pages, bool index, bool schema = false)
        : pages_(pages), index_(index), schema_(schema), levels_(1)
    {}

    void add(std::int64_t rowid, const std::string& record)
    {
        std::string cell;
        putVarint(cell, record.size());
        if (!index_)
            putVarint(cell, std::uint64_t(rowid));
        const std::size_t local = localSize(record.size(), index_, kPageSize);
        cell.append(record, 0, local);
        if (local < record.size())
            cell.append(overflow(record, local));
        if (cell.size() < 4)
            cell.resize(4);  // SQLite gives a cell 4 bytes at least

        if (levels_[0].bytes + cell.size() + 2 > kPageSize - 8) {
            // The page is full. In an index b-tree the entry between two leaves lives in
            // their parent: the last cell of the page goes up. In a table b-tree the parent
            // gets the largest rowid of the page.
            std::string divider;
            if (index_) {
                divider = std::move(levels_[0].cells.back());
                levels_[0].cells.pop_back();
            } else {
                putVarint(divider, std::uint64_t(lastRowid_));
            }
            const std::uint32_t number = pages_.allocate();
            writePage(number, 0, 0);
            addChild(1, number, std::move(divider));
        }
        levels_[0].bytes += cell.size() + 2;
        levels_[0].cells.push_back(std::move(cell));
        lastRowid_ = rowid;
    }

    /// Writes the pages that are still open. Returns the root page.
    std::uint32_t finish()
    {
        std::uint32_t child = 0;
        for (std::size_t level = 0; level < levels_.size(); ++level) {
            // Page 1 has 100 bytes less: the file header.
            const bool first =
                schema_ && level + 1 == levels_.size() && levels_[level].bytes + 112 <= kPageSize;
            const std::uint32_t number = first ? 1 : pages_.allocate();
            writePage(number, level, child);
            child = number;
        }
        if (schema_ && child != 1) {
            // The root does not fit in page 1. SQLite then keeps a root with no cell and one child there.
            levels_.emplace_back();
            writePage(1, levels_.size() - 1, child);
            child = 1;
        }
        return child;
    }

private:
    /// An open page. A leaf has cells. An interior page has, for each cell, the child to
    /// its left; the child that arrives last becomes the right-most pointer.
    struct Level
    {
        std::vector<std::string> cells;
        std::vector<std::uint32_t> children;
        std::size_t bytes = 0;  ///< the cells with their pointers
    };

    /// Writes the bytes of record from local on to a chain of overflow pages. Returns the 4-byte number of the first.
    std::string overflow(const std::string& record, std::size_t local)
    {
        const std::size_t perPage = kPageSize - 4;
        std::uint32_t number = pages_.allocate();
        std::string first(4, '\0');
        put32(reinterpret_cast<std::uint8_t*>(&first[0]), number);
        for (std::size_t at = local; at < record.size(); at += perPage) {
            std::uint8_t page[kPageSize] = {};
            const std::size_t n = std::min(perPage, record.size() - at);
            const std::uint32_t next = at + n < record.size() ? pages_.allocate() : 0;
            put32(page, next);
            std::memcpy(page + 4, record.data() + at, n);
            pages_.write(number, page);
            number = next;
        }
        return first;
    }

    /// Adds, at an interior level, a finished child and the cell that divides it from the next child.
    void addChild(std::size_t level, std::uint32_t child, std::string cell)
    {
        if (levels_.size() <= level)
            levels_.emplace_back();
        if (levels_[level].bytes + cell.size() + 6 > kPageSize - 12) {
            // Full: the last child becomes the right-most pointer and its cell goes up. The
            // page keeps a cell (a page takes three or more) and the new one starts the next page.
            std::string divider = std::move(levels_[level].cells.back());
            const std::uint32_t right = levels_[level].children.back();
            levels_[level].cells.pop_back();
            levels_[level].children.pop_back();
            const std::uint32_t number = pages_.allocate();
            writePage(number, level, right);
            addChild(level + 1, number, std::move(divider));
        }
        levels_[level].bytes += cell.size() + 6;
        levels_[level].cells.push_back(std::move(cell));
        levels_[level].children.push_back(child);
    }

    /// Writes the open page of a level as page number and empties the level.
    void writePage(std::uint32_t number, std::size_t level, std::uint32_t right)
    {
        Level& open = levels_[level];
        const bool leaf = level == 0;
        std::uint8_t page[kPageSize] = {};
        const std::size_t header = number == 1 ? 100 : 0;
        std::size_t pointer = header + (leaf ? 8 : 12);
        std::size_t content = kPageSize;
        for (std::size_t i = 0; i < open.cells.size(); ++i) {
            content -= open.cells[i].size();
            std::memcpy(page + content, open.cells[i].data(), open.cells[i].size());
            if (!leaf) {
                content -= 4;
                put32(page + content, open.children[i]);
            }
            put16(page + pointer, std::uint32_t(content));
            pointer += 2;
        }
        page[header] = std::uint8_t((index_ ? 0x02 : 0x05) | (leaf ? 0x08 : 0));
        put16(page + header + 3, std::uint32_t(open.cells.size()));
        put16(page + header + 5, std::uint32_t(content));
        if (!leaf)
            put32(page + header + 8, right);
        pages_.write(number, page);
        open = Level();
    }

    Pages& pages_;
    bool index_;
    bool schema_;
    std::vector<Level> levels_;
    std::int64_t lastRowid_ = 0;
};

/// One field of a record that the export writes.
struct Field
{
    std::string sql;  ///< the expression that reads it
    int column = -1;  ///< the table column, or -1
    Collation collation = Collation::Binary;
    bool desc = false;
    bool real = false;  ///< REAL affinity: SQLite stores a whole number as an integer
};

/// An index to write: its name and the fields of its key.
struct IndexPlan
{
    std::string name;
    std::string sql;  ///< CREATE INDEX; empty for an automatic index
    std::vector<Field> key;
    std::string where;        ///< the condition of a partial index
    bool primaryKey = false;  ///< the index of the PRIMARY KEY
    bool computed = false;    ///< has an expression or a condition
};

/// SQLite's order of two values in an index: NULL, numbers, text, blobs.
int indexOrder(const Value& a, const Value& b, Collation collation)
{
    auto rank = [](const Value& v) {
        switch (v.type()) {
            case Type::Null: return 0;
            case Type::Integer:
            case Type::Real: return 1;
            case Type::Blob: return 3;
            default: return 2;
        }
    };
    if (rank(a) != rank(b))
        return rank(a) < rank(b) ? -1 : 1;
    auto sign = [](auto x, auto y) { return x < y ? -1 : x > y ? 1 : 0; };
    switch (a.type()) {
        case Type::Null: return 0;
        case Type::Integer:
        case Type::Real: {
            if (a.type() == b.type())
                return a.type() == Type::Integer ? sign(a.integer(), b.integer())
                                                 : sign(a.real(), b.real());
            // An integer against a real, without the loss of a conversion to double.
            const std::int64_t i = a.type() == Type::Integer ? a.integer() : b.integer();
            const double r = a.type() == Type::Integer ? b.real() : a.real();
            int order;
            if (r < -9223372036854775808.0)
                order = 1;
            else if (r >= 9223372036854775808.0)
                order = -1;
            else if (i != std::int64_t(r))
                order = sign(i, std::int64_t(r));
            else
                order = sign(double(i), r);
            return a.type() == Type::Integer ? order : -order;
        }
        case Type::Blob: {
            const BlobView x = a.blob(), y = b.blob();
            const int c = std::memcmp(x.data(), y.data(), std::min(x.size(), y.size()));
            return c ? c : sign(x.size(), y.size());
        }
        default: {
            std::string_view x = a.text(), y = b.text();
            if (collation == Collation::RTrim) {
                while (!x.empty() && x.back() == ' ')
                    x.remove_suffix(1);
                while (!y.empty() && y.back() == ' ')
                    y.remove_suffix(1);
            }
            if (collation == Collation::NoCase) {
                auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; };
                for (std::size_t i = 0; i < x.size() && i < y.size(); ++i) {
                    if (lower(x[i]) != lower(y[i]))
                        return sign(static_cast<unsigned char>(lower(x[i])),
                                    static_cast<unsigned char>(lower(y[i])));
                }
                return sign(x.size(), y.size());
            }
            const int c = std::memcmp(x.data(), y.data(), std::min(x.size(), y.size()));
            return c ? c : sign(x.size(), y.size());
        }
    }
}

/// Appends the record of the values, encoded as SQLite encodes it.
void encodeRecord(std::string& out, const std::vector<Value>& values,
                  const std::vector<Field>& fields)
{
    std::string types, body;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const Value& v = values[i];
        std::int64_t integer = 0;
        bool isInteger = v.type() == Type::Integer;
        if (isInteger) {
            integer = v.integer();
        } else if (v.type() == Type::Real && fields[i].real && v.real() >= -140737488355328.0 &&
                   v.real() <= 140737488355327.0 && v.real() == double(std::int64_t(v.real()))) {
            // A whole number that takes less than the 8 bytes of a real.
            integer = std::int64_t(v.real());
            isInteger = true;
        }
        if (isInteger) {
            const std::uint64_t magnitude =
                integer < 0 ? ~std::uint64_t(integer) : std::uint64_t(integer);
            const int bytes = magnitude <= 127               ? 1
                              : magnitude <= 32767           ? 2
                              : magnitude <= 8388607         ? 3
                              : magnitude <= 2147483647      ? 4
                              : magnitude <= 140737488355327 ? 6
                                                             : 8;
            if (integer == 0 || integer == 1) {
                types += char(8 + integer);  // the types of the constants 0 and 1
                continue;
            }
            types += char(bytes <= 4 ? bytes : bytes == 6 ? 5 : 6);
            for (int shift = 8 * (bytes - 1); shift >= 0; shift -= 8)
                body += char(std::uint64_t(integer) >> shift);
        } else if (v.type() == Type::Real) {
            std::uint64_t bits;
            const double d = v.real();
            std::memcpy(&bits, &d, sizeof bits);
            types += char(7);
            for (int shift = 56; shift >= 0; shift -= 8)
                body += char(bits >> shift);
        } else if (v.type() == Type::Text) {
            putVarint(types, 13 + 2 * std::uint64_t(v.text().size()));
            body += v.text();
        } else if (v.type() == Type::Blob) {
            putVarint(types, 12 + 2 * std::uint64_t(v.blob().size()));
            body.append(reinterpret_cast<const char*>(v.blob().data()), v.blob().size());
        } else {
            types += char(0);
        }
    }
    // The header starts with its own size, which counts the bytes of that size too.
    std::size_t header = types.size() + 1;
    for (std::size_t limit = 128; header >= limit; limit <<= 7)
        ++header;
    putVarint(out, header);
    out += types;
    out += body;
}

/// True when the statement has a FOR JSON clause, which SQLite cannot parse.
bool hasForJson(std::string_view sql)
{
    std::string previous, word;
    for (std::size_t i = 0; i < sql.size();) {
        const char c = sql[i];
        if (c == '\'' || c == '"' || c == '\x60' || c == '[') {
            const char close = c == '[' ? ']' : c;
            for (++i; i < sql.size() && sql[i] != close; ++i) {}
            ++i;
        } else if (sql.compare(i, 2, "--") == 0) {
            i = std::min(sql.find('\n', i), sql.size());
        } else if (sql.compare(i, 2, "/*") == 0) {
            i = std::min(sql.find("*/", i + 2), sql.size() - 2) + 2;
        } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
            word.clear();
            for (; i < sql.size() &&
                   (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_');
                 ++i)
                word += sql[i];
            if (internal::equalsNoCase(previous, "FOR") && internal::equalsNoCase(word, "JSON"))
                return true;
            previous = word;
        } else {
            if (!std::isspace(static_cast<unsigned char>(c)))
                previous.clear();
            ++i;
        }
    }
    return false;
}

class Exporter
{
public:
    Exporter(Database& db, const std::string& path, const Warn& warn)
        : read_(db.beginRead()),
          schema_(internal::loadSchema(read_.txn())),
          db_(db),
          pages_(path),
          warn_(warn)
    {}

    void run()
    {
        std::vector<std::string> exported;
        bool sequences = false;
        for (const auto& table : schema_->tables) {
            const Table& t = *table;
            if (!t.withoutRowid && rowidName(t).empty()) {
                warn_("skipped the table " + t.name +
                      ": its columns hide the names rowid, _rowid_ and oid");
                continue;
            }
            bool datetimeColumn = false;
            for (const internal::Column& c : t.columns)
                datetimeColumn =
                    datetimeColumn || (t.strict && c.strictType == internal::StrictType::Datetime);
            if (datetimeColumn) {
                warn_("skipped the table " + t.name +
                      ": SQLite has no DATETIME column in a STRICT table");
                continue;
            }
            datetimes_ = false;
            std::vector<IndexPlan> indexes = automaticIndexes(t);
            std::uint32_t root = t.withoutRowid ? writeKeyedTable(t) : writeRowidTable(t);
            rows_.push_back({"table", t.name, t.name, root, t.sql});
            exported.push_back(t.name);
            sequences = sequences || t.autoincrement;

            for (const internal::Index* ix : t.indexes) {
                if (!ix->sql.empty())
                    indexes.push_back(plan(t, *ix));
            }
            for (IndexPlan& ix : indexes) {
                if (ix.primaryKey && t.withoutRowid)
                    continue;  // the table itself
                if (ix.computed && datetimes_) {
                    // SQLite would compute the expression from the text and could get another value.
                    warn_("skipped the index " + ix.name +
                          ": it has an expression or a condition, and the table " + t.name +
                          " holds DATETIME values");
                    continue;
                }
                addTail(t, ix);
                std::string select;
                for (const Field& f : ix.key)
                    select += (select.empty() ? "SELECT " : ", ") + f.sql;
                select += " FROM " + quoteName(t.name);
                if (!ix.where.empty())
                    select += " WHERE (" + ix.where + ")";
                root = writeSorted(select, ix.key, ix.key.size());
                rows_.push_back({"index", ix.name, t.name, root, ix.sql});
            }
        }
        if (sequences)
            writeSequences(exported);

        auto isExported = [&](const std::string& name) {
            for (const std::string& e : exported) {
                if (internal::equalsNoCase(e, name))
                    return true;
            }
            return false;
        };
        for (const auto& v : schema_->views) {
            if (hasForJson(v->sql)) {
                warn_("skipped the view " + v->name + ": SQLite has no FOR JSON");
                continue;
            }
            rows_.push_back({"view", v->name, v->name, 0, v->sql});
            exported.push_back(v->name);
        }
        for (const auto& t : schema_->triggers) {
            if (hasForJson(t->sql))
                warn_("skipped the trigger " + t->name + ": SQLite has no FOR JSON");
            else if (!isExported(t->table))
                warn_("skipped the trigger " + t->name + ": its table " + t->table +
                      " was skipped");
            else
                rows_.push_back({"trigger", t->name, t->table, 0, t->sql});
        }

        Tree tree(pages_, false, true);
        const std::vector<Field> plain(5);
        std::string record;
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            const SchemaRow& r = rows_[i];
            record.clear();
            encodeRecord(record,
                         {Value(r.type), Value(r.name), Value(r.table),
                          Value(std::int64_t(r.rootPage)), r.sql.empty() ? Value() : Value(r.sql)},
                         plain);
            tree.add(std::int64_t(i) + 1, record);
        }
        tree.finish();
        pages_.finish(schema_->userVersion, schema_->applicationId);
    }

private:
    Field field(const Table& t, int column) const
    {
        const internal::Column& c = t.columns[std::size_t(column)];
        Field f;
        f.sql = quoteName(c.name);
        f.column = column;
        f.collation = c.collation;
        f.real = c.affinity == internal::Affinity::Real;
        return f;
    }

    /// The key of the PRIMARY KEY, each column once.
    std::vector<Field> primaryKey(const Table& t) const
    {
        std::vector<Field> key;
        for (std::size_t k = 0; k < t.primaryKey.size(); ++k) {
            Field f = field(t, t.primaryKey[k]);
            f.collation = t.pkCollation[k];
            f.desc = t.pkDesc[k];
            if (!has(key, f))
                key.push_back(std::move(f));
        }
        return key;
    }

    /// True when the key has the column of f under the same collation.
    static bool has(const std::vector<Field>& key, const Field& f)
    {
        for (const Field& k : key) {
            if (k.column >= 0 && k.column == f.column && k.collation == f.collation)
                return true;
        }
        return false;
    }

    /// The indexes SQLite makes for the PRIMARY KEY and UNIQUE constraints of t, with the
    /// names SQLite gives them: sqlite_autoindex_<table>_<n>, numbered in the order of the
    /// constraints. A constraint with the columns and collations of an earlier one makes none.
    std::vector<IndexPlan> automaticIndexes(const Table& t) const
    {
        const internal::StatementNode node = internal::parseOne(t.sql);
        const auto& def = std::get<internal::CreateTableStmt>(node.body);
        // An INTEGER PRIMARY KEY is the rowid and needs no index.
        const bool keyIndexed = !t.primaryKey.empty() && (t.withoutRowid || t.rowidAlias < 0);
        std::vector<IndexPlan> out;
        auto add = [&](std::vector<Field> key, bool primaryKey) {
            for (IndexPlan& earlier : out) {
                bool same = earlier.key.size() == key.size();
                for (std::size_t i = 0; same && i < key.size(); ++i)
                    same = earlier.key[i].column == key[i].column &&
                           earlier.key[i].collation == key[i].collation;
                if (same) {
                    earlier.primaryKey = earlier.primaryKey || primaryKey;
                    return;
                }
            }
            IndexPlan ix;
            ix.name = "sqlite_autoindex_" + t.name + "_" + std::to_string(out.size() + 1);
            ix.key = std::move(key);
            ix.primaryKey = primaryKey;
            out.push_back(std::move(ix));
        };
        for (const internal::ColumnDef& d : def.columns) {
            if (d.primaryKey && keyIndexed)
                add(primaryKey(t), true);
            if (d.unique)
                add({field(t, t.find(d.name))}, false);
        }
        for (const internal::TableConstraint& tc : def.constraints) {
            if (tc.kind == internal::TableConstraint::Kind::PrimaryKey && keyIndexed) {
                add(primaryKey(t), true);
            } else if (tc.kind == internal::TableConstraint::Kind::Unique) {
                std::vector<Field> key;
                for (const internal::IndexedColumn& ic : tc.columns) {
                    Field f = field(t, t.find(ic.expr->name));
                    if (!ic.collation.empty())
                        f.collation = *internal::collationOfName(ic.collation);
                    f.desc = ic.desc;
                    key.push_back(std::move(f));
                }
                add(std::move(key), false);
            }
        }
        return out;
    }

    /// The plan of an index made by CREATE INDEX.
    IndexPlan plan(const Table& t, const internal::Index& ix) const
    {
        IndexPlan out;
        out.name = ix.name;
        out.sql = ix.sql;
        out.where = ix.whereSql;
        out.computed = !ix.whereSql.empty();
        for (const internal::IndexPart& part : ix.parts) {
            Field f;
            if (part.column >= 0) {
                f = field(t, part.column);
            } else if (part.column == -2) {
                f.sql = rowidName(t);
            } else {
                f.sql = "(" + part.exprSql + ")";
                out.computed = true;
            }
            f.collation = part.collation;
            f.desc = part.desc;
            out.key.push_back(std::move(f));
        }
        return out;
    }

    /// Adds what SQLite puts after the key of an index: the rowid, or in a WITHOUT ROWID
    /// table the PRIMARY KEY columns that the key does not have.
    void addTail(const Table& t, IndexPlan& ix) const
    {
        if (!t.withoutRowid) {
            Field f;
            f.sql = rowidName(t);
            ix.key.push_back(std::move(f));
            return;
        }
        const std::vector<Field> own = ix.key;
        for (Field& f : primaryKey(t)) {
            if (has(own, f))
                continue;
            // SQLite keeps a DESC of the PRIMARY KEY here for CREATE INDEX only: its automatic
            // indexes have these columns ascending.
            f.desc = f.desc && !ix.sql.empty();
            ix.key.push_back(std::move(f));
        }
    }

    /// A value as the file holds it: a DATETIME, which SQLite does not have, as text.
    Value stored(const Value& v)
    {
        if (v.type() != Type::Datetime)
            return v;
        datetimes_ = true;
        return Value(formatDatetime(v.datetime()));
    }

    std::uint32_t writeRowidTable(const Table& t)
    {
        std::vector<Field> fields;
        std::string select = "SELECT " + rowidName(t);
        for (int c = 0; c < int(t.columns.size()); ++c) {
            if (t.columns[std::size_t(c)].generated == 1)
                continue;  // SQLite does not store a VIRTUAL column
            fields.push_back(field(t, c));
            select += ", " + fields.back().sql;
        }
        select += " FROM " + quoteName(t.name) + " ORDER BY 1";

        Tree tree(pages_, false);
        std::vector<Value> values(fields.size());
        std::string record;
        std::int64_t last = 0;
        bool first = true;
        Statement rows = db_.prepare(select);
        rows.each(read_, [&](const RowView& row) {
            const std::int64_t rowid = row[0].integer();
            if (!first && rowid <= last)
                throw FileError("the rowids of the table " + t.name + " are not in order");
            first = false;
            last = rowid;
            for (std::size_t i = 0; i < fields.size(); ++i) {
                // The rowid is the value of an INTEGER PRIMARY KEY column: SQLite stores NULL there.
                values[i] = fields[i].column == t.rowidAlias ? Value() : stored(row[i + 1]);
            }
            record.clear();
            encodeRecord(record, values, fields);
            tree.add(rowid, record);
            return true;
        });
        return tree.finish();
    }

    /// A WITHOUT ROWID table is an index b-tree: the PRIMARY KEY columns, then the other columns.
    std::uint32_t writeKeyedTable(const Table& t)
    {
        std::vector<Field> fields = primaryKey(t);
        const std::size_t keySize = fields.size();
        for (int c = 0; c < int(t.columns.size()); ++c) {
            bool inKey = false;
            for (std::size_t k = 0; k < keySize; ++k)
                inKey = inKey || fields[k].column == c;
            if (!inKey && t.columns[std::size_t(c)].generated != 1)
                fields.push_back(field(t, c));
        }
        std::string select;
        for (const Field& f : fields)
            select += (select.empty() ? "SELECT " : ", ") + f.sql;
        return writeSorted(select + " FROM " + quoteName(t.name), fields, keySize);
    }

    /// Runs select, sorts its rows by their first keySize fields in SQLite's index order, and
    /// writes them as an index b-tree. Returns the root page. The rows are sorted in memory.
    std::uint32_t writeSorted(const std::string& select, const std::vector<Field>& fields,
                              std::size_t keySize)
    {
        std::vector<std::vector<Value>> rows;
        Statement statement = db_.prepare(select);
        statement.each(read_, [&](const RowView& row) {
            std::vector<Value> values;
            values.reserve(row.size());
            for (const Value& v : row)
                values.push_back(stored(v));
            rows.push_back(std::move(values));
            return true;
        });
        std::sort(rows.begin(), rows.end(),
                  [&](const std::vector<Value>& a, const std::vector<Value>& b) {
                      for (std::size_t i = 0; i < keySize; ++i) {
                          const int c = indexOrder(a[i], b[i], fields[i].collation);
                          if (c != 0)
                              return fields[i].desc ? c > 0 : c < 0;
                      }
                      return false;
                  });
        Tree tree(pages_, true);
        std::string record;
        for (const std::vector<Value>& values : rows) {
            record.clear();
            encodeRecord(record, values, fields);
            tree.add(0, record);
        }
        return tree.finish();
    }

    /// Writes sqlite_sequence with the AUTOINCREMENT counters of the exported tables.
    void writeSequences(const std::vector<std::string>& exported)
    {
        Tree tree(pages_, false);
        const std::vector<Field> plain(2);
        std::string record;
        std::int64_t rowid = 0;
        for (const Row& row : db_.prepare("SELECT name, seq FROM sqlite_sequence").exec(read_)) {
            if (std::find(exported.begin(), exported.end(), row[0].toText()) == exported.end())
                continue;
            record.clear();
            encodeRecord(record, {row[0], row[1]}, plain);
            tree.add(++rowid, record);
        }
        rows_.push_back({"table", "sqlite_sequence", "sqlite_sequence", tree.finish(),
                         "CREATE TABLE sqlite_sequence(name,seq)"});
    }

    Transaction read_;  ///< one snapshot for the schema and every row
    std::shared_ptr<const internal::Schema> schema_;
    Database& db_;
    Pages pages_;
    const Warn& warn_;
    std::vector<SchemaRow> rows_;
    bool datetimes_ = false;  ///< the table being written holds DATETIME values
};

}  // namespace

void exportFile(Database& db, const std::string& path, const Warn& warn)
{
    namespace fs = std::filesystem;
    if (fs::exists(path))
        throw FileError(path + " exists; the export does not overwrite a file");
    const std::string temporary = path + ".tmp";
    try {
        Exporter(db, temporary, warn).run();
        fs::rename(temporary, path);
    } catch (...) {
        std::error_code ec;
        fs::remove(temporary, ec);
        throw;
    }
}

}  // namespace sqlitefile

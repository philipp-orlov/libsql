// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Database files of SQLite 3, read and written without SQLite: the header,
// the b-tree pages, overflow chains, varints and records of its file format.
// importFile() loads such a file into a libsql database and exportFile()
// writes a libsql database as one.
#pragma once

#include <cstdint>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "sql/sql.hpp"

namespace sqlitefile {

/// A file that cannot be read or written; what() says why.
struct FileError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

/// One row of sqlite_schema.
struct SchemaRow
{
    std::string type, name, table;
    std::uint32_t rootPage = 0;
    std::string sql;  ///< empty for an automatic index
};

/// Receives one row of a b-tree: the rowid (0 in an index b-tree) and the
/// fields of the record. Text is UTF-8.
using RowFn = std::function<void(std::int64_t rowid, std::vector<sql::Value>& record)>;

/// Reads a SQLite 3 database file. It trusts nothing in the file: a damaged
/// file gives a FileError.
class Reader
{
public:
    /// Checks the header and reads sqlite_schema.
    explicit Reader(const std::string& path);

    const std::vector<SchemaRow>& schema() const noexcept { return schema_; }
    std::int32_t userVersion() const noexcept { return userVersion_; }
    std::int32_t applicationId() const noexcept { return applicationId_; }

    /// Calls fn for each row of the table b-tree at root, in rowid order. A
    /// page belongs to one b-tree, so a second read of the same root fails.
    void readTable(std::uint32_t root, const RowFn& fn) { walk(root, false, 0, fn); }
    /// The same for an index b-tree (an index, or a WITHOUT ROWID table).
    void readIndex(std::uint32_t root, const RowFn& fn) { walk(root, true, 0, fn); }

private:
    [[noreturn]] void damaged(const std::string& what) const;
    void readPage(std::uint32_t number, std::vector<std::uint8_t>& page);
    void walk(std::uint32_t number, bool index, int depth, const RowFn& fn);
    void readPayload(const std::uint8_t* p, const std::uint8_t* end, std::uint64_t size,
                     bool index);
    void decode();

    std::string path_;
    std::ifstream in_;
    std::uint32_t pageSize_ = 0;
    std::uint32_t usable_ = 0;  ///< page size less the reserved bytes
    std::uint32_t pages_ = 0;   ///< pages in the file
    int encoding_ = 1;          ///< 1 UTF-8, 2 UTF-16LE, 3 UTF-16BE
    std::int32_t userVersion_ = 0;
    std::int32_t applicationId_ = 0;
    std::vector<bool> seen_;  ///< pages already read: a second visit is a cycle
    std::vector<SchemaRow> schema_;
    std::string payload_;
    std::vector<sql::Value> record_;
    std::vector<std::vector<std::uint8_t>> pageStack_;
    std::vector<std::uint8_t> overflowPage_;
};

/// Receives each warning: an object that was skipped, and why.
using Warn = std::function<void(const std::string&)>;

/// Loads the tables, rows, indexes, views and triggers of the SQLite file at
/// path into db. Throws FileError or sql::Error.
void importFile(sql::Database& db, const std::string& path, const Warn& warn);

/// Writes db as a SQLite 3 database file at path, which must not exist.
/// Throws FileError or sql::Error.
void exportFile(sql::Database& db, const std::string& path, const Warn& warn);

}  // namespace sqlitefile

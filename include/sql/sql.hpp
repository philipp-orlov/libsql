// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libsql -- a small SQL engine over a libnosql store.
//
//   * the SQL language of SQLite 3.45, plus libsql's FOR JSON clause
//   * NULL, INTEGER, REAL, TEXT, BLOB and (libsql's) DATETIME values
//   * every statement runs inside a libnosql transaction, so it inherits
//     that store's ACID guarantees and MVCC snapshot reads
//
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "sql/error.hpp"
#include "sql/value.hpp"

namespace nosql {
class Env;
class Txn;
enum class Durability;
}  // namespace nosql

namespace sql {

namespace internal {
struct DatabaseImpl;
struct TxnImpl;
struct StatementImpl;
struct ResultBuilder;
struct ResultStorage;
struct RemoteSession;
struct RemoteTxn;
struct RemoteStatement;
}  // namespace internal

class Database;
class Transaction;
class Statement;

// -------------------------------------------------------------- schema ----

struct ColumnInfo
{
    std::string name;
    /// The storage class a STRICT column holds; Type::Null ("any") for ANY
    /// columns and for every column of an ordinary table, which follows
    /// SQLite's flexible typing.
    Type type = Type::Null;
    std::string declaredType;  ///< as written in CREATE TABLE
    std::string affinity;      ///< INTEGER, REAL, NUMERIC, TEXT or BLOB
    std::string collation;     ///< BINARY, NOCASE, RTRIM or a collation of the caller's
    bool primaryKey = false;
    bool notNull = false;
    bool unique = false;
    bool hasDefault = false;
    Value defaultValue;        ///< when the default is a constant
    std::string defaultSql;    ///< the DEFAULT expression as written
    int generated = 0;         ///< 0 no, 1 VIRTUAL, 2 STORED
};

struct TableInfo
{
    std::string name;
    std::vector<ColumnInfo> columns;
    /// Positions in `columns` of the PRIMARY KEY, in key order; one entry for
    /// a plain key, several for a composite one. Empty when the table has an
    /// implicit integer key, which SQL still addresses under the name `rowid`.
    std::vector<int> primaryKey;
    bool strict = false;
    bool withoutRowid = false;
    std::string sql;  ///< the CREATE TABLE statement, as sqlite_schema holds it
};

struct IndexInfo
{
    std::string name;
    std::string table;
    /// Column names; an expression part appears as its SQL text.
    std::vector<std::string> columns;
    bool unique = false;
    bool partial = false;
    std::string sql;  ///< empty for indexes made by UNIQUE constraints
};

/// Result column names, shared by a Result and its Rows.
struct ColumnNames : std::enable_shared_from_this<ColumnNames>
{
    std::vector<std::string> names;
    /// `alias.column` for a result column that is a plain column reference,
    /// else empty; `row["t.c"]` finds the column through it.
    std::vector<std::string> qualified;
    /// The declared type of each column of a SELECT ("INTEGER", "DECIMAL(18,2)", ...), else empty; see
    /// Result::declaredTypes().
    std::vector<std::string> types;
};

// ------------------------------------------------------------- results ----

/// The values of one row. Inside a Result, every row points into its Result's
/// slab storage (`borrowed_ == true`), so Values itself is just 16 bytes.
class Values
{
public:
    Values() noexcept = default;
    Values(const Value* first, std::size_t count);
    explicit Values(std::vector<Value>&& values);
    Values(const Values& other) : Values(other.data_, other.size_) {}
    Values(Values&& other) noexcept { take(other); }
    Values& operator=(const Values& other);
    Values& operator=(Values&& other) noexcept;
    ~Values() { release(); }

    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    const Value* data() const noexcept { return data_; }
    const Value* begin() const noexcept { return data_; }
    const Value* end() const noexcept { return data_ + size_; }
    const Value& operator[](std::size_t i) const noexcept { return data_[i]; }
    std::vector<Value> toVector() const { return std::vector<Value>(begin(), end()); }

private:
    friend struct internal::ResultBuilder;
    friend struct internal::ResultStorage;
    friend class Result;
    /// Builds the values in place from `first` into `cells` (slab storage owned by Result)
    /// when given, or a standalone heap array otherwise.
    void fill(Value* first, std::size_t count, bool move, Value* cells = nullptr);
    /// Adopts an already-constructed slice of `count` cells in ResultStorage.
    void attachBorrowed(Value* cells, std::size_t count) noexcept
    {
        release();
        data_ = cells;
        size_ = std::uint32_t(count);
        borrowed_ = true;
    }
    void take(Values& other) noexcept;
    void release() noexcept;

    Value* data_ = nullptr;
    std::uint32_t size_ = 0;
    bool borrowed_ = false;  ///< data_ lives in a Result's ResultStorage chunk, not ours to free
};

static_assert(sizeof(Values) == 16, "Values must stay 16 bytes");

/// One 24-byte result row. Values are owned by the Result (or directly by a
/// copied Row), so a row outlives the statement and transaction that produced it.
class Row
{
public:
    Row() noexcept = default;
    Row(const Row& other);
    Row(Row&& other) noexcept : names_(other.names_), values_(std::move(other.values_))
    {
        other.names_ = 0;
    }
    Row& operator=(const Row& other);
    Row& operator=(Row&& other) noexcept;
    ~Row() { releaseNames(); }

    std::size_t size() const noexcept { return values_.size(); }
    bool empty() const noexcept { return values_.empty(); }

    const Value& at(std::size_t i) const;
    const Value& at(std::string_view column) const;
    const Value& operator[](std::size_t i) const { return at(i); }
    const Value& operator[](std::string_view column) const { return at(column); }
    bool has(std::string_view column) const noexcept;

    const Values& values() const noexcept { return values_; }
    const Value* begin() const noexcept { return values_.begin(); }
    const Value* end() const noexcept { return values_.end(); }

private:
    friend class Result;
    friend class RowView;
    friend struct internal::ResultBuilder;
    /// Borrows `names` (low bit 0; owned by enclosing Result).
    Row(const ColumnNames* names, Values values) noexcept
        : names_(reinterpret_cast<std::uintptr_t>(names)), values_(std::move(values))
    {}
    /// Owns a heap-allocated shared_ptr wrapper (low bit 1; used when detached from Result).
    static std::uintptr_t retainNames(const ColumnNames* names);
    const ColumnNames* namesPtr() const noexcept;
    void releaseNames() noexcept;

    std::uintptr_t names_ = 0;
    Values values_;
};

static_assert(sizeof(Row) == 24, "Row must stay 24 bytes");

/// A row as it streams past Statement::each: valid only during the call. Its
/// text and blob cells may borrow bytes from the database file (see
/// Value::borrowed); a copied Value, or row(), owns its bytes.
class RowView
{
public:
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    const Value* begin() const noexcept { return values_; }
    const Value* end() const noexcept { return values_ + size_; }
    const Value& operator[](std::size_t i) const noexcept { return values_[i]; }
    const Value& at(std::size_t i) const;
    /// By result column name (or `alias.column`), as Row does.
    const Value& at(std::string_view column) const;
    const Value& operator[](std::string_view column) const { return at(column); }
    const std::vector<std::string>& columns() const;
    /// An owned copy.
    Row row() const;

private:
    friend struct internal::ResultBuilder;
    RowView(const Value* values, std::size_t size, const std::shared_ptr<const ColumnNames>* names) noexcept
        : values_(values), size_(size), names_(names)
    {}
    const Value* values_;
    std::size_t size_;
    const std::shared_ptr<const ColumnNames>* names_;
};

/// Called for each row by Statement::each; return false to stop early.
using RowCallback = std::function<bool(const RowView&)>;

/// A borrowed reference to whatever Statement::each calls per row: a lambda
/// is called where it is, never copied into a std::function, so no call
/// allocates. Valid only while the callable it refers to lives.
class RowVisitor
{
public:
    template <class F,
              class = std::enable_if_t<!std::is_same_v<std::remove_const_t<F>, RowVisitor>>>
    RowVisitor(F& fn) noexcept
        : fn_(const_cast<void*>(static_cast<const void*>(&fn))),
          call_([](void* f, const RowView& row) { return bool((*static_cast<F*>(f))(row)); })
    {}
    bool operator()(const RowView& row) const { return call_(fn_, row); }

private:
    void* fn_;
    bool (*call_)(void*, const RowView&);
};

/// What a statement's result looks like, before any row arrives. The
/// references are valid during ResultConsumer::begin only; copy what you keep.
struct ResultShape
{
    /// Result column names, as Result::columns().
    const std::vector<std::string>& names;
    /// `alias.column` for a plain column reference, else empty, as
    /// Result::qualifiedColumns(): the vector may be empty (none qualified) or
    /// hold one entry per column.
    const std::vector<std::string>& qualified;
    /// The declared type of each column ("INTEGER", "DATETIME", ...); empty
    /// for an expression. One entry per column.
    const std::vector<std::string>& declTypes;
};

/// Receives the result of the last statement of an exec(), as it is produced,
/// instead of a Result: a writer can encode rows into its own format without
/// a Value per cell in between. See Database::exec(text, params, consumer).
class ResultConsumer
{
public:
    virtual ~ResultConsumer() = default;
    /// Once, before the first row, also when there are no rows. Not called when
    /// the last statement returns no columns (INSERT without RETURNING, DDL, ...).
    virtual void begin(const ResultShape& shape) = 0;
    /// Each row; the RowView is valid during the call only, and its text and
    /// blob cells may borrow from the database file: copy what you keep.
    /// Return false to stop the statement there.
    virtual bool row(const RowView& row) = 0;
    /// Once, after the statement finished (also after row() returned false).
    /// Not called when the statement throws. `changes` and `lastInsertId` are
    /// what Result::changes() and Result::lastInsertId() would have been.
    virtual void end(std::uint64_t changes, std::int64_t lastInsertId) = 0;
};

/// What a statement produced: rows for SELECT, counters for everything else.
class Result
{
public:
    Result();
    Result(Result&& other) noexcept;
    Result& operator=(Result&& other) noexcept;
    /// Copies own their values.
    Result(const Result& other);
    Result& operator=(const Result& other);
    ~Result();

    const std::vector<std::string>& columns() const;
    /// Per column, `alias.column` when it is a plain column reference, else
    /// empty: the names `row["t.c"]` also answers to.
    const std::vector<std::string>& qualifiedColumns() const;
    /// Per column, the type that its declaration gives ("INTEGER", "NVARCHAR(40)", "DECIMAL(18,2)"), as
    /// ResultShape::declTypes: empty for an expression. The vector is empty when the result is not of a SELECT, or
    /// comes from a remote database. A value of the column can still be of another storage class.
    const std::vector<std::string>& declaredTypes() const;
    std::size_t size() const noexcept { return rows_.size(); }
    bool empty() const noexcept { return rows_.empty(); }

    const Row& at(std::size_t i) const;
    const Row& operator[](std::size_t i) const { return at(i); }
    std::vector<Row>::const_iterator begin() const noexcept { return rows_.begin(); }
    std::vector<Row>::const_iterator end() const noexcept { return rows_.end(); }

    /// Rows inserted, updated or deleted by the statement.
    std::uint64_t changes() const noexcept { return changes_; }
    /// Key of the last row INSERT gave an integer primary key to; 0 otherwise.
    std::int64_t lastInsertId() const noexcept { return lastInsertId_; }

private:
    friend struct internal::ResultBuilder;
    friend struct internal::ResultStorage;
    internal::ResultStorage& ensureStorage();
    void rewindStorage();
    void appendRow(Value* values, std::size_t count, bool move);

    std::shared_ptr<const ColumnNames> names_;
    /// Slab-backed storage for all Value cells and non-inline text/blob bytes.
    /// Declared before rows_ so rows_ destroy before storage frees chunks.
    std::unique_ptr<internal::ResultStorage> store_;
    std::vector<Row> rows_;
    std::uint64_t changes_ = 0;
    std::int64_t lastInsertId_ = 0;
};

/// Values bound to the `?` placeholders of a statement, left to right.
using Params = std::vector<Value>;
/// Values bound by name: {":id", Value(4)}. A name spelled with its prefix
/// (:, @, $) matches exactly; spelled without one ("id") it matches :id, @id
/// or $id.
using NamedParams = std::vector<std::pair<std::string, Value>>;

// --------------------------------------------------------- transaction ----

/// A explicit multi-statement transaction. Move-only, and rolls back if it goes
/// out of scope without a commit.
class Transaction
{
public:
    Transaction() noexcept = default;
    Transaction(Transaction&&) noexcept;
    Transaction& operator=(Transaction&&) noexcept;
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction();

    bool valid() const noexcept { return impl_ != nullptr || remote_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    /// Runs every `;`-separated statement in `text` and returns the result of
    /// the last one.
    Result exec(std::string_view text, const Params& params = {});
    Result exec(std::string_view text, const NamedParams& params);
    /// Like exec(text, params), but the rows of the last statement go to
    /// `consumer` instead of into a Result (see Database::exec). Returns the
    /// rows changed by the last statement.
    std::uint64_t exec(std::string_view text, const Params& params, ResultConsumer& consumer);
    std::uint64_t exec(std::string_view text, const NamedParams& params, ResultConsumer& consumer);

    void commit();
    void rollback();

    /// For a transaction opened with Database::beginRead: true while a read transaction opened now would see the
    /// same data, in every store this one looks at (see nosql::Txn::isLatest). A caller that runs many short reads
    /// keeps one read transaction for them and opens another when this turns false: a point query inside an open
    /// transaction costs about a third of one that opens its own. False for a remote transaction.
    bool latest() const;

    /// The libnosql transaction underneath, for reading or writing something
    /// that lives beside the tables in the same store -- a
    /// nosql::BlobStorage index, say -- under this transaction's snapshot and
    /// commit. Borrowed: valid until this transaction finishes. Local
    /// transactions only: a remote one throws ErrorCode::Unsupported.
    nosql::Txn& txn();

private:
    friend class Database;
    friend class Statement;
    Result run(std::string_view text, const Params& params, ResultConsumer* consumer);
    explicit Transaction(std::shared_ptr<internal::TxnImpl> impl) noexcept : impl_(std::move(impl))
    {}
    explicit Transaction(std::shared_ptr<internal::RemoteTxn> remote) noexcept : remote_(std::move(remote))
    {}
    std::shared_ptr<internal::TxnImpl> impl_;
    std::shared_ptr<internal::RemoteTxn> remote_;  ///< Database::connect: the transaction on the server
};

// ----------------------------------------------------- prepared statement --

/// A statement parsed once and run as often as you like.
///
/// Parsing is what `prepare` gets out of the way, and the plan made on the
/// first run is kept until the schema changes, so a prepared statement keeps
/// working after the schema changes and always uses whatever indexes exist at
/// the time.
///
/// A statement belongs to the database it was prepared from, and holds it open.
/// It is move-only and not safe to run from two threads at once.
class Statement
{
public:
    Statement() noexcept = default;
    Statement(Statement&&) noexcept;
    Statement& operator=(Statement&&) noexcept;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement();

    bool valid() const noexcept { return impl_ != nullptr || remote_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    /// The text this was prepared from.
    const std::string& sql() const;
    /// How many parameters it carries: the largest parameter number used.
    std::size_t parameters() const;
    /// 1-based index of the parameter spelled `name` (":id", "@id", "$id",
    /// "?3", or "id" for whichever prefix it carries); 0 when there is none.
    std::size_t parameterIndex(std::string_view name) const;
    /// The spelling of parameter `index` (1-based); empty for a plain `?`.
    std::string parameterName(std::size_t index) const;
    /// The names of the columns the statement returns (empty for statements
    /// that return none). Plans the statement if it has not run yet.
    std::vector<std::string> columnNames();
    /// True when running it needs a write transaction.
    bool writes() const;

    /// Bind one parameter. `index` is 1-based, as in SQLite. Parameters that
    /// are never bound are NULL.
    Statement& bind(std::size_t index, Value value);
    /// The cell of parameter `index` (1-based), to set in place (Value::setInteger, setText and the like): the cell
    /// keeps its buffer, and no Value is made and moved for the bind. Valid until the statement is destroyed.
    Value& parameter(std::size_t index);
    /// Bind a parameter by name, prefix optional (see NamedParams).
    Statement& bind(std::string_view name, Value value);
    /// Bind every parameter at once; the count must match `parameters()`.
    Statement& bind(const Params& params);
    Statement& bind(const NamedParams& params);
    /// Put every parameter back to NULL.
    Statement& clear();

    /// Run with the bindings currently in place, in a transaction of its own.
    Result exec();
    /// Run inside a transaction the caller controls.
    Result exec(Transaction& txn);
    /// Bind, then run.
    Result exec(const Params& params) { return bind(params).exec(); }
    Result exec(Transaction& txn, const Params& params) { return bind(params).exec(txn); }
    Result exec(const NamedParams& params) { return bind(params).exec(); }
    /// Bind in place, then run: each value is copied into the statement's
    /// own parameter cell, which keeps its buffer, so no Params vector is
    /// built and a warm call allocates nothing. A Value::textRef or
    /// Value::blobRef stays a reference: its bytes must outlive the run.
    Result exec(std::initializer_list<Value> params);
    Result exec(Transaction& txn, std::initializer_list<Value> params);

    /// Run with the bindings in place, the rows of the last statement going to
    /// `consumer` (see Database::exec). Returns the rows changed.
    std::uint64_t exec(ResultConsumer& consumer);
    std::uint64_t exec(Transaction& txn, ResultConsumer& consumer);

    /// Runs in a transaction of its own (or inside `txn`) into `out`, reusing
    /// it: the rows `out` holds from its last run of this statement are
    /// refilled in place, each cell keeping its buffer, so a warm run
    /// allocates nothing. `out` keeps the rows of its largest run until it is
    /// destroyed. Returns `out`.
    Result& execInto(Result& out);
    Result& execInto(Transaction& txn, Result& out);

    /// Runs like exec(), but hands each row to `fn` as it is produced instead
    /// of collecting a Result: nothing is copied or kept, so a large result
    /// costs no memory. `fn` returning false stops the statement there.
    /// Returns the number of rows changed. A lambda is called through a
    /// RowVisitor, so the call itself allocates nothing.
    std::uint64_t each(const RowCallback& fn);
    std::uint64_t each(Transaction& txn, const RowCallback& fn);
    template <class F>
    std::uint64_t each(F&& fn)
    {
        return eachRow(nullptr, RowVisitor(fn));
    }
    template <class F>
    std::uint64_t each(Transaction& txn, F&& fn)
    {
        return eachRow(&txn, RowVisitor(fn));
    }

private:
    std::uint64_t eachRow(Transaction* txn, RowVisitor fn);
    Result run(Transaction& txn, const RowVisitor* each, Result* into = nullptr,
               ResultConsumer* consumer = nullptr);
    friend class Database;
    explicit Statement(std::shared_ptr<internal::StatementImpl> impl) noexcept
        : impl_(std::move(impl))
    {}
    explicit Statement(std::shared_ptr<internal::RemoteStatement> remote) noexcept
        : remote_(std::move(remote))
    {}
    std::shared_ptr<internal::StatementImpl> impl_;
    std::shared_ptr<internal::RemoteStatement> remote_;  ///< Database::connect: the statement on the server
};

// ------------------------------------------------------------ database ----

// ------------------------------------------------------- remote options ----

/// How a remote database is reached (Database::connect).
class RemoteOptions
{
public:
    /// Sent as "Authorization: <value>" in the handshake, e.g. "Bearer abc".
    RemoteOptions& authorization(std::string value)
    {
        authorization_ = std::move(value);
        return *this;
    }
    /// Sent in the first message when the handshake cannot carry credentials.
    RemoteOptions& token(std::string value)
    {
        token_ = std::move(value);
        return *this;
    }
    /// An extra handshake header (Cookie, X-Tenant, ...).
    RemoteOptions& header(std::string name, std::string value)
    {
        headers_.emplace_back(std::move(name), std::move(value));
        return *this;
    }
    /// wss:// only: a PEM file of trusted certificates instead of the system's roots.
    RemoteOptions& caFile(std::string path)
    {
        caFile_ = std::move(path);
        return *this;
    }
    /// wss:// only: accept any certificate. For tests; it removes the protection TLS gives.
    RemoteOptions& insecureSkipVerify(bool on = true)
    {
        insecureSkipVerify_ = on;
        return *this;
    }
    /// A read-only session: every write fails with ErrorCode::ReadOnly.
    RemoteOptions& readOnly(bool on = true)
    {
        readOnly_ = on;
        return *this;
    }
    RemoteOptions& connectTimeout(std::chrono::milliseconds t)
    {
        connectTimeout_ = t;
        return *this;
    }
    /// A request running longer is interrupted and fails with ErrorCode::Interrupted. 0 (default) = no limit.
    RemoteOptions& requestTimeout(std::chrono::milliseconds t)
    {
        requestTimeout_ = t;
        return *this;
    }
    /// How often a call that waits sends a WebSocket ping, so an idle-timeout on the way does not cut it.
    RemoteOptions& pingInterval(std::chrono::milliseconds t)
    {
        pingInterval_ = t;
        return *this;
    }
    /// Bytes of result rows the server may have in flight before this client has read them.
    RemoteOptions& window(std::size_t bytes)
    {
        window_ = bytes;
        return *this;
    }
    /// The largest WebSocket message this client accepts.
    RemoteOptions& maxMessage(std::size_t bytes)
    {
        maxMessage_ = bytes;
        return *this;
    }
    /// Reconnect by itself, before a request, when the server closed an idle connection and no transaction
    /// was open (prepared statements are prepared again on their next use). Default true.
    RemoteOptions& reconnect(bool on)
    {
        reconnect_ = on;
        return *this;
    }
    // How the server batches the rows it sends back (sql::BufsOptions of its encoder); 0 = its default.
    RemoteOptions& batchRows(std::size_t n)
    {
        batchRows_ = n;
        return *this;
    }
    RemoteOptions& batchBytes(std::size_t n)
    {
        batchBytes_ = n;
        return *this;
    }
    RemoteOptions& blobPrefix(std::size_t n)
    {
        blobPrefix_ = n;
        return *this;
    }
    RemoteOptions& dictionary(bool on)
    {
        dictionary_ = on;
        return *this;
    }
    RemoteOptions& narrowing(bool on)
    {
        narrowing_ = on;
        return *this;
    }
    /// Reported to the server in the first message; default "libsql/<version> C++".
    RemoteOptions& clientName(std::string name)
    {
        clientName_ = std::move(name);
        return *this;
    }

    const std::string& authorization() const noexcept { return authorization_; }
    const std::string& token() const noexcept { return token_; }
    const std::string& caFile() const noexcept { return caFile_; }
    bool isInsecure() const noexcept { return insecureSkipVerify_; }
    const std::vector<std::pair<std::string, std::string>>& headers() const noexcept { return headers_; }
    bool isReadOnly() const noexcept { return readOnly_; }
    std::chrono::milliseconds connectTimeout() const noexcept { return connectTimeout_; }
    std::chrono::milliseconds requestTimeout() const noexcept { return requestTimeout_; }
    std::chrono::milliseconds pingInterval() const noexcept { return pingInterval_; }
    std::size_t window() const noexcept { return window_; }
    std::size_t maxMessage() const noexcept { return maxMessage_; }
    bool reconnects() const noexcept { return reconnect_; }
    std::size_t batchRows() const noexcept { return batchRows_; }
    std::size_t batchBytes() const noexcept { return batchBytes_; }
    std::size_t blobPrefix() const noexcept { return blobPrefix_; }
    bool dictionary() const noexcept { return dictionary_; }
    bool narrowing() const noexcept { return narrowing_; }
    const std::string& clientName() const noexcept { return clientName_; }

private:
    std::string authorization_, token_, clientName_, caFile_;
    std::vector<std::pair<std::string, std::string>> headers_;
    bool insecureSkipVerify_ = false;
    bool readOnly_ = false;
    bool reconnect_ = true;
    bool dictionary_ = true;
    bool narrowing_ = true;
    std::chrono::milliseconds connectTimeout_{10000};
    std::chrono::milliseconds requestTimeout_{0};
    std::chrono::milliseconds pingInterval_{20000};
    std::size_t window_ = 1 << 20;
    std::size_t maxMessage_ = 16 << 20;
    std::size_t batchRows_ = 0, batchBytes_ = 0, blobPrefix_ = 0;
};

/// How much memory a Database keeps between statements so that the next
/// statement need not allocate it again. Every figure can also be set on its
/// own (Database::Options); an explicit setting wins over the profile's.
///
/// | profile    | statement cache | scratch kept | sort memory | arena block |
/// |------------|-----------------|--------------|-------------|-------------|
/// | Compact    | 8               | 64 KiB       | 8 MiB       | 1 KiB       |
/// | Balanced   | 32              | 2 MiB        | 64 MiB      | 4 KiB       |
/// | Throughput | 128             | 16 MiB       | 256 MiB     | 16 KiB      |
enum class MemoryProfile : std::uint8_t
{
    Compact,     ///< many databases per process, small devices
    Balanced,    ///< the default
    Throughput,  ///< one busy database that may use memory freely
};

// --------------------------------------- functions, collations and hooks ----

/// A scalar SQL function of the caller's. It reads `count` arguments and writes `result`, which is NULL on
/// entry. The arguments live for the call only. Throw sql::Error to fail the statement.
using ScalarFunction = std::function<void(const Value* const* args, int count, Value& result)>;

/// One run of an aggregate function of the caller's over one group of rows.
class Aggregate
{
public:
    virtual ~Aggregate() = default;
    /// One row of the group.
    virtual void step(const Value* const* args, int count) = 0;
    /// The result for the rows seen; `result` is NULL on entry. A group with no rows gets this call with no step
    /// before it. With FunctionOptions::window the call can come more than once.
    virtual void result(Value& result) = 0;
    /// Takes back a step made earlier with the same arguments. Called only with FunctionOptions::window, as a
    /// window frame moves past a row.
    virtual void inverse(const Value* const* args, int count)
    {
        (void)args;
        (void)count;
    }
};

/// Makes the state for one group.
using AggregateFactory = std::function<std::unique_ptr<Aggregate>()>;

struct FunctionOptions
{
    /// The same arguments always give the same result. Only such a function may appear in an index, a CHECK
    /// constraint or a generated column.
    bool deterministic = false;
    /// The aggregate also works with OVER: result() can run more than once and inverse() is implemented.
    bool window = false;
    /// Only SQL given to the handle can call the function: a view or a trigger that names it fails.
    bool directOnly = false;
};

/// Negative, zero or positive as `a` sorts before, with or after `b`. It must be a total order, and the same one
/// on every call.
using CollationFunction = std::function<int(std::string_view a, std::string_view b)>;

enum class RowChange
{
    Insert = 0,
    Update,
    Delete,
};

/// Called after each row a statement writes to a rowid table. As with SQLite, not for a row that REPLACE removes, and not
/// for DELETE without WHERE on a table with no triggers and no foreign keys to it. It must not use the database.
using UpdateHook = std::function<void(RowChange change, std::string_view schema, std::string_view table, std::int64_t rowid)>;

/// The database: one libnosql store holding the catalog, the table data and
/// the indexes.
class Database
{
public:
    /// Fluent open builder: `Database::configure().maxSize(1 << 30).open(path)`.
    class Options
    {
    public:
        /// Hard upper bound on the store file. It grows on demand up to this.
        /// The default is 64 GiB: a ceiling for a database that owns its disk,
        /// not a budget. Set a bound from the consumer's own capacity when the
        /// volume is shared, so a runaway writer fails with MapFull instead of
        /// filling it.
        Options& maxSize(std::uint64_t bytes)
        {
            maxSize_ = bytes;
            return *this;
        }
        Options& readOnly(bool on = true)
        {
            readOnly_ = on;
            return *this;
        }
        Options& createIfMissing(bool on = true)
        {
            create_ = on;
            return *this;
        }
        /// On is nosql::Durability::Safe: every commit is flushed. Off is
        /// nosql::Durability::None: commits are flushed only by
        /// nosql::Env::sync(), on close, or when libnosql decides to; a crash
        /// loses the commits since then. The store reopens on a consistent
        /// snapshot after a process crash either way; after a power loss it
        /// does so only with a libnosql that keeps the newest meta page in
        /// memory until a sync (deferred meta). An older libnosql writes meta
        /// and data unordered under None, so do not use durable(false) on a
        /// store that must survive a power cut there.
        Options& durable(bool on = true)
        {
            durable_ = on;
            return *this;
        }
        /// Any libnosql durability mode, for example nosql::Durability::Lazy
        /// with syncInterval(). Wins over durable().
        Options& durability(nosql::Durability mode)
        {
            durability_ = mode;
            durabilitySet_ = true;
            return *this;
        }
        /// Whether a commit empties the drive's own cache on macOS (nosql::Env::Options::flushDriveCache). On by
        /// default; off, a power loss can lose the newest commits. PRAGMA fullfsync changes it on an open database.
        Options& flushDriveCache(bool on = true)
        {
            flushDriveCache_ = on;
            return *this;
        }
        /// libnosql's sync interval for Durability::Lazy (one second by
        /// default): the longest a commit may wait to become durable.
        Options& syncInterval(std::chrono::milliseconds interval)
        {
            syncInterval_ = interval;
            return *this;
        }
        /// libnosql's page size for a store being created; an existing store
        /// keeps its own (pinning a different one is an error). 4096 by
        /// default.
        Options& pageSize(std::size_t bytes)
        {
            pageSize_ = bytes;
            return *this;
        }
        /// Size a new store file starts at, and the least it grows by each
        /// time (libnosql's initialSize and growthStep).
        Options& initialSize(std::uint64_t bytes)
        {
            initialSize_ = bytes;
            return *this;
        }
        Options& growthStep(std::uint64_t bytes)
        {
            growthStep_ = bytes;
            return *this;
        }
        /// Payload bytes of page buffers libnosql keeps for reuse between
        /// transactions (32 MiB by default); size it to the dirty set of a
        /// typical commit.
        Options& bufferCache(std::size_t bytes)
        {
            bufferCache_ = bytes;
            return *this;
        }
        /// The most dirty page bytes one write transaction may hold (256 MiB
        /// by default); a larger one spills its dirty pages to the file first (see
        /// libnosql/docs/limitations.md) and fails with nosql::ErrorCode::OutOfMemory only if spilling is turned off.
        Options& dirtyLimit(std::uint64_t bytes)
        {
            dirtyLimit_ = bytes;
            return *this;
        }
        /// Let reads trust a page checksum the process has already verified
        /// since that page was last written, instead of re-hashing every page
        /// on every access. Roughly halves the cost of a point lookup. The
        /// trade is that damage done to the file from outside -- a media or
        /// memory fault -- is noticed on the next verification rather than the
        /// next read; every remembered check expires after `revalidateAfter`
        /// (default one minute), and writes always verify. On by default;
        /// `cacheReadChecksums(false)` verifies every page on every read.
        Options& cacheReadChecksums(bool on = true,
                                    std::chrono::milliseconds revalidateAfter = std::chrono::minutes(1))
        {
            cacheReads_ = on;
            revalidateAfter_ = revalidateAfter;
            return *this;
        }
        /// How long a remembered page check is trusted (see
        /// cacheReadChecksums); zero trusts it for ever.
        Options& revalidateAfter(std::chrono::milliseconds interval)
        {
            revalidateAfter_ = interval;
            return *this;
        }

        /// How long a write transaction waits for another one to finish
        /// before failing with Busy ("database is locked"); the initial value
        /// of PRAGMA busy_timeout. Zero, the default, waits indefinitely.
        Options& busyTimeout(std::chrono::milliseconds wait)
        {
            busyTimeout_ = wait;
            return *this;
        }

        /// Memory an ORDER BY may use before it writes sorted runs to a
        /// temporary file and merges them (64 MiB by default). An ORDER BY
        /// with LIMIT keeps only the rows that can make the cut and does not
        /// need this. PRAGMA temp_store = MEMORY turns spilling off.
        Options& sortMemoryLimit(std::uint64_t bytes)
        {
            sortMemory_ = bytes;
            return *this;
        }

        /// Whether ATTACH may open files (and VACUUM INTO write one, and VACUUM shrink the file). Turn it off for a database served to others: ATTACH takes any path the
        /// process can reach, and creates the file when the database is writable.
        Options& allowAttach(bool on)
        {
            allowAttach_ = on;
            return *this;
        }

        /// Bytes of working memory one statement may use (group tables, DISTINCT key sets, materialized rows); past it
        /// the statement fails instead of the process running out of memory. Row text is not counted, so treat the
        /// figure as approximate. 0 = no limit, the default; MemoryProfile::Compact defaults to 128 MiB.
        Options& statementMemoryLimit(std::uint64_t bytes)
        {
            statementMemory_ = bytes;
            return *this;
        }

        /// Sets the memory figures below (and sortMemoryLimit) from a
        /// profile; any of them set explicitly keeps its explicit value.
        Options& memoryProfile(MemoryProfile profile)
        {
            profile_ = profile;
            return *this;
        }
        /// One-off statement texts kept planned, per Database and per
        /// transaction, so `exec` of the same text in a loop parses and plans
        /// once; and as many discarded prepared statements, so `prepare` of
        /// a text prepared before does not parse it again. 0 turns both off.
        Options& statementCacheSize(std::size_t statements)
        {
            statementCache_ = statements;
            return *this;
        }
        /// Bytes of per-run working memory (group tables, DISTINCT and IN key
        /// sets, sort buffers) a statement keeps for its next run. A run that
        /// needed more frees the excess when it ends.
        Options& scratchRetain(std::uint64_t bytes)
        {
            scratchRetain_ = bytes;
            return *this;
        }
        /// Block size of the arenas that hold each parsed statement's tree.
        Options& arenaBlockSize(std::size_t bytes)
        {
            arenaBlock_ = bytes;
            return *this;
        }

        Database open(const std::filesystem::path& path) const;

    private:
        static constexpr std::uint64_t kUnset = ~std::uint64_t(0);
        MemoryProfile profile_ = MemoryProfile::Balanced;
        std::uint64_t statementCache_ = kUnset;
        std::uint64_t scratchRetain_ = kUnset;
        std::uint64_t arenaBlock_ = kUnset;
        std::uint64_t sortMemory_ = kUnset;
        std::uint64_t statementMemory_ = kUnset;
        std::chrono::milliseconds busyTimeout_{0};
        std::uint64_t maxSize_ = 64ull << 30;
        bool readOnly_ = false;
        bool create_ = true;
        bool allowAttach_ = true;
        bool durable_ = true;
        bool cacheReads_ = true;
        std::chrono::milliseconds revalidateAfter_{60000};
        bool flushDriveCache_ = true;
        bool durabilitySet_ = false;
        nosql::Durability durability_{};
        std::chrono::milliseconds syncInterval_{-1};  ///< negative: libnosql's default
        std::uint64_t pageSize_ = kUnset;
        std::uint64_t initialSize_ = kUnset;
        std::uint64_t growthStep_ = kUnset;
        std::uint64_t bufferCache_ = kUnset;
        std::uint64_t dirtyLimit_ = kUnset;
    };

    static Options configure() { return Options(); }

    Database() noexcept = default;
    Database(Database&&) noexcept = default;
    Database& operator=(Database&&) noexcept = default;
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    ~Database();

    /// Convenience: open with all defaults.
    explicit Database(const std::filesystem::path& path) { *this = configure().open(path); }

    bool valid() const noexcept { return impl_ != nullptr || remote_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }
    /// The file of a local database; the URL of a remote one.
    const std::filesystem::path& path() const;

    /// Opens a remote database served by a sql::remote::SqlSocket at `url`:
    /// "ws://host:port/path", "wss://..." or, for a server on this machine,
    /// "unix:///path/to/socket" (shared memory). The result behaves like a local
    /// Database: exec, prepare, begin, Statement, Transaction, ResultConsumer
    /// and BufsWriter work unchanged, and errors carry the server's codes and
    /// messages. Only env() and Transaction::txn() are local-only and throw
    /// ErrorCode::Unsupported. Throws ErrorCode::Connection when the server
    /// cannot be reached, PermissionDenied when it refuses the credentials,
    /// and Unsupported when libsql was built without SQL_WITH_REMOTE.
    static Database connect(std::string_view url, const RemoteOptions& options = RemoteOptions());
    /// True for a database opened with connect().
    bool remote() const noexcept { return remote_ != nullptr; }

    /// Runs every `;`-separated statement in `text` in one transaction and
    /// returns the result of the last one. Committed on return, rolled back if
    /// anything throws. A batch that contains BEGIN, COMMIT, ROLLBACK,
    /// SAVEPOINT or RELEASE runs SQLite's way instead: each statement outside
    /// an explicit transaction commits on its own, and a transaction opened
    /// with BEGIN stays open across calls until COMMIT or ROLLBACK.
    Result exec(std::string_view text, const Params& params = {});
    Result exec(std::string_view text, const NamedParams& params);
    /// Runs like exec, and returns every result set of the batch in order: the rows of each SELECT, also of the
    /// SELECTs in the stored procedures that the batch calls (a build for the Transact-SQL dialect). A build for
    /// the SQLite dialect, and a remote database, give one result: that of exec. So does a batch with no result set.
    std::vector<Result> execAll(std::string_view text, const Params& params = {});
    std::vector<Result> execAll(std::string_view text, const NamedParams& params);
    /// Like execAll(text, params), but each result goes to `consumer`: begin() and the rows for a result set, then
    /// end(), once per result set of the batch, or once for the last statement when there is none. The result sets
    /// of a Transact-SQL batch reach the consumer after the batch has run. Returns the rows changed by the last
    /// result.
    std::uint64_t execAll(std::string_view text, const Params& params, ResultConsumer& consumer);
    std::uint64_t execAll(std::string_view text, const NamedParams& params, ResultConsumer& consumer);
    /// Runs like exec(text, params): the same statements, transactions and
    /// errors. But the rows of the last statement go to `consumer` as they are
    /// produced instead of into a Result, so a writer can encode them into its
    /// own format (JSON, CSV, sql::BufsWriter) without a Value per cell in
    /// between. Earlier statements of the text run as usual and their rows are
    /// dropped. `consumer` sees begin() (when the statement has columns), each
    /// row, then end(); an exception from the statement or from the consumer
    /// propagates, and end() is not called. Returns the rows changed by the
    /// last statement.
    std::uint64_t exec(std::string_view text, const Params& params, ResultConsumer& consumer);
    std::uint64_t exec(std::string_view text, const NamedParams& params, ResultConsumer& consumer);

    /// Parse `text` now so that running it later costs no parsing. Worth it for
    /// anything that runs in a loop; `exec` is fine for one-offs.
    Statement prepare(std::string_view text);

    /// Open a transaction spanning several `exec` calls. Only one write
    /// transaction may be live at a time, so this blocks until any other one
    /// finishes.
    Transaction begin();
    /// A transaction that only reads. It takes a snapshot instead of the
    /// writer slot, so it neither blocks nor is blocked, and it rejects any
    /// statement that would write.
    Transaction beginRead() const;

    /// A read-only handle on the same open store, for another thread. It
    /// shares the file, mapping and lock (no second open) but owns its own
    /// schema cache and statements, so a `Database` per thread needs no
    /// external locking: readers run concurrently with each other and with the
    /// writer, each on a snapshot. `exec`, `prepare` and `begin` on it reject
    /// anything that writes with `ErrorCode::ReadOnly`. It stays usable after
    /// the `Database` it came from is closed.
    ///
    /// A single `Database` (or `Statement`) is still not safe to use from two
    /// threads at once; hand each thread its own reader.
    Database openReader() const;

    /// A writable handle on the same open store, for another thread or session:
    /// it shares the file, mapping and lock like openReader(), but may write.
    /// Writers on all handles take turns on the store's writer slot (a writer
    /// waits up to busy_timeout, then fails with ErrorCode::Busy); readers never
    /// wait. A handle of a read-only database is read-only. Safe to call from
    /// any thread while other threads use this Database.
    Database openHandle() const;

    /// Rows changed by the most recent INSERT, UPDATE or DELETE on this handle.
    std::int64_t changes() const;
    /// Rows changed since the handle was opened, triggers included.
    std::int64_t totalChanges() const;
    /// Rowid of the most recent successful INSERT into a rowid table.
    std::int64_t lastInsertRowid() const;
    /// True while a transaction opened with SQL BEGIN or SAVEPOINT is open.
    bool inTransaction() const;
    /// True while that transaction has written: it holds the writer slot until it ends, and other writers wait.
    bool holdsWriter() const;
    /// True when nothing a session could have left on this handle remains: no temp store, no
    /// attached database and every connection PRAGMA at its default. A pool reuses only these.
    bool pristine() const;
    /// How long a writer waits for the writer slot (PRAGMA busy_timeout); zero waits indefinitely.
    std::chrono::milliseconds busyTimeout() const;
    void setBusyTimeout(std::chrono::milliseconds wait);
    /// Bytes of working memory one statement may use (PRAGMA hard_heap_limit); zero is no limit.
    std::uint64_t statementMemoryLimit() const;
    void setStatementMemoryLimit(std::uint64_t bytes);
    /// Turns ATTACH, DETACH, VACUUM and VACUUM INTO on or off for this handle (see Options::allowAttach()).
    void allowFileStatements(bool on);
    /// Asks the statement running on this handle (from another thread) to stop
    /// with ErrorCode::Interrupted at its next row.
    void interrupt();

    /// Adds the SQL function `name` to this handle, for `argCount` arguments (-1: any number, at most 127). It
    /// takes the place of a built-in or an earlier function with the same name and argument count. Statements
    /// prepared before see it at their next run. Handles from openReader() and openHandle() have their own
    /// functions. Fails with ErrorCode::Busy while a statement of this handle runs.
    void createFunction(std::string_view name, int argCount, ScalarFunction fn, FunctionOptions options = {});
    /// The same for an aggregate function: `make` gives the state for one group.
    void createAggregate(std::string_view name, int argCount, AggregateFactory make, FunctionOptions options = {});
    /// Removes a function made by createFunction() or createAggregate(); false if there is none.
    bool removeFunction(std::string_view name, int argCount);

    /// Adds the collation `name`, or replaces it, for every connection of this process: `COLLATE name` then works
    /// in comparisons, ORDER BY, GROUP BY, DISTINCT, joins and column definitions. It cannot order a PRIMARY KEY,
    /// a UNIQUE constraint or an index, because stored keys must mean the same in every process. A collation
    /// remembers each distinct text it grouped or sorted until it is replaced or removed. Safe from any thread.
    static void createCollation(std::string_view name, CollationFunction compare);
    /// Removes a collation made by createCollation(); false if there is none.
    static bool removeCollation(std::string_view name);

    /// Sets (or, with an empty function, clears) the function called after each row this handle writes.
    void setUpdateHook(UpdateHook hook);
    /// Sets the function called before a write transaction of this handle commits. When it returns false the
    /// transaction rolls back and the commit fails with ErrorCode::ConstraintViolation.
    void setCommitHook(std::function<bool()> hook);
    /// Sets the function called after a write transaction of this handle rolled back.
    void setRollbackHook(std::function<void()> hook);
    /// Sets the function that gets the messages of a batch: PRINT, and RAISERROR below severity 11 (Transact-SQL
    /// builds, SQL_DIALECT=mssql). Not for a remote database.
    void setMessageHook(std::function<void(std::string_view)> hook);

    std::vector<std::string> tables() const;
    TableInfo table(std::string_view name) const;
    /// Every index, or only those on `table` when a name is given.
    std::vector<IndexInfo> indexes(std::string_view table = {}) const;

    /// The libnosql store underneath, so other libnosql layers can share the
    /// file with the tables: `nosql::BlobStorage::open(db.env(), "images")`
    /// keeps bulk payloads in a side-car archive whose index lives in this
    /// database. Borrowed: valid while this Database is open, so close it
    /// only after everything built on the Env is gone. Sub-database names
    /// used by libsql itself are reserved; pick your own.
    nosql::Env& env() const;

    /// Releases idle cached statements, pooled transactions, and unused pool pages.
    void releaseMemory();

    /// A local database closes its store; a remote one says goodbye to the
    /// server and closes the connection (its statements and transactions
    /// become unusable).
    void close();

private:
    std::shared_ptr<internal::DatabaseImpl> impl_;
    std::shared_ptr<internal::RemoteSession> remote_;  ///< connect(): the session
};

/// Library version, as "major.minor.year.monthday", for example "1.0.26.1206".
const char* version() noexcept;

/// The SQL dialect that this build reads: "sqlite" or "mssql" (the CMake value SQL_DIALECT).
const char* dialect() noexcept;

/// True when `text` ends with a complete SQL statement: a `;` that is outside
/// quotes, comments and CREATE TRIGGER bodies (sqlite3_complete).
bool complete(std::string_view text);

}  // namespace sql

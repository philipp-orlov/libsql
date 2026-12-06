// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libsql -- the Tabular Data Stream (TDS) protocol of Microsoft SQL Server, versions 7.2 to 7.4: the messages that a
// server reads (PRELOGIN, LOGIN7, SQL batch, RPC, transaction manager requests) and the tokens that it writes. No
// sockets here: src/tds/server.cpp moves the bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "sql/sql.hpp"

namespace sql::tds {

enum PacketType : std::uint8_t
{
    kSqlBatch = 1,
    kRpc = 3,
    kReply = 4,
    kAttention = 6,
    kBulkLoad = 7,
    kTransaction = 14,
    kLogin7 = 16,
    kSspi = 17,
    kPrelogin = 18,
};

enum PacketStatus : std::uint8_t
{
    kEndOfMessage = 0x01,
    kIgnore = 0x02,
    kResetConnection = 0x08,
    kResetConnectionSkipTran = 0x10,
};

constexpr std::size_t kHeaderSize = 8;
constexpr std::size_t kMinPacketSize = 512;
constexpr std::size_t kMaxPacketSize = 32767;

enum Encryption : std::uint8_t
{
    kEncryptOff = 0,
    kEncryptOn = 1,
    kEncryptNotSupported = 2,
    kEncryptRequired = 3,
};

/// TDS versions as LOGIN7 and LOGINACK give them.
constexpr std::uint32_t kTds72 = 0x72090002;
constexpr std::uint32_t kTds74 = 0x74000004;
constexpr std::uint32_t kTds80 = 0x08000000;

/// Tokens of the reply stream.
enum Token : std::uint8_t
{
    kReturnStatus = 0x79,
    kColMetadata = 0x81,
    kError = 0xAA,
    kInfo = 0xAB,
    kReturnValue = 0xAC,
    kLoginAck = 0xAD,
    kFeatureExtAck = 0xAE,
    kRow = 0xD1,
    kEnvChange = 0xE3,
    kDone = 0xFD,
    kDoneProc = 0xFE,
    kDoneInProc = 0xFF,
};

enum DoneStatus : std::uint16_t
{
    kDoneFinal = 0x00,
    kDoneMore = 0x01,
    kDoneError = 0x02,
    kDoneCount = 0x10,
    kDoneAttention = 0x20,
};

enum EnvChangeType : std::uint8_t
{
    kEnvDatabase = 1,
    kEnvLanguage = 2,
    kEnvPacketSize = 4,
    kEnvCollation = 7,
    kEnvBeginTransaction = 8,
    kEnvCommitTransaction = 9,
    kEnvRollbackTransaction = 10,
    kEnvResetConnection = 18,
};

/// Requests of a transaction manager message (packet type 14).
enum TransactionRequestType : std::uint16_t
{
    kTmGetDtcAddress = 0,
    kTmPropagate = 1,
    kTmBegin = 5,
    kTmPromote = 6,
    kTmCommit = 7,
    kTmRollback = 8,
    kTmSave = 9,
};

/// The data types of TYPE_INFO.
enum DataType : std::uint8_t
{
    kNull = 0x1F,
    kInt1 = 0x30,
    kBit = 0x32,
    kInt2 = 0x34,
    kInt4 = 0x38,
    kDatetime4 = 0x3A,
    kFloat4 = 0x3B,
    kMoney = 0x3C,
    kDatetime = 0x3D,
    kFloat8 = 0x3E,
    kMoney4 = 0x7A,
    kInt8 = 0x7F,
    kGuid = 0x24,
    kIntN = 0x26,
    kDecimal = 0x37,
    kNumeric = 0x3F,
    kBitN = 0x68,
    kDecimalN = 0x6A,
    kNumericN = 0x6C,
    kFloatN = 0x6D,
    kMoneyN = 0x6E,
    kDatetimeN = 0x6F,
    kDateN = 0x28,
    kTimeN = 0x29,
    kDatetime2N = 0x2A,
    kDatetimeOffsetN = 0x2B,
    kBigVarBinary = 0xA5,
    kBigVarChar = 0xA7,
    kBigBinary = 0xAD,
    kBigChar = 0xAF,
    kNVarChar = 0xE7,
    kNChar = 0xEF,
    kXml = 0xF1,
    kText = 0x23,
    kImage = 0x22,
    kNText = 0x63,
};

/// The collation of every text that the server sends: SQL_Latin1_General_CP1_CI_AS.
extern const std::uint8_t kCollation[5];

/// The bytes of a message, read from the start. A read past the end sets failed() and gives zeros.
class Reader
{
public:
    Reader(const std::uint8_t* data, std::size_t size) : p_(data), end_(data + size) {}
    std::uint8_t u8();
    std::uint16_t u16();
    std::uint32_t u32();
    std::uint64_t u64();
    /// `count` bytes; null when fewer are left.
    const std::uint8_t* bytes(std::size_t count);
    /// `units` UTF-16 code units as UTF-8.
    std::string utf16(std::size_t units);
    std::string bVarChar() { return utf16(u8()); }
    std::string usVarChar() { return utf16(u16()); }
    std::size_t left() const noexcept { return std::size_t(end_ - p_); }
    bool atEnd() const noexcept { return p_ >= end_; }
    bool failed() const noexcept { return failed_; }
    std::uint8_t peek() const noexcept { return p_ < end_ ? *p_ : 0; }

private:
    const std::uint8_t* p_;
    const std::uint8_t* end_;
    bool failed_ = false;
};

/// UTF-16LE bytes as UTF-8.
std::string utf8FromUtf16(const std::uint8_t* data, std::size_t bytes);

// ------------------------------------------------------------- requests ----

struct Prelogin
{
    std::uint8_t encryption = kEncryptOff;
};
bool parsePrelogin(const std::uint8_t* data, std::size_t size, Prelogin& out);
/// The payload of the reply: the version, `encryption`, no instance, no MARS.
std::vector<std::uint8_t> preloginReply(std::uint8_t encryption);

struct Login7
{
    std::uint32_t tdsVersion = 0;
    std::uint32_t packetSize = 0;
    std::string hostName, userName, password, appName, serverName, language, database;
    bool integratedSecurity = false;  ///< SSPI: Windows authentication
    bool featureExtension = false;    ///< the client asked for features (FEATUREEXT)
};
bool parseLogin7(const std::uint8_t* data, std::size_t size, Login7& out);

/// The type of a parameter as the client wrote it (TYPE_INFO).
struct TypeInfo
{
    std::uint8_t type = 0;
    std::uint32_t maxLength = 0;
    std::uint8_t precision = 0;
    std::uint8_t scale = 0;
};

/// The Transact-SQL name of a TYPE_INFO, for DECLARE: "INT", "NVARCHAR(40)", "DECIMAL(18, 2)", ...
std::string sqlTypeName(const TypeInfo& type);

struct Param
{
    std::string name;  ///< with its @; empty for a parameter given by position
    bool output = false;
    TypeInfo type;
    Value value;
};

struct RpcCall
{
    std::string name;          ///< the procedure; empty when procId names it
    std::uint16_t procId = 0;  ///< see ProcId
    std::vector<Param> params;
};

enum ProcId : std::uint16_t
{
    kSpExecuteSql = 10,
    kSpPrepare = 11,
    kSpExecute = 12,
    kSpPrepExec = 13,
    kSpUnprepare = 15,
};

/// The text of a SQL batch message.
bool parseSqlBatch(const std::uint8_t* data, std::size_t size, std::string& text);
/// The calls of an RPC message. False with `error` for a message that is malformed or uses a type that this server
/// does not read.
bool parseRpc(const std::uint8_t* data, std::size_t size, std::vector<RpcCall>& calls, std::string& error);

struct TransactionRequest
{
    std::uint16_t type = 0;
    std::string name;
    bool beginAfter = false;  ///< COMMIT or ROLLBACK, then BEGIN a new transaction
};
bool parseTransactionRequest(const std::uint8_t* data, std::size_t size, TransactionRequest& out);

// -------------------------------------------------------------- replies ----

/// The wire type of a result column (see describe()).
enum class Kind : std::uint8_t
{
    TinyInt,
    SmallInt,
    Int,
    BigInt,
    Bit,
    Real,
    Float,
    Decimal,        ///< DECIMAL(precision, scale)
    Money,
    SmallMoney,
    Text,           ///< NVARCHAR(4000)
    TextMax,        ///< NVARCHAR(MAX)
    Binary,         ///< VARBINARY(8000)
    BinaryMax,      ///< VARBINARY(MAX)
    Datetime,       ///< DATETIME
    SmallDatetime,  ///< SMALLDATETIME
    Datetime2,      ///< DATETIME2(7)
    Date,
    Time,           ///< TIME(7)
    Guid,           ///< UNIQUEIDENTIFIER
};

struct Column
{
    std::string name;
    Kind kind = Kind::Int;
    std::uint8_t precision = 0, scale = 0;  ///< Kind::Decimal
};

/// The type of a column from its declaration ("DECIMAL(18,2)", "NVARCHAR(40)"); false for a declaration that maps
/// to no wire type. A text type gives Kind::Text: describe() picks Kind::TextMax for long values.
bool declaredKind(std::string_view declaration, Column& out);
/// True when `value` can go to the client in the type of `column` (NULL always can).
bool fits(const Column& column, const Value& value);
/// The columns of a result set. A column gets the type of its declaration when all of its values fit that type; an
/// expression, and a column with a value that does not fit, get the narrowest type that holds all of its values.
std::vector<Column> describe(const Result& result);

/// Writes the tokens of a reply.
class TokenWriter
{
public:
    explicit TokenWriter(std::vector<std::uint8_t>& out) : out_(out) {}
    /// The bytes written so far: where the next token starts.
    std::size_t size() const noexcept { return out_.size(); }

    void envChange(std::uint8_t type, std::string_view newValue, std::string_view oldValue);
    void envChangeBinary(std::uint8_t type, const std::uint8_t* newValue, std::size_t newSize,
                         const std::uint8_t* oldValue, std::size_t oldSize);
    void loginAck(std::uint32_t tdsVersion, std::string_view programName);
    void featureExtAck();
    /// An ERROR token, or with `error` false an INFO token (PRINT).
    void message(bool error, std::int32_t number, std::uint8_t state, std::uint8_t severity, std::string_view text,
                 std::string_view server, std::string_view procedure = {}, std::uint32_t line = 1);
    void done(std::uint8_t token, std::uint16_t status, std::uint16_t command, std::uint64_t rows);
    void colMetadata(const std::vector<Column>& columns);
    void row(const std::vector<Column>& columns, const Value* values, std::size_t count);
    void returnStatus(std::int32_t status);
    /// An OUTPUT parameter, in the type that the client gave it when the server can write that type, else in the
    /// type of the value.
    void returnValue(std::uint16_t ordinal, std::string_view name, const TypeInfo& type, const Value& value);

private:
    void u8(std::uint8_t v) { out_.push_back(v); }
    void u16(std::uint16_t v);
    void u32(std::uint32_t v);
    void u64(std::uint64_t v);
    void utf16(std::string_view text);  ///< UTF-16LE, no length
    void bVarChar(std::string_view text);
    void usVarChar(std::string_view text);
    void typeInfo(const Column& column);
    void value(const Column& column, const Value& v);
    void decimal(std::uint8_t precision, std::uint8_t scale, const Value& v);
    void plp(const std::uint8_t* data, std::size_t size);
    bool typedValue(const TypeInfo& type, const Value& v);
    std::size_t mark();          ///< a u16 length, filled in later
    void fill(std::size_t at);   ///< the length of what came after `at`
    std::vector<std::uint8_t>& out_;
};

/// Appends `payload` as a message of packets of at most `packetSize` bytes, the last with END OF MESSAGE.
void appendPackets(std::vector<std::uint8_t>& out, std::uint8_t type, const std::uint8_t* payload, std::size_t size,
                   std::size_t packetSize, std::uint16_t spid);

}  // namespace sql::tds

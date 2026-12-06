// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The TDS server (include/sql/tds/server.hpp) against a small client written here: login, batches, result sets,
// RPC with OUTPUT values, transactions, messages, errors and attention. The clients of SQL Server themselves
// (Microsoft.Data.SqlClient, python-tds) are tried by hand: see docs/mssql.md.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "sql/tds/server.hpp"
#include "sql_test.hpp"
#include "sys/net.hpp"
#include "tds/protocol.hpp"

using namespace sql;
using Bytes = std::vector<std::uint8_t>;

namespace {

const sys::Pal pal;

void put16(Bytes& b, std::uint16_t v)
{
    b.push_back(std::uint8_t(v));
    b.push_back(std::uint8_t(v >> 8));
}

void put32(Bytes& b, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        b.push_back(std::uint8_t(v >> (8 * i)));
}

void putUtf16(Bytes& b, const std::string& ascii)
{
    for (const char c : ascii)
        put16(b, std::uint8_t(c));
}

void putBVarChar(Bytes& b, const std::string& ascii)
{
    b.push_back(std::uint8_t(ascii.size()));
    putUtf16(b, ascii);
}

/// ALL_HEADERS with one transaction descriptor header.
Bytes allHeaders()
{
    Bytes b;
    put32(b, 22);
    put32(b, 18);
    put16(b, 2);
    for (int i = 0; i < 8; ++i)
        b.push_back(0);
    put32(b, 1);
    return b;
}

Bytes prelogin()
{
    Bytes b = {0, 0, 11, 0, 6, 1, 0, 17, 0, 1, 0xFF, 16, 0, 0, 0, 0, 0, tds::kEncryptNotSupported};
    return b;
}

Bytes login7(const std::string& user, const std::string& password)
{
    const std::string fields[9] = {"testhost", user, password, "test_tds", "", "", "test", "", ""};
    Bytes b(94, 0);
    auto at32 = [&](std::size_t at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            b[at + i] = std::uint8_t(v >> (8 * i));
    };
    at32(4, tds::kTds74);
    at32(8, 4096);
    std::size_t offset = 94;
    for (int i = 0; i < 9; ++i) {
        b[36 + i * 4] = std::uint8_t(offset);
        b[37 + i * 4] = std::uint8_t(offset >> 8);
        b[38 + i * 4] = std::uint8_t(fields[i].size());
        offset += fields[i].size() * 2;
    }
    for (int i = 0; i < 9; ++i) {
        for (const char c : fields[i]) {
            std::uint8_t lo = std::uint8_t(c), hi = 0;
            if (i == 2) {  // the password: halves swapped, then XOR 0xA5
                lo = std::uint8_t(((lo << 4) | (lo >> 4)) ^ 0xA5);
                hi = 0xA5;
            }
            b.push_back(lo);
            b.push_back(hi);
        }
    }
    at32(0, std::uint32_t(b.size()));
    return b;
}

Bytes batch(const std::string& text)
{
    Bytes b = allHeaders();
    putUtf16(b, text);
    return b;
}

void putNVarChar(Bytes& b, const std::string& name, const std::string& value)
{
    putBVarChar(b, name);
    b.push_back(0);
    b.push_back(tds::kNVarChar);
    put16(b, 8000);
    b.insert(b.end(), tds::kCollation, tds::kCollation + 5);
    put16(b, std::uint16_t(value.size() * 2));
    putUtf16(b, value);
}

void putInt(Bytes& b, const std::string& name, bool output, const std::int32_t* value)
{
    putBVarChar(b, name);
    b.push_back(output ? 1 : 0);
    b.push_back(tds::kIntN);
    b.push_back(4);
    if (value) {
        b.push_back(4);
        put32(b, std::uint32_t(*value));
    } else {
        b.push_back(0);
    }
}

Bytes transaction(std::uint16_t type)
{
    Bytes b = allHeaders();
    put16(b, type);
    if (type == tds::kTmBegin)
        b.push_back(0);  // the isolation level
    b.push_back(0);      // no name
    if (type != tds::kTmBegin)
        b.push_back(0);  // no BEGIN after it
    return b;
}

/// A connection, with blocking calls.
class Client
{
public:
    explicit Client(std::uint16_t port)
    {
        socket_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(socket_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0)
            tst::fail(__FILE__, __LINE__, "cannot connect");
    }
    ~Client() { sys::closeSocket(socket_); }

    void send(std::uint8_t type, const Bytes& payload)
    {
        Bytes packets;
        tds::appendPackets(packets, type, payload.data(), payload.size(), 4096, 0);
        std::size_t at = 0;
        while (at < packets.size()) {
            const auto n = ::send(socket_, reinterpret_cast<const char*>(packets.data() + at), int(packets.size() - at), 0);
            if (n <= 0)
                tst::fail(__FILE__, __LINE__, "send failed");
            at += std::size_t(n);
        }
    }

    /// The payload of the next message; empty when the server closed the connection.
    Bytes receive()
    {
        Bytes payload;
        for (;;) {
            std::uint8_t header[8];
            if (!read(header, 8))
                return payload;
            const std::size_t length = std::size_t(header[2]) << 8 | header[3];
            const std::size_t at = payload.size();
            payload.resize(at + length - 8);
            if (!read(payload.data() + at, length - 8))
                return Bytes();
            if (header[1] & tds::kEndOfMessage)
                return payload;
        }
    }

    /// The trace of the reply to a message (see trace()).
    std::string ask(std::uint8_t type, const Bytes& payload);

    void login(const std::string& password = "pw")
    {
        send(tds::kPrelogin, prelogin());
        receive();
        send(tds::kLogin7, login7("sa", password));
    }

private:
    bool read(std::uint8_t* p, std::size_t n)
    {
        while (n) {
            const auto got = ::recv(socket_, reinterpret_cast<char*>(p), int(n), 0);
            if (got <= 0)
                return false;
            p += got;
            n -= std::size_t(got);
        }
        return true;
    }
    sys::socket_t socket_;
};

struct ColumnType
{
    std::uint8_t type = 0;
    std::uint32_t maxLength = 0;
    std::uint8_t scale = 0;
};

ColumnType readType(tds::Reader& r)
{
    ColumnType t;
    t.type = r.u8();
    switch (t.type) {
        case tds::kIntN:
        case tds::kBitN:
        case tds::kFloatN:
        case tds::kMoneyN:
        case tds::kDatetimeN:
        case tds::kGuid: t.maxLength = r.u8(); break;
        case tds::kDateN: break;
        case tds::kTimeN: t.scale = r.u8(); break;
        case tds::kDecimalN:
            t.maxLength = r.u8();
            r.u8();
            t.scale = r.u8();
            break;
        case tds::kDatetime2N: t.scale = r.u8(); break;
        case tds::kNVarChar:
            t.maxLength = r.u16();
            r.bytes(5);
            break;
        case tds::kBigVarBinary: t.maxLength = r.u16(); break;
        default: tst::fail(__FILE__, __LINE__, "unexpected type " + std::to_string(t.type));
    }
    return t;
}

std::string readValue(tds::Reader& r, const ColumnType& t)
{
    if (t.type == tds::kNVarChar || t.type == tds::kBigVarBinary) {
        std::string bytes;
        if (t.maxLength == 0xFFFF) {
            if (r.u64() == ~std::uint64_t(0))
                return "NULL";
            for (std::uint32_t chunk = r.u32(); chunk; chunk = r.u32())
                bytes.append(reinterpret_cast<const char*>(r.bytes(chunk)), chunk);
        } else {
            const std::uint16_t n = r.u16();
            if (n == 0xFFFF)
                return "NULL";
            bytes.assign(reinterpret_cast<const char*>(r.bytes(n)), n);
        }
        if (t.type == tds::kNVarChar)
            return "'" + tds::utf8FromUtf16(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()) + "'";
        std::string hex = "0x";
        for (const char c : bytes) {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%02X", unsigned(static_cast<std::uint8_t>(c)));
            hex += buf;
        }
        return hex;
    }
    const std::uint8_t n = r.u8();
    if (n == 0)
        return "NULL";
    const std::uint8_t* p = r.bytes(n);
    std::uint64_t v = 0;
    auto le = [&](int from, int count) {
        std::uint64_t x = 0;
        for (int i = from + count - 1; i >= from; --i)
            x = (x << 8) | p[i];
        return x;
    };
    if (t.type != tds::kDecimalN && t.type != tds::kGuid)
        v = le(0, t.type == tds::kDatetime2N ? 5 : t.type == tds::kMoneyN ? 0 : n);
    char buf[64];
    switch (t.type) {
        case tds::kIntN:
            if (n == 1)
                return std::to_string(v);
            if (n == 2)
                return std::to_string(std::int16_t(v));
            if (n == 4)
                return std::to_string(std::int32_t(v));
            return std::to_string(std::int64_t(v));
        case tds::kBitN: return std::to_string(v);
        case tds::kFloatN: {
            if (n == 4) {
                float f;
                const std::uint32_t bits = std::uint32_t(v);
                std::memcpy(&f, &bits, 4);
                std::snprintf(buf, sizeof buf, "%g", double(f));
            } else {
                double d;
                std::memcpy(&d, &v, 8);
                std::snprintf(buf, sizeof buf, "%g", d);
            }
            return buf;
        }
        case tds::kDecimalN: {
            std::string digits = std::to_string(le(1, 8));
            while (digits.size() <= t.scale)
                digits.insert(0, "0");
            if (t.scale)
                digits.insert(digits.size() - t.scale, ".");
            return (p[0] ? "" : "-") + digits;
        }
        case tds::kMoneyN: {
            const std::int64_t m = n == 8 ? std::int64_t((le(0, 4) << 32) | le(4, 4)) : std::int32_t(le(0, 4));
            std::snprintf(buf, sizeof buf, "%.4f", double(m) / 10000);
            return buf;
        }
        case tds::kDatetimeN: return "days1900:" + std::to_string(le(0, 4)) + "/ticks:" + std::to_string(le(4, 4));
        case tds::kDateN: return "days:" + std::to_string(v);
        case tds::kTimeN: return "time:" + std::to_string(v);
        case tds::kDatetime2N: return "days:" + std::to_string(le(5, 3)) + "/time:" + std::to_string(v);
        case tds::kGuid: {
            std::string hex;
            for (int i = 0; i < 16; ++i) {
                std::snprintf(buf, sizeof buf, "%02X", p[i]);
                hex += buf;
            }
            return hex;
        }
        default: return "?";
    }
}

/// The tokens of a reply as text: "LOGINACK", "COLS(a,b)", "ROW(1|'x')", "DONE:2" (a count), "+" (MORE), "!"
/// (ERROR), "@" (ATTENTION), "ERROR208", "INFO0:text", "STATUS0", "OUT@o=5", "ENV8".
std::string trace(const Bytes& reply)
{
    tds::Reader r(reply.data(), reply.size());
    std::vector<ColumnType> columns;
    std::string out;
    auto add = [&](const std::string& s) { out += (out.empty() ? "" : " ") + s; };
    while (!r.atEnd() && !r.failed()) {
        const std::uint8_t token = r.u8();
        switch (token) {
            case tds::kEnvChange: {
                const std::uint16_t n = r.u16();
                const std::uint8_t* p = r.bytes(n);
                add("ENV" + std::to_string(p ? p[0] : 0));
                break;
            }
            case tds::kError:
            case tds::kInfo: {
                const std::uint16_t n = r.u16();
                tds::Reader m(r.bytes(n), n);
                const std::uint32_t number = m.u32();
                m.u8();
                m.u8();
                const std::string text = m.usVarChar();
                add(token == tds::kError ? "ERROR" + std::to_string(number) : "INFO" + std::to_string(number) + ":" + text);
                break;
            }
            case tds::kLoginAck: r.bytes(r.u16()); add("LOGINACK"); break;
            case tds::kFeatureExtAck: r.u8(); add("FEATUREEXTACK"); break;
            case tds::kColMetadata: {
                const std::uint16_t count = r.u16();
                columns.clear();
                std::string names;
                for (std::uint16_t i = 0; i < count; ++i) {
                    r.u32();
                    r.u16();
                    columns.push_back(readType(r));
                    names += (i ? "," : "") + r.bVarChar();
                }
                add("COLS(" + names + ")");
                break;
            }
            case tds::kRow: {
                std::string values;
                for (std::size_t i = 0; i < columns.size(); ++i)
                    values += (i ? "|" : "") + readValue(r, columns[i]);
                add("ROW(" + values + ")");
                break;
            }
            case tds::kDone:
            case tds::kDoneProc:
            case tds::kDoneInProc: {
                const std::uint16_t status = r.u16();
                r.u16();
                const std::uint64_t rows = r.u64();
                std::string s = token == tds::kDone ? "DONE" : token == tds::kDoneProc ? "DONEPROC" : "DONEINPROC";
                if (status & tds::kDoneCount)
                    s += ":" + std::to_string(rows);
                if (status & tds::kDoneMore)
                    s += "+";
                if (status & tds::kDoneError)
                    s += "!";
                if (status & tds::kDoneAttention)
                    s += "@";
                add(s);
                break;
            }
            case tds::kReturnStatus: add("STATUS" + std::to_string(std::int32_t(r.u32()))); break;
            case tds::kReturnValue: {
                r.u16();
                const std::string name = r.bVarChar();
                r.u8();
                r.u32();
                r.u16();
                const ColumnType t = readType(r);
                add("OUT" + name + "=" + readValue(r, t));
                break;
            }
            default: add("?" + std::to_string(token)); return out;
        }
    }
    return out;
}

std::string Client::ask(std::uint8_t type, const Bytes& payload)
{
    send(type, payload);
    return trace(receive());
}

struct Served
{
    explicit Served(const char* tag, const std::string& password = "pw") : scratch(tag), db(scratch.file("tds.sqldb"))
    {
        tds::ServerOptions options;
        options.port = 0;
        options.password = password;
        options.workers = 2;
        server = std::make_unique<tds::Server>(db, options);
        server->start();
    }
    tst::Scratch scratch;
    Database db;
    std::unique_ptr<tds::Server> server;
};

}  // namespace

TEST(loginGivesTheDatabaseAndTheVersion)
{
    Served s("tds-login");
    Client c(s.server->port());
    c.login();
    CHECK_EQ(trace(c.receive()), std::string("ENV1 INFO5701:Changed database context to 'tds'. ENV7 ENV2 LOGINACK ENV4 DONE"));
}

TEST(aWrongPasswordIsRefused)
{
    Served s("tds-password");
    Client c(s.server->port());
    c.login("nope");
    CHECK_EQ(trace(c.receive()), std::string("ERROR18456 DONE!"));
    CHECK(c.receive().empty());  // and the server closes the connection
}

TEST(batchesGiveTheirResultSets)
{
    Served s("tds-batch");
    Client c(s.server->port());
    c.login();
    c.receive();
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("CREATE TABLE t (id INT PRIMARY KEY, name NVARCHAR(20), big BIGINT)")),
             std::string("DONE"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("INSERT INTO t VALUES (1, N'Ann', 5000000000), (2, NULL, NULL)")),
             std::string("DONE:2"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT id, name, big, 2.5 AS r FROM t ORDER BY id")),
             std::string("COLS(id,name,big,r) ROW(1|'Ann'|5000000000|2.5) ROW(2|NULL|NULL|2.5) DONE:2"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT 1 AS a; SELECT N'x' AS b")),
             std::string("COLS(a) ROW(1) DONE:1+ COLS(b) ROW('x') DONE:1"));
    std::string ab;  // longer than NVARCHAR(4000): NVARCHAR(MAX)
    for (int i = 0; i < 3000; ++i)
        ab += "ab";
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT REPLICATE('ab', 3000) AS long")), "COLS(long) ROW('" + ab + "') DONE:1");
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SET NOCOUNT ON")), std::string("DONE"));
}

TEST(columnsGetTheTypesOfTheirDeclarations)
{
    Served s("tds-types");
    Client c(s.server->port());
    c.login();
    c.receive();
    c.ask(tds::kSqlBatch, batch("CREATE TABLE t (i TINYINT, s SMALLINT, b BIT, r REAL, d DECIMAL(10,2), m MONEY, "
                                "dt DATETIME, d2 DATETIME2, da DATE, ti TIME, g UNIQUEIDENTIFIER, v VARBINARY(10), "
                                "n NVARCHAR(10))"));
    c.ask(tds::kSqlBatch, batch("INSERT INTO t VALUES (7, -3, 1, 1.5, 12.5, 3.25, '2024-07-04 10:00:00.000', "
                                "'2024-07-04 10:00:00', '2024-07-04', '10:30:00', "
                                "'6F9619FF-8B86-D011-B42D-00C04FC964FF', X'0102', 42), "
                                "(NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL)"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT * FROM t")),
             std::string("COLS(i,s,b,r,d,m,dt,d2,da,ti,g,v,n) ROW(7|-3|1|1.5|12.50|3.2500|days1900:45475/ticks:10800000|"
                         "days:739070/time:360000000000|days:739070|time:378000000000|FF19966F868B11D0B42D00C04FC964FF|0x0102|'42') "
                         "ROW(NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL|NULL) DONE:2"));
    // A value that its declaration cannot carry: the column gets the type of its values.
    c.ask(tds::kSqlBatch, batch("CREATE TABLE u (i INT, d DATETIME); INSERT INTO u VALUES (1, 'soon'), (2, NULL)"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT i, d, i * 2 AS twice FROM u ORDER BY i")),
             std::string("COLS(i,d,twice) ROW(1|'soon'|2) ROW(2|NULL|4) DONE:2"));
    c.ask(tds::kSqlBatch, batch("INSERT INTO u VALUES ('x', NULL)"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT i FROM u ORDER BY i")),
             std::string("COLS(i) ROW('1') ROW('2') ROW('x') DONE:3"));
}

TEST(errorsAndMessagesAreTokens)
{
    Served s("tds-errors");
    Client c(s.server->port());
    c.login();
    c.receive();
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT * FROM nosuch")), std::string("ERROR208 DONE!"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("PRINT 'hello'; SELECT 7 AS n")),
             std::string("INFO0:hello COLS(n) ROW(7) DONE:1"));
}

TEST(sp_executesqlTakesParametersAndGivesOutputValues)
{
    Served s("tds-rpc");
    Client c(s.server->port());
    c.login();
    c.receive();
    Bytes rpc = allHeaders();
    put16(rpc, 0xFFFF);
    put16(rpc, tds::kSpExecuteSql);
    put16(rpc, 0);
    putNVarChar(rpc, "", "SELECT @p + 1 AS next; SET @o = @p * 10");
    putNVarChar(rpc, "", "@p INT, @o INT OUTPUT");
    const std::int32_t four = 4;
    putInt(rpc, "@p", false, &four);
    putInt(rpc, "@o", true, nullptr);
    CHECK_EQ(c.ask(tds::kRpc, rpc), std::string("COLS(next) ROW(5) DONEINPROC:1+ STATUS0 OUT@o=40 DONEPROC"));
}

TEST(storedProceduresGiveTheirStatusAndOutputValues)
{
    Served s("tds-proc");
    Client c(s.server->port());
    c.login();
    c.receive();
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("CREATE PROCEDURE dbo.Twice @n INT, @r INT OUTPUT AS BEGIN SET @r = @n * 2; "
                                         "RETURN 3 END")),
             std::string("DONE"));
    Bytes rpc = allHeaders();
    put16(rpc, 9);
    putUtf16(rpc, "dbo.Twice");
    put16(rpc, 0);
    const std::int32_t value = 21;
    putInt(rpc, "@n", false, &value);
    putInt(rpc, "@r", true, nullptr);
    CHECK_EQ(c.ask(tds::kRpc, rpc), std::string("STATUS3 OUT@r=42 DONEPROC"));
}

TEST(transactionRequestsBeginAndEndATransaction)
{
    Served s("tds-txn");
    Client c(s.server->port());
    c.login();
    c.receive();
    c.ask(tds::kSqlBatch, batch("CREATE TABLE t (id INT)"));
    CHECK_EQ(c.ask(tds::kTransaction, transaction(tds::kTmBegin)), std::string("ENV8 DONE"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("INSERT INTO t VALUES (1)")), std::string("DONE:1"));
    CHECK_EQ(c.ask(tds::kTransaction, transaction(tds::kTmRollback)), std::string("ENV10 DONE"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT COUNT(*) AS n FROM t")), std::string("COLS(n) ROW(0) DONE:1"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("BEGIN TRANSACTION; INSERT INTO t VALUES (2)")), std::string("ENV8 DONE:1"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("COMMIT")), std::string("ENV9 DONE"));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT COUNT(*) AS n FROM t")), std::string("COLS(n) ROW(1) DONE:1"));
}

TEST(theHolderOfTheWriterSlotRunsWhileAllWorkersWaitForIt)
{
    Served s("tds-holder");
    s.db.setBusyTimeout(std::chrono::seconds(5));
    Client a(s.server->port()), b(s.server->port()), c(s.server->port());
    for (Client* x : {&a, &b, &c}) {
        x->login();
        x->receive();
    }
    a.ask(tds::kSqlBatch, batch("CREATE TABLE t (id INT)"));
    CHECK_EQ(a.ask(tds::kSqlBatch, batch("BEGIN TRANSACTION; INSERT INTO t VALUES (1)")), std::string("ENV8 DONE:1"));
    // Both workers wait for the writer slot that `a` holds.
    b.send(tds::kSqlBatch, batch("INSERT INTO t VALUES (2)"));
    c.send(tds::kSqlBatch, batch("INSERT INTO t VALUES (3)"));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto start = std::chrono::steady_clock::now();
    CHECK_EQ(a.ask(tds::kSqlBatch, batch("COMMIT")), std::string("ENV9 DONE"));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK_EQ(trace(b.receive()), std::string("DONE:1"));
    CHECK_EQ(trace(c.receive()), std::string("DONE:1"));
    CHECK_EQ(a.ask(tds::kSqlBatch, batch("SELECT COUNT(*) AS n FROM t")), std::string("COLS(n) ROW(3) DONE:1"));
}

TEST(attentionStopsARequest)
{
    Served s("tds-attention");
    Client c(s.server->port());
    c.login();
    c.receive();
    CHECK_EQ(c.ask(tds::kAttention, Bytes()), std::string("DONE@"));
    const auto start = std::chrono::steady_clock::now();
    c.send(tds::kSqlBatch, batch("WAITFOR DELAY '00:00:05'; SELECT 1 AS n"));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    c.send(tds::kAttention, Bytes());
    CHECK_EQ(trace(c.receive()), std::string("DONE@"));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    CHECK_EQ(c.ask(tds::kSqlBatch, batch("SELECT 2 AS n")), std::string("COLS(n) ROW(2) DONE:1"));
}

TEST(connectionsHaveTheirOwnSessions)
{
    Served s("tds-sessions");
    Client a(s.server->port()), b(s.server->port());
    a.login();
    a.receive();
    b.login();
    b.receive();
    CHECK_EQ(a.ask(tds::kSqlBatch, batch("CREATE TABLE #mine (id INT); INSERT INTO #mine VALUES (1)")),
             std::string("DONE:1"));
    CHECK_EQ(a.ask(tds::kSqlBatch, batch("SELECT COUNT(*) AS n FROM #mine")), std::string("COLS(n) ROW(1) DONE:1"));
    CHECK_EQ(b.ask(tds::kSqlBatch, batch("SELECT COUNT(*) AS n FROM #mine")).substr(0, 5), std::string("ERROR"));
}

int main()
{
    return tst::runAll("tds");
}

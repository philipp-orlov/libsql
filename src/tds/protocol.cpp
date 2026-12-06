// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libsql -- the TDS messages and tokens (protocol.hpp). The layouts follow [MS-TDS], the Tabular Data Stream
// protocol specification: section numbers in the comments are those of that document.

#include "tds/protocol.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "base/utf16.hpp"

namespace sql::tds {

const std::uint8_t kCollation[5] = {0x09, 0x04, 0xD0, 0x00, 0x34};

namespace {

/// The server version that PRELOGIN and LOGINACK give: 16.0.1000 (SQL Server 2022). Clients choose features by it.
constexpr std::uint8_t kVersion[4] = {16, 0, 0x03, 0xE8};

/// Days from 1970-01-01 to 0001-01-01 and to 1900-01-01.
constexpr std::int64_t kDaysTo0001 = -719162;
constexpr std::int64_t kDaysTo1900 = -25567;

/// The calendar date of a day number counted from 1970-01-01 (H. Hinnant's civil_from_days).
void civilFromDays(std::int64_t z, int& year, unsigned& month, unsigned& day)
{
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = std::int64_t(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    day = doy - (153 * mp + 2) / 5 + 1;
    month = mp < 10 ? mp + 3 : mp - 9;
    year = int(y + (month <= 2));
}

std::int64_t floorDiv(std::int64_t a, std::int64_t b)
{
    std::int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        --q;
    return q;
}

/// "YYYY-MM-DD".
std::string dateText(std::int64_t days)
{
    int y;
    unsigned m, d;
    civilFromDays(days, y, m, d);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u", y, m, d);
    return buf;
}

/// "HH:MM:SS", and ".fff" when `withFraction` (the form of the engine's DATETIME) or when there are milliseconds.
std::string timeText(std::uint64_t hundredNanoseconds, bool withFraction)
{
    const std::uint64_t ms = hundredNanoseconds / 10000;
    const unsigned h = unsigned(ms / 3600000 % 24), mi = unsigned(ms / 60000 % 60), s = unsigned(ms / 1000 % 60);
    const unsigned f = unsigned(ms % 1000);
    char buf[32];
    if (withFraction || f != 0)
        std::snprintf(buf, sizeof buf, "%02u:%02u:%02u.%03u", h, mi, s, f);
    else
        std::snprintf(buf, sizeof buf, "%02u:%02u:%02u", h, mi, s);
    return buf;
}

std::uint64_t littleEndian(const std::uint8_t* p, std::size_t n)
{
    std::uint64_t v = 0;
    for (std::size_t i = n; i-- > 0;)
        v = (v << 8) | p[i];
    return v;
}

std::int64_t signedLittleEndian(const std::uint8_t* p, std::size_t n)
{
    const std::uint64_t v = littleEndian(p, n);
    if (n >= 8)
        return std::int64_t(v);
    const std::uint64_t sign = std::uint64_t(1) << (n * 8 - 1);
    return std::int64_t((v ^ sign) - sign);
}

/// The size of a fixed-length type; 0 for any other.
std::uint32_t fixedSize(std::uint8_t type)
{
    switch (type) {
        case kNull: return 0;
        case kInt1:
        case kBit: return 1;
        case kInt2: return 2;
        case kInt4:
        case kDatetime4:
        case kFloat4:
        case kMoney4: return 4;
        case kMoney:
        case kDatetime:
        case kFloat8:
        case kInt8: return 8;
        default: return 0;
    }
}

bool isFixed(std::uint8_t type)
{
    return type == kNull || fixedSize(type) != 0;
}

/// Windows-1252 text, the code page of the server's collation, as UTF-8.
std::string utf8FromCp1252(const std::uint8_t* p, std::size_t n)
{
    static const char16_t k80[32] = {0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                     0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
                                     0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                     0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
    std::u16string wide(n, u'\0');
    for (std::size_t i = 0; i < n; ++i)
        wide[i] = p[i] >= 0x80 && p[i] < 0xA0 ? k80[p[i] - 0x80] : char16_t(p[i]);
    std::string out;
    base::appendUtf8FromUtf16(wide, out);
    return out;
}

/// UTF-16 code units of a UTF-8 text.
std::size_t utf16Units(std::string_view s)
{
    std::size_t units = 0;
    for (const char c : s) {
        const auto b = static_cast<std::uint8_t>(c);
        if ((b & 0xC0) != 0x80)
            units += b >= 0xF0 ? 2 : 1;
    }
    return units;
}

std::string guidText(const std::uint8_t* p)
{
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", unsigned(littleEndian(p, 4)),
                  unsigned(littleEndian(p + 4, 2)), unsigned(littleEndian(p + 6, 2)), p[8], p[9], p[10], p[11], p[12],
                  p[13], p[14], p[15]);
    return buf;
}

/// The day number from 1970-01-01 of a calendar date (H. Hinnant's days_from_civil).
std::int64_t daysFromCivil(std::int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + std::int64_t(doe) - 719468;
}

constexpr std::int64_t kDay = 86400000000;  // microseconds

/// Microseconds since 1970-01-01 of a DATETIME value or of a text in the engine's form ("YYYY-MM-DD[ HH:MM:SS.fff]").
bool toUsec(const Value& v, std::int64_t& usec)
{
    if (v.type() == Type::Datetime) {
        usec = v.datetime().usec;
        return true;
    }
    if (v.type() != Type::Text)
        return false;
    try {
        usec = parseDatetime(v.text()).usec;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

/// The time of day in units of 100 ns: of a date and time, or of a text "HH:MM:SS[.fff]".
bool timeOfDay(const Value& v, std::uint64_t& time)
{
    std::int64_t usec = 0;
    if (v.type() == Type::Text && v.text().find('-') == std::string_view::npos) {
        try {
            usec = parseDatetime("1970-01-01 " + std::string(v.text())).usec;
        } catch (const std::exception&) {
            return false;
        }
    } else if (!toUsec(v, usec)) {
        return false;
    }
    time = std::uint64_t(usec - floorDiv(usec, kDay) * kDay) * 10;
    return true;
}

/// The 16 bytes of a UNIQUEIDENTIFIER text ("6F9619FF-8B86-D011-B42D-00C04FC964FF"), in the order of the wire.
bool guidBytes(const Value& v, std::uint8_t out[16])
{
    if (v.type() != Type::Text || v.text().size() != 36)
        return false;
    const std::string_view t = v.text();
    std::uint8_t raw[16];
    std::size_t k = 0;
    for (std::size_t i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (t[i] != '-')
                return false;
            ++i;
            continue;
        }
        int pair = 0;
        for (int half = 0; half < 2; ++half, ++i) {
            const char c = t[i];
            const int digit = c >= '0' && c <= '9'   ? c - '0'
                              : c >= 'a' && c <= 'f' ? c - 'a' + 10
                              : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                     : -1;
            if (digit < 0)
                return false;
            pair = pair * 16 + digit;
        }
        raw[k++] = std::uint8_t(pair);
    }
    // Data1, Data2 and Data3 are little-endian on the wire; the last 8 bytes are as written.
    const std::uint8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; ++i)
        out[i] = raw[order[i]];
    return true;
}

/// The magnitude of a number times 10^scale, rounded. False when it does not fit in 64 bits.
bool scaled(const Value& v, std::uint8_t scale, std::uint64_t& magnitude, bool& negative)
{
    if (v.type() == Type::Integer && scale == 0) {
        const std::int64_t i = v.integer();
        negative = i < 0;
        magnitude = negative ? std::uint64_t(0) - std::uint64_t(i) : std::uint64_t(i);
        return true;
    }
    if (v.type() != Type::Integer && v.type() != Type::Real)
        return false;
    const long double s = std::round(static_cast<long double>(v.toReal()) * std::pow(10.0L, scale));
    if (!(std::fabs(s) < 1.8e19L))
        return false;
    negative = s < 0;
    magnitude = std::uint64_t(std::fabs(s));
    return true;
}

std::uint8_t decimalLength(std::uint8_t precision)
{
    return precision <= 9 ? 5 : precision <= 19 ? 9 : precision <= 28 ? 13 : 17;
}

/// A value of `type` in its `n` bytes (2.2.5.5).
bool decode(const TypeInfo& type, const std::uint8_t* p, std::size_t n, Value& out, std::string& error)
{
    switch (type.type) {
        case kInt1: out = Value(std::int64_t(p[0])); return true;
        case kInt2:
        case kInt4:
        case kInt8:
        case kIntN:
            if (n == 1)
                out = Value(std::int64_t(p[0]));
            else if (n == 2 || n == 4 || n == 8)
                out = Value(signedLittleEndian(p, n));
            else
                break;
            return true;
        case kBit:
        case kBitN: out = Value(std::int64_t(p[0] != 0)); return true;
        case kFloat4:
        case kFloat8:
        case kFloatN:
            if (n == 4) {
                float f;
                std::uint32_t bits = std::uint32_t(littleEndian(p, 4));
                std::memcpy(&f, &bits, 4);
                out = Value(double(f));
            } else if (n == 8) {
                double d;
                std::uint64_t bits = littleEndian(p, 8);
                std::memcpy(&d, &bits, 8);
                out = Value(d);
            } else {
                break;
            }
            return true;
        case kMoney:
        case kMoney4:
        case kMoneyN:
            if (n == 4)
                out = Value(double(signedLittleEndian(p, 4)) / 10000.0);
            else if (n == 8)
                out = Value(double(std::int64_t((littleEndian(p, 4) << 32) | littleEndian(p + 4, 4))) / 10000.0);
            else
                break;
            return true;
        case kDatetime:
        case kDatetime4:
        case kDatetimeN:
            if (n == 8) {
                const std::int64_t days = signedLittleEndian(p, 4);
                const std::uint64_t ticks = littleEndian(p + 4, 4);  // 1/300 s
                out = Value(dateText(days + kDaysTo1900) + " " + timeText((ticks * 100000 + 1) / 3, true));
            } else if (n == 4) {
                const std::int64_t days = std::int64_t(littleEndian(p, 2));
                const std::uint64_t minutes = littleEndian(p + 2, 2);
                out = Value(dateText(days + kDaysTo1900) + " " + timeText(minutes * 600000000ull, true));
            } else {
                break;
            }
            return true;
        case kDecimal:
        case kNumeric:
        case kDecimalN:
        case kNumericN: {
            if (n < 2)
                break;
            const bool negative = p[0] == 0;
            bool small = true;
            for (std::size_t i = 9; i < n; ++i)
                small = small && p[i] == 0;
            if (small) {
                const std::uint64_t magnitude = littleEndian(p + 1, std::min<std::size_t>(n - 1, 8));
                if (type.scale == 0 && magnitude <= std::uint64_t(std::numeric_limits<std::int64_t>::max())) {
                    out = Value(negative ? -std::int64_t(magnitude) : std::int64_t(magnitude));
                    return true;
                }
            }
            long double v = 0;
            for (std::size_t i = n; i-- > 1;)
                v = v * 256 + p[i];
            v /= std::pow(10.0L, type.scale);
            out = Value(double(negative ? -v : v));
            return true;
        }
        case kGuid:
            if (n != 16)
                break;
            out = Value(guidText(p));
            return true;
        case kDateN:
            if (n != 3)
                break;
            out = Value(dateText(std::int64_t(littleEndian(p, 3)) + kDaysTo0001));
            return true;
        case kTimeN:
        case kDatetime2N:
        case kDatetimeOffsetN: {
            const std::size_t timeBytes = type.scale <= 2 ? 3 : type.scale <= 4 ? 4 : 5;
            const std::size_t dateBytes = type.type == kTimeN ? 0 : 3;
            const std::size_t offsetBytes = type.type == kDatetimeOffsetN ? 2 : 0;
            if (n != timeBytes + dateBytes + offsetBytes || type.scale > 7)
                break;
            std::uint64_t time = littleEndian(p, timeBytes);
            for (int s = type.scale; s < 7; ++s)
                time *= 10;  // to units of 100 ns
            if (type.type == kTimeN) {
                out = Value(timeText(time, false));
                return true;
            }
            std::int64_t days = std::int64_t(littleEndian(p + timeBytes, 3)) + kDaysTo0001;
            std::string offset;
            if (offsetBytes) {
                // The time and date are UTC: the text gives the local time and the offset.
                const std::int64_t minutes = signedLittleEndian(p + timeBytes + 3, 2);
                std::int64_t local = std::int64_t(time) + minutes * 600000000;
                const std::int64_t day = 864000000000;
                days += floorDiv(local, day);
                local -= floorDiv(local, day) * day;
                time = std::uint64_t(local);
                char buf[16];
                const std::int64_t a = minutes < 0 ? -minutes : minutes;
                std::snprintf(buf, sizeof buf, " %c%02d:%02d", minutes < 0 ? '-' : '+', int(a / 60), int(a % 60));
                offset = buf;
            }
            out = Value(dateText(days) + " " + timeText(time, true) + offset);
            return true;
        }
        case kNVarChar:
        case kNChar:
        case kNText:
        case kXml: out = Value(utf8FromUtf16(p, n & ~std::size_t(1))); return true;
        case kBigVarChar:
        case kBigChar:
        case kText: out = Value(utf8FromCp1252(p, n)); return true;
        case kBigVarBinary:
        case kBigBinary:
        case kImage: out = Value::blob(p, n); return true;
        default: break;
    }
    char buf[96];
    std::snprintf(buf, sizeof buf, "The value of a parameter of type 0x%02X has a length of %zu bytes.", type.type, n);
    error = buf;
    return false;
}

/// TYPE_INFO (2.2.5.6).
bool readTypeInfo(Reader& r, TypeInfo& t, std::string& error)
{
    t.type = r.u8();
    switch (t.type) {
        case kGuid:
        case kIntN:
        case kBitN:
        case kFloatN:
        case kMoneyN:
        case kDatetimeN: t.maxLength = r.u8(); break;
        case kDecimal:
        case kNumeric:
        case kDecimalN:
        case kNumericN:
            t.maxLength = r.u8();
            t.precision = r.u8();
            t.scale = r.u8();
            break;
        case kDateN: t.maxLength = 3; break;
        case kTimeN:
        case kDatetime2N:
        case kDatetimeOffsetN: t.scale = r.u8(); break;
        case kBigVarBinary:
        case kBigBinary: t.maxLength = r.u16(); break;
        case kBigVarChar:
        case kBigChar:
        case kNVarChar:
        case kNChar:
            t.maxLength = r.u16();
            r.bytes(5);  // the collation
            break;
        case kText:
        case kNText:
        case kImage:
            t.maxLength = r.u32();
            if (t.type != kImage)
                r.bytes(5);
            break;
        case kXml:
            if (r.u8() != 0) {  // a schema collection: the database, the schema and the name
                r.bVarChar();
                r.bVarChar();
                r.usVarChar();
            }
            t.maxLength = 0xFFFF;
            break;
        default:
            if (isFixed(t.type)) {
                t.maxLength = fixedSize(t.type);
                break;
            }
            char buf[96];
            std::snprintf(buf, sizeof buf, "The server does not read parameters of TDS type 0x%02X.", t.type);
            error = buf;
            return false;
    }
    return true;
}

/// A value of partially length-prefixed (PLP) type: a total length, then chunks (2.2.5.2.3).
bool readPlp(Reader& r, std::string& bytes, bool& null)
{
    const std::uint64_t total = r.u64();
    null = total == ~std::uint64_t(0);
    if (null)
        return !r.failed();
    for (;;) {
        const std::uint32_t chunk = r.u32();
        if (r.failed())
            return false;
        if (chunk == 0)
            return true;
        const std::uint8_t* p = r.bytes(chunk);
        if (!p)
            return false;
        bytes.append(reinterpret_cast<const char*>(p), chunk);
    }
}

bool readValue(Reader& r, const TypeInfo& t, Value& out, std::string& error)
{
    std::size_t n = 0;
    bool null = false;
    std::string plp;
    const std::uint8_t* p = nullptr;
    switch (t.type) {
        case kBigVarBinary:
        case kBigBinary:
        case kBigVarChar:
        case kBigChar:
        case kNVarChar:
        case kNChar:
        case kXml:
            if (t.maxLength == 0xFFFF) {
                if (!readPlp(r, plp, null))
                    break;
                p = reinterpret_cast<const std::uint8_t*>(plp.data());
                n = plp.size();
            } else {
                n = r.u16();
                null = n == 0xFFFF;
                if (!null)
                    p = r.bytes(n);
            }
            break;
        case kText:
        case kNText:
        case kImage: {
            const std::uint32_t length = r.u32();
            null = length == 0xFFFFFFFFu;
            n = null ? 0 : length;
            if (!null)
                p = r.bytes(n);
            break;
        }
        default:
            if (isFixed(t.type)) {
                n = t.maxLength;
                null = t.type == kNull;
            } else {
                n = r.u8();
                null = n == 0;
            }
            if (!null)
                p = r.bytes(n);
            break;
    }
    if (r.failed()) {
        error = "The RPC request is malformed: a parameter value goes past the end of the message.";
        return false;
    }
    if (null) {
        out = Value();
        return true;
    }
    return decode(t, p, n, out, error);
}

void skipAllHeaders(Reader& r)
{
    const std::uint32_t total = r.u32();
    if (total < 4)
        r.bytes(r.left() + 1);  // fails
    else
        r.bytes(total - 4);
}

}  // namespace

// ---------------------------------------------------------------- Reader ----

std::uint8_t Reader::u8()
{
    if (p_ >= end_) {
        failed_ = true;
        return 0;
    }
    return *p_++;
}

std::uint16_t Reader::u16()
{
    const std::uint8_t* p = bytes(2);
    return p ? std::uint16_t(p[0] | (p[1] << 8)) : 0;
}

std::uint32_t Reader::u32()
{
    const std::uint8_t* p = bytes(4);
    return p ? std::uint32_t(littleEndian(p, 4)) : 0;
}

std::uint64_t Reader::u64()
{
    const std::uint8_t* p = bytes(8);
    return p ? littleEndian(p, 8) : 0;
}

const std::uint8_t* Reader::bytes(std::size_t count)
{
    if (left() < count) {
        failed_ = true;
        p_ = end_;
        return nullptr;
    }
    const std::uint8_t* at = p_;
    p_ += count;
    return at;
}

std::string Reader::utf16(std::size_t units)
{
    const std::uint8_t* p = bytes(units * 2);
    return p ? utf8FromUtf16(p, units * 2) : std::string();
}

std::string utf8FromUtf16(const std::uint8_t* data, std::size_t bytes)
{
    std::u16string wide(bytes / 2, u'\0');
    for (std::size_t i = 0; i < wide.size(); ++i)
        wide[i] = char16_t(data[2 * i] | (data[2 * i + 1] << 8));
    std::string out;
    base::appendUtf8FromUtf16(wide, out);
    return out;
}

// -------------------------------------------------------------- requests ----

bool parsePrelogin(const std::uint8_t* data, std::size_t size, Prelogin& out)
{
    // Option headers (token, offset, length; big-endian), up to 0xFF, then the option data (2.2.6.5).
    for (std::size_t at = 0; at < size;) {
        const std::uint8_t token = data[at];
        if (token == 0xFF)
            return true;
        if (at + 5 > size)
            return false;
        const std::size_t offset = std::size_t(data[at + 1]) << 8 | data[at + 2];
        const std::size_t length = std::size_t(data[at + 3]) << 8 | data[at + 4];
        if (offset + length > size)
            return false;
        if (token == 1 && length >= 1)
            out.encryption = data[offset];
        at += 5;
    }
    return false;
}

std::vector<std::uint8_t> preloginReply(std::uint8_t encryption)
{
    // VERSION, ENCRYPTION, INSTOPT, THREADID, MARS.
    const std::uint8_t tokens[5] = {0, 1, 2, 3, 4};
    const std::uint16_t lengths[5] = {6, 1, 1, 0, 1};
    std::vector<std::uint8_t> out;
    std::uint16_t offset = 5 * 5 + 1;
    for (int i = 0; i < 5; ++i) {
        out.push_back(tokens[i]);
        out.push_back(std::uint8_t(offset >> 8));
        out.push_back(std::uint8_t(offset));
        out.push_back(std::uint8_t(lengths[i] >> 8));
        out.push_back(std::uint8_t(lengths[i]));
        offset = std::uint16_t(offset + lengths[i]);
    }
    out.push_back(0xFF);
    out.insert(out.end(), kVersion, kVersion + 4);
    out.push_back(0);  // subbuild
    out.push_back(0);
    out.push_back(encryption);
    out.push_back(0);  // the default instance
    out.push_back(0);  // no MARS
    return out;
}

bool parseLogin7(const std::uint8_t* data, std::size_t size, Login7& out)
{
    // A fixed part of 94 bytes, then the strings that it points at (2.2.6.4).
    if (size < 94)
        return false;
    Reader r(data, size);
    r.u32();  // the length
    out.tdsVersion = r.u32();
    out.packetSize = r.u32();
    r.bytes(12);  // the program version, the process and the connection
    r.u8();       // OptionFlags1
    const std::uint8_t flags2 = r.u8();
    r.u8();  // TypeFlags
    const std::uint8_t flags3 = r.u8();
    r.bytes(8);  // the time zone and the LCID
    out.integratedSecurity = (flags2 & 0x80) != 0;
    out.featureExtension = (flags3 & 0x10) != 0;
    std::string* fields[9] = {&out.hostName, &out.userName, &out.password, &out.appName, &out.serverName,
                              nullptr,       nullptr,       &out.language, &out.database};
    for (int i = 0; i < 9; ++i) {
        const std::size_t offset = r.u16(), length = r.u16();
        if (!fields[i])
            continue;
        if (offset + length * 2 > size)
            return false;
        if (i == 2) {
            // The password: each byte with its halves swapped, then XOR 0xA5.
            std::vector<std::uint8_t> plain(data + offset, data + offset + length * 2);
            for (std::uint8_t& b : plain) {
                b ^= 0xA5;
                b = std::uint8_t((b << 4) | (b >> 4));
            }
            *fields[i] = utf8FromUtf16(plain.data(), plain.size());
        } else {
            *fields[i] = utf8FromUtf16(data + offset, length * 2);
        }
    }
    return !r.failed();
}

std::string sqlTypeName(const TypeInfo& t)
{
    auto sized = [&](const char* name, std::uint32_t units) {
        if (t.maxLength == 0xFFFF)
            return std::string(name) + "(MAX)";
        return std::string(name) + "(" + std::to_string(std::max<std::uint32_t>(units, 1)) + ")";
    };
    switch (t.type) {
        case kInt1: return "TINYINT";
        case kInt2: return "SMALLINT";
        case kInt4: return "INT";
        case kInt8: return "BIGINT";
        case kIntN: return t.maxLength == 1 ? "TINYINT" : t.maxLength == 2 ? "SMALLINT" : t.maxLength == 4 ? "INT" : "BIGINT";
        case kBit:
        case kBitN: return "BIT";
        case kFloat4: return "REAL";
        case kFloat8: return "FLOAT";
        case kFloatN: return t.maxLength == 4 ? "REAL" : "FLOAT";
        case kMoney: return "MONEY";
        case kMoney4: return "SMALLMONEY";
        case kMoneyN: return t.maxLength == 4 ? "SMALLMONEY" : "MONEY";
        case kDatetime: return "DATETIME";
        case kDatetime4: return "SMALLDATETIME";
        case kDatetimeN: return t.maxLength == 4 ? "SMALLDATETIME" : "DATETIME";
        case kDecimal:
        case kNumeric:
        case kDecimalN:
        case kNumericN: return "DECIMAL(" + std::to_string(t.precision) + ", " + std::to_string(t.scale) + ")";
        case kGuid: return "UNIQUEIDENTIFIER";
        case kDateN: return "DATE";
        case kTimeN: return "TIME";
        case kDatetime2N: return "DATETIME2";
        case kDatetimeOffsetN: return "NVARCHAR(40)";
        case kNVarChar: return sized("NVARCHAR", t.maxLength / 2);
        case kNChar: return sized("NCHAR", t.maxLength / 2);
        case kBigVarChar: return sized("VARCHAR", t.maxLength);
        case kBigChar: return sized("CHAR", t.maxLength);
        case kBigVarBinary: return sized("VARBINARY", t.maxLength);
        case kBigBinary: return sized("BINARY", t.maxLength);
        case kText: return "VARCHAR(MAX)";
        case kImage: return "VARBINARY(MAX)";
        default: return "NVARCHAR(MAX)";  // NTEXT, XML
    }
}

bool parseSqlBatch(const std::uint8_t* data, std::size_t size, std::string& text)
{
    Reader r(data, size);
    skipAllHeaders(r);
    if (r.failed())
        return false;
    const std::size_t left = r.left();
    text = utf8FromUtf16(r.bytes(left), left & ~std::size_t(1));
    return true;
}

bool parseRpc(const std::uint8_t* data, std::size_t size, std::vector<RpcCall>& calls, std::string& error)
{
    // ALL_HEADERS, then calls separated by a batch flag: 0xFF (TDS 7.2 and later), 0x80 or 0xFE (2.2.6.6).
    Reader r(data, size);
    skipAllHeaders(r);
    while (!r.failed() && !r.atEnd()) {
        RpcCall call;
        const std::uint16_t nameLength = r.u16();
        if (nameLength == 0xFFFF)
            call.procId = r.u16();
        else
            call.name = r.utf16(nameLength);
        r.u16();  // option flags: WithRecomp, NoMetaData, ReuseMetaData
        while (!r.failed() && !r.atEnd()) {
            const std::uint8_t next = r.peek();
            if (next == 0xFF || next == 0x80 || next == 0xFE) {
                r.u8();
                break;
            }
            Param p;
            p.name = r.bVarChar();
            const std::uint8_t status = r.u8();
            p.output = (status & 0x01) != 0;
            if (status & 0x08) {
                error = "The server does not read encrypted parameters (Always Encrypted).";
                return false;
            }
            if (!readTypeInfo(r, p.type, error) || !readValue(r, p.type, p.value, error))
                return false;
            call.params.push_back(std::move(p));
        }
        calls.push_back(std::move(call));
    }
    if (r.failed()) {
        error = "The RPC request is malformed.";
        return false;
    }
    return true;
}

bool parseTransactionRequest(const std::uint8_t* data, std::size_t size, TransactionRequest& out)
{
    Reader r(data, size);
    skipAllHeaders(r);
    out.type = r.u16();
    switch (out.type) {
        case kTmBegin:
            r.u8();  // the isolation level
            out.name = r.bVarChar();
            break;
        case kTmCommit:
        case kTmRollback:
            out.name = r.bVarChar();
            if (!r.atEnd())
                out.beginAfter = (r.u8() & 0x01) != 0;
            break;
        case kTmSave: out.name = r.bVarChar(); break;
        default: break;
    }
    return !r.failed();
}

// --------------------------------------------------------------- replies ----

bool declaredKind(std::string_view declaration, Column& out)
{
    // The name in upper case with single spaces, and the numbers in parentheses.
    std::string name;
    std::vector<int> args;
    std::size_t i = 0;
    for (; i < declaration.size() && declaration[i] != '('; ++i) {
        const char c = declaration[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!name.empty() && name.back() != ' ')
                name += ' ';
        } else {
            name += char(std::toupper(static_cast<unsigned char>(c)));
        }
    }
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    for (int n = -1; i < declaration.size(); ++i) {
        const char c = declaration[i];
        if (c >= '0' && c <= '9') {
            n = (n < 0 ? 0 : n) * 10 + (c - '0');
            if (n > 1000000)
                return false;
        } else {
            if (n >= 0)
                args.push_back(n);
            n = -1;
        }
    }
    struct Name
    {
        const char* name;
        Kind kind;
    };
    static const Name kNames[] = {
        {"TINYINT", Kind::TinyInt},       {"SMALLINT", Kind::SmallInt},
        {"INT", Kind::Int},               {"INTEGER", Kind::Int},
        {"BIGINT", Kind::BigInt},         {"BIT", Kind::Bit},
        {"REAL", Kind::Real},             {"FLOAT", Kind::Float},
        {"DOUBLE", Kind::Float},          {"DOUBLE PRECISION", Kind::Float},
        {"DECIMAL", Kind::Decimal},       {"NUMERIC", Kind::Decimal},
        {"DEC", Kind::Decimal},           {"MONEY", Kind::Money},
        {"SMALLMONEY", Kind::SmallMoney}, {"DATETIME", Kind::Datetime},
        {"SMALLDATETIME", Kind::SmallDatetime}, {"DATETIME2", Kind::Datetime2},
        {"DATE", Kind::Date},             {"TIME", Kind::Time},
        {"UNIQUEIDENTIFIER", Kind::Guid}, {"CHAR", Kind::Text},
        {"VARCHAR", Kind::Text},          {"NCHAR", Kind::Text},
        {"NVARCHAR", Kind::Text},         {"TEXT", Kind::Text},
        {"NTEXT", Kind::Text},            {"SYSNAME", Kind::Text},
        {"XML", Kind::Text},              {"BINARY", Kind::Binary},
        {"VARBINARY", Kind::Binary},      {"IMAGE", Kind::Binary},
    };
    for (const Name& n : kNames) {
        if (name != n.name)
            continue;
        out.kind = n.kind;
        if (n.kind == Kind::Float && name == "FLOAT" && !args.empty() && args[0] <= 24)
            out.kind = Kind::Real;
        if (n.kind == Kind::Decimal) {
            out.precision = std::uint8_t(args.empty() ? 18 : args[0]);
            out.scale = std::uint8_t(args.size() < 2 ? 0 : args[1]);
            if (args.size() > 2 || (!args.empty() && (args[0] < 1 || args[0] > 38)) ||
                (args.size() == 2 && args[1] > args[0]))
                return false;
        }
        return true;
    }
    return false;
}

bool fits(const Column& c, const Value& v)
{
    if (v.isNull())
        return true;
    const bool integer = v.type() == Type::Integer, number = integer || v.type() == Type::Real;
    switch (c.kind) {
        case Kind::TinyInt: return integer && v.integer() >= 0 && v.integer() <= 255;
        case Kind::SmallInt: return integer && v.integer() >= -32768 && v.integer() <= 32767;
        case Kind::Int:
            return integer && v.integer() >= std::numeric_limits<std::int32_t>::min() &&
                   v.integer() <= std::numeric_limits<std::int32_t>::max();
        case Kind::BigInt:
        case Kind::Bit: return integer;
        case Kind::Real:
        case Kind::Float: return number;
        case Kind::Decimal: {
            std::uint64_t magnitude;
            bool negative;
            if (!scaled(v, c.scale, magnitude, negative))
                return false;
            return c.precision >= 19 || static_cast<long double>(magnitude) < std::pow(10.0L, c.precision);
        }
        case Kind::Money: return number && std::fabs(v.toReal()) < 9.2e14;
        case Kind::SmallMoney: return number && std::fabs(v.toReal()) <= 214748.3647;
        case Kind::Text:
        case Kind::TextMax: return true;
        case Kind::Binary:
        case Kind::BinaryMax: return v.type() == Type::Blob;
        case Kind::Datetime:
        case Kind::SmallDatetime:
        case Kind::Datetime2:
        case Kind::Date: {
            std::int64_t usec;
            if (!toUsec(v, usec))
                return false;
            const std::int64_t days = floorDiv(usec, kDay);
            if (c.kind == Kind::Datetime)
                return days >= daysFromCivil(1753, 1, 1) && days <= daysFromCivil(9999, 12, 31);
            if (c.kind == Kind::SmallDatetime)
                return days >= kDaysTo1900 && days < daysFromCivil(2079, 6, 6);
            return days >= kDaysTo0001 && days <= daysFromCivil(9999, 12, 31);
        }
        case Kind::Time: {
            std::uint64_t time;
            return timeOfDay(v, time);
        }
        case Kind::Guid: {
            std::uint8_t bytes[16];
            return guidBytes(v, bytes);
        }
    }
    return false;
}

std::vector<Column> describe(const Result& result)
{
    const std::size_t count = result.columns().size();
    struct Seen
    {
        bool integer = false, real = false, text = false, blob = false, datetime = false, wide = false;
        std::size_t units = 0, bytes = 0;
    };
    std::vector<Seen> seen(count);
    for (const Row& row : result) {
        for (std::size_t c = 0; c < count && c < row.size(); ++c) {
            const Value& v = row[c];
            Seen& s = seen[c];
            switch (v.type()) {
                case Type::Integer:
                    s.integer = true;
                    s.wide = s.wide || v.integer() < std::numeric_limits<std::int32_t>::min() ||
                             v.integer() > std::numeric_limits<std::int32_t>::max();
                    s.units = std::max<std::size_t>(s.units, 20);
                    break;
                case Type::Real:
                    s.real = true;
                    s.units = std::max<std::size_t>(s.units, 32);
                    break;
                case Type::Text:
                    s.text = true;
                    s.units = std::max(s.units, utf16Units(v.text()));
                    break;
                case Type::Blob:
                    s.blob = true;
                    s.bytes = std::max(s.bytes, v.blob().size());
                    s.units = std::max(s.units, v.blob().size() * 2);
                    break;
                case Type::Datetime:
                    s.datetime = true;
                    s.units = std::max<std::size_t>(s.units, 32);
                    break;
                default: break;
            }
        }
    }
    const std::vector<std::string>& declared = result.declaredTypes();
    std::vector<Column> columns(count);
    for (std::size_t c = 0; c < count; ++c) {
        const Seen& s = seen[c];
        Column& column = columns[c];
        column.name = result.columns()[c];
        // The type of the declaration, when every value fits it.
        if (declared.size() == count && !declared[c].empty() && declaredKind(declared[c], column)) {
            if (column.kind == Kind::Text && s.units > 4000)
                column.kind = Kind::TextMax;
            if (column.kind == Kind::Binary && s.bytes > 8000)
                column.kind = Kind::BinaryMax;
            bool all = true;
            for (const Row& row : result) {
                if (c < row.size() && !fits(column, row[c])) {
                    all = false;
                    break;
                }
            }
            if (all)
                continue;
            column.precision = column.scale = 0;
        }
        // Else the narrowest type that holds every value.
        const int classes = int(s.integer || s.real) + int(s.text) + int(s.blob) + int(s.datetime);
        if (classes > 1 || s.text)
            column.kind = s.units <= 4000 ? Kind::Text : Kind::TextMax;
        else if (s.blob)
            column.kind = s.bytes <= 8000 ? Kind::Binary : Kind::BinaryMax;
        else if (s.datetime)
            column.kind = Kind::Datetime2;
        else if (s.real)
            column.kind = Kind::Float;
        else
            column.kind = s.wide ? Kind::BigInt : Kind::Int;
    }
    return columns;
}

void TokenWriter::u16(std::uint16_t v)
{
    out_.push_back(std::uint8_t(v));
    out_.push_back(std::uint8_t(v >> 8));
}

void TokenWriter::u32(std::uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        out_.push_back(std::uint8_t(v >> (8 * i)));
}

void TokenWriter::u64(std::uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out_.push_back(std::uint8_t(v >> (8 * i)));
}

void TokenWriter::utf16(std::string_view text)
{
    std::u16string wide;
    base::appendUtf16FromUtf8(text, wide);
    for (const char16_t c : wide) {
        out_.push_back(std::uint8_t(c));
        out_.push_back(std::uint8_t(c >> 8));
    }
}

void TokenWriter::bVarChar(std::string_view text)
{
    std::u16string wide;
    base::appendUtf16FromUtf8(text, wide);
    if (wide.size() > 255)
        wide.resize(255);
    u8(std::uint8_t(wide.size()));
    for (const char16_t c : wide)
        u16(c);
}

void TokenWriter::usVarChar(std::string_view text)
{
    std::u16string wide;
    base::appendUtf16FromUtf8(text, wide);
    if (wide.size() > 0xFFFF)
        wide.resize(0xFFFF);
    u16(std::uint16_t(wide.size()));
    for (const char16_t c : wide)
        u16(c);
}

std::size_t TokenWriter::mark()
{
    const std::size_t at = out_.size();
    u16(0);
    return at;
}

void TokenWriter::fill(std::size_t at)
{
    const std::size_t length = out_.size() - at - 2;
    out_[at] = std::uint8_t(length);
    out_[at + 1] = std::uint8_t(length >> 8);
}

void TokenWriter::envChange(std::uint8_t type, std::string_view newValue, std::string_view oldValue)
{
    u8(kEnvChange);
    const std::size_t at = mark();
    u8(type);
    bVarChar(newValue);
    bVarChar(oldValue);
    fill(at);
}

void TokenWriter::envChangeBinary(std::uint8_t type, const std::uint8_t* newValue, std::size_t newSize,
                                  const std::uint8_t* oldValue, std::size_t oldSize)
{
    u8(kEnvChange);
    const std::size_t at = mark();
    u8(type);
    u8(std::uint8_t(newSize));
    out_.insert(out_.end(), newValue, newValue + newSize);
    u8(std::uint8_t(oldSize));
    out_.insert(out_.end(), oldValue, oldValue + oldSize);
    fill(at);
}

void TokenWriter::loginAck(std::uint32_t tdsVersion, std::string_view programName)
{
    u8(kLoginAck);
    const std::size_t at = mark();
    u8(1);  // Transact-SQL
    for (int i = 3; i >= 0; --i)
        u8(std::uint8_t(tdsVersion >> (8 * i)));  // big-endian, unlike LOGIN7
    bVarChar(programName);
    out_.insert(out_.end(), kVersion, kVersion + 4);
    fill(at);
}

void TokenWriter::featureExtAck()
{
    u8(kFeatureExtAck);
    u8(0xFF);  // no feature
}

void TokenWriter::message(bool error, std::int32_t number, std::uint8_t state, std::uint8_t severity,
                          std::string_view text, std::string_view server, std::string_view procedure, std::uint32_t line)
{
    u8(error ? kError : kInfo);
    const std::size_t at = mark();
    u32(std::uint32_t(number));
    u8(state);
    u8(severity);
    usVarChar(text);
    bVarChar(server);
    bVarChar(procedure);
    u32(line);
    // A message longer than a token can carry is cut: the length is 16 bits.
    if (out_.size() - at - 2 > 0xFFFF) {
        out_.resize(at);
        message(error, number, state, severity, text.substr(0, 16000), server, procedure, line);
        return;
    }
    fill(at);
}

void TokenWriter::done(std::uint8_t token, std::uint16_t status, std::uint16_t command, std::uint64_t rows)
{
    u8(token);
    u16(status);
    u16(command);
    u64(rows);
}

void TokenWriter::typeInfo(const Column& c)
{
    switch (c.kind) {
        case Kind::TinyInt:
        case Kind::SmallInt:
        case Kind::Int:
        case Kind::BigInt:
            u8(kIntN);
            u8(c.kind == Kind::TinyInt ? 1 : c.kind == Kind::SmallInt ? 2 : c.kind == Kind::Int ? 4 : 8);
            break;
        case Kind::Bit:
            u8(kBitN);
            u8(1);
            break;
        case Kind::Real:
        case Kind::Float:
            u8(kFloatN);
            u8(c.kind == Kind::Real ? 4 : 8);
            break;
        case Kind::Decimal:
            u8(kDecimalN);
            u8(decimalLength(c.precision));
            u8(c.precision);
            u8(c.scale);
            break;
        case Kind::Money:
        case Kind::SmallMoney:
            u8(kMoneyN);
            u8(c.kind == Kind::Money ? 8 : 4);
            break;
        case Kind::Text:
        case Kind::TextMax:
            u8(kNVarChar);
            u16(c.kind == Kind::Text ? 8000 : 0xFFFF);
            out_.insert(out_.end(), kCollation, kCollation + 5);
            break;
        case Kind::Binary:
        case Kind::BinaryMax:
            u8(kBigVarBinary);
            u16(c.kind == Kind::Binary ? 8000 : 0xFFFF);
            break;
        case Kind::Datetime:
        case Kind::SmallDatetime:
            u8(kDatetimeN);
            u8(c.kind == Kind::Datetime ? 8 : 4);
            break;
        case Kind::Datetime2:
            u8(kDatetime2N);
            u8(7);
            break;
        case Kind::Date: u8(kDateN); break;
        case Kind::Time:
            u8(kTimeN);
            u8(7);
            break;
        case Kind::Guid:
            u8(kGuid);
            u8(16);
            break;
    }
}

void TokenWriter::plp(const std::uint8_t* data, std::size_t size)
{
    u64(size);
    if (size) {
        u32(std::uint32_t(size));
        out_.insert(out_.end(), data, data + size);
    }
    u32(0);
}

void TokenWriter::decimal(std::uint8_t precision, std::uint8_t scale, const Value& v)
{
    std::uint64_t magnitude = 0;
    bool negative = false;
    if (v.isNull() || !scaled(v, scale, magnitude, negative)) {
        u8(0);
        return;
    }
    const std::uint8_t n = decimalLength(precision);
    u8(n);
    u8(negative ? 0 : 1);
    for (int k = 0; k < n - 1; ++k)
        u8(k < 8 ? std::uint8_t(magnitude >> (8 * k)) : 0);
}

void TokenWriter::value(const Column& c, const Value& v)
{
    switch (c.kind) {
        case Kind::TinyInt:
        case Kind::SmallInt:
        case Kind::Int:
        case Kind::BigInt: {
            if (v.isNull()) {
                u8(0);
                break;
            }
            const int n = c.kind == Kind::TinyInt ? 1 : c.kind == Kind::SmallInt ? 2 : c.kind == Kind::Int ? 4 : 8;
            const std::uint64_t i = std::uint64_t(v.toInteger());
            u8(std::uint8_t(n));
            for (int k = 0; k < n; ++k)
                u8(std::uint8_t(i >> (8 * k)));
            break;
        }
        case Kind::Bit:
            if (v.isNull()) {
                u8(0);
            } else {
                u8(1);
                u8(v.truthy() ? 1 : 0);
            }
            break;
        case Kind::Real:
        case Kind::Float: {
            if (v.isNull()) {
                u8(0);
            } else if (c.kind == Kind::Real) {
                const float f = float(v.toReal());
                std::uint32_t bits;
                std::memcpy(&bits, &f, 4);
                u8(4);
                u32(bits);
            } else {
                const double d = v.toReal();
                std::uint64_t bits;
                std::memcpy(&bits, &d, 8);
                u8(8);
                u64(bits);
            }
            break;
        }
        case Kind::Decimal: decimal(c.precision, c.scale, v); break;
        case Kind::Money:
        case Kind::SmallMoney: {
            if (v.isNull()) {
                u8(0);
                break;
            }
            const std::int64_t m = std::llround(v.toReal() * 10000.0);
            if (c.kind == Kind::Money) {
                u8(8);
                u32(std::uint32_t(std::uint64_t(m) >> 32));
                u32(std::uint32_t(m));
            } else {
                u8(4);
                u32(std::uint32_t(std::int32_t(m)));
            }
            break;
        }
        case Kind::Text:
        case Kind::TextMax: {
            if (v.isNull()) {
                if (c.kind == Kind::Text)
                    u16(0xFFFF);
                else
                    u64(~std::uint64_t(0));
                break;
            }
            const std::string owned = v.type() == Type::Text ? std::string() : v.toText();
            std::u16string wide;
            base::appendUtf16FromUtf8(v.type() == Type::Text ? v.text() : std::string_view(owned), wide);
            if (c.kind == Kind::Text) {
                if (wide.size() > 4000)
                    wide.resize(4000);
                u16(std::uint16_t(wide.size() * 2));
                for (const char16_t ch : wide)
                    u16(ch);
            } else {
                std::vector<std::uint8_t> bytes(wide.size() * 2);
                for (std::size_t i = 0; i < wide.size(); ++i) {
                    bytes[2 * i] = std::uint8_t(wide[i]);
                    bytes[2 * i + 1] = std::uint8_t(wide[i] >> 8);
                }
                plp(bytes.data(), bytes.size());
            }
            break;
        }
        case Kind::Binary:
        case Kind::BinaryMax: {
            if (v.isNull()) {
                if (c.kind == Kind::Binary)
                    u16(0xFFFF);
                else
                    u64(~std::uint64_t(0));
                break;
            }
            const std::string_view bytes = v.type() == Type::Blob
                                               ? std::string_view(reinterpret_cast<const char*>(v.blob().data()),
                                                                  v.blob().size())
                                               : v.text();
            const auto* p = reinterpret_cast<const std::uint8_t*>(bytes.data());
            if (c.kind == Kind::Binary) {
                const std::size_t n = std::min<std::size_t>(bytes.size(), 8000);
                u16(std::uint16_t(n));
                out_.insert(out_.end(), p, p + n);
            } else {
                plp(p, bytes.size());
            }
            break;
        }
        case Kind::Datetime:
        case Kind::SmallDatetime:
        case Kind::Datetime2:
        case Kind::Date: {
            std::int64_t usec;
            if (v.isNull() || !toUsec(v, usec)) {
                u8(0);
                break;
            }
            std::int64_t days = floorDiv(usec, kDay);
            const std::int64_t timeUsec = usec - days * kDay;
            if (c.kind == Kind::Datetime) {
                // Days from 1900-01-01, and the time in 1/300 s.
                std::int64_t ticks = (timeUsec * 3 + 5000) / 10000;
                if (ticks >= 25920000) {
                    ticks = 0;
                    ++days;
                }
                u8(8);
                u32(std::uint32_t(std::int32_t(days - kDaysTo1900)));
                u32(std::uint32_t(ticks));
            } else if (c.kind == Kind::SmallDatetime) {
                std::int64_t minutes = (timeUsec + 30000000) / 60000000;
                if (minutes >= 1440) {
                    minutes = 0;
                    ++days;
                }
                u8(4);
                u16(std::uint16_t(days - kDaysTo1900));
                u16(std::uint16_t(minutes));
            } else {
                const std::uint64_t date = std::uint64_t(days - kDaysTo0001);
                const std::uint64_t time = std::uint64_t(timeUsec) * 10;  // units of 100 ns
                u8(c.kind == Kind::Date ? 3 : 8);
                if (c.kind == Kind::Datetime2) {
                    for (int i = 0; i < 5; ++i)
                        u8(std::uint8_t(time >> (8 * i)));
                }
                for (int i = 0; i < 3; ++i)
                    u8(std::uint8_t(date >> (8 * i)));
            }
            break;
        }
        case Kind::Time: {
            std::uint64_t time;
            if (v.isNull() || !timeOfDay(v, time)) {
                u8(0);
                break;
            }
            u8(5);
            for (int i = 0; i < 5; ++i)
                u8(std::uint8_t(time >> (8 * i)));
            break;
        }
        case Kind::Guid: {
            std::uint8_t bytes[16];
            if (v.isNull() || !guidBytes(v, bytes)) {
                u8(0);
                break;
            }
            u8(16);
            out_.insert(out_.end(), bytes, bytes + 16);
            break;
        }
    }
}

void TokenWriter::colMetadata(const std::vector<Column>& columns)
{
    u8(kColMetadata);
    u16(std::uint16_t(columns.size()));
    for (const Column& c : columns) {
        u32(0);       // the user type
        u16(0x0001);  // nullable
        typeInfo(c);
        bVarChar(c.name);
    }
}

void TokenWriter::row(const std::vector<Column>& columns, const Value* values, std::size_t count)
{
    static const Value null;
    u8(kRow);
    for (std::size_t c = 0; c < columns.size(); ++c)
        value(columns[c], c < count ? values[c] : null);
}

void TokenWriter::returnStatus(std::int32_t status)
{
    u8(kReturnStatus);
    u32(std::uint32_t(status));
}

bool TokenWriter::typedValue(const TypeInfo& t, const Value& v)
{
    switch (t.type) {
        case kInt1:
        case kInt2:
        case kInt4:
        case kInt8:
        case kIntN: {
            const std::uint8_t n = std::uint8_t(t.type == kIntN ? t.maxLength : fixedSize(t.type));
            if (n != 1 && n != 2 && n != 4 && n != 8)
                return false;
            u8(kIntN);
            u8(n);
            if (v.isNull()) {
                u8(0);
            } else {
                u8(n);
                const std::uint64_t i = std::uint64_t(v.toInteger());
                for (int k = 0; k < n; ++k)
                    u8(std::uint8_t(i >> (8 * k)));
            }
            return true;
        }
        case kBit:
        case kBitN:
            u8(kBitN);
            u8(1);
            if (v.isNull()) {
                u8(0);
            } else {
                u8(1);
                u8(v.truthy() ? 1 : 0);
            }
            return true;
        case kFloat4:
        case kFloat8:
        case kFloatN: {
            const std::uint8_t n = std::uint8_t(t.type == kFloatN ? t.maxLength : fixedSize(t.type));
            u8(kFloatN);
            u8(n == 4 ? 4 : 8);
            if (v.isNull()) {
                u8(0);
            } else if (n == 4) {
                const float f = float(v.toReal());
                std::uint32_t bits;
                std::memcpy(&bits, &f, 4);
                u8(4);
                u32(bits);
            } else {
                const double d = v.toReal();
                std::uint64_t bits;
                std::memcpy(&bits, &d, 8);
                u8(8);
                u64(bits);
            }
            return true;
        }
        case kMoney:
        case kMoney4:
        case kMoneyN: {
            u8(kMoneyN);
            u8(8);
            if (v.isNull()) {
                u8(0);
                return true;
            }
            const std::uint64_t m = std::uint64_t(std::llround(v.toReal() * 10000.0));
            u8(8);
            u32(std::uint32_t(m >> 32));
            u32(std::uint32_t(m));
            return true;
        }
        case kDecimal:
        case kNumeric:
        case kDecimalN:
        case kNumericN: {
            if (t.precision < 1 || t.precision > 38 || t.scale > t.precision)
                return false;
            std::uint64_t magnitude;
            bool negative;
            if (!v.isNull() && !scaled(v, t.scale, magnitude, negative))
                return false;  // wider than this writer goes: the type of the value instead
            u8(kDecimalN);
            u8(decimalLength(t.precision));
            u8(t.precision);
            u8(t.scale);
            decimal(t.precision, t.scale, v);
            return true;
        }
        case kNVarChar:
        case kNChar:
        case kBigVarChar:
        case kBigChar: {
            const bool max = t.maxLength == 0xFFFF;
            const bool wide = t.type == kNVarChar || t.type == kNChar;
            const std::size_t limit = max ? 0 : std::min<std::size_t>(wide ? t.maxLength : t.maxLength * 2, 8000);
            u8(kNVarChar);
            u16(max ? 0xFFFF : std::uint16_t(limit));
            out_.insert(out_.end(), kCollation, kCollation + 5);
            if (v.isNull()) {
                if (max)
                    u64(~std::uint64_t(0));
                else
                    u16(0xFFFF);
                return true;
            }
            const std::string text = v.toText();
            std::u16string units;
            base::appendUtf16FromUtf8(text, units);
            if (!max && units.size() * 2 > limit)
                units.resize(limit / 2);
            std::vector<std::uint8_t> bytes(units.size() * 2);
            for (std::size_t i = 0; i < units.size(); ++i) {
                bytes[2 * i] = std::uint8_t(units[i]);
                bytes[2 * i + 1] = std::uint8_t(units[i] >> 8);
            }
            if (max) {
                plp(bytes.data(), bytes.size());
            } else {
                u16(std::uint16_t(bytes.size()));
                out_.insert(out_.end(), bytes.begin(), bytes.end());
            }
            return true;
        }
        case kBigVarBinary:
        case kBigBinary: {
            if (!v.isNull() && v.type() != Type::Blob)
                return false;
            const bool max = t.maxLength == 0xFFFF;
            u8(kBigVarBinary);
            u16(max ? 0xFFFF : std::uint16_t(std::min<std::uint32_t>(t.maxLength, 8000)));
            if (v.isNull()) {
                if (max)
                    u64(~std::uint64_t(0));
                else
                    u16(0xFFFF);
                return true;
            }
            const auto* p = reinterpret_cast<const std::uint8_t*>(v.blob().data());
            std::size_t n = v.blob().size();
            if (max) {
                plp(p, n);
            } else {
                n = std::min<std::size_t>(n, std::min<std::uint32_t>(t.maxLength, 8000));
                u16(std::uint16_t(n));
                out_.insert(out_.end(), p, p + n);
            }
            return true;
        }
        default: return false;
    }
}

void TokenWriter::returnValue(std::uint16_t ordinal, std::string_view name, const TypeInfo& type, const Value& v)
{
    u8(kReturnValue);
    u16(ordinal);
    bVarChar(name);
    u8(0x01);  // an OUTPUT parameter
    u32(0);    // the user type
    u16(0x0001);
    if (typedValue(type, v))
        return;
    Column column;
    switch (v.type()) {
        case Type::Integer: column.kind = Kind::BigInt; break;
        case Type::Real: column.kind = Kind::Float; break;
        case Type::Blob: column.kind = Kind::BinaryMax; break;
        case Type::Datetime: column.kind = Kind::Datetime2; break;
        default: column.kind = Kind::TextMax; break;
    }
    typeInfo(column);
    value(column, v);
}

void appendPackets(std::vector<std::uint8_t>& out, std::uint8_t type, const std::uint8_t* payload, std::size_t size,
                   std::size_t packetSize, std::uint16_t spid)
{
    const std::size_t room = packetSize - kHeaderSize;
    std::uint8_t id = 1;
    std::size_t at = 0;
    do {
        const std::size_t n = std::min(room, size - at);
        const bool last = at + n == size;
        const std::size_t length = n + kHeaderSize;
        const std::uint8_t header[kHeaderSize] = {type,
                                                  std::uint8_t(last ? kEndOfMessage : 0),
                                                  std::uint8_t(length >> 8),
                                                  std::uint8_t(length),
                                                  std::uint8_t(spid >> 8),
                                                  std::uint8_t(spid),
                                                  id++,
                                                  0};
        out.insert(out.end(), header, header + kHeaderSize);
        out.insert(out.end(), payload + at, payload + at + n);
        at += n;
    } while (at < size);
}

}  // namespace sql::tds

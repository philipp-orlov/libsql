// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tokenizer. Comments and whitespace vanish here; everything else becomes a
// token carrying enough information that the parser never re-reads the source.

#include "internal/lexer.hpp"

#include <cctype>

#include "internal/cnumeric.hpp"
#include "internal/dialect.hpp"
#include "internal/types.hpp"

namespace sql::internal {

namespace {

[[noreturn]] void unrecognized(std::string_view text, std::size_t at, std::size_t end)
{
    throw Error(ErrorCode::SyntaxError,
                "unrecognized token: \"" + std::string(text.substr(at, end - at)) + "\"");
}

bool isDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isIdentStart(char c) noexcept
{
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u >= 0x80;
}

bool isIdentChar(char c) noexcept
{
    return isIdentStart(c) || isDigit(c) || c == '$';
}

bool isSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

int hexDigit(char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/// Reads the body of a quoted run, honoring the doubled-delimiter escape.
/// Returns false when the run is unterminated.
bool readQuoted(std::string_view text, std::size_t& i, char close, std::string& out)
{
    ++i;  // the opening delimiter
    std::size_t run = i;
    for (;;) {
        if (i >= text.size())
            return false;
        if (text[i] == close) {
            out.append(text.data() + run, i - run);
            if (i + 1 < text.size() && text[i + 1] == close) {
                out += close;
                i += 2;
                run = i;
                continue;
            }
            ++i;
            return true;
        }
        ++i;
    }
}

/// E'...' (PostgreSQL): a string with backslash escapes, at the opening quote. Appends UTF-8 to out.
bool readEscaped(std::string_view text, std::size_t& i, std::string& out)
{
    ++i;
    const auto hexValue = [&](std::size_t from, std::size_t maxDigits, std::size_t& used) {
        std::uint32_t v = 0;
        used = 0;
        while (used < maxDigits && from + used < text.size() && hexDigit(text[from + used]) >= 0)
            v = v * 16 + std::uint32_t(hexDigit(text[from + used++]));
        return v;
    };
    const auto utf8 = [&](std::uint32_t cp) {
        if (cp < 0x80) {
            out += char(cp);
        } else if (cp < 0x800) {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        } else {
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
    };
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\'') {
            if (i + 1 < text.size() && text[i + 1] == '\'') {
                out += '\'';
                i += 2;
                continue;
            }
            ++i;
            return true;
        }
        if (c != '\\' || i + 1 >= text.size()) {
            out += c;
            ++i;
            continue;
        }
        const char e = text[i + 1];
        i += 2;
        std::size_t used = 0;
        switch (e) {
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'x': {
                const std::uint32_t v = hexValue(i, 2, used);
                if (used == 0) {
                    out += 'x';
                } else {
                    out += char(v);
                    i += used;
                }
                break;
            }
            case 'u':
            case 'U': {
                const std::size_t want = e == 'u' ? 4 : 8;
                const std::uint32_t v = hexValue(i, want, used);
                if (used != want || v > 0x10FFFF)
                    return false;
                utf8(v);
                i += used;
                break;
            }
            default:
                if (e >= '0' && e <= '7') {
                    std::uint32_t v = std::uint32_t(e - '0');
                    for (int k = 0; k < 2 && i < text.size() && text[i] >= '0' && text[i] <= '7'; ++k)
                        v = v * 8 + std::uint32_t(text[i++] - '0');
                    out += char(v & 0xFF);
                } else {
                    out += e;
                }
        }
    }
    return false;
}

/// $$...$$ or $tag$...$tag$ at text[i] == '$': on a match, the content goes to out and i passes the closing tag.
bool readDollarQuoted(std::string_view text, std::size_t& i, std::string& out)
{
    std::size_t k = i + 1;
    if (k < text.size() && isIdentStart(text[k])) {
        while (k < text.size() && isIdentChar(text[k]) && text[k] != '$')
            ++k;
    }
    if (k >= text.size() || text[k] != '$')
        return false;
    const std::string_view tag = text.substr(i, k - i + 1);
    const std::size_t end = text.find(tag, k + 1);
    if (end == std::string_view::npos)
        return false;
    out.assign(text.data() + k + 1, end - k - 1);
    i = end + tag.size();
    return true;
}

}  // namespace

namespace {

std::uint16_t punctOps(std::string_view p) noexcept
{
    if (p == "=" || p == "==" || p == "<>" || p == "!=")
        return kOpEquality;
    if (p == "<" || p == "<=" || p == ">" || p == ">=")
        return kOpRelational;
    if (p == "&" || p == "|" || p == "<<" || p == ">>")
        return kOpBitwise;
    if (p == "+" || p == "-")
        return kOpAdditive;
    if (p == "*" || p == "/" || p == "%")
        return kOpMultiplicative;
    if (p == "||" || p == "->" || p == "->>")
        return kOpConcat;
    if (kPostgresql && (p == "~" || p == "~*" || p == "!~" || p == "!~*" || p == "~~" || p == "!~~" || p == "~~*" || p == "!~~*" ||
                        p == "~~~" || p == "@>" || p == "<@" || p == "&&"))
        return kOpEquality;
    if (kPostgresql && (p == "^" || p == "^@" || p == "#>" || p == "#>>" || p == "#-"))
        return kOpConcat;
    if (kPostgresql && (p == "?|" || p == "?&"))
        return kOpEquality;
    return 0;
}

/// The words the lexer flags: reserved (SQLite keywords without %fallback,
/// never a bare name), join words, and the operator words of the expression
/// grammar. Looked up for every identifier, through a small open-addressing
/// table keyed by the token's folded spelling.
struct WordInfo
{
    const char* word;
    bool reserved;
    bool join;
    std::uint16_t ops;
};

constexpr WordInfo kWordList[] = {
    {"ADD", true, false, 0},          {"ALL", true, false, 0},
    {"ALTER", true, false, 0},        {"AND", true, false, kOpAnd},
    {"AS", true, false, 0},           {"AUTOINCREMENT", true, false, 0},
    {"BETWEEN", true, false, kOpEquality}, {"CASE", true, false, 0},
    {"CHECK", true, false, 0},        {"COLLATE", true, false, kOpCollate},
    {"COMMIT", true, false, 0},       {"CONSTRAINT", true, false, 0},
    {"CREATE", true, false, 0},       {"DEFAULT", true, false, 0},
    {"DEFERRABLE", true, false, 0},   {"DELETE", true, false, 0},
    {"DISTINCT", true, false, 0},     {"DROP", true, false, 0},
    {"ELSE", true, false, 0},         {"ESCAPE", true, false, 0},
    {"EXCEPT", true, false, 0},       {"EXISTS", true, false, 0},
    {"FOREIGN", true, false, 0},      {"FROM", true, false, 0},
    {"GROUP", true, false, 0},        {"HAVING", true, false, 0},
    {"IN", true, false, kOpEquality}, {"INDEX", true, false, 0},
    {"INSERT", true, false, 0},       {"INTERSECT", true, false, 0},
    {"INTO", true, false, 0},         {"IS", true, false, kOpEquality},
    {"ISNULL", true, false, kOpEquality}, {"JOIN", true, false, 0},
    {"LIMIT", true, false, 0},        {"NOT", true, false, kOpEquality},
    {"NOTHING", true, false, 0},      {"NOTNULL", true, false, kOpEquality},
    {"NULL", true, false, 0},         {"ON", true, false, 0},
    {"OR", true, false, kOpOr},       {"ORDER", true, false, 0},
    {"PRIMARY", true, false, 0},      {"REFERENCES", true, false, 0},
    {"SELECT", true, false, 0},       {"SET", true, false, 0},
    {"TABLE", true, false, 0},        {"THEN", true, false, 0},
    {"TO", true, false, 0},           {"TRANSACTION", true, false, 0},
    {"UNION", true, false, 0},        {"UNIQUE", true, false, 0},
    {"UPDATE", true, false, 0},       {"USING", true, false, 0},
    {"VALUES", true, false, 0},       {"WHEN", true, false, 0},
    {"WHERE", true, false, 0},
    {"NATURAL", false, true, 0},      {"LEFT", false, true, 0},
    {"RIGHT", false, true, 0},        {"FULL", false, true, 0},
    {"OUTER", false, true, 0},        {"CROSS", false, true, 0},
    {"INNER", false, true, 0},
    {"LIKE", false, false, kOpEquality}, {"GLOB", false, false, kOpEquality},
    {"REGEXP", false, false, kOpEquality}, {"MATCH", false, false, kOpEquality},
    {"ILIKE", false, false, kPostgresql ? kOpEquality : 0},
    {"SIMILAR", false, false, kPostgresql ? kOpEquality : 0},
};

constexpr std::size_t kWordSlots = 256;  // a power of two, under a third full

constexpr std::size_t wordSlot(std::uint64_t fold, std::size_t length) noexcept
{
    std::uint64_t h = (fold ^ (std::uint64_t(length) << 56)) * 0x9E3779B97F4A7C15ull;
    return std::size_t(h >> 56) & (kWordSlots - 1);
}

constexpr std::size_t cstrlen(const char* s) noexcept
{
    std::size_t n = 0;
    while (s[n])
        ++n;
    return n;
}

class WordTable
{
public:
    WordTable() noexcept
    {
        for (std::int16_t& s : slots_)
            s = -1;
        for (std::size_t i = 0; i < sizeof kWordList / sizeof kWordList[0]; ++i) {
            const std::size_t n = cstrlen(kWordList[i].word);
            const std::uint64_t f = Token::foldWord(kWordList[i].word, n);
            std::size_t at = wordSlot(f, n);
            while (slots_[at] >= 0)
                at = (at + 1) & (kWordSlots - 1);
            slots_[at] = std::int16_t(i);
            folds_[at] = f;
            lengths_[at] = std::uint8_t(n);
        }
    }

    /// The entry spelled `w` (any case), or null. `fold` is foldWord(w).
    const WordInfo* find(std::string_view w, std::uint64_t fold) const noexcept
    {
        if (w.empty() || w.size() > 15)
            return nullptr;
        for (std::size_t at = wordSlot(fold, w.size());; at = (at + 1) & (kWordSlots - 1)) {
            const std::int16_t i = slots_[at];
            if (i < 0)
                return nullptr;
            if (folds_[at] == fold && lengths_[at] == w.size() &&
                (w.size() <= 8 || equalsNoCase(w.substr(8), std::string_view(kWordList[i].word + 8))))
                return &kWordList[i];
        }
    }

private:
    std::int16_t slots_[kWordSlots];
    std::uint64_t folds_[kWordSlots] = {};
    std::uint8_t lengths_[kWordSlots] = {};
};

const WordTable& words() noexcept
{
    static const WordTable table;
    return table;
}

const WordInfo* lookupWord(std::string_view w) noexcept
{
    return words().find(w, Token::foldWord(w.data(), w.size()));
}

}  // namespace

bool isReservedWord(std::string_view w) noexcept
{
    const WordInfo* info = lookupWord(w);
    return info && info->reserved;
}

bool isJoinWord(std::string_view w) noexcept
{
    const WordInfo* info = lookupWord(w);
    return info && info->join;
}

std::vector<Token> tokenize(std::string_view text)
{
    std::vector<Token> out;
    tokenizeInto(text, out);
    return out;
}

void tokenizeInto(std::string_view text, std::vector<Token>& out, bool typed)
{
    out.clear();
    out.reserve(text.size() / 3 + 4);
    std::size_t i = 0;

    while (i < text.size()) {
        const char c = text[i];

        if (isSpace(c)) {
            ++i;
            continue;
        }
        if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
            while (i < text.size() && text[i] != '\n')
                ++i;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            if (kPostgresql) {
                // PostgreSQL's block comments nest, and must end.
                const std::size_t from = i;
                int depth = 1;
                i += 2;
                while (i < text.size() && depth > 0) {
                    if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
                        ++depth;
                        i += 2;
                    } else if (text[i] == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                        --depth;
                        i += 2;
                    } else {
                        ++i;
                    }
                }
                if (depth > 0)
                    throw Error(ErrorCode::SyntaxError, "unterminated /* comment at or near \"" +
                                                            std::string(text.substr(from, 2)) + "\"");
                continue;
            }
            // SQLite lets an unterminated block comment run to the end.
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/'))
                ++i;
            i = i + 1 < text.size() ? i + 2 : text.size();
            continue;
        }

        Token& t = out.emplace_back();
        t.offset = std::uint32_t(i);
        const std::size_t start = i;

        // X'0011ff' -- a blob literal, checked before the identifier rule.
        if ((c == 'x' || c == 'X') && i + 1 < text.size() && text[i + 1] == '\'') {
            i += 2;
            const std::size_t hexStart = i;
            while (i < text.size() && text[i] != '\'')
                ++i;
            if (i >= text.size() || (i - hexStart) % 2 != 0)
                unrecognized(text, start, i < text.size() ? i + 1 : i);
            const std::size_t hexLen = i - hexStart;
            const std::size_t byteLen = hexLen / 2;
            ++i;
            std::byte* dst = t.value.resetBlob(byteLen);
            for (std::size_t k = 0; k < byteLen; ++k) {
                const int hi = hexDigit(text[hexStart + k * 2]);
                const int lo = hexDigit(text[hexStart + k * 2 + 1]);
                if (hi < 0 || lo < 0)
                    unrecognized(text, start, i);
                dst[k] = std::byte(hi * 16 + lo);
            }
            t.kind = Tok::BlobLiteral;
        } else if (kMssql && (c == 'N' || c == 'n') && i + 1 < text.size() && text[i + 1] == '\'') {
            // N'text': a Unicode string. Every string is UTF-8 here.
            ++i;
            std::string s;
            if (!readQuoted(text, i, '\'', s))
                unrecognized(text, start, text.size());
            t.kind = Tok::String;
            t.value = Value(std::move(s));
        } else if (kDollarQuotes && (c == 'E' || c == 'e') && i + 1 < text.size() && text[i + 1] == '\'') {
            // E'text': backslash escapes.
            ++i;
            std::string s;
            if (!readEscaped(text, i, s))
                unrecognized(text, start, text.size());
            t.kind = Tok::String;
            t.value = Value(std::move(s));
        } else if (kDollarQuotes && c == '$' && i + 1 < text.size() && (text[i + 1] == '$' || isIdentStart(text[i + 1])) &&
                   [&] {
                       std::string s;
                       std::size_t k = i;
                       if (!readDollarQuoted(text, k, s))
                           return false;
                       i = k;
                       t.kind = Tok::String;
                       t.value = Value(std::move(s));
                       return true;
                   }()) {
            // $$text$$ and $tag$text$tag$: a string with no escapes.
        } else if (kDollarQuotes && c == '$' && i + 1 < text.size() && isDigit(text[i + 1])) {
            // $1, $2: parameters by number.
            ++i;
            while (i < text.size() && isDigit(text[i]))
                ++i;
            t.kind = Tok::Parameter;
            t.text.assign(text.data() + start, i - start);
        } else if (kPostgresql && c == ':' && i + 1 < text.size() && (text[i + 1] == ':' || text[i + 1] == '=')) {
            // :: casts, := assigns (PL/pgSQL and named arguments).
            t.kind = Tok::Punct;
            t.text.assign(text.data() + i, 2);
            i += 2;
        } else if (typed && c == ':') {
            // x[a:b], and name: value.
            t.kind = Tok::Punct;
            t.text = ":";
            ++i;
        } else if (kMssql && (c == '#' || (c == '@' && i + 1 < text.size() && text[i + 1] == '@'))) {
            // #temp and ##temp are table names; @@name is a function with no arguments.
            while (i < text.size() && (text[i] == c))
                ++i;
            while (i < text.size() && isIdentChar(text[i]))
                ++i;
            if (i - start < 2 || (c == '@' && i - start < 3))
                unrecognized(text, start, i);
            t.kind = Tok::Identifier;
            t.text.assign(text.data() + start, i - start);
        } else if (isIdentStart(c)) {
            while (i < text.size() && isIdentChar(text[i]))
                ++i;
            t.kind = Tok::Identifier;
            t.text.assign(text.data() + (start), i - start);
            if (kFoldNamesToLower && !typed)
                for (char& ch : t.text)
                    ch = ch >= 'A' && ch <= 'Z' ? char(ch + 32) : ch;
        } else if (c == '"' || (c == '`' && !kPostgresql)) {
            t.kind = Tok::Identifier;
            t.quoted = true;
            if (!readQuoted(text, i, c, t.text))
                unrecognized(text, start, text.size());
        } else if (c == '[' && !kPostgresql) {
            while (i < text.size() && text[i] != ']')
                ++i;
            if (i >= text.size())
                unrecognized(text, start, text.size());
            t.kind = Tok::Identifier;
            t.quoted = true;
            t.text.assign(text.data() + (start + 1), i - start - 1);
            ++i;
        } else if (c == '\'') {
            std::string s;
            if (!readQuoted(text, i, '\'', s))
                unrecognized(text, start, text.size());
            t.kind = Tok::String;
            t.value = Value(std::move(s));
        } else if (isDigit(c) || (c == '.' && i + 1 < text.size() && isDigit(text[i + 1]))) {
            t.kind = Tok::Number;
            if (c == '0' && i + 2 < text.size() + 0 && (text[i + 1] == 'x' || text[i + 1] == 'X') &&
                i + 2 < text.size() && hexDigit(text[i + 2]) >= 0) {
                i += 2;
                std::uint64_t v = 0;
                std::size_t digits = 0;
                while (i < text.size() && hexDigit(text[i]) >= 0) {
                    v = (v << 4) | std::uint64_t(hexDigit(text[i]));
                    ++digits;
                    ++i;
                }
                if (i < text.size() && isIdentChar(text[i])) {
                    while (i < text.size() && isIdentChar(text[i]))
                        ++i;
                    unrecognized(text, start, i);
                }
                if (digits > 16)
                    throw Error(ErrorCode::SyntaxError,
                                "hex literal too big: " + std::string(text.substr(start, i - start)));
                t.value = Value(std::int64_t(v));
            } else if (const auto isBit = [&](std::size_t k) { return k < text.size() && (text[k] == '0' || text[k] == '1'); };
                       typed && c == '0' && i + 2 < text.size() && (text[i + 1] == 'b' || text[i + 1] == 'B') && isBit(i + 2)) {
                std::uint64_t v = 0;
                for (i += 2; isBit(i) || (i < text.size() && text[i] == '_' && isBit(i + 1)); ++i) {
                    if (v >> 62)
                        throw Error(ErrorCode::SyntaxError, "binary literal too big");
                    v = text[i] == '_' ? v : v << 1 | std::uint64_t(text[i] - '0');
                }
                t.value = Value(std::int64_t(v));
            } else {
                bool fractional = false;
                // Typed parse: 1_000.
                const auto isPart = [&] { return isDigit(text[i]) || (typed && text[i] == '_' && isDigit(text[i - 1]) && i + 1 < text.size() && isDigit(text[i + 1])); };
                while (i < text.size() && isPart())
                    ++i;
                if (i < text.size() && text[i] == '.' && !(kPostgresql && i + 1 < text.size() && text[i + 1] == '.')) {
                    fractional = true;
                    ++i;
                    while (i < text.size() && isPart())
                        ++i;
                }
                if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
                    std::size_t probe = i + 1;
                    if (probe < text.size() && (text[probe] == '+' || text[probe] == '-'))
                        ++probe;
                    if (probe < text.size() && isDigit(text[probe])) {
                        fractional = true;
                        i = probe;
                        while (i < text.size() && isDigit(text[i]))
                            ++i;
                    } else {
                        unrecognized(text, start, probe);
                    }
                }
                if (i < text.size() && isIdentChar(text[i])) {
                    while (i < text.size() && isIdentChar(text[i]))
                        ++i;
                    unrecognized(text, start, i);
                }
                std::string_view digits = text.substr(start, i - start);
                std::string plain;
                if (digits.find('_') != std::string_view::npos) {
                    for (const char d : digits)
                        if (d != '_')
                            plain += d;
                    digits = plain;
                }
                std::int64_t iv = 0;
                double dv = 0;
                if (!fractional && parseNumber(digits, iv, dv, true) == NumKind::Integer) {
                    t.value = Value(iv);
                } else {
                    parseNumber(digits, iv, dv, true);
                    t.value = Value(dv);
                    t.minInt = !fractional && digits == "9223372036854775808";
                }
            }
        } else if (kPostgresql && c == '?' && i + 1 < text.size() && (text[i + 1] == '|' || text[i + 1] == '&')) {
            // ?| and ?&: jsonb has any of the keys, has all of them.
            t.kind = Tok::Punct;
            t.text.assign(text.data() + i, 2);
            i += 2;
        } else if (kPostgresql && c == '#' && i + 1 < text.size() && (text[i + 1] == '>' || text[i + 1] == '-')) {
            // #> and #>>: the value at a path of jsonb; #-: jsonb without it.
            t.kind = Tok::Punct;
            const std::size_t len = text[i + 1] == '>' && i + 2 < text.size() && text[i + 2] == '>' ? 3 : 2;
            t.text.assign(text.data() + i, len);
            i += len;
        } else if (c == '?') {
            ++i;
            while (i < text.size() && isDigit(text[i]))
                ++i;
            t.kind = Tok::Parameter;
            t.text.assign(text.data() + (start), i - start);
        } else if (kPostgresql && c == '@' && i + 1 < text.size() && text[i + 1] == '>') {
            // @> contains, of arrays.
            t.kind = Tok::Punct;
            t.text.assign("@>");
            i += 2;
        } else if (c == ':' || c == '@' || c == '$' || c == '#') {
            ++i;
            while (i < text.size() && isIdentChar(text[i]))
                ++i;
            // TCL-style $a::b(c) suffixes, which SQLite also accepts. In a typed parse, :: after a parameter is a cast.
            if (c == '$' && !typed) {
                while (i + 1 < text.size() && text[i] == ':' && text[i + 1] == ':') {
                    i += 2;
                    while (i < text.size() && isIdentChar(text[i]))
                        ++i;
                }
                if (i < text.size() && text[i] == '(') {
                    while (i < text.size() && text[i] != ')' && !isSpace(text[i]))
                        ++i;
                    if (i < text.size() && text[i] == ')')
                        ++i;
                }
            }
            if (i == start + 1 && kMssql && c == ':') {
                // The end of a label (Transact-SQL).
                t.kind = Tok::Punct;
                t.text.assign(":");
            } else {
                if (i == start + 1)
                    unrecognized(text, start, i);
                t.kind = Tok::Parameter;
                t.text.assign(text.data() + (start), i - start);
            }
        } else {
            // Longest operator first: ->> then the two-character ones.
            t.kind = Tok::Punct;
            const char n1 = i + 1 < text.size() ? text[i + 1] : '\0';
            const char n2 = i + 2 < text.size() ? text[i + 2] : '\0';
            std::size_t len = 1;
            switch (c) {
                case '-': len = n1 == '>' ? (n2 == '>' ? 3 : 2) : 1; break;
                case '{': case '}':  // {'a': 1}
                    if (!typed)
                        unrecognized(text, start, start + 1);
                    break;
                case '[': case ']': case '^':
                    if (!kPostgresql)
                        unrecognized(text, start, start + 1);
                    len = c == '^' && n1 == '@' ? 2 : 1;
                    break;
                case '<': len = (n1 == '>' || n1 == '=' || n1 == '<' || (kPostgresql && n1 == '@')) ? 2 : 1; break;
                case '>': len = (n1 == '=' || n1 == '>') ? 2 : 1; break;
                case '!':
                    if (kPostgresql && n1 == '~') {
                        len = n2 == '*' ? 3 : n2 == '~' ? (i + 3 < text.size() && text[i + 3] == '*' ? 4 : 3) : 2;
                        break;
                    }
                    if (kMssql && (n1 == '<' || n1 == '>')) {
                        // !< is >= and !> is <=.
                        t.text = n1 == '<' ? ">=" : "<=";
                        i += 2;
                        len = 0;
                        break;
                    }
                    if (n1 != '=')
                        unrecognized(text, start, start + 1);
                    len = 2;
                    break;
                case '=': len = n1 == '=' || (kPostgresql && n1 == '>') ? 2 : 1; break;
                case '|': len = n1 == '|' ? 2 : 1; break;
                case '+': case '*': case '/': case '%':
                    // += -= *= /= %= assign in SET and UPDATE.
                    len = kMssql && n1 == '=' ? 2 : 1;
                    break;
                case '.': len = kPostgresql && n1 == '.' ? 2 : 1; break;
                case '~': len = !kPostgresql ? 1 : n1 == '*' ? 2 : n1 == '~' ? (n2 == '*' || n2 == '~' ? 3 : 2) : 1; break;
                case '&': len = kPostgresql && n1 == '&' ? 2 : 1; break;
                case '(': case ')': case ',': case ';': break;
                default: unrecognized(text, start, start + 1);
            }
            if (kMssql && c == '-' && n1 == '=')
                len = 2;
            if (len) {
                t.text.assign(text.data() + i, len);
                i += len;
            }
        }
        t.length = std::uint32_t(i - start);
        if (t.kind == Tok::Punct)
            t.ops = punctOps(t.text);
        else if (kPostgresql && t.kind == Tok::Parameter && t.text == "?")
            t.ops = kOpEquality;  // after an expression, jsonb ? key
        else if (t.kind == Tok::Identifier) {
            t.fold = Token::foldWord(t.text.data(), t.text.size());
            if (const WordInfo* info = words().find(t.text, t.fold)) {
                if (!t.quoted)
                    t.ops = info->ops;
                t.reserved = info->reserved;
                t.joinWord = info->join;
            }
        }
    }

    Token end;
    end.offset = std::uint32_t(text.size());
    out.push_back(std::move(end));
}

namespace {

}  // namespace

bool isCompleteStatement(std::string_view text)
{
    // Zero-allocation streaming state machine matching sqlite3_complete:
    // tracks whether the last significant token is ';' outside a CREATE TRIGGER body.
    bool sawSemi = false;
    int state = 0;      // 0 normal, 1 saw CREATE, 2 saw CREATE [TEMP] TRIGGER, 3 in body, 4 other DDL/stmt
    int caseDepth = 0;  // nested CASE ... END inside trigger body
    bool pendingEnd = false;
    const auto tagChar = [](char ch) noexcept {
        return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' ||
               static_cast<unsigned char>(ch) >= 0x80;
    };
    const auto wordIs = [](std::string_view w, std::string_view kw) noexcept {
        return w.size() == kw.size() && equalsNoCase(w, kw);
    };
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n) {
        const char ch = text[i];
        if (isSpace(ch)) {
            ++i;
            continue;
        }
        if (ch == '-' && i + 1 < n && text[i + 1] == '-') {
            i += 2;
            while (i < n && text[i] != '\n')
                ++i;
            continue;
        }
        if (ch == '/' && i + 1 < n && text[i + 1] == '*') {
            if (kPostgresql) {
                int depth = 1;
                i += 2;
                while (i < n && depth > 0) {
                    if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
                        ++depth;
                        i += 2;
                    } else if (text[i] == '*' && i + 1 < n && text[i + 1] == '/') {
                        --depth;
                        i += 2;
                    } else {
                        ++i;
                    }
                }
                if (depth > 0)
                    return true;  // matches previous catch-block behavior for non-quote lexer error
                continue;
            }
            i += 2;
            while (i + 1 < n && !(text[i] == '*' && text[i + 1] == '/'))
                ++i;
            i = i + 1 < n ? i + 2 : n;
            continue;
        }
        if (kDollarQuotes && ch == '$' && i + 1 < n && (text[i + 1] == '$' || isIdentStart(text[i + 1]))) {
            std::size_t j = i + 1;
            while (j < n && tagChar(text[j]))
                ++j;
            if (j < n && text[j] == '$') {
                const std::string_view tag = text.substr(i, j + 1 - i);
                const std::size_t close = text.find(tag, j + 1);
                if (close == std::string_view::npos)
                    return false;
                i = close + tag.size();
                sawSemi = false;
                pendingEnd = false;
                continue;
            }
        }
        if (kDollarQuotes && (ch == 'E' || ch == 'e') && i + 1 < n && text[i + 1] == '\'') {
            i += 2;
            bool closed = false;
            while (i < n) {
                if (text[i] == '\\') {
                    if (i + 1 >= n)
                        return false;
                    i += 2;
                    continue;
                }
                if (text[i] == '\'') {
                    if (i + 1 < n && text[i + 1] == '\'') {
                        i += 2;
                        continue;
                    }
                    ++i;
                    closed = true;
                    break;
                }
                ++i;
            }
            if (!closed)
                return false;
            sawSemi = false;
            pendingEnd = false;
            continue;
        }
        if (ch == '\'' || ch == '"' || (ch == '`' && !kPostgresql)) {
            const char q = ch;
            ++i;
            bool closed = false;
            while (i < n) {
                if (text[i] == q) {
                    if (i + 1 < n && text[i + 1] == q) {
                        i += 2;
                        continue;
                    }
                    ++i;
                    closed = true;
                    break;
                }
                ++i;
            }
            if (!closed)
                return false;
            sawSemi = false;
            pendingEnd = false;
            continue;
        }
        if (ch == '[' && !kPostgresql) {
            ++i;
            while (i < n && text[i] != ']')
                ++i;
            if (i >= n)
                return true;  // unterminated bracket matches previous catch-block behavior
            ++i;
            sawSemi = false;
            pendingEnd = false;
            continue;
        }
        if (ch == ';') {
            ++i;
            if (state == 3) {
                if (pendingEnd && caseDepth == 0) {
                    state = 0;
                    sawSemi = true;
                } else {
                    sawSemi = false;
                }
                pendingEnd = false;
                continue;
            }
            state = 0;
            caseDepth = 0;
            pendingEnd = false;
            sawSemi = true;
            continue;
        }
        if (isIdentStart(ch)) {
            const std::size_t start = i;
            ++i;
            while (i < n && isIdentChar(text[i]))
                ++i;
            const std::string_view w = text.substr(start, i - start);
            sawSemi = false;
            pendingEnd = false;
            switch (state) {
                case 0:
                    if (wordIs(w, "CREATE"))
                        state = 1;
                    break;
                case 1:
                    if (wordIs(w, "TRIGGER"))
                        state = 2;
                    else if (!(wordIs(w, "TEMP") || wordIs(w, "TEMPORARY")))
                        state = 4;
                    break;
                case 2:
                    if (wordIs(w, "BEGIN")) {
                        state = 3;
                        caseDepth = 0;
                    }
                    break;
                case 3:
                    if (wordIs(w, "CASE"))
                        ++caseDepth;
                    else if (wordIs(w, "END")) {
                        if (caseDepth > 0)
                            --caseDepth;
                        else
                            pendingEnd = true;
                    }
                    break;
                default:
                    break;
            }
            continue;
        }
        ++i;
        sawSemi = false;
        pendingEnd = false;
    }
    return sawSemi;
}

}  // namespace sql::internal

// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "internal/cnumeric.hpp"

#include <charconv>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "base/number.hpp"

#ifdef _WIN32
#include <locale.h>
#else
#include <locale.h>
#if defined(__APPLE__)
#include <xlocale.h>  // _snprintf_l / strtod_l fallback
#endif
#endif

namespace sql::internal {
namespace {

#ifdef _WIN32
_locale_t cLocale() noexcept
{
    static const _locale_t locale = _create_locale(LC_ALL, "C");
    return locale;
}
#else
locale_t cLocale() noexcept
{
    static const locale_t locale = newlocale(LC_ALL_MASK, "C", static_cast<locale_t>(nullptr));
    return locale;
}

/// Makes the C locale current for this thread only, so snprintf writes '.'.
class ScopedCLocale
{
public:
    ScopedCLocale() noexcept : previous_(uselocale(cLocale())) {}
    ~ScopedCLocale() { uselocale(previous_); }
    ScopedCLocale(const ScopedCLocale&) = delete;
    ScopedCLocale& operator=(const ScopedCLocale&) = delete;

private:
    locale_t previous_;
};
#endif

bool isAsciiSpace(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

}  // namespace

double parseDouble(std::string_view text, std::size_t* consumed) noexcept
{
    std::size_t ws = 0;
    while (ws < text.size() && isAsciiSpace(text[ws]))
        ++ws;
    const base::ParsedDouble r = base::parseDouble(text.substr(ws));
    if (consumed)
        *consumed = r.consumed ? ws + r.consumed : 0;
    return r.value;
}

double parseDouble(const char* text, char** end) noexcept
{
    if (!text) {
        if (end)
            *end = nullptr;
        return 0.0;
    }
    std::size_t used = 0;
    const double v = parseDouble(std::string_view(text), &used);
    if (end)
        *end = const_cast<char*>(text + used);
    return v;
}

int formatShortest(char* buf, std::size_t size, double v) noexcept
{
    // The test of buf is for GCC: with the sanitizers it warns about a path with a null buffer.
    if (!buf || size == 0)
        return 0;
    if (std::isfinite(v) && size > base::kMaxShortest) {
        if (v == 0.0) {
            std::size_t n = 0;
            if (std::signbit(v))
                buf[n++] = '-';
            buf[n++] = '0';
            buf[n] = '\0';
            return int(n);
        }
        std::size_t n = 0;
        if (v < 0.0) {
            buf[n++] = '-';
            v = -v;
        }
        const base::ShortestDigits d = base::shortestDigits(v);
        const int exp = d.pointPosition - 1;
        // Match %.15g exponent thresholds: fixed for -4 <= exp < 15 (and clean integers up to 15 digits).
        if (exp >= -4 && exp < 15) {
            if (d.pointPosition <= 0) {
                buf[n++] = '0';
                buf[n++] = '.';
                for (int i = 0; i < -d.pointPosition; ++i)
                    buf[n++] = '0';
                std::memcpy(buf + n, d.digits, std::size_t(d.count));
                n += std::size_t(d.count);
            } else if (d.pointPosition >= d.count) {
                std::memcpy(buf + n, d.digits, std::size_t(d.count));
                n += std::size_t(d.count);
                for (int i = d.count; i < d.pointPosition; ++i)
                    buf[n++] = '0';
            } else {
                const std::size_t intPart = std::size_t(d.pointPosition);
                std::memcpy(buf + n, d.digits, intPart);
                n += intPart;
                buf[n++] = '.';
                const std::size_t fracPart = std::size_t(d.count - d.pointPosition);
                std::memcpy(buf + n, d.digits + intPart, fracPart);
                n += fracPart;
            }
        } else {
            buf[n++] = d.digits[0];
            if (d.count > 1) {
                buf[n++] = '.';
                std::memcpy(buf + n, d.digits + 1, std::size_t(d.count - 1));
                n += std::size_t(d.count - 1);
            }
            buf[n++] = 'e';
            int e = exp;
            if (e < 0) {
                buf[n++] = '-';
                e = -e;
            } else {
                buf[n++] = '+';
            }
            if (e >= 100) {
                buf[n++] = char('0' + e / 100);
                e %= 100;
            }
            buf[n++] = char('0' + e / 10);
            buf[n++] = char('0' + e % 10);
        }
        buf[n] = '\0';
        return int(n);
    }
#ifndef _WIN32
    const ScopedCLocale scope;
#endif
    int n = 0;
    for (const int precision : {15, 16, 17}) {
#ifdef _WIN32
        n = _snprintf_l(buf, size, "%.*g", cLocale(), precision, v);
#else
        n = std::snprintf(buf, size, "%.*g", precision, v);
#endif
        if (parseDouble(buf, nullptr) == v)
            break;
    }
    return n;
}

int formatPrecision(char* buf, std::size_t size, double v, int precision) noexcept
{
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    if (size > 1 && std::isfinite(v) && precision >= 1) {
        const std::to_chars_result r =
            std::to_chars(buf, buf + size - 1, v, std::chars_format::general, precision);
        if (r.ec == std::errc()) {
            *r.ptr = '\0';
            return int(r.ptr - buf);
        }
    }
#endif
#ifdef _WIN32
    return _snprintf_l(buf, size, "%.*g", cLocale(), precision, v);
#else
    const ScopedCLocale scope;
    return std::snprintf(buf, size, "%.*g", precision, v);
#endif
}

int formatDouble(char* buf, std::size_t size, const char* spec, double v) noexcept
{
#ifdef _WIN32
    return _snprintf_l(buf, size, spec, cLocale(), v);
#else
    const ScopedCLocale scope;
    return std::snprintf(buf, size, spec, v);
#endif
}

}  // namespace sql::internal

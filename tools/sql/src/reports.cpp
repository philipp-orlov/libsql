// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "reports.hpp"

#include "json/json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace sqlweb {

namespace {

bool withinMaxDepth(std::string_view text, int maxDepth) noexcept
{
    int depth = 0;
    bool inString = false;
    bool escape = false;
    for (char c : text) {
        if (inString) {
            if (escape) {
                escape = false;
            } else if (c == '\\') {
                escape = true;
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (c == '"') {
            inString = true;
        } else if (c == '{' || c == '[') {
            if (++depth > maxDepth)
                return false;
        } else if (c == '}' || c == ']') {
            if (--depth < 0)
                return false;
        }
    }
    return !inString && depth == 0;
}

}  // namespace

bool ReportStore::validName(std::string_view name)
{
    if (name.empty() || name.size() > 80 || name.back() == '.')
        return false;
    if (!std::isalnum(static_cast<unsigned char>(name.front())))
        return false;
    for (char c : name) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '_' || c == '-' || c == '.';
        if (!ok || static_cast<unsigned char>(c) >= 0x80)
            return false;
    }
    return name.find("..") == std::string_view::npos;
}

bool ReportStore::validJson(std::string_view text)
{
    if (!withinMaxDepth(text, 64))
        return false;
    json::Json parsed;
    std::string err;
    json::Json::Limits limits;
    limits.maxBytes = kMaxBytes;
    return json::Json::parse(text, parsed, err, limits);
}

std::filesystem::path ReportStore::file(std::string_view name) const
{
    return directory_ / (std::string(name) + ".json");
}

std::vector<ReportInfo> ReportStore::list() const
{
    std::vector<ReportInfo> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory_, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        if (path.extension() != ".json" || !it->is_regular_file(ec))
            continue;
        const std::string name = path.stem().string();
        if (!validName(name))
            continue;
        ReportInfo info;
        info.name = name;
        info.size = static_cast<std::uint64_t>(it->file_size(ec));
        // file_clock has no portable conversion before C++20: measure against "now" on both clocks
        const auto age = std::filesystem::file_time_type::clock::now() - it->last_write_time(ec);
        info.modified = std::chrono::duration_cast<std::chrono::seconds>(
                            (std::chrono::system_clock::now() - age).time_since_epoch())
                            .count();
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const ReportInfo& a, const ReportInfo& b) { return a.name < b.name; });
    return out;
}

std::optional<std::string> ReportStore::read(std::string_view name) const
{
    if (!validName(name))
        return std::nullopt;
    const auto path = file(name);
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaxBytes)
        return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string text;
    text.resize(static_cast<std::size_t>(size));
    if (size > 0 && !in.read(text.data(), static_cast<std::streamsize>(size)))
        return std::nullopt;
    return text;
}

void ReportStore::write(std::string_view name, std::string_view json) const
{
    if (!validName(name))
        throw std::runtime_error("invalid report name");
    std::error_code ec;
    std::filesystem::create_directories(directory_, ec);
    if (ec)
        throw std::runtime_error("cannot create " + directory_.string() + ": " + ec.message());
    const auto target = file(name);
    auto temporary = target;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(json.data(), static_cast<std::streamsize>(json.size()));
        out.flush();
        if (!out)
            throw std::runtime_error("cannot write " + temporary.string());
    }
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot replace " + target.string());
    }
}

bool ReportStore::remove(std::string_view name) const
{
    if (!validName(name))
        return false;
    std::error_code ec;
    return std::filesystem::remove(file(name), ec);
}

}  // namespace sqlweb

#include "util.h"

#include <cctype>
#include <cstdint>
#include <cstdio>

namespace NYdb::NOdbc {

namespace {

void TrimInPlace(std::string& value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
}

} // namespace

std::string FormatDbmsVersion(const std::string& version) {
    unsigned major = 0, minor = 0, patch = 0;
    const auto format = version.starts_with("stable-") ? "stable-%2u-%2u-%4u" : "%2u.%2u.%4u";
    if (std::sscanf(version.c_str(), format, &major, &minor, &patch) < 2) {
        return "00.00.0000 " + version;
    }
    char prefix[32];
    std::snprintf(prefix, sizeof(prefix), "%02u.%02u.%04u", major, minor, patch);
    return std::string(prefix) + " " + version;
}

std::string GetString(SQLCHAR* str, SQLINTEGER length) {
    if (!str) {
        return {};
    }
    if (length == SQL_NTS) {
        return std::string(reinterpret_cast<const char*>(str));
    }
    if (length <= 0) {
        return {};
    }
    size_t size = static_cast<size_t>(length);
    if (str[size - 1] == 0) {
        --size;
    }
    return std::string(reinterpret_cast<const char*>(str), size);
}

std::string GetString(SQLWCHAR* str, SQLINTEGER length) {
    if (!str) {
        return {};
    }

    size_t size = 0;
    if (length == SQL_NTS) {
        while (str[size] != 0) {
            ++size;
        }
    } else if (length > 0) {
        size = static_cast<size_t>(length);
    } else {
        return {};
    }

    return DecodeWideString({str, size});
}

std::string DecodeWideString(std::span<const SQLWCHAR> text) {
    // Accept explicit lengths that include the terminating NUL.
    if (!text.empty() && text.back() == 0) {
        text = text.first(text.size() - 1);
    }
    std::string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        uint32_t codePoint = text[i];
        if (codePoint >= 0xd800 && codePoint <= 0xdbff) {
            if (i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
                codePoint = 0x10000 + ((codePoint - 0xd800) << 10) + (text[++i] - 0xdc00);
            } else {
                codePoint = 0xfffd;
            }
        } else if (codePoint >= 0xdc00 && codePoint <= 0xdfff) {
            codePoint = 0xfffd;
        }

        if (codePoint <= 0x7f) {
            result.push_back(static_cast<char>(codePoint));
        } else if (codePoint <= 0x7ff) {
            result.push_back(static_cast<char>(0xc0 | (codePoint >> 6)));
            result.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
        } else if (codePoint <= 0xffff) {
            result.push_back(static_cast<char>(0xe0 | (codePoint >> 12)));
            result.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (codePoint >> 18)));
            result.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (codePoint & 0x3f)));
        }
    }
    return result;
}

bool StartsWithPrefix(const char* s, size_t sLen, const char* prefix, size_t prefixLen) {
    if (sLen < prefixLen) {
        return false;
    }
    for (size_t i = 0; i < prefixLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

TConnectionStringEntries ParseConnectionStringEntries(std::string_view connectionString) {
    TConnectionStringEntries entries;
    size_t pos = 0;
    while (pos < connectionString.size()) {
        const size_t eq = connectionString.find_first_of("=;", pos);
        if (eq == std::string::npos) break;
        if (connectionString[eq] == ';') {
            pos = eq + 1;
            continue;
        }
        std::string key(connectionString.substr(pos, eq - pos));
        TrimInPlace(key);
        if (key.empty()) {
            break;
        }

        size_t valueStart = eq + 1;
        size_t valueEnd = connectionString.size();
        if (valueStart < connectionString.size() && connectionString[valueStart] == '{') {
            ++valueStart;
            std::string value;
            size_t i = valueStart;
            while (i < connectionString.size()) {
                if (connectionString[i] != '}') {
                    value.push_back(connectionString[i++]);
                    continue;
                }
                if (i + 1 < connectionString.size() && connectionString[i + 1] == '}') {
                    value.push_back('}');
                    i += 2;
                    continue;
                }
                pos = i + 1;
                if (pos < connectionString.size() && connectionString[pos] == ';') {
                    ++pos;
                }
                break;
            }
            if (i == connectionString.size()) {
                pos = connectionString.size();
            }
            entries.emplace_back(std::move(key), std::move(value));
            continue;
        }

        const size_t sc = connectionString.find(';', valueStart);
        if (sc != std::string::npos) {
            valueEnd = sc;
            pos = sc + 1;
        } else {
            pos = connectionString.size();
        }
        std::string val(connectionString.substr(valueStart, valueEnd - valueStart));
        TrimInPlace(val);
        entries.emplace_back(std::move(key), std::move(val));
    }
    return entries;
}

std::map<std::string, std::string> ParseConnectionString(std::string_view connectionString) {
    std::map<std::string, std::string> params;
    for (auto&& [key, value] : ParseConnectionStringEntries(connectionString)) {
        params[std::move(key)] = std::move(value);
    }
    return params;
}

} // namespace NYdb::NOdbc

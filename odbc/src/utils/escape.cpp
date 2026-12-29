#include "escape.h"

#include "sql_type_map.h"
#include "error_manager.h"

#include <chrono>

#include <algorithm>
#include <bitset>
#include <cctype>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace NYdb::NOdbc {
namespace {

bool EqualNoCase(std::string_view lhs, std::string_view rhs) {
    return lhs.size() == rhs.size() && std::ranges::equal(lhs, rhs, [](unsigned char lhs, unsigned char rhs) {
        return std::tolower(lhs) == std::tolower(rhs);
    });
}

bool StartsWithKeyword(std::string_view sql, size_t pos, std::string_view keyword) {
    if (pos > sql.size()
        || (pos > 0 && (std::isalnum(static_cast<unsigned char>(sql[pos - 1]))
            || sql[pos - 1] == '_'))
        || sql.size() - pos < keyword.size()
        || !EqualNoCase(sql.substr(pos, keyword.size()), keyword)) {
        return false;
    }
    const size_t end = pos + keyword.size();
    return end == sql.size()
        || (!std::isalnum(static_cast<unsigned char>(sql[end])) && sql[end] != '_');
}

bool ValidTemporalEscape(std::string_view value, bool date, bool time) {
    const auto number = [](std::string_view text) {
        unsigned n = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, n);
        return parsed.ec == std::errc{} && parsed.ptr == end ? n : 10000u;
    };
    if (!time) {
        if (value.size() < 10 || value[4] != '-' || value[7] != '-') return false;
        const auto year = number(value.substr(0, 4));
        const auto month = number(value.substr(5, 2));
        const auto day = number(value.substr(8, 2));
        if (!year || year > 9999 || month > 12 || day > 31
            || !(std::chrono::year(year) / month / day).ok()) return false;
        if (date) return value.size() == 10;
        if (value.size() < 11 || (value[10] != ' ' && value[10] != 'T')) return false;
        value.remove_prefix(11);
    }
    if (value.ends_with('Z')) value.remove_suffix(1);
    if (value.size() < 8 || value[2] != ':' || value[5] != ':'
        || number(value.substr(0, 2)) > 23 || number(value.substr(3, 2)) > 59
        || number(value.substr(6, 2)) > 59) return false;
    return value.size() == 8 || (!time && value.size() > 9 && value[8] == '.'
        && value.find_first_not_of("0123456789", 9) == std::string_view::npos
        && value.find_first_not_of('0', 15) == std::string_view::npos);
}

struct TSqlScanner {
    static constexpr auto MaxParameters = std::numeric_limits<SQLSMALLINT>::max();
    std::string_view Sql_;
    std::string* Output_;
    bool RewriteEscapes_;
    bool AnsiQuotes_ = false;

    size_t QuestionCount = 0;
    bool CapturedParameter = false;
    SQLUSMALLINT MinDollarIndex = MaxParameters;
    SQLSMALLINT MaxDollarIndex = 0;
    std::bitset<MaxParameters + 1U> Indices;
    std::vector<std::string_view> LocalNames;

    TSqlScanner(std::string_view sql, std::string* output, bool escapes)
        : Sql_(sql), Output_(output), RewriteEscapes_(escapes)
    {
        AnsiQuotes_ = Sql_.substr(0, SkipSqlTrivia(0, Sql_.size())).find("--!ansi_lexer")
            != std::string_view::npos;
    }

    SQLSMALLINT ParameterCount() const {
        return std::max(static_cast<SQLSMALLINT>(QuestionCount), MaxDollarIndex);
    }

    void Append(std::string_view text) {
        if (Output_) {
            Output_->append(text);
        }
    }

    void Append(char ch) {
        if (Output_) {
            Output_->push_back(ch);
        }
    }

    size_t SkipTrivia(size_t pos, size_t end) const {
        while (pos < end && std::isspace(static_cast<unsigned char>(Sql_[pos]))) {
            ++pos;
        }
        return pos;
    }

    size_t SkipQuoted(size_t pos, size_t end, bool backslashEscapes = true) const {
        const char quote = Sql_[pos++];
        backslashEscapes = backslashEscapes && (!AnsiQuotes_ || quote == '`');
        while (pos < end) {
            const char ch = Sql_[pos++];
            if (backslashEscapes && ch == '\\' && pos < end) {
                ++pos;
                continue;
            }
            if (ch != quote) {
                continue;
            }
            if (pos < end && Sql_[pos] == quote) {
                ++pos;
            } else {
                return pos;
            }
        }
        return std::string_view::npos;
    }

    size_t SkipLiteral(size_t pos, size_t end, bool backslashEscapes = true) const {
        if (Sql_[pos] == '\'' || Sql_[pos] == '"' || Sql_[pos] == '`') {
            return SkipQuoted(pos, end, backslashEscapes);
        }
        if (pos + 1 >= end || Sql_.substr(pos, 2) != "@@") {
            return pos;
        }
        for (pos += 2; pos + 1 < end; pos += 4) {
            pos = Sql_.find("@@", pos);
            if (pos == std::string_view::npos || pos + 1 >= end) {
                break;
            }
            if (end - pos < 4 || Sql_.substr(pos, 4) != "@@@@") {
                return pos + 2;
            }
        }
        return std::string_view::npos;
    }

    size_t SkipComment(size_t pos, size_t end) const {
        if (pos + 1 >= end) {
            return pos;
        }
        if (Sql_[pos] == '-' && Sql_[pos + 1] == '-') {
            const size_t newline = Sql_.find('\n', pos + 2);
            return newline == std::string_view::npos || newline >= end ? end : newline + 1;
        }
        if (Sql_[pos] == '/' && Sql_[pos + 1] == '*') {
            if (AnsiQuotes_) {
                size_t depth = 1;
                for (pos += 2; pos + 1 < end; ++pos) {
                    if (Sql_.substr(pos, 2) == "/*") {
                        ++depth;
                        ++pos;
                    } else if (Sql_.substr(pos, 2) == "*/") {
                        if (--depth == 0) {
                            return pos + 2;
                        }
                        ++pos;
                    }
                }
                return end;
            }
            const size_t close = Sql_.find("*/", pos + 2);
            return close == std::string_view::npos || close + 2 > end ? end : close + 2;
        }
        return pos;
    }

    size_t SkipSqlTrivia(size_t pos, size_t end) const {
        while (pos < end) {
            pos = SkipTrivia(pos, end);
            const size_t commentEnd = SkipComment(pos, end);
            if (commentEnd == pos) {
                break;
            }
            pos = commentEnd;
        }
        return pos;
    }

    size_t FindStatementEnd(size_t pos, size_t end) const {
        while (pos < end) {
            const size_t commentEnd = SkipComment(pos, end);
            if (commentEnd != pos) {
                pos = commentEnd;
            } else if (const auto next = SkipLiteral(pos, end); next != pos) {
                pos = std::min(next, end);
            } else if (Sql_[pos] == '{') {
                const auto close = FindClose(pos, end, '{', '}');
                pos = close == std::string_view::npos ? end : close + 1;
            } else if (Sql_[pos] == ';') {
                return pos;
            } else {
                ++pos;
            }
        }
        return std::string_view::npos;
    }

    size_t FindDefineEnd(size_t pos, size_t end) const {
        while (pos < end) {
            const size_t commentEnd = SkipComment(pos, end);
            if (commentEnd != pos) {
                pos = commentEnd;
                continue;
            }
            if (const auto next = SkipLiteral(pos, end); next != pos) {
                pos = std::min(next, end);
                continue;
            }
            if (StartsWithKeyword(Sql_, pos, "END")) {
                const size_t define = SkipSqlTrivia(pos + 3, end);
                if (StartsWithKeyword(Sql_, define, "DEFINE")) {
                    const size_t semicolon = SkipSqlTrivia(define + 6, end);
                    if (semicolon < end && Sql_[semicolon] == ';') {
                        return semicolon;
                    }
                }
            }
            ++pos;
        }
        return std::string_view::npos;
    }

    size_t ReadNames(size_t pos, size_t end, std::vector<std::string_view>* names = nullptr) const {
        for (;;) {
            const size_t start = pos;
            if (pos >= end || Sql_[pos++] != '$' || pos >= end
                || (!std::isalpha(static_cast<unsigned char>(Sql_[pos])) && Sql_[pos] != '_')) {
                return end;
            }
            while (++pos < end
                && (std::isalnum(static_cast<unsigned char>(Sql_[pos])) || Sql_[pos] == '_')) {
            }
            if (names && Sql_.substr(start, 2) == "$p") {
                names->push_back(Sql_.substr(start, pos - start));
            }
            pos = SkipSqlTrivia(pos, end);
            if (pos == end || Sql_[pos] != ',') return pos;
            pos = SkipSqlTrivia(pos + 1, end);
        }
    }

    bool ScanLambda(size_t& pos, size_t end) {
        const size_t args = SkipSqlTrivia(pos + 1, end);
        if (args == end || Sql_[args] != '$') return false;
        std::vector<std::string_view> names;
        const size_t close = ReadNames(args, end, &names);
        if (close == end || Sql_[close] != ')') return false;
        const size_t arrow = SkipSqlTrivia(close + 1, end);
        if (arrow + 2 > end || Sql_.substr(arrow, 2) != "->") return false;
        const size_t body = SkipSqlTrivia(arrow + 2, end);
        if (body == end || (Sql_[body] != '(' && Sql_[body] != '{')) return false;
        const bool block = Sql_[body] == '{';
        const size_t last = FindClose(body, end, Sql_[body], block ? '}' : ')');
        if (last == std::string_view::npos) return false;

        Append(Sql_.substr(pos, body + 1 - pos));
        const auto outer = LocalNames.size();
        LocalNames.insert(LocalNames.end(), names.begin(), names.end());
        Scan(body + 1, last, true, block);
        LocalNames.resize(outer);
        Append(Sql_[last]);
        pos = last + 1;
        return true;
    }

    size_t FindPrologueEnd(size_t pos, size_t end) const {
        if (pos < end && Sql_[pos] == ';') return pos;
        if (StartsWithKeyword(Sql_, pos, "DEFINE")) {
            return FindDefineEnd(pos + 6, end);
        }
        const size_t afterNames = ReadNames(pos, end);
        if (StartsWithKeyword(Sql_, pos, "DECLARE")
            || StartsWithKeyword(Sql_, pos, "PRAGMA")
            || (afterNames < end && Sql_[afterNames] == '=')) {
            return FindStatementEnd(pos, end);
        }
        return std::string_view::npos;
    }

    size_t FindClose(
        size_t open,
        size_t end,
        char left,
        char right,
        bool backslashEscapes = true) const {
        size_t depth = 1;
        for (size_t pos = open + 1; pos < end;) {
            const size_t commentEnd = SkipComment(pos, end);
            if (commentEnd != pos) {
                pos = commentEnd;
                continue;
            }
            if (const auto next = SkipLiteral(pos, end, backslashEscapes); next != pos) {
                pos = next;
                continue;
            }
            if (Sql_[pos] == left) {
                ++depth;
            } else if (Sql_[pos] == right && --depth == 0) {
                return pos;
            }
            ++pos;
        }
        return std::string_view::npos;
    }

    std::string_view ReadIdent(size_t& pos, size_t end) const {
        pos = SkipTrivia(pos, end);
        const size_t start = pos;
        while (pos < end && (std::isalpha(static_cast<unsigned char>(Sql_[pos])) || Sql_[pos] == '_')) {
            ++pos;
        }
        return Sql_.substr(start, pos - start);
    }

    bool ReadQuoted(
        size_t& pos,
        size_t end,
        size_t& valueBegin,
        size_t& valueEnd,
        bool backslashEscapes = true) const {
        pos = SkipTrivia(pos, end);
        if (pos >= end || Sql_[pos] != '\'') {
            return false;
        }
        valueBegin = pos + 1;
        pos = SkipQuoted(pos, end, backslashEscapes);
        if (pos != std::string_view::npos) {
            valueEnd = pos - 1;
            return true;
        }
        return false;
    }

    void AppendDecoded(size_t begin, size_t end, bool timestamp = false) {
        bool hasZulu = false;
        bool changedSpace = false;
        for (size_t pos = begin; pos < end; ++pos) {
            char ch = Sql_[pos];
            if (ch == '\'' && pos + 1 < end && Sql_[pos + 1] == '\'') {
                ++pos;
            }
            if (timestamp && ch == ' ' && !changedSpace) {
                ch = 'T';
                changedSpace = true;
            }
            hasZulu = hasZulu || ch == 'Z';
            Append(ch);
        }
        if (timestamp && !hasZulu) {
            Append('Z');
        }
    }

    bool RewriteBrace(size_t& pos, size_t end, bool parameters) {
        size_t inner = SkipTrivia(pos + 1, end);
        const bool outputCall = inner + 1 < end && Sql_[inner] == '?' && Sql_[inner + 1] == '=';
        if (outputCall) {
            inner += 2;
        }
        const std::string_view keyword = ReadIdent(inner, end);
        const bool escapeClause = EqualNoCase(keyword, "escape");
        const size_t close = FindClose(pos, end, '{', '}', !escapeClause);
        if (close == std::string_view::npos || inner > close) {
            return false;
        }
        if (outputCall && !EqualNoCase(keyword, "call")) {
            return false;
        }
        const bool body = EqualNoCase(keyword, "fn") || EqualNoCase(keyword, "oj")
            || EqualNoCase(keyword, "call");
        if (body) {
            inner = SkipTrivia(inner, close);
            if (EqualNoCase(keyword, "call")) {
                Append("CALL ");
            }
            Scan(inner, close, parameters);
            pos = close + 1;
            return true;
        }
        size_t valueBegin = 0, valueEnd = 0;
        if ((!EqualNoCase(keyword, "d") && !EqualNoCase(keyword, "t")
             && !EqualNoCase(keyword, "ts") && !EqualNoCase(keyword, "escape"))
            || !ReadQuoted(inner, close, valueBegin, valueEnd, !escapeClause)
            || SkipTrivia(inner, close) != close) {
            return false;
        }
        if (EqualNoCase(keyword, "escape")) {
            Append(" ESCAPE '");
            for (const char ch : Sql_.substr(valueBegin, valueEnd - valueBegin)) {
                if (ch == '\\' && !AnsiQuotes_) {
                    Append('\\');
                }
                Append(ch);
            }
            Append('\'');
        } else {
            if (!ValidTemporalEscape(Sql_.substr(valueBegin, valueEnd - valueBegin),
                                     EqualNoCase(keyword, "d"), EqualNoCase(keyword, "t"))) {
                throw TOdbcException("22007", 0, "Invalid date or time escape");
            }
            Append("CAST('");
            if (EqualNoCase(keyword, "t")) {
                Append("1970-01-01T");
            }
            AppendDecoded(valueBegin, valueEnd, !EqualNoCase(keyword, "d"));
            const auto year = Sql_.substr(valueBegin, 4);
            const bool wide = year < "1970" || year >= "2106";
            if (EqualNoCase(keyword, "d")) {
                Append(wide ? "'s AS Date32)" : "'s AS Date)");
            } else if (EqualNoCase(keyword, "t")) {
                Append("'s AS Datetime)");
            } else {
                Append(wide ? "'s AS Timestamp64)" : "'s AS Timestamp)");
            }
        }
        pos = close + 1;
        return true;
    }

    bool RewriteConvert(size_t& pos, size_t end, bool parameters) {
        constexpr std::string_view Token = "CONVERT";
        if (pos + Token.size() > end || (pos > 0 && Sql_[pos - 1] == '$')
            || !StartsWithKeyword(Sql_, pos, Token)) {
            return false;
        }
        size_t open = SkipTrivia(pos + Token.size(), end);
        if (open >= end || Sql_[open] != '(') {
            return false;
        }
        const size_t close = FindClose(open, end, '(', ')');
        if (close == std::string_view::npos) {
            return false;
        }
        size_t comma = open + 1;
        size_t depth = 1;
        for (; comma < close;) {
            const size_t commentEnd = SkipComment(comma, close);
            if (commentEnd != comma) {
                comma = commentEnd;
                continue;
            }
            if (const auto next = SkipLiteral(comma, close); next != comma) {
                comma = next;
                continue;
            }
            if (Sql_[comma] == '(') {
                ++depth;
            } else if (Sql_[comma] == ')') {
                --depth;
            } else if (Sql_[comma] == ',' && depth == 1) {
                break;
            }
            ++comma;
        }
        size_t typePos = comma < close ? comma + 1 : close;
        const std::string_view type = ReadIdent(typePos, close);
        if (comma == close || type.empty() || SkipTrivia(typePos, close) != close) {
            return false;
        }
        Append("CAST(");
        Scan(open + 1, comma, parameters);
        Append(" AS ");
        Append(MapSqlTypeToken(type));
        Append(')');
        pos = close + 1;
        return true;
    }

    // Only skip a postfix '?' in a type position. A comparison such as x > ? still binds.
    size_t SkipOptionalType(size_t pos, size_t end) const {
        if (!StartsWithKeyword(Sql_, pos, "AS")) return pos;
        size_t type = SkipSqlTrivia(pos + 2, end);
        if (type >= end || !std::isalpha(static_cast<unsigned char>(Sql_[type]))) return pos;
        while (type < end && (std::isalnum(static_cast<unsigned char>(Sql_[type])) || Sql_[type] == '_')) ++type;
        type = SkipSqlTrivia(type, end);
        if (type < end && (Sql_[type] == '<' || Sql_[type] == '(')) {
            const size_t close = FindClose(type, end, Sql_[type], Sql_[type] == '<' ? '>' : ')');
            if (close == std::string_view::npos) return pos;
            const bool composite = Sql_[type] == '<';
            type = SkipSqlTrivia(close + 1, end);
            if (composite && (type == end || Sql_[type] != '?')) return close + 1;
        }
        return type < end && Sql_[type] == '?' ? type + 1 : pos;
    }

    bool IsQuestionMark(size_t pos) const {
        if (Sql_[pos] != '?') return false;
        size_t start = pos;
        while (start && (std::isalnum(static_cast<unsigned char>(Sql_[start - 1])) || Sql_[start - 1] == '_')) --start;
        if (start == pos) return !pos || Sql_[pos - 1] != ')';
        if (start && Sql_[start - 1] == '$') return false;
        const auto keyword = Sql_.substr(start, pos - start);
        // These keywords introduce an expression, never a postfix optional type.
        for (const auto word : {"LIMIT", "OFFSET", "SELECT", "DISTINCT", "ALL", "WHERE", "WHEN", "THEN",
                                "ELSE", "CASE", "AND", "OR", "NOT", "ON", "BY", "HAVING", "BETWEEN", "LIKE"}) {
            if (EqualNoCase(keyword, word)) return true;
        }
        return false;
    }

    bool ReadDollar(size_t pos, size_t end, SQLUSMALLINT& index) const {
        if (pos + 2 >= end || Sql_[pos] != '$' || Sql_[pos + 1] != 'p'
            || Sql_[pos + 2] == '0' || !std::isdigit(static_cast<unsigned char>(Sql_[pos + 2]))) {
            return false;
        }
        size_t digitsEnd = pos + 2;
        while (digitsEnd < end && std::isdigit(static_cast<unsigned char>(Sql_[digitsEnd]))) {
            ++digitsEnd;
        }
        if (digitsEnd < end && (std::isalnum(static_cast<unsigned char>(Sql_[digitsEnd]))
            || Sql_[digitsEnd] == '_')) {
            return false;
        }
        if (std::ranges::find(LocalNames, Sql_.substr(pos, digitsEnd - pos)) != LocalNames.end()) {
            return false;
        }
        unsigned value = 0;
        for (size_t i = pos + 2; i < digitsEnd; ++i) {
            value = value * 10 + static_cast<unsigned>(Sql_[i] - '0');
            if (value > MaxParameters) {
                throw std::length_error("Too many parameters (maximum 32767)");
            }
        }
        index = static_cast<SQLUSMALLINT>(value);
        return true;
    }

    void TrackDollar(size_t pos, size_t end) {
        SQLUSMALLINT index = 0;
        if (ReadDollar(pos, end, index)) {
            MinDollarIndex = std::min(MinDollarIndex, index);
            MaxDollarIndex = std::max(MaxDollarIndex, static_cast<SQLSMALLINT>(index));
            if (Output_) {
                Indices.set(index);
            }
        }
    }

    void Scan(size_t begin, size_t end, bool parameters, bool scanStatements = false) {
        bool statementStart = scanStatements;
        for (size_t pos = begin; pos < end;) {
            const size_t commentEnd = SkipComment(pos, end);
            if (commentEnd != pos) {
                Append(Sql_.substr(pos, commentEnd - pos));
                pos = commentEnd;
                continue;
            }
            if (statementStart && !std::isspace(static_cast<unsigned char>(Sql_[pos]))) {
                statementStart = false;
                if (StartsWithKeyword(Sql_, pos, "DECLARE")) {
                    const size_t semicolon = FindStatementEnd(pos, end);
                    const size_t next = semicolon == std::string_view::npos ? end : semicolon + 1;
                    if (parameters) {
                        TrackDollar(SkipSqlTrivia(pos + 7, next), next);
                    }
                    Append(Sql_.substr(pos, next - pos));
                    pos = next;
                    statementStart = true;
                    continue;
                }
                if (StartsWithKeyword(Sql_, pos, "DEFINE")) {
                    if (const auto semicolon = FindDefineEnd(pos + 6, end); semicolon != std::string_view::npos) {
                        Scan(pos, semicolon + 1, parameters);
                        pos = semicolon + 1;
                        statementStart = true;
                        continue;
                    }
                }
                if (Sql_[pos] == '$') {
                    std::vector<std::string_view> names;
                    const size_t equal = ReadNames(pos, end, &names);
                    if (equal < end && Sql_[equal] == '=') {
                        Append(Sql_.substr(pos, equal + 1 - pos));
                        const size_t semicolon = FindStatementEnd(equal + 1, end);
                        pos = semicolon == std::string_view::npos ? end : semicolon + 1;
                        Scan(equal + 1, pos, parameters);
                        LocalNames.insert(LocalNames.end(), names.begin(), names.end());
                        statementStart = true;
                        continue;
                    }
                }
            }
            if (parameters && (Sql_[pos] == 'A' || Sql_[pos] == 'a')) {
                const auto next = SkipOptionalType(pos, end);
                if (next != pos) {
                    Append(Sql_.substr(pos, next - pos));
                    pos = next;
                    continue;
                }
            }
            if (parameters && Sql_[pos] == '(' && ScanLambda(pos, end)) {
                continue;
            }
            if (const auto literal = SkipLiteral(pos, end); literal != pos) {
                const size_t next = std::min(literal, end);
                Append(Sql_.substr(pos, next - pos));
                pos = next;
                continue;
            }
            if (Sql_[pos] == '{') {
                if (RewriteEscapes_ && RewriteBrace(pos, end, parameters)) {
                    continue;
                }
                const size_t close = FindClose(pos, end, '{', '}');
                const size_t next = close == std::string_view::npos ? end : close + 1;
                Append(Sql_.substr(pos, next - pos));
                pos = next;
                continue;
            }
            if (RewriteEscapes_ && RewriteConvert(pos, end, parameters)) {
                continue;
            }
            if (pos + 1 < end && Sql_.substr(pos, 2) == "??") {
                Append("??");
                pos += 2;
                continue;
            }
            if (parameters && IsQuestionMark(pos)) {
                if (++QuestionCount > MaxParameters) {
                    throw std::length_error("Too many parameters (maximum 32767)");
                }
                const auto index = static_cast<SQLUSMALLINT>(QuestionCount);
                if (Output_) {
                    Indices.set(index);
                    const auto name = "$p" + std::to_string(index);
                    if (std::ranges::find(LocalNames, name) != LocalNames.end()) {
                        CapturedParameter = true;
                    }
                    Append(name);
                }
                ++pos;
                continue;
            }
            if (parameters && Sql_[pos] == '$') {
                TrackDollar(pos, end);
            }
            if (scanStatements && Sql_[pos] == ';') {
                statementStart = true;
            }
            Append(Sql_[pos++]);
        }
    }

};

} // namespace

TParamRewriteResult RewriteOdbcSql(std::string_view sql, const std::vector<TBoundParam>& boundParams,
                                   bool escapes, const TParamDeclarations& declared) {
    std::string body;
    body.reserve(sql.size());
    TSqlScanner scanner{sql, &body, escapes};
    scanner.Scan(0, sql.size(), true, true);
    if (scanner.Indices.none()) {
        return {.Sql = std::move(body)};
    }
    if (scanner.CapturedParameter || (scanner.QuestionCount > 0 && scanner.MaxDollarIndex > 0
        && scanner.MinDollarIndex <= scanner.QuestionCount)) {
        return {.Success = false, .SqlState = "07002", .Message = "Positional parameter conflicts with a YQL parameter"};
    }
    if (scanner.QuestionCount > 0 && static_cast<size_t>(scanner.ParameterCount()) != boundParams.size()) {
        return {.Success = false, .SqlState = "07002", .Message = "COUNT field incorrect: unbound ? placeholders"};
    }
    for (const auto name : scanner.LocalNames) {
        size_t index = 0;
        const auto [end, error] = std::from_chars(name.data() + 2, name.data() + name.size(), index);
        if (error == std::errc{} && end == name.data() + name.size()
            && name[2] != '0' && index <= scanner.QuestionCount) {
            return {.Success = false, .SqlState = "07002", .Message = "Parameter conflicts with a YQL local name"};
        }
    }
    std::string declarations;
    for (size_t rawIndex = 0; rawIndex < scanner.Indices.size(); ++rawIndex) {
        if (!scanner.Indices.test(rawIndex)) {
            continue;
        }
        const auto index = static_cast<SQLUSMALLINT>(rawIndex);
        if (declared[index].has_value()) continue;
        const std::string prefix = "DECLARE $p" + std::to_string(index) + " AS";
        const auto bound = index && index <= boundParams.size() && boundParams[index - 1].ParamNumber == index
            ? boundParams.begin() + (index - 1) : std::ranges::find(boundParams, index, &TBoundParam::ParamNumber);
        if (bound == boundParams.end()) {
            return {.Success = false, .SqlState = "07002", .Message = "COUNT field incorrect"};
        }
        const auto type = ResolveParamType(*bound);
        if (!type) {
            return {.Success = false, .SqlState = "07006", .Message = "Restricted data type attribute violation"};
        }
        declarations += prefix + " " + type->YqlType
            + (BoundParamIsNull(*bound) ? "?;\n" : ";\n");
    }
    return {.Sql = declarations.empty() ? std::move(body) : AddSqlPreamble(body, declarations)};
}

std::string AddSqlPreamble(std::string_view sql, std::string_view preamble) {
    // Lexer directives must precede generated statements.
    const TSqlScanner scanner{sql, nullptr, false};
    const size_t pos = scanner.SkipSqlTrivia(0, sql.size());
    std::string result;
    result.reserve(sql.size() + preamble.size());
    result.append(sql.substr(0, pos));
    result.append(preamble);
    result.append(sql.substr(pos));
    return result;
}

std::string RewriteOdbcEscapes(const std::string& sql) {
    std::string result;
    result.reserve(sql.size());
    TSqlScanner scanner{sql, &result, true};
    scanner.Scan(0, sql.size(), false);
    return result;
}

TParamDeclarations::TParamDeclarations(std::string_view sql) {
    const TSqlScanner scanner{sql, nullptr, false};
    for (size_t pos = scanner.SkipSqlTrivia(0, sql.size()); pos < sql.size();) {
        const bool isDeclare = StartsWithKeyword(sql, pos, "DECLARE");
        const size_t semicolon = scanner.FindPrologueEnd(pos, sql.size());
        if (semicolon == std::string_view::npos) {
            break;
        }
        size_t token = isDeclare ? scanner.SkipSqlTrivia(pos + 7, semicolon) : semicolon;
        SQLUSMALLINT index = 0;
        if (isDeclare && scanner.ReadDollar(token, semicolon, index)) {
            token += 2;
            while (token < semicolon && std::isdigit(static_cast<unsigned char>(sql[token]))) ++token;
            token = scanner.SkipSqlTrivia(token, semicolon);
            if (StartsWithKeyword(sql, token, "AS")) {
                const size_t start = scanner.SkipSqlTrivia(token + 2, semicolon);
                auto type = TrimTrailingSqlTrivia(sql.substr(start, semicolon - start));
                constexpr std::string_view optional = "Optional";
                const size_t open = scanner.SkipSqlTrivia(start + optional.size(), semicolon);
                const bool wrapped = StartsWithKeyword(type, 0, optional) && open < semicolon && sql[open] == '<';
                if (Params_.size() <= index) Params_.resize(index + 1);
                auto& param = Params_[index];
                param.Optional = type.ends_with('?') || wrapped;
                if (wrapped && type.ends_with('>')) {
                    const auto inner = scanner.SkipSqlTrivia(open + 1, semicolon);
                    const auto close = start + type.size() - 1;
                    if (inner < close) type = TrimTrailingSqlTrivia(sql.substr(inner, close - inner));
                } else if (type.ends_with('?')) {
                    type = TrimTrailingSqlTrivia(type.substr(0, type.size() - 1));
                }
                if (EqualNoCase(type, "Date32")) param.Temporal = EWideTemporal::Date32;
                if (EqualNoCase(type, "Datetime")) param.Temporal = EWideTemporal::Datetime;
                if (EqualNoCase(type, "Datetime64")) param.Temporal = EWideTemporal::Datetime64;
                if (EqualNoCase(type, "Timestamp64")) param.Temporal = EWideTemporal::Timestamp64;
            }
        }
        pos = scanner.SkipSqlTrivia(semicolon + 1, sql.size());
    }
}

std::string_view TrimTrailingSqlTrivia(std::string_view sql) {
    const TSqlScanner scanner{sql, nullptr, false};
    size_t codeEnd = 0;
    for (size_t pos = 0; pos < sql.size();) {
        const size_t commentEnd = scanner.SkipComment(pos, sql.size());
        if (commentEnd != pos) {
            if (sql[pos] == '/' && sql.find("*/", pos + 2) == std::string_view::npos) {
                return sql;
            }
            pos = commentEnd;
        } else if (std::isspace(static_cast<unsigned char>(sql[pos]))) {
            ++pos;
        } else if (const auto next = scanner.SkipLiteral(pos, sql.size()); next != pos) {
            pos = std::min(next, sql.size());
            codeEnd = pos;
        } else {
            codeEnd = ++pos;
        }
    }
    return sql.substr(0, codeEnd);
}

std::string_view GetSqlStatement(std::string_view sql) {
    const TSqlScanner scanner{sql, nullptr, false};
    size_t statement = scanner.SkipSqlTrivia(0, sql.size());
    while (statement < sql.size()) {
        const size_t prologueEnd = scanner.FindPrologueEnd(statement, sql.size());
        if (prologueEnd == std::string_view::npos) {
            break;
        }
        const size_t next = scanner.SkipSqlTrivia(prologueEnd + 1, sql.size());
        if (next == sql.size()) {
            break;
        }
        statement = next;
    }
    return sql.substr(statement);
}

bool HasMultipleSqlStatements(std::string_view sql) {
    const TSqlScanner scanner{sql, nullptr, false};
    const std::string_view statement = GetSqlStatement(sql);
    const size_t statementBegin = sql.size() - statement.size();
    const size_t statementEnd = scanner.FindStatementEnd(statementBegin, sql.size());
    if (statementEnd == std::string_view::npos) {
        return false;
    }
    size_t tail = scanner.SkipSqlTrivia(statementEnd + 1, sql.size());
    while (tail < sql.size() && sql[tail] == ';') {
        tail = scanner.SkipSqlTrivia(tail + 1, sql.size());
    }
    return tail < sql.size();
}

bool HasReturningClause(std::string_view sql) {
    const TSqlScanner scanner{sql, nullptr, false};
    for (size_t pos = sql.size() - GetSqlStatement(sql).size(); pos < sql.size();) {
        if (const auto next = scanner.SkipSqlTrivia(pos, sql.size()); next != pos) {
            pos = next;
        } else if (const auto literal = scanner.SkipLiteral(pos, sql.size()); literal != pos) {
            pos = std::min(literal, sql.size());
        } else if (sql[pos] == '(') {
            const auto close = scanner.FindClose(pos, sql.size(), '(', ')');
            pos = close == std::string_view::npos ? sql.size() : close + 1;
        } else if ((pos == 0 || sql[pos - 1] != '$') && StartsWithKeyword(sql, pos, "RETURNING")) {
            pos = scanner.SkipSqlTrivia(pos + std::string_view("RETURNING").size(), sql.size());
            if (pos == sql.size()) {
                break;
            }
            const auto first = static_cast<unsigned char>(sql[pos]);
            // RETURNING can also be an unquoted table name, column name, or alias.
            if ((std::isalnum(first) || first == '_' || first == '*' || first == '`' || first == '"')
                && !std::ranges::any_of(std::initializer_list<std::string_view>{"AS", "FROM", "SELECT", "SET", "VALUES", "WHERE",
                    "WITH", "AND", "OR", "IN", "IS", "LIKE", "JOIN", "ORDER", "GROUP", "LIMIT"},
                    [&](std::string_view keyword) { return StartsWithKeyword(sql, pos, keyword); })) {
                return true;
            }
        } else {
            ++pos;
        }
    }
    return false;
}

SQLSMALLINT CountOdbcParams(std::string_view sql, bool rewriteEscapes) {
    TSqlScanner scanner{sql, nullptr, rewriteEscapes};
    scanner.Scan(0, sql.size(), true, true);
    return scanner.ParameterCount();
}

bool StartsWithSqlStatement(
    std::string_view sql,
    std::initializer_list<std::string_view> keywords) {
    sql = GetSqlStatement(sql);
    return std::ranges::any_of(keywords, [&](std::string_view keyword) {
        return StartsWithKeyword(sql, 0, keyword);
    });
}

std::optional<TParamMetadataQuery> BuildParamMetadataQuery(
    std::string_view input, bool rewriteEscapes, SQLUSMALLINT paramNumber, SQLSMALLINT paramCount) {
    const std::string sql = rewriteEscapes ? RewriteOdbcEscapes(std::string(input)) : std::string(input);
    if (HasMultipleSqlStatements(sql)) {
        return std::nullopt;
    }
    const auto count = CountOdbcParams(sql, false);
    if (count != paramCount || paramNumber < 1 || paramNumber > count) {
        return std::nullopt;
    }
    const TSqlScanner scanner{sql, nullptr, false};
    struct TToken {
        std::string_view Text;
        SQLUSMALLINT Parameter = 0;
    };
    std::vector<TToken> tokens;
    SQLUSMALLINT question = 0;
    const size_t bodyOffset = sql.size() - GetSqlStatement(sql).size();
    const size_t trivia = scanner.SkipSqlTrivia(0, sql.size());
    for (size_t pos = trivia; pos < bodyOffset;) {
        if (!StartsWithKeyword(sql, pos, "PRAGMA")) return std::nullopt;
        const auto name = scanner.SkipSqlTrivia(pos + 6, bodyOffset);
        const auto end = scanner.FindStatementEnd(name, bodyOffset);
        if (end == std::string_view::npos) return std::nullopt;
        const auto pragma = TrimTrailingSqlTrivia(std::string_view(sql).substr(name, end - name));
        if (!EqualNoCase(pragma, "OrderedColumns") && !EqualNoCase(pragma, "UnicodeLiterals")) return std::nullopt;
        pos = scanner.SkipSqlTrivia(end + 1, bodyOffset);
    }
    for (size_t pos = bodyOffset; (pos = scanner.SkipSqlTrivia(pos, sql.size())) < sql.size();) {
        const size_t begin = pos;
        SQLUSMALLINT parameter = 0;
        const unsigned char ch = sql[pos++];
        if (const auto literal = scanner.SkipLiteral(begin, sql.size()); literal != begin) {
            pos = literal;
            if (pos == std::string_view::npos) {
                return std::nullopt;
            }
        } else if (ch == '{') {
            const size_t close = scanner.FindClose(begin, sql.size(), '{', '}');
            if (close == std::string_view::npos) {
                return std::nullopt;
            }
            pos = close + 1;
        } else if (ch == '?' && pos < sql.size() && sql[pos] == '?') {
            ++pos;
        } else if (ch == '?' && scanner.IsQuestionMark(begin)) {
            parameter = ++question;
        } else if (std::isalnum(ch) || ch == '_' || ch == '$') {
            while (pos < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[pos]))
                    || sql[pos] == '_' || (std::isdigit(ch) && sql[pos] == '.')
                    || (std::isdigit(ch) && (sql[pos - 1] == 'e' || sql[pos - 1] == 'E')
                        && (sql[pos] == '+' || sql[pos] == '-')))) {
                ++pos;
            }
            scanner.ReadDollar(begin, pos, parameter);
        } else if (pos < sql.size() && (ch == '<' || ch == '>' || ch == '!')
                   && (sql[pos] == '=' || (ch == '<' && sql[pos] == '>'))) {
            ++pos;
        }
        tokens.push_back({std::string_view(sql).substr(begin, pos - begin), parameter});
    }
    const auto is = [&](size_t i, std::string_view text) {
        return i < tokens.size() && EqualNoCase(tokens[i].Text, text);
    };
    const auto identifier = [&](size_t i) {
        return i < tokens.size() && !tokens[i].Parameter
            && (std::isalpha(static_cast<unsigned char>(tokens[i].Text.front()))
                || tokens[i].Text.front() == '_' || tokens[i].Text.front() == '`'
                || (scanner.AnsiQuotes_ && tokens[i].Text.front() == '"'));
    };
    const auto nameEnd = [&](size_t i) {
        if (!identifier(i)) {
            return i;
        }
        while (is(i + 1, ".") && identifier(i + 2)) {
            i += 2;
        }
        return i + 1;
    };
    const auto span = [&](size_t begin, size_t end) {
        return std::string(tokens[begin].Text.data(),
            tokens[end - 1].Text.data() + tokens[end - 1].Text.size());
    };
    std::vector<std::string> sources(static_cast<size_t>(count));
    const auto assign = [&](SQLUSMALLINT parameter, std::string expression) {
        if (parameter > 0 && parameter <= sources.size() && !expression.empty()) {
            auto& source = sources[parameter - 1];
            source = source.empty() || source == expression ? std::move(expression) : "NULL";
        }
    };
    constexpr size_t body = 0;
    if (!is(body, "SELECT") && !is(body, "INSERT") && !is(body, "UPSERT") && !is(body, "REPLACE")
        && !is(body, "UPDATE") && !is(body, "DELETE")) {
        return std::nullopt;
    }
    std::string table;
    size_t tableEnd = 0;
    int depth = 0;
    for (size_t i = body; i < tokens.size(); ++i) {
        if (is(i, "(")) ++depth;
        if (is(i, ")")) --depth;
        if (depth == 0 && (is(i, "FROM") || is(i, "INTO") || (i == body && is(i, "UPDATE")))) {
            const auto end = nameEnd(i + 1);
            if (end == i + 1 || !table.empty()) {
                return std::nullopt;
            }
            table = span(i + 1, end);
            tableEnd = end;
            if (is(body, "SELECT") || is(body, "DELETE")) {
                const auto clause = [&](size_t i) {
                    return i == tokens.size() || is(i, ";") || is(i, "WHERE") || is(i, "ORDER")
                        || is(i, "GROUP") || is(i, "HAVING") || is(i, "LIMIT") || is(i, "OFFSET")
                        || is(i, "UNION") || is(i, "WINDOW");
                };
                size_t tail = end;
                if (is(tail, "AS")) {
                    if (!identifier(++tail)) return std::nullopt;
                    table += " AS " + std::string(tokens[tail++].Text);
                } else if (identifier(tail) && !clause(tail)) {
                    table += " AS " + std::string(tokens[tail++].Text);
                }
                if (!clause(tail)) return std::nullopt;
            }
        }
        if (is(i, "CAST") && is(i + 1, "(") && is(i + 3, "AS") && is(i + 5, ")")
            && (is(i + 4, "Date32") || is(i + 4, "Datetime64") || is(i + 4, "Timestamp64"))) {
            assign(tokens[i + 2].Parameter, "CAST(NULL AS " + std::string(tokens[i + 4].Text) + ")");
        }
        if (is(i, "JOIN") || (is(i, "SELECT") && i != body)) {
            return std::nullopt;
        }
    }
    if (depth != 0) return std::nullopt;
    const bool insert = is(body, "INSERT") || is(body, "UPSERT") || is(body, "REPLACE");
    if (insert && is(tableEnd, "(")) {
        std::vector<std::string> columns;
        size_t pos = tableEnd + 1;
        while (identifier(pos)) {
            columns.emplace_back(tokens[pos++].Text);
            if (!is(pos, ",")) break;
            ++pos;
        }
        if (!columns.empty() && is(pos, ")") && is(pos + 1, "VALUES")) {
            for (pos += 2; is(pos, "("); ++pos) {
                size_t start = ++pos, column = 0;
                int nested = 0;
                for (; pos < tokens.size(); ++pos) {
                    if (nested == 0 && (is(pos, ",") || is(pos, ")"))) {
                        if (column < columns.size() && pos == start + 1) {
                            assign(tokens[start].Parameter, columns[column]);
                        }
                        ++column;
                        start = pos + 1;
                        if (is(pos, ")")) break;
                    }
                    if (is(pos, "(")) ++nested;
                    if (is(pos, ")")) --nested;
                }
                if (!is(pos + 1, ",")) break;
                ++pos;
            }
        }
    }
    const auto boundary = [&](size_t i) {
        return i >= tokens.size() || is(i, "(") || is(i, ")") || is(i, ",") || is(i, ";")
            || is(i, "WHERE") || is(i, "SET") || is(i, "AND") || is(i, "OR")
            || is(i, "WHEN") || is(i, "THEN") || is(i, "ORDER") || is(i, "LIMIT")
            || is(i, "SELECT") || is(i, "AS");
    };
    const auto comparison = [&](size_t i) {
        return is(i, "=") || is(i, "<>") || is(i, "!=") || is(i, "<") || is(i, "<=") || is(i, ">") || is(i, ">=");
    };
    for (size_t i = body; i < tokens.size(); ++i) {
        size_t end = i + 1;
        std::string expression;
        const auto text = tokens[i].Text;
        if (std::isdigit(static_cast<unsigned char>(text.front())) || is(i, "TRUE") || is(i, "FALSE")) {
            expression = "Just(" + std::string(text) + ")";
        } else if ((is(i, "-") || is(i, "+")) && i + 1 < tokens.size()
                   && std::isdigit(static_cast<unsigned char>(tokens[i + 1].Text.front()))) {
            expression = "Just(" + span(i, ++end) + ")";
        } else if (!table.empty() && identifier(i)) {
            end = nameEnd(i);
            expression = span(i, end);
        }
        if (expression.empty()) continue;
        // A floating literal fixes the arithmetic result type without narrowing integer inputs.
        const auto operation = [&](size_t op) {
            return comparison(op) || (text.find_first_of(".eE") != std::string_view::npos
                && std::isdigit(static_cast<unsigned char>(text.front()))
                && (is(op, "+") || is(op, "-") || is(op, "*") || is(op, "/")));
        };
        if ((i == body || boundary(i - 1)) && operation(end) && end + 1 < tokens.size()
            && tokens[end + 1].Parameter && boundary(end + 2)) {
            assign(tokens[end + 1].Parameter, expression);
        }
        if (i >= body + 3 && (i == body + 3 || boundary(i - 3))
            && tokens[i - 2].Parameter && operation(i - 1) && !is(end, "(") && boundary(end)) {
            assign(tokens[i - 2].Parameter, expression);
        }
    }
    if (sources[paramNumber - 1].empty() || sources[paramNumber - 1] == "NULL") {
        return std::nullopt;
    }
    TParamMetadataQuery result;
    std::string query = "SELECT ";
    for (size_t i = 0; i < sources.size(); ++i) {
        if (i) query += ", ";
        query += (sources[i].empty() ? "NULL" : sources[i]) + " AS __p" + std::to_string(i + 1);
    }
    result.Sql = (scanner.AnsiQuotes_ || trivia < bodyOffset ? sql.substr(0, bodyOffset) : std::string{})
        + query + (table.empty() ? "" : " FROM " + table + " WHERE FALSE");

    // Leave expressions, qualified names and escaped identifiers to the SQL parser.
    const auto simpleName = [&](std::string& name) {
        if (name.empty() || name == "NULL") return false;
        if (name.front() == '`' || (scanner.AnsiQuotes_ && name.front() == '"')) {
            if (name.size() <= 2 || name.back() != name.front()) return false;
            name = name.substr(1, name.size() - 2);
            return name.find_first_of("`\"\\") == std::string::npos;
        }
        return std::ranges::all_of(name, [](unsigned char ch) { return std::isalnum(ch) || ch == '_'; });
    };
    if (!insert || !simpleName(table)) return result;
    for (auto& source : sources) {
        if (!simpleName(source)) return result;
    }
    result.Table = std::move(table);
    result.Columns = std::move(sources);
    return result;
}

} // namespace NYdb::NOdbc

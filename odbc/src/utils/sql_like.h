#pragma once

#include <string_view>

namespace NYdb::NOdbc {

//  SQL LIKE — '%' is any substring, '_' is any single character.
inline bool SqlLikeMatch(std::string_view text, std::string_view pattern) {
    size_t textPos = 0;
    size_t patPos = 0;
    size_t retryPat = std::string_view::npos;
    size_t retryText = 0;

    const size_t textLen = text.size();
    const size_t patLen = pattern.size();
    const auto nextCharacter = [&](size_t pos) {
        do {
            ++pos;
        } while (pos < textLen && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80);
        return pos;
    };

    while (textPos < textLen) {
        if (patPos < patLen && pattern[patPos] == '%') {
            retryPat = ++patPos;
            retryText = textPos;
            continue;
        }

        if (patPos < patLen) {
            size_t nextPat = patPos + 1;
            char expected = pattern[patPos];
            bool anyCharacter = expected == '_';
            if (expected == '\\' && nextPat < patLen
                && (pattern[nextPat] == '%' || pattern[nextPat] == '_'
                    || pattern[nextPat] == '\\')) {
                expected = pattern[nextPat++];
                anyCharacter = false;
            }
            if (anyCharacter || expected == text[textPos]) {
                textPos = anyCharacter ? nextCharacter(textPos) : textPos + 1;
                patPos = nextPat;
                continue;
            }
        }

        if (retryPat != std::string_view::npos) {
            patPos = retryPat;
            retryText = nextCharacter(retryText);
            textPos = retryText;
            continue;
        }

        return false;
    }

    while (patPos < patLen && pattern[patPos] == '%') {
        ++patPos;
    }
    return patPos == patLen;
}

} // namespace NYdb::NOdbc

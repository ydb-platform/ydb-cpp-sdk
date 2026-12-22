#include "utils/escape.h"

#include <gtest/gtest.h>

using NYdb::NOdbc::RewriteOdbcEscapes;

TEST(OdbcEscapeRewrite, FnUnwraps) {
    EXPECT_EQ(RewriteOdbcEscapes("SELECT {fn ABS(-12)} AS v"), "SELECT ABS(-12) AS v");
}

TEST(OdbcEscapeRewrite, FnCaseInsensitive) {
    EXPECT_EQ(RewriteOdbcEscapes("{FN LOWER('A')}"), "LOWER('A')");
}

TEST(OdbcEscapeRewrite, OjUnwraps) {
    EXPECT_EQ(RewriteOdbcEscapes("{oj LEFT OUTER JOIN t ON a=b}"), "LEFT OUTER JOIN t ON a=b");
}

TEST(OdbcEscapeRewrite, DateLiteral) {
    EXPECT_EQ(RewriteOdbcEscapes("SELECT {d '2024-01-01'}"), "SELECT CAST('2024-01-01's AS Date)");
    EXPECT_EQ(RewriteOdbcEscapes("{d '1969-12-31'}"), "CAST('1969-12-31's AS Date32)");
    EXPECT_EQ(RewriteOdbcEscapes("{ts '2106-01-01 00:00:00'}"), "CAST('2106-01-01T00:00:00Z's AS Timestamp64)");
}

TEST(OdbcEscapeRewrite, InvalidTemporalEscapes) {
    for (const char* sql : {"{d '2025-02-29'}", "{d '2025-02-30'}", "{t '25:01:00'}",
                            "{ts '2026-03-01 01:02:60'}", "{ts '2026-03-01 01:02:03.1234567'}"}) {
        EXPECT_THROW(RewriteOdbcEscapes(sql), std::exception);
    }
}

TEST(OdbcEscapeRewrite, TimeLiteral) {
    EXPECT_EQ(RewriteOdbcEscapes("{t '14:30:00'}"), "CAST('1970-01-01T14:30:00Z's AS Datetime)");
}

TEST(OdbcEscapeRewrite, TimestampLiteralNormalizesSpaceToT) {
    EXPECT_EQ(
        RewriteOdbcEscapes("SELECT {ts '2024-06-15 14:30:00.123456'} AS v"),
        "SELECT CAST('2024-06-15T14:30:00.123456Z's AS Timestamp) AS v");
}

TEST(OdbcEscapeRewrite, TimestampLiteralKeepsExistingZ) {
    EXPECT_EQ(
        RewriteOdbcEscapes("SELECT {ts '2024-06-15T14:30:00Z'} AS v"),
        "SELECT CAST('2024-06-15T14:30:00Z's AS Timestamp) AS v");
}

TEST(OdbcEscapeRewrite, TemporalLiteralsWithUnicodeLiterals) {
    EXPECT_EQ(
        RewriteOdbcEscapes("--!ansi_lexer\nPRAGMA UnicodeLiterals;\n"
            "SELECT {d '2024-01-01'}, {t '14:30:00'}, {ts '2024-06-15 14:30:00.123456'}"),
        "--!ansi_lexer\nPRAGMA UnicodeLiterals;\n"
            "SELECT CAST('2024-01-01's AS Date), CAST('1970-01-01T14:30:00Z's AS Datetime), "
            "CAST('2024-06-15T14:30:00.123456Z's AS Timestamp)");
}

TEST(OdbcEscapeRewrite, Call) {
    EXPECT_EQ(RewriteOdbcEscapes("{call sp_demo(1, 2)}"), "CALL sp_demo(1, 2)");
}

TEST(OdbcEscapeRewrite, OutputCallBecomesPlainCall) {
    EXPECT_EQ(RewriteOdbcEscapes("{?= call sp(1)}"), "CALL sp(1)");
}

TEST(OdbcEscapeRewrite, EscapeClause) {
    EXPECT_EQ(RewriteOdbcEscapes("LIKE 'a%' {escape '\\'}"), "LIKE 'a%'  ESCAPE '\\\\'");
}

TEST(OdbcEscapeRewrite, QuotesLikeEscapeForTheActiveLexer) {
    EXPECT_EQ(RewriteOdbcEscapes("--!ansi_lexer\n" R"(SELECT x LIKE y {escape '\'})"),
              "--!ansi_lexer\n" R"(SELECT x LIKE y  ESCAPE '\')");
    EXPECT_EQ(RewriteOdbcEscapes("SELECT x LIKE y {escape ''''}"), "SELECT x LIKE y  ESCAPE ''''");
}

TEST(OdbcEscapeRewrite, ConvertOdbcToYqlCast) {
    EXPECT_EQ(
        RewriteOdbcEscapes("SELECT {fn CONVERT(42, SQL_SMALLINT)} AS v"),
        "SELECT CAST(42 AS Int16) AS v");
}

TEST(OdbcEscapeRewrite, PreservesNativeConvertIdentifiers) {
    const std::string sql = "SELECT $myconvert(42, SQL_INTEGER), $convert(42, SQL_INTEGER)";
    EXPECT_EQ(RewriteOdbcEscapes(sql), sql);
}

TEST(OdbcEscapeRewrite, ConvertNestedInFn) {
    EXPECT_EQ(RewriteOdbcEscapes("{fn CONVERT(x, SQL_INTEGER)}"), "CAST(x AS Int32)");
}

TEST(OdbcEscapeRewrite, NestedFnEscapes) {
    EXPECT_EQ(RewriteOdbcEscapes("{fn {fn ABS(1)}}"), "ABS(1)");
}

TEST(OdbcEscapeRewrite, NestedConvertArguments) {
    EXPECT_EQ(RewriteOdbcEscapes("{fn CONVERT(@@a,b@@, SQL_VARCHAR)}"), "CAST(@@a,b@@ AS Utf8)");
    EXPECT_EQ(
        RewriteOdbcEscapes("{fn CONVERT(COALESCE(x, 1), SQL_INTEGER)}"),
        "CAST(COALESCE(x, 1) AS Int32)");
}

TEST(OdbcEscapeRewrite, LeavesQuotedEscapesAlone) {
    EXPECT_EQ(RewriteOdbcEscapes("SELECT '{fn ABS(1)}'"), "SELECT '{fn ABS(1)}'");
}

TEST(OdbcEscapeRewrite, LeavesBackslashEscapedQuoteAlone) {
    EXPECT_EQ(
        RewriteOdbcEscapes("SELECT 'can\\'{fn ABS(1)}'"),
        "SELECT 'can\\'{fn ABS(1)}'");
}

TEST(OdbcEscapeRewrite, LeavesCommentedEscapesAlone) {
    EXPECT_EQ(
        RewriteOdbcEscapes("-- {fn ABS(-1)}\nSELECT {fn ABS(-1)} /* {fn ABS(-2)} */"),
        "-- {fn ABS(-1)}\nSELECT ABS(-1) /* {fn ABS(-2)} */");
}

TEST(OdbcEscapeRewrite, UnknownBraceLeftUnchanged) {
    EXPECT_EQ(RewriteOdbcEscapes("{not_a_keyword 1}"), "{not_a_keyword 1}");
}

TEST(OdbcEscapeRewrite, EmptyInput) {
    EXPECT_EQ(RewriteOdbcEscapes(""), "");
}

#include "utils/bindings.h"
#include "utils/param_rewrite.h"

#include <gtest/gtest.h>
#include <stdexcept>

using NYdb::NOdbc::RewriteOdbcSql;
using NYdb::NOdbc::CountOdbcParams;
using NYdb::NOdbc::TParamDeclarations;
using NYdb::NOdbc::HasMultipleSqlStatements;
using NYdb::NOdbc::StartsWithSqlStatement;
using NYdb::NOdbc::TBoundParam;
using NYdb::NOdbc::BuildParamMetadataQuery;

namespace {

std::optional<bool> GetDeclaredParamOptionality(std::string_view sql, SQLUSMALLINT n) {
    return TParamDeclarations(sql)[n];
}

TBoundParam IntParam(SQLUSMALLINT n) {
    static SQLINTEGER value = 0;
    return {n, SQL_C_LONG, SQL_INTEGER, 0, 0, &value, 0, nullptr};
}

TBoundParam NullIntParam(SQLUSMALLINT n) {
    static SQLINTEGER value = 0;
    static SQLLEN indicator = SQL_NULL_DATA;
    return {n, SQL_C_LONG, SQL_INTEGER, 0, 0, &value, 0, &indicator};
}

NYdb::NOdbc::TParamRewriteResult RewriteParams(
    std::string_view sql,
    const std::vector<TBoundParam>& params) {
    return RewriteOdbcSql(sql, params, false);
}

} // namespace

TEST(OdbcParamRewrite, RewritesQuestionMarks) {
    const std::vector<TBoundParam> params = {IntParam(1), IntParam(2)};
    const auto result = RewriteParams("SELECT ? + ? AS result", params);
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql,
        "DECLARE $p1 AS Int32;\n"
        "DECLARE $p2 AS Int32;\n"
        "SELECT $p1 + $p2 AS result");
    EXPECT_EQ(RewriteParams("--!ansi_lexer\n/* header */ SELECT ? AS \"result\"", {IntParam(1)}).Sql,
        "--!ansi_lexer\n/* header */ DECLARE $p1 AS Int32;\nSELECT $p1 AS \"result\"");
}

TEST(OdbcParamRewrite, KeepsNativeMarkersAndDeclarations) {
    EXPECT_EQ(CountOdbcParams("SELECT ? + $p2"), 2);
    EXPECT_EQ(RewriteParams("SELECT ? + $p2", {IntParam(1), IntParam(2)}).Sql,
        "DECLARE $p1 AS Int32;\nDECLARE $p2 AS Int32;\nSELECT $p1 + $p2");
    const auto collision = RewriteParams("INSERT INTO t (id, quantity) VALUES ($p1, ?)", {IntParam(1)});
    EXPECT_FALSE(collision.Success);
    EXPECT_EQ(collision.SqlState, "07002");
    const std::string sql = "$x = 1; DECLARE $p1 AS Int32 /* optional */ ?; SELECT $p1 + $x";
    EXPECT_EQ(GetDeclaredParamOptionality(sql, 1), true);
    EXPECT_EQ(RewriteParams(sql, {IntParam(1)}).Sql, sql);
    EXPECT_EQ(CountOdbcParams("SELECT (x ?? 0) + ? FROM t"), 1);
    EXPECT_EQ(GetDeclaredParamOptionality("; DECLARE $p1 AS Int32?; SELECT $p1", 1), true);
    const auto casts = "SELECT CAST(1 AS Int32 ?), CAST(AsList(1) AS List<Int32>?), CAST(AsList(1) AS List<Int32 ?>)";
    EXPECT_EQ(CountOdbcParams(casts), 0);
    EXPECT_EQ(RewriteParams(casts, {}).Sql, casts);
    EXPECT_EQ(CountOdbcParams("SELECT CAST(? AS Int32 ?) > ?"), 2);
    EXPECT_EQ(RewriteParams("SELECT (x ?? 0) + ? FROM t", {IntParam(1)}).Sql,
        "DECLARE $p1 AS Int32;\nSELECT (x ?? 0) + $p1 FROM t");
    EXPECT_FALSE(HasMultipleSqlStatements("SELECT 1; /* comment */ ; -- trailing\n;"));
}

TEST(OdbcParamRewrite, SkipsMultilineStringsAndAnsiNestedComments) {
    const std::string sql = "SELECT @@?; @@@@ $p9@@, ?";
    EXPECT_EQ(CountOdbcParams(sql), 1);
    EXPECT_FALSE(HasMultipleSqlStatements(sql));
    EXPECT_EQ(RewriteParams(sql, {IntParam(1)}).Sql,
        "DECLARE $p1 AS Int32;\nSELECT @@?; @@@@ $p9@@, $p1");
    constexpr auto nested = "--!ansi_lexer\nSELECT 42 /* outer /* inner */ ? $p7 */";
    EXPECT_EQ(CountOdbcParams(nested), 0);
    EXPECT_EQ(RewriteParams(nested, {}).Sql, nested);
}

TEST(OdbcParamRewrite, DirectWriteParameterColumns) {
    const auto direct = BuildParamMetadataQuery(
        "--!ansi_lexer\nREPLACE INTO \"dir/t\" (\"ts\", id, d) VALUES (?, 1, ?), (?, 2, ?)", true, 1, 4);
    ASSERT_TRUE(direct);
    EXPECT_EQ(direct->Table, "dir/t");
    EXPECT_EQ(direct->Columns, (std::vector<std::string>{"ts", "d", "ts", "d"}));

    for (const char* sql : {"SELECT * FROM t WHERE id = ?", "INSERT INTO t (d) VALUES (CAST(? AS Date32))",
                            "INSERT INTO db.t (d) VALUES (?)", "INSERT INTO `a``b` (d) VALUES (?)"}) {
        SCOPED_TRACE(sql);
        const auto query = BuildParamMetadataQuery(sql, true, 1, 1);
        ASSERT_TRUE(query);
        EXPECT_TRUE(query->Table.empty());
        EXPECT_TRUE(query->Columns.empty());
    }
}

TEST(OdbcParamRewrite, ParameterMetadataProbes) {
    const std::pair<const char*, const char*> cases[] = {
        {"/* ? */ INSERT INTO `test` (`id`, str) VALUES (?, ?)",
         "SELECT `id` AS __p1, str AS __p2 FROM `test` WHERE FALSE"},
        {"SELECT * FROM t AS x WHERE x.id = ? AND x.str = ? ORDER BY id, str",
         "SELECT x.id AS __p1, x.str AS __p2 FROM t AS x WHERE FALSE"},
        {"SELECT * FROM t x WHERE x.id = ?", "SELECT x.id AS __p1 FROM t AS x WHERE FALSE"},
        {"UPDATE t SET value = ?, id = ? WHERE id = ?",
         "SELECT value AS __p1, id AS __p2, id AS __p3 FROM t WHERE FALSE"},
        {"SELECT CASE WHEN (? = 1) THEN 1.5 ELSE 2.5 END, (? = 'x'), ? IS NULL",
         "SELECT Just(1) AS __p1, NULL AS __p2, NULL AS __p3"},
        {"SELECT ? + 1.0 AS a", "SELECT Just(1.0) AS __p1"},
        {"SELECT 1.0 + ? AS a", "SELECT Just(1.0) AS __p1"},
        {"SELECT (? * 1e-3)", "SELECT Just(1e-3) AS __p1"},
        {"SELECT (? = -1)", "SELECT Just(-1) AS __p1"},
        {"--!ansi_lexer\nPRAGMA UnicodeLiterals;\nINSERT INTO t (id) VALUES (?)",
         "--!ansi_lexer\nPRAGMA UnicodeLiterals;\nSELECT id AS __p1 FROM t WHERE FALSE"},
        {"--!ansi_lexer\nINSERT INTO \"t\" (\"d\") VALUES (?)",
         "--!ansi_lexer\nSELECT \"d\" AS __p1 FROM \"t\" WHERE FALSE"},
    };
    for (const auto& [sql, expected] : cases) {
        SCOPED_TRACE(sql);
        const auto query = BuildParamMetadataQuery(sql, true, 1, CountOdbcParams(sql));
        ASSERT_TRUE(query);
        EXPECT_EQ(query->Sql, expected);
    }
    for (const char* sql : {"SELECT ?", "SELECT (? = DangerousFunction())",
            "SELECT * FROM t WHERE ? = DangerousFunction()",
            "SELECT (? = 1 + 2)", "SELECT (? = 1); DELETE FROM t", "SELECT * FROM t, u WHERE t.id = ?",
            "SELECT * FROM t WHERE price * ? > 100", "SELECT * FROM t WHERE ts - ? > Timestamp('2026-01-01')",
            "PRAGMA TablePathPrefix = '/local'; SELECT ? = 1",
            "SELECT * FROM t VIEW idx WHERE id = ?", "SELECT * FROM t SAMPLE 0.1 WHERE id = ?",
            "SELECT * FROM t TABLESAMPLE SYSTEM(1) WHERE id = ?", "SELECT * FROM t FLATTEN BY a WHERE id = ?",
            "SELECT ? + 1", "SELECT ? + 1.0 + 2",
            "SELECT ? = 'x'", "SELECT CAST(? AS Int32)",
            "DECLARE $p1 AS Int32?; SELECT $p1 = 1",
            "SELECT * FROM t JOIN u ON t.id = u.id WHERE t.id = ?"}) {
        SCOPED_TRACE(sql);
        EXPECT_FALSE(BuildParamMetadataQuery(sql, true, 1, CountOdbcParams(sql)));
    }
    EXPECT_FALSE(BuildParamMetadataQuery("SELECT * FROM t WHERE id = ? AND ? IS NULL", true, 2, 2));
    EXPECT_FALSE(BuildParamMetadataQuery("SELECT ?, {fn CONVERT(?, SQL_INTEGER)}", true, 1, 1));
}

TEST(OdbcParamRewrite, RewritesEscapesAndParametersInOnePass) {
    const auto result = RewriteOdbcSql(
        "SELECT {fn CONVERT(?, SQL_INTEGER)}", {IntParam(1)}, true);
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql, "DECLARE $p1 AS Int32;\nSELECT CAST($p1 AS Int32)");
}

TEST(OdbcParamRewrite, KeepsNativeNamedExpressionsLocal) {
    constexpr auto sql = "PRAGMA OrderedColumns;\n$p1 /* assignment */ = 42;\nSELECT $p1";
    EXPECT_EQ(CountOdbcParams(sql), 0);
    EXPECT_EQ(RewriteParams(sql, {}).Sql, sql);
    for (const auto query : {"$f = ($p1) -> ($p1 + 1); SELECT $f(41);",
                             "$p1, $unused = AsTuple(42, 0); SELECT $p1;",
                             "$f = ($a, $p1) -> { RETURN $p1 + $a; }; SELECT $f(1, 2);"}) {
        EXPECT_EQ(CountOdbcParams(query), 0);
        EXPECT_EQ(RewriteParams(query, {}).Sql, query);
    }
    EXPECT_EQ(CountOdbcParams("$f = ($p1) -> ($p1 + 1); SELECT $p1"), 1);
    EXPECT_FALSE(RewriteParams("$f = ($p1) -> ($p1 + ?); SELECT $f(1)", {IntParam(1)}).Success);
    EXPECT_EQ(CountOdbcParams("$p999999 = $p2; SELECT $p999999"), 2);
    EXPECT_FALSE(RewriteParams("$p1 = 42; SELECT $p1, ?", {IntParam(1)}).Success);
}

TEST(OdbcParamRewrite, SkipsParametersInUntranslatedEscapes) {
    constexpr std::string_view sql = "SELECT {fn CONVERT(?, SQL_INTEGER)} FROM t WHERE id = ?";
    EXPECT_EQ(CountOdbcParams(sql, true), 2);
    EXPECT_EQ(CountOdbcParams(sql, false), 1);
    EXPECT_EQ(CountOdbcParams("SELECT {fn ABS($p3)}, $p1", false), 1);
    const auto result = RewriteOdbcSql(sql, {IntParam(1)}, false);
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql,
        "DECLARE $p1 AS Int32;\nSELECT {fn CONVERT(?, SQL_INTEGER)} FROM t WHERE id = $p1");
    const auto query = BuildParamMetadataQuery(sql, false, 1, 1);
    ASSERT_TRUE(query);
    EXPECT_EQ(query->Sql, "SELECT id AS __p1 FROM t WHERE FALSE");
}

TEST(OdbcParamRewrite, UsesBoundCTypeForYdbDeclaration) {
    SQLUBIGINT value = 42;
    const std::vector<TBoundParam> params = {{
        1, SQL_C_UBIGINT, SQL_BIGINT, 0, 0,
        &value, sizeof(value), nullptr
    }};
    EXPECT_EQ(RewriteParams("SELECT ?", params).Sql,
              "DECLARE $p1 AS Uint64;\nSELECT $p1");
    auto wide = params.front();
    wide.ValueType = SQL_C_ULONG;
    EXPECT_EQ(RewriteParams("SELECT ?", {wide}).Sql,
              "DECLARE $p1 AS Uint64;\nSELECT $p1");
}

TEST(OdbcParamRewrite, PreservesTemporalAndDecimalTypes) {
    SQL_TIMESTAMP_STRUCT timestamp{};
    SQLDOUBLE decimal = 0;
    const std::vector<TBoundParam> params = {
        {1, SQL_C_TYPE_TIMESTAMP, SQL_TYPE_TIMESTAMP, 0, 0,
         &timestamp, sizeof(timestamp), nullptr},
        {2, SQL_C_DOUBLE, SQL_DECIMAL, 18, 5,
         &decimal, sizeof(decimal), nullptr},
    };
    EXPECT_EQ(RewriteParams("SELECT ?, ?", params).Sql,
              "DECLARE $p1 AS Timestamp;\n"
              "DECLARE $p2 AS Decimal(18, 5);\n"
              "SELECT $p1, $p2");
}

TEST(OdbcParamRewrite, SkipsLiteralAndYqlOptionalSyntax) {
    const std::vector<TBoundParam> params = {IntParam(1)};
    EXPECT_EQ(RewriteParams("SELECT '?', ?", params).Sql,
        "DECLARE $p1 AS Int32;\nSELECT '?', $p1");
    EXPECT_EQ(RewriteParams("DECLARE $p1 AS Int32?;\nSELECT $p1", params).Sql,
        "DECLARE $p1 AS Int32?;\nSELECT $p1");
    EXPECT_EQ(CountOdbcParams("--!ansi_lexer\nSELECT '\\', ?"), 1);
    EXPECT_EQ(RewriteParams("SELECT $p1 + 10", params).Sql,
        "DECLARE $p1 AS Int32;\nSELECT $p1 + 10");
}

TEST(OdbcParamRewrite, KeywordMarkersAndNativeDeclarations) {
    EXPECT_EQ(CountOdbcParams("SELECT DISTINCT?"), 1);
    EXPECT_EQ(CountOdbcParams("SELECT DISTINCT ?"), 1);
    EXPECT_EQ(CountOdbcParams("SELECT $p01, $p0"), 0);
    EXPECT_EQ(RewriteParams("SELECT $p01, ?", {IntParam(1)}).Sql, "DECLARE $p1 AS Int32;\nSELECT $p01, $p1");
    const std::string sql = "DECLARE $p3 AS Int32?; SELECT $p3 LIMIT? OFFSET?";
    const TParamDeclarations declarations(sql);
    EXPECT_EQ(declarations[3], true);
    EXPECT_FALSE(declarations[1].has_value());
    EXPECT_EQ(CountOdbcParams(sql), 3);
    const auto result = RewriteOdbcSql(sql, {IntParam(1), IntParam(2), IntParam(3)}, false, declarations);
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql, "DECLARE $p1 AS Int32;\nDECLARE $p2 AS Int32;\nDECLARE $p3 AS Int32?; SELECT $p3 LIMIT$p1 OFFSET$p2");
}

TEST(OdbcParamRewrite, DetectsOptionalDeclarationsBeforeComments) {
    EXPECT_EQ(GetDeclaredParamOptionality(
        "DECLARE $p1 AS Int32? /* nullable */;\nSELECT $p1", 1), true);
    EXPECT_EQ(GetDeclaredParamOptionality(
        "DECLARE $p1 AS Int32? -- nullable\n;\nSELECT $p1", 1), true);
    EXPECT_EQ(GetDeclaredParamOptionality(
        "DECLARE $p1 AS Int32 /* not optional?; */;\nSELECT $p1", 1), false);
    EXPECT_EQ(GetDeclaredParamOptionality(
        "/* DECLARE $p1 AS Int32?; */\nSELECT $p1", 1), std::nullopt);
    EXPECT_EQ(GetDeclaredParamOptionality(
        "pragma TablePathPrefix = \"/local\"; declare /* p */ $p1 as Int32?; SELECT $p1", 1),
        true);
    EXPECT_EQ(GetDeclaredParamOptionality(
        "DECLARE $p1 AS /* type */ Optional /* item */ <Int32>; SELECT $p1", 1), true);
}

TEST(OdbcParamRewrite, SkipsParameterMarkersInComments) {
    const std::string sql = "SELECT ? -- optional ? $p8\n/* disabled $p9 ? */";
    const auto result = RewriteParams(sql, {IntParam(1)});
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql,
        "DECLARE $p1 AS Int32;\n"
        "SELECT $p1 -- optional ? $p8\n/* disabled $p9 ? */");
    EXPECT_EQ(CountOdbcParams(sql), 1);
    EXPECT_EQ(CountOdbcParams("SELECT 1 -- optional ? $p8"), 0);
    EXPECT_EQ(CountOdbcParams("SELECT 1 /* disabled ? $p9"), 0);
}

TEST(OdbcParamRewrite, PrependsDeclareForNativeDollarParams) {
    const std::vector<TBoundParam> params = {IntParam(1), IntParam(2)};
    const auto result = RewriteParams("SELECT $p1 + $p2 AS result", params);
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql,
        "DECLARE $p1 AS Int32;\n"
        "DECLARE $p2 AS Int32;\n"
        "SELECT $p1 + $p2 AS result");
}

TEST(OdbcParamRewrite, DeclaresOnlyNullValuesOptional) {
    const auto result = RewriteParams(
        "SELECT ?, ?", {IntParam(1), NullIntParam(2)});
    ASSERT_TRUE(result.Success);
    EXPECT_EQ(result.Sql,
        "DECLARE $p1 AS Int32;\n"
        "DECLARE $p2 AS Int32?;\n"
        "SELECT $p1, $p2");
}

TEST(OdbcParamRewrite, RejectsMismatchedBindCount) {
    const auto result = RewriteParams("SELECT ? + ?", {IntParam(1)});
    ASSERT_FALSE(result.Success);
    EXPECT_EQ(result.SqlState, "07002");
}

TEST(OdbcParamRewrite, CountOdbcParams) {
    EXPECT_EQ(CountOdbcParams("SELECT ? + ?"), 2);
    EXPECT_EQ(CountOdbcParams("SELECT $p1"), 1);
    EXPECT_EQ(CountOdbcParams("SELECT $p1 + $p2"), 2);
    EXPECT_EQ(CountOdbcParams("SELECT 1"), 0);
    EXPECT_EQ(CountOdbcParams("SELECT {fn CONVERT(?, SQL_INTEGER)}, {fn ABS(?)}"), 2);
    EXPECT_EQ(CountOdbcParams("SELECT {fn CONVERT($p3, SQL_INTEGER)}"), 3);
    constexpr std::string_view sql = "$p32768_local = 42; SELECT $p32768_local";
    EXPECT_EQ(CountOdbcParams(sql), 0);
    EXPECT_EQ(RewriteParams(sql, {}).Sql, sql);
    EXPECT_EQ(CountOdbcParams("SELECT $p1_local, $p987x, $p2"), 2);
}

TEST(OdbcParamRewrite, ParameterCountLimits) {
    std::string markers;
    for (size_t i = 0; i < 32767; ++i) markers += "?,";
    EXPECT_EQ(CountOdbcParams(markers), 32767);
    EXPECT_EQ(CountOdbcParams("SELECT $p32767"), 32767);
    EXPECT_TRUE(RewriteOdbcSql("SELECT $p32767", {IntParam(32767)}, false).Success);
    markers += "?,";
    for (const auto& sql : {markers, markers + markers, std::string("SELECT $p32768"),
                           std::string("SELECT $p65536"), std::string("SELECT $p999999999999999999999")}) {
        EXPECT_THROW(CountOdbcParams(sql), std::length_error);
        EXPECT_THROW(RewriteOdbcSql(sql, {}, false), std::length_error);
    }
    EXPECT_EQ(CountOdbcParams("SELECT '$p999999999999999999999', '?' /* $p65536 ? */ -- ?"), 0);
}

TEST(OdbcParamRewrite, ClassifiesAfterTrivia) {
    EXPECT_TRUE(StartsWithSqlStatement(" -- lead\n /* block */ INSERT INTO t VALUES (1)", {"INSERT"}));
    EXPECT_TRUE(StartsWithSqlStatement(
        "PRAGMA TablePathPrefix = \"/local\"; DECLARE $p1 AS Int32; UPSERT INTO t VALUES ($p1)",
        {"UPSERT"}));
    EXPECT_TRUE(StartsWithSqlStatement(
        "$rows = (SELECT 1); SELECT * FROM $rows; -- trailing", {"SELECT"}));
    EXPECT_TRUE(StartsWithSqlStatement(
        "DEFINE ACTION $read() AS SELECT 1; END DEFINE; SELECT 2", {"SELECT"}));
    EXPECT_TRUE(StartsWithSqlStatement(
        "PRAGMA config = \"quoted\\\";value\"; CREATE TABLE t (id Int32)", {"CREATE"}));
    EXPECT_TRUE(StartsWithSqlStatement("DELETE FROM t; SELECT * FROM t", {"DELETE"}));
    EXPECT_FALSE(StartsWithSqlStatement("DELETE FROM t; SELECT * FROM t", {"SELECT"}));
    EXPECT_TRUE(HasMultipleSqlStatements("DELETE FROM t; SELECT * FROM t"));
    EXPECT_TRUE(HasMultipleSqlStatements("PRAGMA x; DELETE FROM t; SELECT * FROM t"));
    EXPECT_FALSE(HasMultipleSqlStatements("PRAGMA x; SELECT 1; -- trailing"));
    EXPECT_FALSE(HasMultipleSqlStatements(
        "DEFINE ACTION $read() AS SELECT 1; END DEFINE; SELECT 2"));
    EXPECT_FALSE(StartsWithSqlStatement(" -- lead\n SELECT 1", {"INSERT", "UPDATE"}));
}

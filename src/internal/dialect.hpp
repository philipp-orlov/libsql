// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The SQL dialect of this build (the CMake value SQL_DIALECT), and what follows from it.
//
// To add a dialect: give it a value here and in CMakeLists.txt, set its properties below, and give the parser its
// statement loop (Parser::all) and its forms. Code asks for a property (kScripts, kDefaultCollation, ...) where one
// exists, and for the dialect itself (kMssql) only for a form that one dialect has.
#pragma once

#include <cstdint>

namespace sql::internal {

/// The values stay: a database file keeps the dialect that made it.
enum class Dialect : std::uint8_t
{
    Sqlite = 0,
    Mssql = 1,       // Transact-SQL
    Postgresql = 2,  // PostgreSQL, with PL/pgSQL
};

#if defined(SQL_DIALECT_MSSQL)
inline constexpr Dialect kDialect = Dialect::Mssql;
#elif defined(SQL_DIALECT_POSTGRESQL)
inline constexpr Dialect kDialect = Dialect::Postgresql;
#else
inline constexpr Dialect kDialect = Dialect::Sqlite;
#endif

inline constexpr bool kMssql = kDialect == Dialect::Mssql;
inline constexpr bool kPostgresql = kDialect == Dialect::Postgresql;

constexpr const char* dialectName(Dialect d) noexcept
{
    return d == Dialect::Mssql ? "mssql" : d == Dialect::Postgresql ? "postgresql" : "sqlite";
}

// The properties of the dialect.

/// Batches with variables and control flow, and stored routines (the script runner).
inline constexpr bool kScripts = kDialect != Dialect::Sqlite;
/// A text compares without regard to case when nothing gives it a collation.
inline constexpr bool kTextIgnoresCase = kMssql;
/// The comparison that ignores case (NOCASE) ignores the spaces at the end too: 'a' = 'a '.
inline constexpr bool kTextIgnoresTrailingSpaces = kMssql;
/// A division by zero is an error, not NULL.
inline constexpr bool kDivideByZeroFails = kDialect != Dialect::Sqlite;
/// `a + b` joins two texts.
inline constexpr bool kPlusJoinsText = kMssql;
/// The name of a function is looked for in the database when the statement runs.
inline constexpr bool kStoredFunctions = kScripts;
/// LIKE compares with regard to case unless PRAGMA case_sensitive_like = OFF; ILIKE ignores case.
inline constexpr bool kLikeHonorsCase = kPostgresql;
/// A name that is not quoted is folded to lower case: CREATE TABLE People (Name ...) makes the table people with the
/// column name, and a result column has the name in lower case.
inline constexpr bool kFoldNamesToLower = kPostgresql;
/// A result column that is an expression with no alias is named after its function (count, sum, ...) or after the
/// column a cast reads, else ?column?: the names that PostgreSQL gives.
inline constexpr bool kExpressionColumnNames = kPostgresql;
/// $1, $2 ... are parameters by number, as ?1, ?2; a text between $$ (or $tag$) is a string; E'...' reads backslash
/// escapes.
inline constexpr bool kDollarQuotes = kPostgresql;

}  // namespace sql::internal

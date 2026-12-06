// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Text to statement trees, for the SQLite grammar plus FOR JSON.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "internal/ast.hpp"

namespace sql::internal {

struct ParsedBatch
{
    std::vector<StatementNode> statements;
    /// One entry per parameter slot (1-based number - 1): the name as spelled
    /// (":a", "@a", "$a", "?7") or empty for a plain `?`.
    std::vector<std::string> parameterNames;
    /// Transact-SQL: per parameter slot, 1 for a variable that the batch declares (the caller binds no value).
    std::vector<std::uint8_t> variables;
};

/// A parameter of a stored procedure or a function.
struct RoutineParam
{
    std::string name;        ///< with its @
    std::string type;
    std::string defaultSql;  ///< the text of the default value
    bool hasDefault = false;
    bool output = false;
};

/// The head of a CREATE PROCEDURE or CREATE FUNCTION text, and where its body is.
struct RoutineDef
{
    bool function = false;
    bool orAlter = false;
    bool mustExist = false;
    std::string schema, name;
    std::vector<RoutineParam> params;
    std::string returnType;  ///< functions
    std::uint32_t bodyBegin = 0, bodyEnd = 0;
};

/// Reads the head of a stored CREATE PROCEDURE or CREATE FUNCTION text (Transact-SQL).
RoutineDef parseRoutine(std::string_view text);

/// Parses every `;`-separated statement in `text`. Throws SyntaxError.
ParsedBatch parse(std::string_view text);

/// Parses exactly one statement (used for stored schema SQL).
StatementNode parseOne(std::string_view text);

/// Parses a standalone expression (used for stored defaults and generated
/// columns).
ExprPtr parseExpression(std::string_view text);

}  // namespace sql::internal

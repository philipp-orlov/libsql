// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The SQL dialect of this build (the CMake value SQL_DIALECT): SQLite's, or Transact-SQL.
#pragma once

namespace sql::internal {

#ifdef SQL_DIALECT_MSSQL
inline constexpr bool kMssql = true;
#else
inline constexpr bool kMssql = false;
#endif

}  // namespace sql::internal

# The Transact-SQL dialect

libsql reads one SQL dialect in a build. The CMake value `SQL_DIALECT` selects it:

| Value | Dialect |
|---|---|
| `sqlite` (default) | The language of SQLite. |
| `mssql` | Transact-SQL, the language of Microsoft SQL Server, with stored procedures and functions. |

1. Configure the build: `cmake -S . -B build-mssql -DSQL_DIALECT=mssql`.
2. Build it: `cmake --build build-mssql`.
3. Run the tests: `ctest --test-dir build-mssql`.

The storage, the planner, the executor and the C++ interface are the same in the two builds. A database file is the
same too, but a file with stored procedures or functions needs a `mssql` build to run them.

The `mssql` build reads Transact-SQL in addition to the SQLite forms that do not conflict with it. Thus `LIMIT`,
`||`, `RETURNING`, `PRAGMA`, `SAVEPOINT` and the SQLite triggers stay. This document lists what the build
reads, where it differs from SQL Server, and what is left.

## Queries and data

| Transact-SQL | Notes |
|---|---|
| `SELECT TOP n`, `TOP (expression)` | In the first `SELECT` of a statement. |
| `ORDER BY ... OFFSET n ROWS FETCH NEXT m ROWS ONLY` | |
| `SELECT ... INTO table` | Makes the table. `#name` makes a temporary table. |
| `[name]`, `dbo.name`, `N'text'` | `dbo` is the one schema. |
| `#name`, `##name` | Temporary tables of the connection. |
| `a + b` on two strings | Joins them. |
| `!<`, `!>` | The same as `>=` and `<=`. |
| `WITH (NOLOCK)` and other table hints, `OPTION (...)` | Read, with no effect. |
| `INSERT [INTO]`, `DELETE [FROM]`, `TRUNCATE TABLE` | |
| `OUTPUT inserted.*`, `OUTPUT deleted.*` | The rows of `INSERT`, `UPDATE` (`inserted` only) and `DELETE`. |
| `UPDATE t SET a += 1`, `SET t.a = 1` | Also `-=`, `*=`, `/=`, `%=`. |
| `IDENTITY`, `IDENTITY(1, 1)` | See the differences. |
| `PRIMARY KEY CLUSTERED`, `CREATE NONCLUSTERED INDEX ... INCLUDE (...)`, `ON [PRIMARY]`, `WITH (...)` | Read; the storage options have no effect. |
| `DEFAULT GETDATE()`, `column AS (expression)` | |
| `CAST`, `TRY_CAST`, `CONVERT(type, value)`, `TRY_CONVERT` | See the types. The style of `CONVERT` has no effect. |
| `STRING_AGG(x, ',') WITHIN GROUP (ORDER BY ...)` | |

### Functions

In addition to the functions of the SQLite build:

- Strings: `LEN`, `DATALENGTH`, `CHARINDEX`, `LEFT`, `RIGHT`, `REPLICATE`, `SPACE`, `STUFF`, `REVERSE`,
  `QUOTENAME`, `ASCII`, `NCHAR`.
- Values: `ISNULL`, `ISNUMERIC`, `CHOOSE`, `SQUARE`, `NEWID`, `RAND`, `COUNT_BIG`.
- Dates: `GETDATE`, `SYSDATETIME`, `GETUTCDATE`, `SYSUTCDATETIME`, `DATEADD`, `DATEDIFF`, `DATEDIFF_BIG`,
  `DATEPART`, `DATENAME`, `YEAR`, `MONTH`, `DAY`, `EOMONTH`.
- The connection: `@@ROWCOUNT`, `ROWCOUNT_BIG`, `@@IDENTITY`, `SCOPE_IDENTITY`, `@@TRANCOUNT`, `XACT_STATE`,
  `@@ERROR`, `@@NESTLEVEL`, `@@VERSION`, `@@SPID`, `@@FETCH_STATUS`, `OBJECT_ID`, `DB_NAME`, `USER_NAME`,
  `SUSER_SNAME`, `SCHEMA_NAME`.
- Errors: `ERROR_NUMBER`, `ERROR_MESSAGE`, `ERROR_SEVERITY`, `ERROR_STATE`. `ERROR_LINE` and
  `ERROR_PROCEDURE` give NULL.

### Types

The engine stores integers, floating-point numbers, texts and blobs. Each Transact-SQL type maps to one of them.
`CAST`, `CONVERT` and an assignment to a variable give the form of the type:

| Type | Stored as | What a conversion does |
|---|---|---|
| `INT`, `BIGINT`, `SMALLINT`, `TINYINT` | Integer | Cuts the fraction. |
| `BIT` | Integer | Gives 1 for a value that is not 0. |
| `DECIMAL(p, s)`, `NUMERIC(p, s)` | Number | Rounds to `s` digits. |
| `MONEY`, `SMALLMONEY` | Number | Rounds to 4 digits. |
| `FLOAT`, `REAL` | Floating-point number | |
| `CHAR(n)`, `VARCHAR(n)`, `NCHAR(n)`, `NVARCHAR(n)`, `TEXT`, `NTEXT` | Text (UTF-8) | Cuts to `n` characters. |
| `DATE` | Text `YYYY-MM-DD` | |
| `DATETIME`, `DATETIME2`, `SMALLDATETIME` | Text `YYYY-MM-DD HH:MM:SS.fff` | |
| `TIME` | Text `HH:MM:SS` | |
| `UNIQUEIDENTIFIER` | Text | |
| `BINARY`, `VARBINARY`, `IMAGE` | Blob | |

## Batches

A text given to `Database::exec`, `Statement` or `Transaction::exec` is a batch. The statements of a batch need
no `;` between them.

- Variables: `DECLARE @a INT = 1, @b NVARCHAR(20)`, `SET @a = ...`, `SET @a += 1`, `SELECT @a = column FROM ...`.
  The names ignore case.
- Control: `BEGIN ... END`, `IF ... ELSE`, `WHILE`, `BREAK`, `CONTINUE`, `RETURN`.
- Errors: `BEGIN TRY ... END TRY BEGIN CATCH ... END CATCH`, `THROW number, message, state`, `THROW`,
  `RAISERROR(message, severity, state, arguments)`.
- Messages: `PRINT`, and `RAISERROR` below severity 11. `Database::setMessageHook` sets the function that gets them.
- Transactions: `BEGIN TRANSACTION`, `COMMIT`, `ROLLBACK`, `SAVE TRANSACTION name`, `ROLLBACK TRANSACTION name`.
  A second `BEGIN TRANSACTION` counts, and the transaction ends at the last `COMMIT`.
- Dynamic SQL: `EXEC (text)` and `EXEC sp_executesql text, declarations, arguments`, with `OUTPUT` arguments.
- Session options (`SET NOCOUNT ON`, `SET XACT_ABORT ON`, ...) and `USE`: read, with no effect.
- `GO` alone on a line ends a part of a script. `CREATE PROCEDURE` and `CREATE FUNCTION` take the text to the next
  `GO` line or to the end.

A name with `@` that the batch does not declare is a parameter that the caller binds. Thus one text can use bound
parameters and variables together.

The result of a batch is its last result set. When no statement gave a result set, it is the result of the last
statement. A row function (`Statement::each`) gets the rows of each result set.

## Stored procedures

```sql
CREATE PROCEDURE dbo.AddAccount @Owner NVARCHAR(40), @Balance DECIMAL(18, 2) = 0, @Id INT OUTPUT
AS
BEGIN
    INSERT INTO Accounts (Owner, Balance) VALUES (@Owner, @Balance);
    SET @Id = SCOPE_IDENTITY();
    RETURN 0
END
GO
DECLARE @new INT, @rc INT
EXEC @rc = dbo.AddAccount @Owner = 'Ann', @Id = @new OUTPUT
```

- `CREATE PROCEDURE` (or `PROC`), `CREATE OR ALTER`, `ALTER`, `DROP PROCEDURE [IF EXISTS]`.
- Parameters with defaults and `OUTPUT`; arguments by position or by name; a return value.
- A procedure can call procedures and itself, to 32 levels.
- The errors of the body show at `CREATE`. The names of tables resolve when a statement first runs.
- The catalog keeps the text of the procedure. A connection parses and plans it one time, and plans again when the
  schema changes.

## Functions

```sql
CREATE FUNCTION dbo.Total (@Price DECIMAL(10, 2), @Qty INT) RETURNS DECIMAL(10, 2) AS
BEGIN
    RETURN @Price * @Qty
END
GO
SELECT Id, dbo.Total(Price, Qty) FROM Items WHERE dbo.Total(Price, Qty) >= 10
```

- Scalar functions: `CREATE FUNCTION`, `CREATE OR ALTER`, `ALTER`, `DROP FUNCTION [IF EXISTS]`.
- The body can have variables, control flow and queries. It can call functions and itself.
- A function reads the data that the statement that calls it sees. It cannot change the database or control a
  transaction.
- Call a function as `dbo.name(...)` or `name(...)`.

## Differences from SQL Server

| Subject | libsql |
|---|---|
| String comparison | Compares bytes: `'a' = 'A'` is false. SQL Server's default collation ignores case. Use `COLLATE NOCASE`. |
| Trailing spaces | `'a' = 'a '` is false. |
| Types | A column keeps a value of another type when it cannot convert it without loss (the type affinity of SQLite). `DECIMAL` is a floating-point number, not an exact decimal. A column does not cut a text to its length. |
| `IDENTITY` | The column must be the primary key. It becomes a 64-bit integer key; seed and increment are 1. |
| Division by zero | Gives NULL, not an error. |
| Date texts | The ISO forms (`2024-07-04`, `2024-07-04 10:20:30`). `20240704` and `07/04/2024` are not dates. |
| `0x1F` | An integer, not a binary value. Write a blob as `X'1F'`. |
| Batch without `BEGIN TRANSACTION` | The whole batch is one transaction: an error that no `CATCH` takes undoes all of it. |
| A failed statement in a transaction | Undoes only that statement, as SQL Server does with `XACT_ABORT OFF`. |
| Result sets | The caller gets the last result set of a batch, not all of them. |
| Unknown function | The error shows when the statement runs, not when it is prepared. |
| `UPDATE ... FROM` | The form of SQLite: the target table is not in the `FROM` list again. |
| Triggers | The form of SQLite (`CREATE TRIGGER ... BEGIN ... END` with `NEW` and `OLD`). |
| Schemas | `dbo` only. |
| Error numbers | 2627 (key), 515 (NOT NULL), 547 (CHECK, foreign key), 208 (table), 207 (column), 102 (syntax); 50000 for the others. |

## What is left

In the order that I would do it:

1. Table-valued functions (`RETURNS TABLE`, `RETURNS @t TABLE`) and table variables (`DECLARE @t TABLE`).
2. Cursors (`DECLARE CURSOR`, `OPEN`, `FETCH`, `CLOSE`, `DEALLOCATE`).
3. `MERGE`, `INSERT ... EXEC`, `OUTPUT ... INTO`, `OUTPUT deleted` in `UPDATE`, `UPDATE` and `DELETE` with `TOP` or
   with the Transact-SQL `FROM` form.
4. Transact-SQL triggers (`AFTER INSERT AS ...` with the `inserted` and `deleted` tables).
5. Case-insensitive comparison as the default of a database.
6. `CROSS APPLY` and `OUTER APPLY`, `PIVOT`, `TOP ... PERCENT`, `WITH TIES`, `FOR XML`.
7. The catalog views (`sys.objects`, `INFORMATION_SCHEMA`), `sp_help` and the other system procedures.
8. `FORMAT`, `PATINDEX`, `STR`, `ISDATE`, `TRY_PARSE`, the styles of `CONVERT`, `GOTO`, `WAITFOR`.
9. Exact `DECIMAL` arithmetic, and `DATETIMEOFFSET` with its zone.
10. All result sets of a batch for the caller, and the TDS protocol for SQL Server's client programs.
11. The `sql` tool: it runs in a `mssql` build, but its `.schema` and `--import` paths do not show procedures.

## How it works

- **Parser.** One parser reads the two dialects. A constant of the build (`kMssql`) selects the Transact-SQL forms,
  so the SQLite build has no cost from them. Most Transact-SQL forms become the tree that the SQLite form makes:
  `TOP` is a limit, `ISNULL` is `ifnull`, `OUTPUT` is `RETURNING`, `CONVERT` is a cast.
- **Batch.** The parser turns the control statements into a flat list of steps with jumps. A step that needs a value
  is a hidden `SELECT` of that value. A variable is a parameter slot of the batch, so each statement reads variables
  as it reads bound parameters, and the planner and the executor did not change.
- **Routines.** The catalog keeps the `CREATE` text under the key `'R' + name`. A procedure or a function is a batch
  of its own with slots of its own. A function of the database becomes a function of the connection at its first
  use, and its body runs in the transaction of the statement that calls it.

Measured on one fast core, release build, 2026-12-05:

| Operation | Time |
|---|---|
| One step of a loop (`SET @i += 1`, a `WHILE` test) | 120 ns |
| One `INSERT` in a `WHILE` loop of a procedure, with its two steps | 430 ns |
| One call of a scalar function with one statement, from a query | 240 ns |

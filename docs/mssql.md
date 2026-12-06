# The Transact-SQL dialect

libsql reads one SQL dialect in a build. The CMake value `SQL_DIALECT` selects it:

| Value | Dialect |
|---|---|
| `sqlite` (default) | The language of SQLite. |
| `mssql` | Transact-SQL, the language of Microsoft SQL Server, with stored procedures and functions. |
| `postgresql` | Reserved. The build stops with a message: the parser for it is not written. |

1. Configure the build: `cmake -S . -B build-mssql -DSQL_DIALECT=mssql`.
2. Build it: `cmake --build build-mssql`.
3. Run the tests: `ctest --test-dir build-mssql`.

The storage, the planner, the executor and the C++ interface are the same in the two builds.

WARNING: A database file belongs to the dialect that made it. A build for another dialect refuses the file with
an error, because the dialect decides how a text column compares, and thus the keys of its indexes.

The `mssql` build reads Transact-SQL in addition to the SQLite forms that do not conflict with it. Thus `LIMIT`,
`||`, `RETURNING`, `PRAGMA`, `SAVEPOINT` and the SQLite triggers stay. This document lists what the build
reads, where it differs from SQL Server, what is left, and how to add a dialect.

## Queries and data

| Transact-SQL | Notes |
|---|---|
| `SELECT TOP n`, `TOP (expression)` | In the first `SELECT` of a statement. |
| `ORDER BY ... OFFSET n ROWS FETCH NEXT m ROWS ONLY` | |
| `SELECT ... INTO table` | Makes the table. `#name` makes a temporary table. |
| `[name]`, `dbo.name`, `database.dbo.name`, `database..name`, `N'text'` | `dbo` is the one schema. The database part has no effect. |
| `#name`, `##name` | Temporary tables of the connection. A procedure drops the ones that it made when it ends. |
| `a + b` on two strings | Joins them. |
| `!<`, `!>` | The same as `>=` and `<=`. |
| `WITH (NOLOCK)` and other table hints, `OPTION (...)` | Read, with no effect. |
| `(SELECT ...) AS s (a, b)`, `(VALUES ...) AS s (a, b)` | The names of the columns of a derived table. |
| `CROSS APPLY f(...)`, `OUTER APPLY f(...)` | With a function on the right. The function reads the row on the left. |
| `INSERT [INTO]`, `DELETE [FROM]`, `TRUNCATE TABLE` | |
| `INSERT ... EXEC procedure` | All result sets of the procedure go to the table. |
| `UPDATE a SET ... FROM t AS a JOIN u ON ...`, `DELETE a FROM t AS a JOIN u ON ...` | The target can be a table or an alias of the `FROM` list. |
| `UPDATE TOP (n)`, `DELETE TOP (n)` | |
| `MERGE ... USING ... ON ... WHEN [NOT] MATCHED [BY SOURCE] [AND ...] THEN ...` | See the differences. |
| `OUTPUT inserted.*`, `OUTPUT deleted.*`, `OUTPUT ... INTO table` | The rows of `INSERT`, `UPDATE` and `DELETE`. An `UPDATE` reads the row before the change (`deleted`) and after it (`inserted`). |
| `OPENJSON(json [, path])`, `OPENJSON(...) WITH (name type 'path' [AS JSON], ...)` | Also after `CROSS APPLY`. |
| `UPDATE t SET a += 1`, `SET t.a = 1` | Also `-=`, `*=`, `/=`, `%=`. |
| `IDENTITY`, `IDENTITY(1, 1)` | See the differences. |
| `PRIMARY KEY CLUSTERED`, `CREATE NONCLUSTERED INDEX ... INCLUDE (...)`, `ON [PRIMARY]`, `WITH (...)` | Read; the storage options have no effect. |
| `DEFAULT GETDATE()`, `column AS (expression)` | |
| `CAST`, `TRY_CAST`, `CONVERT(type, value [, style])`, `TRY_CONVERT` | See the types and the styles. |
| `STRING_AGG(x, ',') WITHIN GROUP (ORDER BY ...)` | |

### Functions

In addition to the functions of the SQLite build:

- Strings: `LEN`, `DATALENGTH`, `CHARINDEX`, `PATINDEX`, `LEFT`, `RIGHT`, `REPLICATE`, `SPACE`, `STUFF`,
  `REVERSE`, `QUOTENAME`, `ASCII`, `NCHAR`, `STR`, `TRANSLATE`, `FORMAT`, and the table functions
  `STRING_SPLIT` and `OPENJSON`.
- Values: `ISNULL`, `ISNUMERIC`, `CHOOSE`, `SQUARE`, `LOG` (natural, or with a base), `ATN2`, `NEWID`, `RAND`,
  `COUNT_BIG`, `JSON_VALUE`, `JSON_QUERY`, `ISJSON`.
- Dates: `GETDATE`, `SYSDATETIME`, `GETUTCDATE`, `SYSUTCDATETIME`, `DATEADD`, `DATEDIFF`, `DATEDIFF_BIG`,
  `DATEPART`, `DATENAME`, `YEAR`, `MONTH`, `DAY`, `EOMONTH`, `ISDATE`, `DATEFROMPARTS`, `DATETIMEFROMPARTS`.
- The connection: `@@ROWCOUNT`, `ROWCOUNT_BIG`, `@@IDENTITY`, `SCOPE_IDENTITY`, `@@TRANCOUNT`, `XACT_STATE`,
  `@@ERROR`, `@@NESTLEVEL`, `@@FETCH_STATUS`, `@@VERSION`, `@@SPID`, `@@SERVERNAME`, `OBJECT_ID`, `DB_NAME`,
  `USER_NAME`, `SUSER_SNAME`, `SCHEMA_NAME`, `HOST_NAME`, `APP_NAME`, `CURRENT_USER`, `SYSTEM_USER`,
  `SESSION_USER`.
- Errors: `ERROR_NUMBER`, `ERROR_MESSAGE`, `ERROR_SEVERITY`, `ERROR_STATE`. `ERROR_LINE` and
  `ERROR_PROCEDURE` give NULL.

`FORMAT` reads the usual .NET formats: `N2`, `F1`, `C`, `D5`, `P1`, `X`, patterns such as `#,##0.00`, and date
patterns such as `yyyy-MM-dd HH:mm:ss` and `dddd, MMMM d, yyyy`. The culture is always US English.

`CONVERT` reads these styles for a date: 0, 1 to 8, 10 to 12, 14, 20, 21, 23, 25, 126, 127, and the same with the
century (101, 103, 112, 120, ...). With a date type as the target, the styles 3, 4 and 5 read the day first.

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
| `DATE` | Text `YYYY-MM-DD` | Reads ISO text, `20240704` and `07/04/2024`. |
| `DATETIME`, `DATETIME2`, `SMALLDATETIME` | Text `YYYY-MM-DD HH:MM:SS.fff` | The same. |
| `TIME` | Text `HH:MM:SS` | |
| `UNIQUEIDENTIFIER` | Text | |
| `BINARY`, `VARBINARY`, `IMAGE` | Blob | |

### Catalog views

These views show the main database: `sys.objects`, `sys.tables`, `sys.views`, `sys.procedures`, `sys.triggers`,
`sys.columns`, `sys.indexes`, `sys.schemas`, `sys.sql_modules`, `INFORMATION_SCHEMA.TABLES`,
`INFORMATION_SCHEMA.COLUMNS`, `INFORMATION_SCHEMA.VIEWS` and `INFORMATION_SCHEMA.ROUTINES`. Each has the columns
that scripts read most (name, `object_id`, type, and the like), not all columns of SQL Server.

## Batches

A text given to `Database::exec`, `Statement` or `Transaction::exec` is a batch. The statements of a batch need
no `;` between them.

- Variables: `DECLARE @a INT = 1, @b NVARCHAR(20)`, `SET @a = ...`, `SET @a += 1`, `SELECT @a = column FROM ...`.
  The names ignore case.
- Table variables: `DECLARE @t TABLE (columns)`. Use the variable where a table name goes.
- Control: `BEGIN ... END`, `IF ... ELSE`, `WHILE`, `BREAK`, `CONTINUE`, `RETURN`, `GOTO label`, `WAITFOR DELAY`.
- Cursors: `DECLARE c CURSOR ... FOR SELECT ...`, `OPEN`, `FETCH NEXT | PRIOR | FIRST | LAST | ABSOLUTE n |
  RELATIVE n FROM c [INTO @a, @b]`, `CLOSE`, `DEALLOCATE`, `@@FETCH_STATUS`. With no `INTO`, the row is a result set.
- Errors: `BEGIN TRY ... END TRY BEGIN CATCH ... END CATCH`, `THROW number, message, state`, `THROW`,
  `RAISERROR(message, severity, state, arguments)`. With no `TRY` block, `RAISERROR` lets the batch go on, and the
  caller gets the first such error when the batch ends.
- Messages: `PRINT`, and `RAISERROR` below severity 11. `Database::setMessageHook` sets the function that gets them.
- Transactions: `BEGIN TRANSACTION`, `COMMIT`, `ROLLBACK`, `SAVE TRANSACTION name`, `ROLLBACK TRANSACTION name`.
  A second `BEGIN TRANSACTION` counts, and the transaction ends at the last `COMMIT`.
- Dynamic SQL: `EXEC (text)` and `EXEC sp_executesql text, declarations, arguments`, with `OUTPUT` arguments.
- Session options (`SET NOCOUNT ON`, `SET XACT_ABORT ON`, ...) and `USE`: read, with no effect.
- In the `sql` tool of a `mssql` build, a line with `GO` runs the batch, as in `sqlcmd`. `sql::dialect()` gives
  the dialect of the build.
- `GO` alone on a line ends a part of a script. `CREATE PROCEDURE` and `CREATE FUNCTION` take the text to the next
  `GO` line or to the end.

A name with `@` that the batch does not declare is a parameter that the caller binds. Thus one text can use bound
parameters and variables together.

`Database::exec` gives the last result set of a batch. When no statement gave a result set, it gives the result of
the last statement. `Database::execAll` gives all result sets in order, also those of the procedures that the batch
calls. For a batch with no result set, it gives the one result of `exec`. The `sql` tool shows all result sets. A row function (`Statement::each`) gets the rows of each result set.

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
CREATE FUNCTION dbo.OrdersOf (@Customer VARCHAR(20)) RETURNS TABLE AS
RETURN (SELECT Id, dbo.Total(Price, Qty) AS Total FROM Orders WHERE Customer = @Customer)
GO
SELECT c.Name, o.Total FROM Customers c CROSS APPLY dbo.OrdersOf(c.Name) o WHERE o.Total >= 10
```

- Scalar functions, inline table-valued functions (`RETURNS TABLE AS RETURN (SELECT ...)`) and table-valued
  functions with a body (`RETURNS @t TABLE (columns) AS BEGIN ... RETURN END`).
- `CREATE FUNCTION`, `CREATE OR ALTER`, `ALTER`, `DROP FUNCTION [IF EXISTS]`.
- The body can have variables, control flow, cursors and queries. It can call functions and itself.
- A function reads the data that the statement that calls it sees. It cannot change the database or control a
  transaction.
- A table variable of a function, and the table that a function returns, are in memory. They take `INSERT` and
  `SELECT`, not `UPDATE` or `DELETE`, and they have 64 columns at most.
- Call a scalar function as `dbo.name(...)` or `name(...)`. Use a table-valued function in `FROM` or after `APPLY`.

## Triggers

```sql
CREATE TRIGGER trAccounts ON dbo.Accounts AFTER INSERT, UPDATE, DELETE AS
BEGIN
    SET NOCOUNT ON
    INSERT INTO Audit (Id, Was, Now) SELECT COALESCE(i.Id, d.Id), d.Balance, i.Balance
        FROM inserted i FULL JOIN deleted d ON d.Id = i.Id
    IF UPDATE(Balance) AND EXISTS (SELECT 1 FROM inserted WHERE Balance < 0)
    BEGIN
        RAISERROR('The balance cannot be negative.', 16, 1)
        ROLLBACK TRANSACTION
    END
END
```

- `CREATE TRIGGER name ON table AFTER | FOR events AS batch`, `CREATE OR ALTER`, `ALTER TRIGGER`, `DROP TRIGGER`.
- The trigger runs one time after the statement, with all rows of the statement in `inserted` and `deleted`.
- `UPDATE(column)` tells if the statement set the column.
- An error in the trigger undoes the statement and the work of the trigger.
- `ROLLBACK` in the trigger ends the transaction and the batch with error 3609.
- A trigger can change other tables, and their triggers run. A trigger does not start again while it runs.
- `sys.triggers` and `sys.objects` list the triggers.
- The SQLite form (`CREATE TRIGGER name AFTER INSERT ON table BEGIN ... END`, for each row) stays.

## Differences from SQL Server

| Subject | libsql |
|---|---|
| String comparison | A text ignores the case of the ASCII letters (`'a' = 'A'`) and the spaces at its end (`'a' = 'a '`), as SQL Server's default collation does. It does not ignore the case of other letters, or accents. `COLLATE BINARY` on a column or an expression compares bytes. The collation names of SQL Server are not known. |
| Trailing spaces | `COLLATE BINARY` and `LIKE` do not ignore the spaces at the end of a text. |
| `REPLACE`, `LIKE` | `LIKE` ignores the case of ASCII letters. `REPLACE` does not. |
| Types | A column keeps a value of another type when it cannot convert it without loss (the type affinity of SQLite). `DECIMAL` is a floating-point number, not an exact decimal. A column does not cut a text to its length. |
| `IDENTITY` | The column must be the primary key. It becomes a 64-bit integer key; seed and increment are 1. |
| Division by zero | Error 8134, as in SQL Server. The session options that change this have no effect. |
| Date texts | A date is a text. The date functions and `CAST` read ISO text, `20240704` and `07/04/2024`. A comparison of a date column with `'20240704'` compares texts: convert the text first. |
| `0x1F` | An integer, not a binary value. Write a blob as `X'1F'`. |
| Batch without `BEGIN TRANSACTION` | The whole batch is one transaction: an error that no `CATCH` takes undoes all of it. |
| A failed statement in a transaction | Undoes only that statement, as SQL Server does with `XACT_ABORT OFF`. |
| Table variables | In a batch or a procedure, a table variable is a temporary table: `ROLLBACK` undoes its changes, and a procedure that calls itself cannot declare one. In a function, see the section on functions. |
| Cursors | Static: the cursor reads all rows at `OPEN`. A cursor belongs to its batch or routine. `WHERE CURRENT OF` is not read. |
| `MERGE` | Runs as separate statements: the `BY SOURCE` clauses, then the `MATCHED` clauses, then the `INSERT`. Two rows of the source that match one row of the target give no error. `OUTPUT` and `$action` are not read. `@@ROWCOUNT` is the count of the last of these statements. |
| `UPDATE`/`DELETE ... FROM` | An outer join to the target is not read. |
| `APPLY` | Takes a function, not a subquery. |
| Unknown function | The error shows when the statement runs, not when it is prepared. |
| Triggers | A trigger does not run for a statement that changes no row. `INSTEAD OF` triggers, and a second start of a trigger through another trigger, are not read. The result sets of a trigger do not go to the caller. `inserted` and `deleted` are tables of the trigger: a procedure that the trigger calls does not see them. `COMMIT` of the transaction in a trigger is an error. |
| `WAITFOR` | `DELAY` only. |
| `OPENJSON` | A path is not strict: `strict` is read as `lax`. |
| Schemas | `dbo` only. |
| Error numbers | 2627 (key), 515 (NOT NULL), 547 (CHECK, foreign key), 208 (table), 207 (column), 102 (syntax), 8134 (division by zero); 50000 for the others. |

## What is left

In the order of the plan:

1. `UPDATE` and `DELETE` of a table variable in a function.
2. `OUTPUT` in `MERGE`, an outer join to the target of `UPDATE ... FROM`, `APPLY` with a subquery.
3. Comparison without case for letters outside ASCII.
4. `PIVOT`, `TOP ... PERCENT`, `WITH TIES`, `FOR XML`, `FOR JSON`, sequences (`NEXT VALUE FOR`).
5. `INSTEAD OF` triggers, cursor variables, `sp_help` and the other system procedures.
6. Exact `DECIMAL` arithmetic, and `DATETIMEOFFSET` with its zone.
7. The TDS protocol, for the client programs of SQL Server.
8. The `sql` tool: its demo database is a file of the SQLite dialect.

## How it works

- **Parser.** One parser reads the two dialects. A constant of the build selects the Transact-SQL forms, so the
  SQLite build has no cost from them. Most Transact-SQL forms become the tree that the SQLite form makes: `TOP` is
  a limit, `ISNULL` is `ifnull`, `OUTPUT` is `RETURNING`, `CONVERT` is a cast, `MERGE` is two to four statements.
- **Batch.** The parser turns the control statements into a flat list of steps with jumps. A step that needs a value
  is a hidden `SELECT` of that value. A variable is a parameter slot of the batch, so each statement reads variables
  as it reads bound parameters, and the planner and the executor did not change.
- **Routines.** The catalog keeps the `CREATE` text under the key `'R' + name`. A procedure or a function is a batch
  of its own with slots of its own. A scalar function of the database becomes a function of the connection at its
  first use; a table-valued function becomes a table function, as `json_each` is. The body runs in the transaction
  of the statement that calls it.
- **Triggers.** The catalog keeps a Transact-SQL trigger as it keeps a SQLite trigger, with a mark. For a table with
  such a trigger, the writer keeps each row that it changes. When the statement ends, the runner puts the rows into
  the temporary tables `inserted#name` and `deleted#name` and runs the body as a batch, in the nested level of the
  statement.
- **Table variables.** In a function, the frame of the call keeps the rows, and `FROM @t` reads them through the
  table function `tsql_rows`. In a batch or a procedure, a table variable is a temporary table. Its name has the hash of the batch text, so two
  routines that declare the same name get two tables. The table stays for the connection and is emptied at each
  declaration, so a call of a routine changes no schema after the first.

Measured on one fast core, release build, 2026-12-05:

| Operation | Time |
|---|---|
| One step of a loop (`SET @i += 1`, a `WHILE` test) | 125 ns |
| One `INSERT` in a `WHILE` loop of a procedure, with its two steps | 540 ns |
| One call of a scalar function with one statement, from a query | 260 ns |
| One call of an inline table-valued function, from `CROSS APPLY` | 290 ns |
| One row of a cursor loop (`FETCH`, a `SET`, the `WHILE` test) | 330 ns |
| One `INSERT` into a table variable in a loop | 700 ns |

## Adding a dialect

The dialect is a value of the build, and the code asks for its properties. To add a dialect such as PostgreSQL:

1. Add the name to `SQL_DIALECTS` in `CMakeLists.txt`. The build then defines `SQL_DIALECT_<NAME>`.
2. Give the dialect its value in `enum class Dialect` (`src/internal/dialect.hpp`). `Postgresql` has one. Do not
   change a value: the database file keeps it.
3. Set the properties of the dialect in the same file: `kScripts` (batches with control flow, and stored routines),
   `kTextIgnoresCase`, `kDivideByZeroFails`, `kPlusJoinsText`, `kStoredFunctions`. Add a property when the new
   dialect differs in a new way; do not test for the dialect in the engine.
4. Give the parser the statement loop of the dialect in `Parser::all` (`src/internal/parser.cpp`), and put its
   forms in a file of its own, as `parser_tsql.inc` is. Turn each form into the tree that exists for it.
5. Put the functions of the dialect in a file of their own, as `func_tsql.cpp` is, and register them in
   `FunctionRegistry::builtins`.
6. Use the script runner (`src/tsql_script.inc`) for a procedural language. It runs a flat list of steps
   (`ScriptStep` in `src/internal/ast.hpp`), so a parser for PL/pgSQL needs only to make those steps. The state of
   a batch is in `ConnectionState::Tsql`.
7. Add a test file for the dialect to `tests/CMakeLists.txt`, as `test_tsql.cpp` is.

What a new dialect does not touch: the storage, the catalog format, the planner, the executor and the C++
interface.

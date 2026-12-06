// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Transact-SQL dialect (SQL_DIALECT=mssql): queries, batches with variables and control flow, stored
// procedures and functions.

#include <string>
#include <vector>

#include "sql_test.hpp"

using namespace sql;
using tst::flatten;
using tst::only;

TEST(queriesReadTheTransactSqlForms)
{
    tst::Scratch scratch("tsql-query");
    Database db = scratch.open();
    db.exec("CREATE TABLE dbo.People (Id INT IDENTITY(1,1) PRIMARY KEY, [Name] NVARCHAR(50) NOT NULL, Age INT NULL, "
            "Joined DATETIME DEFAULT GETDATE())");
    db.exec("INSERT INTO People (Name, Age) VALUES (N'Ann', 31), ('Bob', 25), ('Cid', 40), ('Dee', NULL)");
    CHECK_EQ(flatten(db.exec("SELECT TOP 2 Name FROM dbo.People ORDER BY Age DESC")), "Cid;Ann");
    CHECK_EQ(flatten(db.exec("SELECT TOP (1) [Name] FROM People WITH (NOLOCK) WHERE Age !> 25")), "Bob");
    CHECK_EQ(flatten(db.exec("SELECT Name FROM People ORDER BY Id OFFSET 1 ROWS FETCH NEXT 2 ROWS ONLY")), "Bob;Cid");
    CHECK_EQ(flatten(db.exec("SELECT Name + ' is ' + CAST(Age AS VARCHAR(10)) FROM People WHERE Id = 1")), "Ann is 31");
    CHECK_EQ(flatten(db.exec("SELECT ISNULL(Age, -1), LEN(Name), LEFT(Name, 2), RIGHT(Name, 1) FROM People WHERE Id = 4")),
             "-1|3|De|e");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM People WHERE Joined IS NOT NULL")), "4");
    CHECK_EQ(only(db.exec("SELECT CONVERT(INT, '42') + 1")), "43");
    CHECK_EQ(only(db.exec("SELECT CAST(3.14159 AS DECIMAL(10, 2))")), "3.14");
    CHECK_EQ(only(db.exec("SELECT CAST('abcdef' AS VARCHAR(3))")), "abc");
    CHECK_EQ(only(db.exec("SELECT CHARINDEX('lo', 'hello world')")), "4");
    CHECK_EQ(only(db.exec("SELECT REPLICATE('ab', 3) + SPACE(1) + STUFF('abcdef', 2, 3, 'X') + REVERSE('abc')")),
             "ababab aXefcba");
    CHECK_EQ(only(db.exec("SELECT IIF(1 = 1, 'y', 'n') + CHOOSE(2, 'a', 'b', 'c')")), "yb");
    CHECK_EQ(only(db.exec("SELECT STRING_AGG(Name, ',') WITHIN GROUP (ORDER BY Name DESC) FROM People")), "Dee,Cid,Bob,Ann");
    CHECK_EQ(only(db.exec("SELECT LEN(NEWID())")), "36");
    // The identity column gives the keys.
    db.exec("INSERT People (Name) VALUES ('Eve')");
    CHECK_EQ(only(db.exec("SELECT SCOPE_IDENTITY()")), "5");
    CHECK_EQ(flatten(db.exec("INSERT INTO People (Name) OUTPUT inserted.Id, inserted.Name VALUES ('Fay')")), "6|Fay");
    CHECK_EQ(flatten(db.exec("DELETE FROM People OUTPUT deleted.Name WHERE Id = 6")), "Fay");
    db.exec("UPDATE People SET Age += 1 WHERE Name = 'Bob'");
    CHECK_EQ(only(db.exec("SELECT Age FROM People WHERE Name = 'Bob'")), "26");
    db.exec("SELECT Name, Age INTO #old FROM People WHERE Age > 30");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM #old")), "2");
    db.exec("TRUNCATE TABLE #old");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM #old")), "0");
    db.exec("DROP TABLE #old");
}

TEST(dateFunctions)
{
    tst::Scratch scratch("tsql-date");
    Database db = scratch.open();
    CHECK_EQ(only(db.exec("SELECT DATEADD(day, 5, '2024-02-27')")), "2024-03-03");
    CHECK_EQ(only(db.exec("SELECT DATEADD(month, 1, '2024-01-31')")), "2024-02-29");
    CHECK_EQ(only(db.exec("SELECT DATEADD(hour, 2, '2024-01-31 23:30:00')")), "2024-02-01 01:30:00.000");
    CHECK_EQ(only(db.exec("SELECT DATEDIFF(day, '2024-01-01', '2024-03-01')")), "60");
    CHECK_EQ(only(db.exec("SELECT DATEDIFF(year, '2023-12-31', '2024-01-01')")), "1");
    CHECK_EQ(only(db.exec("SELECT DATEDIFF(mm, '2024-01-31', '2024-03-01')")), "2");
    CHECK_EQ(flatten(db.exec("SELECT YEAR('2024-07-04'), MONTH('2024-07-04'), DAY('2024-07-04'), DATEPART(quarter, '2024-07-04'), "
                             "DATEPART(dw, '2024-07-04'), DATENAME(month, '2024-07-04'), DATENAME(weekday, '2024-07-04')")),
             "2024|7|4|3|5|July|Thursday");
    CHECK_EQ(only(db.exec("SELECT EOMONTH('2024-02-10')")), "2024-02-29");
    CHECK_EQ(only(db.exec("SELECT CAST('2024-07-04 10:20:30' AS DATE)")), "2024-07-04");
    CHECK_EQ(only(db.exec("SELECT LEN(GETDATE())")), "23");
}

TEST(variablesAndControlFlow)
{
    tst::Scratch scratch("tsql-flow");
    Database db = scratch.open();
    CHECK_EQ(only(db.exec("DECLARE @i INT = 0, @sum INT = 0\n"
                          "WHILE @i < 10\n"
                          "BEGIN\n"
                          "    SET @i += 1\n"
                          "    IF @i % 2 = 0 CONTINUE\n"
                          "    IF @i > 7 BREAK\n"
                          "    SET @sum = @sum + @i\n"
                          "END\n"
                          "SELECT @sum")),
             "16");
    CHECK_EQ(only(db.exec("DECLARE @s VARCHAR(5) = 'abcdefgh'; SELECT @s")), "abcde");
    CHECK_EQ(only(db.exec("DECLARE @a INT; IF @a IS NULL SELECT 'null' ELSE SELECT 'set'")), "null");
    CHECK_EQ(only(db.exec("DECLARE @Name NVARCHAR(20) = N'x'; SET @name = @NAME + 'y'; SELECT @Name")), "xy");
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    db.exec("INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)");
    CHECK_EQ(flatten(db.exec("DECLARE @n INT, @top INT; SELECT @n = COUNT(*), @top = MAX(v) FROM t; SELECT @n, @top")), "3|30");
    CHECK_EQ(only(db.exec("DECLARE @v INT = 5; SELECT @v = v FROM t WHERE id = 99; SELECT @v")), "5");
    CHECK_EQ(only(db.exec("UPDATE t SET v = v + 1 WHERE id < 3; SELECT @@ROWCOUNT")), "2");
    CHECK_EQ(only(db.exec("IF EXISTS (SELECT 1 FROM t WHERE v = 11) SELECT 'yes' ELSE SELECT 'no'")), "yes");
    CHECK_EQ(only(db.exec("IF OBJECT_ID('dbo.t') IS NOT NULL AND OBJECT_ID('nothing') IS NULL SELECT 1 ELSE SELECT 0")), "1");
    // A bound parameter and a variable in one batch.
    CHECK_EQ(only(db.exec("DECLARE @twice INT = @x * 2; SELECT @twice + @x", NamedParams{{"@x", Value(4)}})), "12");
    CHECK_EQ(only(db.exec("SET NOCOUNT ON; DECLARE @r INT; EXEC sp_executesql N'SELECT @o = @a * 3', N'@a INT, @o INT OUTPUT', "
                          "@a = 7, @o = @r OUTPUT; SELECT @r")),
             "21");
    CHECK_EQ(only(db.exec("DECLARE @q NVARCHAR(100) = 'SELECT COUNT(*) FROM t'; EXEC (@q)")), "3");
    std::vector<std::string> messages;
    db.setMessageHook([&](std::string_view m) { messages.emplace_back(m); });
    db.exec("PRINT 'a' + 'b'; RAISERROR('note %d of %s', 10, 1, 3, 'x')");
    CHECK_EQ(messages.size(), std::size_t(2));
    CHECK_EQ(messages[0], std::string("ab"));
    CHECK_EQ(messages[1], std::string("note 3 of x"));
}

TEST(tryCatchAndTransactions)
{
    tst::Scratch scratch("tsql-try");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v INT NOT NULL)");
    CHECK_EQ(flatten(db.exec("BEGIN TRY\n"
                             "    INSERT INTO t VALUES (1, 1)\n"
                             "    INSERT INTO t VALUES (1, 2)\n"
                             "    SELECT 'not here'\n"
                             "END TRY\n"
                             "BEGIN CATCH\n"
                             "    SELECT ERROR_NUMBER(), @@ERROR\n"
                             "END CATCH")),
             "2627|2627");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "1");
    CHECK_EQ(flatten(db.exec("BEGIN TRY THROW 51000, 'my error', 3; END TRY "
                             "BEGIN CATCH SELECT ERROR_NUMBER(), ERROR_MESSAGE(), ERROR_STATE(), ERROR_SEVERITY() END CATCH")),
             "51000|my error|3|16");
    CHECK_EQ(only(db.exec("SELECT ERROR_MESSAGE()")), "");
    CHECK_THROWS(db.exec("RAISERROR('bad %s', 16, 1, 'thing')"), ErrorCode::Runtime);
    // A THROW with no arguments gives the error to the caller again.
    try {
        db.exec("BEGIN TRY INSERT INTO t VALUES (2, NULL) END TRY BEGIN CATCH THROW; END CATCH");
        CHECK(false);
    } catch (const Error& e) {
        CHECK(std::string(e.what()).find("NOT NULL") != std::string::npos);
    }
    // A transaction that rolls back, and one that commits.
    db.exec("BEGIN TRANSACTION; INSERT INTO t VALUES (5, 5); SELECT @@TRANCOUNT; ROLLBACK TRANSACTION");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "1");
    db.exec("BEGIN TRAN\nINSERT INTO t VALUES (5, 5)\nSAVE TRAN s1\nINSERT INTO t VALUES (6, 6)\nROLLBACK TRAN s1\nCOMMIT TRAN");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t ORDER BY id")), "1;5");
    CHECK_EQ(only(db.exec("SELECT @@TRANCOUNT")), "0");
    // The usual pattern: the CATCH block rolls back.
    db.exec("BEGIN TRY\n"
            "    BEGIN TRAN\n"
            "    INSERT INTO t VALUES (7, 7)\n"
            "    INSERT INTO t VALUES (7, 8)\n"
            "    COMMIT\n"
            "END TRY\n"
            "BEGIN CATCH\n"
            "    IF @@TRANCOUNT > 0 ROLLBACK\n"
            "END CATCH");
    CHECK_EQ(flatten(db.exec("SELECT id FROM t ORDER BY id")), "1;5");
    CHECK(!db.inTransaction());
    // A transaction that stays open between two calls.
    db.exec("BEGIN TRAN; INSERT INTO t VALUES (9, 9)");
    CHECK(db.inTransaction());
    db.exec("COMMIT");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "3");
}

TEST(storedProcedures)
{
    tst::Scratch scratch("tsql-proc");
    {
        Database db = scratch.open();
        db.exec("CREATE TABLE Accounts (Id INT IDENTITY PRIMARY KEY, Owner NVARCHAR(40), Balance DECIMAL(18, 2))");
        db.exec("CREATE PROCEDURE dbo.AddAccount @Owner NVARCHAR(40), @Balance DECIMAL(18, 2) = 0, @Id INT OUTPUT\n"
                "AS\n"
                "BEGIN\n"
                "    SET NOCOUNT ON;\n"
                "    INSERT INTO Accounts (Owner, Balance) VALUES (@Owner, @Balance);\n"
                "    SET @Id = SCOPE_IDENTITY();\n"
                "    RETURN 7\n"
                "END");
        CHECK_EQ(flatten(db.exec("DECLARE @new INT, @rc INT\n"
                                 "EXEC @rc = dbo.AddAccount 'Ann', 100.5, @new OUTPUT\n"
                                 "EXEC AddAccount @Owner = 'Bob', @Id = @new OUTPUT\n"
                                 "SELECT @rc, @new")),
                 "7|2");
        db.exec("CREATE PROC Transfer @From INT, @To INT, @Amount DECIMAL(18, 2) AS\n"
                "BEGIN TRY\n"
                "    BEGIN TRAN\n"
                "    UPDATE Accounts SET Balance = Balance - @Amount WHERE Id = @From\n"
                "    IF (SELECT Balance FROM Accounts WHERE Id = @From) < 0\n"
                "        THROW 50001, 'not enough money', 1\n"
                "    UPDATE Accounts SET Balance = Balance + @Amount WHERE Id = @To\n"
                "    COMMIT\n"
                "END TRY\n"
                "BEGIN CATCH\n"
                "    IF @@TRANCOUNT > 0 ROLLBACK;\n"
                "    THROW\n"
                "END CATCH");
        db.exec("EXEC Transfer 1, 2, 40");
        CHECK_EQ(flatten(db.exec("SELECT Balance FROM Accounts ORDER BY Id")), "60.5;40");
        try {
            db.exec("EXEC Transfer 1, 2, 500");
            CHECK(false);
        } catch (const Error& e) {
            CHECK_EQ(std::string(e.what()), std::string("not enough money"));
        }
        CHECK_EQ(flatten(db.exec("SELECT Balance FROM Accounts ORDER BY Id")), "60.5;40");
        // The result set of a procedure is the result of the batch.
        db.exec("CREATE PROCEDURE Rich @Min DECIMAL(18, 2) AS SELECT Owner FROM Accounts WHERE Balance >= @Min ORDER BY Owner");
        CHECK_EQ(flatten(db.exec("EXEC Rich 50")), "Ann");
        CHECK_EQ(flatten(db.exec("EXEC Rich @Min = 1")), "Ann;Bob");
        // A procedure that calls itself.
        db.exec("CREATE PROCEDURE Fact @n INT, @r BIGINT OUTPUT AS\n"
                "IF @n <= 1 SET @r = 1\n"
                "ELSE BEGIN\n"
                "    DECLARE @sub BIGINT, @m INT = @n - 1\n"
                "    EXEC Fact @m, @sub OUTPUT\n"
                "    SET @r = @n * @sub\n"
                "END");
        CHECK_EQ(only(db.exec("DECLARE @f BIGINT; EXEC Fact 10, @f OUTPUT; SELECT @f")), "3628800");
        db.exec("ALTER PROCEDURE Rich AS SELECT COUNT(*) FROM Accounts");
        CHECK_EQ(only(db.exec("EXEC Rich")), "2");
        db.exec("CREATE OR ALTER PROCEDURE Rich AS SELECT 'again'");
        CHECK_EQ(only(db.exec("EXECUTE Rich")), "again");
        CHECK_THROWS(db.exec("CREATE PROCEDURE Rich AS SELECT 1"), ErrorCode::InvalidArgument);
        CHECK_THROWS(db.exec("EXEC Missing"), ErrorCode::Runtime);
        CHECK_THROWS(db.exec("EXEC Rich 1"), ErrorCode::Runtime);
        CHECK_THROWS(db.exec("CREATE PROCEDURE Bad AS SELEC 1"), ErrorCode::SyntaxError);
        db.exec("DROP PROCEDURE IF EXISTS Fact");
        CHECK_THROWS(db.exec("DROP PROC Fact"), ErrorCode::InvalidArgument);
    }
    // The procedures stay in the database file.
    Database db = scratch.open();
    CHECK_EQ(only(db.exec("EXEC Rich")), "again");
    db.exec("EXEC Transfer 1, 2, 0.5");
    CHECK_EQ(flatten(db.exec("SELECT Balance FROM Accounts ORDER BY Id")), "60;40.5");
}

TEST(scalarFunctions)
{
    tst::Scratch scratch("tsql-func");
    {
        Database db = scratch.open();
        db.exec("CREATE TABLE Items (Id INT PRIMARY KEY, Price DECIMAL(10, 2), Qty INT)");
        db.exec("INSERT INTO Items VALUES (1, 2.5, 4), (2, 10, 1), (3, 1, 0)");
        db.exec("CREATE FUNCTION dbo.Total (@Price DECIMAL(10, 2), @Qty INT) RETURNS DECIMAL(10, 2) AS\n"
                "BEGIN\n"
                "    RETURN @Price * @Qty\n"
                "END");
        CHECK_EQ(flatten(db.exec("SELECT Id, dbo.Total(Price, Qty) FROM Items ORDER BY Id")), "1|10;2|10;3|0");
        CHECK_EQ(flatten(db.exec("SELECT Id FROM Items WHERE dbo.Total(Price, Qty) >= 10 ORDER BY Id")), "1;2");
        // A function that reads a table and has control flow.
        db.exec("CREATE FUNCTION Grade (@Id INT) RETURNS VARCHAR(10)\n"
                "BEGIN\n"
                "    DECLARE @t DECIMAL(10, 2)\n"
                "    SELECT @t = dbo.Total(Price, Qty) FROM Items WHERE Id = @Id\n"
                "    IF @t IS NULL RETURN 'none'\n"
                "    IF @t >= 10 RETURN 'high'\n"
                "    RETURN 'low'\n"
                "END");
        CHECK_EQ(flatten(db.exec("SELECT dbo.Grade(Id) FROM Items ORDER BY Id")), "high;high;low");
        CHECK_EQ(only(db.exec("SELECT dbo.Grade(99)")), "none");
        CHECK_EQ(only(db.exec("DECLARE @g VARCHAR(10); SET @g = dbo.Grade(3); SELECT @g")), "low");
        // A function that calls itself.
        db.exec("CREATE FUNCTION Fib (@n INT) RETURNS INT AS BEGIN IF @n < 2 RETURN @n; RETURN dbo.Fib(@n - 1) + dbo.Fib(@n - 2) END");
        CHECK_EQ(only(db.exec("SELECT dbo.Fib(15)")), "610");
        // A function cannot write.
        db.exec("CREATE FUNCTION Writes () RETURNS INT AS BEGIN DELETE FROM Items; RETURN 1 END");
        CHECK_THROWS(db.exec("SELECT dbo.Writes()"), ErrorCode::Runtime);
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Items")), "3");
        // An update that calls a function for each row.
        db.exec("UPDATE Items SET Qty = Qty + dbo.Fib(Id)");
        CHECK_EQ(flatten(db.exec("SELECT Qty FROM Items ORDER BY Id")), "5;2;2");
        db.exec("ALTER FUNCTION Grade (@Id INT) RETURNS VARCHAR(10) AS BEGIN RETURN 'x' END");
        CHECK_EQ(only(db.exec("SELECT dbo.Grade(1)")), "x");
        db.exec("DROP FUNCTION Writes");
        CHECK_THROWS(db.exec("SELECT dbo.Writes()"), ErrorCode::Unsupported);
    }
    Database db = scratch.open();
    CHECK_EQ(only(db.exec("SELECT dbo.Fib(10) + LEN(dbo.Grade(1))")), "56");
}

TEST(scriptsWithGo)
{
    tst::Scratch scratch("tsql-go");
    Database db = scratch.open();
    db.exec("CREATE TABLE Log (Line NVARCHAR(100))\n"
            "GO\n"
            "CREATE PROCEDURE Note @Line NVARCHAR(100) AS\n"
            "    INSERT INTO Log VALUES (@Line)\n"
            "GO\n"
            "CREATE FUNCTION Twice (@x INT) RETURNS INT AS BEGIN RETURN @x * 2 END\n"
            "GO\n"
            "EXEC Note 'one'\n"
            "EXEC Note 'two'\n"
            "GO\n");
    CHECK_EQ(flatten(db.exec("SELECT Line, dbo.Twice(21) FROM Log ORDER BY Line")), "one|42;two|42");
}

TEST(preparedStatementsAndTransactions)
{
    tst::Scratch scratch("tsql-prep");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    db.exec("CREATE PROCEDURE Put @id INT, @v INT AS INSERT INTO t VALUES (@id, @v)");
    Statement put = db.prepare("EXEC Put @id, @v");
    for (int i = 1; i <= 5; ++i)
        put.bind("@id", Value(i)).bind("@v", Value(i * i)).exec();
    CHECK_EQ(only(db.exec("SELECT SUM(v) FROM t")), "55");
    {
        Transaction txn = db.begin();
        txn.exec("EXEC Put 6, 36");
        txn.exec("DECLARE @n INT = (SELECT COUNT(*) FROM t); IF @n = 6 EXEC Put 7, 49");
        txn.rollback();
    }
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "5");
    Transaction txn = db.begin();
    txn.exec("EXEC Put 6, 36");
    txn.commit();
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "6");
}

TEST(textIgnoresCaseAndDivisionByZeroFails)
{
    tst::Scratch scratch("tsql-case");
    Database db = scratch.open();
    db.exec("CREATE TABLE Users (Login VARCHAR(20) PRIMARY KEY, City NVARCHAR(20), Code VARCHAR(5) COLLATE BINARY)");
    db.exec("CREATE INDEX UsersCity ON Users (City)");
    db.exec("INSERT INTO Users VALUES ('Ann', 'Oslo', 'x'), ('bob', 'OSLO', 'X'), ('Cid', 'Rome', 'y')");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Users WHERE City = 'oslo'")), "2");
    CHECK_EQ(only(db.exec("SELECT Login FROM Users WHERE Login = 'ANN'")), "Ann");
    CHECK_EQ(flatten(db.exec("SELECT Login FROM Users ORDER BY Login")), "Ann;bob;Cid");
    CHECK_EQ(flatten(db.exec("SELECT City, COUNT(*) FROM Users GROUP BY City ORDER BY City")), "Oslo|2;Rome|1");
    CHECK_EQ(only(db.exec("SELECT COUNT(DISTINCT City) FROM Users")), "2");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Users WHERE Code = 'x'")), "1");
    CHECK_EQ(flatten(db.exec("SELECT 'a' = 'A', 'a' < 'B', 'a' = 'A' COLLATE BINARY")), "1|1|0");
    CHECK_EQ(only(db.exec("DECLARE @a VARCHAR(5) = 'yes'; IF @a = 'YES' SELECT 1 ELSE SELECT 0")), "1");
    CHECK_EQ(only(db.exec("SELECT CHARINDEX('LO', 'hello')")), "4");
    CHECK_THROWS(db.exec("INSERT INTO Users VALUES ('ANN', 'x', 'x')"), ErrorCode::ConstraintViolation);
    CHECK_THROWS(db.exec("SELECT 1 / 0"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("SELECT 5 % 0"), ErrorCode::Runtime);
    CHECK_EQ(only(db.exec("BEGIN TRY SELECT 1.5 / 0 END TRY BEGIN CATCH SELECT ERROR_NUMBER() END CATCH")), "8134");
}

TEST(cursors)
{
    tst::Scratch scratch("tsql-cursor");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(10))");
    db.exec("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    CHECK_EQ(only(db.exec("DECLARE @id INT, @v VARCHAR(10), @s VARCHAR(100) = ''\n"
                          "DECLARE c CURSOR LOCAL FAST_FORWARD FOR SELECT id, v FROM t ORDER BY id DESC\n"
                          "OPEN c\n"
                          "FETCH NEXT FROM c INTO @id, @v\n"
                          "WHILE @@FETCH_STATUS = 0\n"
                          "BEGIN\n"
                          "    SET @s = @s + CAST(@id AS VARCHAR(5)) + @v\n"
                          "    FETCH NEXT FROM c INTO @id, @v\n"
                          "END\n"
                          "CLOSE c\n"
                          "DEALLOCATE c\n"
                          "SELECT @s")),
             "3c2b1a");
    // The cursor keeps the rows that the table had at OPEN; a scroll cursor moves both ways.
    CHECK_EQ(flatten(db.exec("DECLARE @a INT, @b INT, @c INT, @d INT, @min INT = 1\n"
                             "DECLARE c SCROLL CURSOR FOR SELECT id FROM t WHERE id > @min ORDER BY id\n"
                             "OPEN c\n"
                             "DELETE FROM t WHERE id = 3\n"
                             "FETCH LAST FROM c INTO @a\n"
                             "FETCH PRIOR FROM c INTO @b\n"
                             "FETCH ABSOLUTE 2 FROM c INTO @c\n"
                             "FETCH NEXT FROM c INTO @d\n"
                             "SELECT @a, @b, @c, @d, @@FETCH_STATUS")),
             "3|2|3|NULL|-1");
    CHECK_THROWS(db.exec("DECLARE @a INT; DECLARE c CURSOR FOR SELECT id FROM t; FETCH NEXT FROM c INTO @a"), ErrorCode::Runtime);
    CHECK_THROWS(db.exec("OPEN nothing"), ErrorCode::SyntaxError);
    // A cursor in a procedure.
    db.exec("CREATE PROCEDURE Total @sum INT OUTPUT AS\n"
            "BEGIN\n"
            "    DECLARE @id INT\n"
            "    SET @sum = 0\n"
            "    DECLARE cur CURSOR FOR SELECT id FROM t\n"
            "    OPEN cur\n"
            "    FETCH NEXT FROM cur INTO @id\n"
            "    WHILE @@FETCH_STATUS = 0 BEGIN SET @sum += @id; FETCH NEXT FROM cur INTO @id END\n"
            "    CLOSE cur; DEALLOCATE cur\n"
            "END");
    CHECK_EQ(only(db.exec("DECLARE @s INT; EXEC Total @s OUTPUT; EXEC Total @s OUTPUT; SELECT @s")), "3");
}

TEST(tableVariablesAndTemporaryTables)
{
    tst::Scratch scratch("tsql-tablevar");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(10))");
    db.exec("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    CHECK_EQ(flatten(db.exec("DECLARE @x TABLE (id INT PRIMARY KEY, name NVARCHAR(20))\n"
                             "INSERT INTO @x VALUES (1, 'x'), (2, 'y')\n"
                             "INSERT @x SELECT id + 10, v FROM t\n"
                             "UPDATE @x SET name = name + '!' WHERE id > 10\n"
                             "DELETE FROM @x WHERE id = 2\n"
                             "SELECT x.id, x.name FROM @x x JOIN t ON t.id + 10 = x.id ORDER BY x.id")),
             "11|a!;12|b!;13|c!");
    // Each batch starts with an empty table.
    CHECK_EQ(only(db.exec("DECLARE @x TABLE (id INT PRIMARY KEY, name NVARCHAR(20)); SELECT COUNT(*) FROM @x")), "0");
    // In a loop, the declaration runs one time.
    CHECK_EQ(only(db.exec("DECLARE @i INT = 0\n"
                          "WHILE @i < 3 BEGIN DECLARE @n TABLE (i INT); INSERT INTO @n VALUES (@i); SET @i += 1 END\n"
                          "SELECT COUNT(*) FROM @n")),
             "3");
    CHECK_THROWS(db.exec("SELECT * FROM @missing"), ErrorCode::SyntaxError);
    // Two procedures with a table variable of one name, and a temporary table that goes at the end of the procedure.
    db.exec("CREATE PROCEDURE Inner1 AS BEGIN DECLARE @r TABLE (a VARCHAR(10)); INSERT INTO @r VALUES ('inner'); "
            "CREATE TABLE #w (a INT); INSERT INTO #w VALUES (1); SELECT a FROM @r END");
    db.exec("CREATE PROCEDURE Outer1 AS BEGIN DECLARE @r TABLE (a INT, b INT); INSERT INTO @r VALUES (1, 2); EXEC Inner1; "
            "CREATE TABLE #w (a INT, b INT); SELECT a + b FROM @r END");
    CHECK_EQ(only(db.exec("EXEC Outer1")), "3");
    CHECK_EQ(only(db.exec("EXEC Outer1")), "3");
    CHECK_THROWS(db.exec("SELECT * FROM #w"), ErrorCode::NoSuchTable);
    // A temporary table of a batch stays for the connection.
    db.exec("CREATE TABLE #keep (a INT); INSERT INTO #keep VALUES (5)");
    CHECK_EQ(only(db.exec("SELECT a FROM #keep")), "5");
    // INSERT ... EXEC takes all result sets of the procedure.
    db.exec("CREATE PROCEDURE Two @n INT AS BEGIN SELECT @n, 'one'; SELECT @n * 2, 'two' END");
    CHECK_EQ(flatten(db.exec("DECLARE @r TABLE (a INT, b VARCHAR(5))\n"
                             "INSERT INTO @r EXEC Two 5\n"
                             "INSERT @r (a, b) EXEC Two @n = 6\n"
                             "INSERT INTO @r EXEC ('SELECT 99, ''text''')\n"
                             "SELECT a, b FROM @r ORDER BY a")),
             "5|one;6|one;10|two;12|two;99|text");
    // OUTPUT ... INTO.
    CHECK_EQ(flatten(db.exec("DECLARE @ids TABLE (id INT, what VARCHAR(10))\n"
                             "INSERT INTO t (id, v) OUTPUT inserted.id, 'new' INTO @ids VALUES (7, 'q'), (8, 'r')\n"
                             "DELETE FROM t OUTPUT deleted.id, 'old' INTO @ids (id, what) WHERE id = 1\n"
                             "SELECT id, what FROM @ids ORDER BY id")),
             "1|old;7|new;8|new");
}

TEST(updateAndDeleteWithFrom)
{
    tst::Scratch scratch("tsql-from");
    Database db = scratch.open();
    db.exec("CREATE TABLE a (id INT PRIMARY KEY, x INT, tag VARCHAR(10))");
    db.exec("CREATE TABLE b (id INT PRIMARY KEY, y INT)");
    db.exec("INSERT INTO a VALUES (1, 0, 'p'), (2, 0, 'q'), (3, 0, 'r'), (4, 0, 's')");
    db.exec("INSERT INTO b VALUES (1, 10), (2, 20), (9, 90)");
    CHECK_EQ(only(db.exec("UPDATE t SET t.x = u.y FROM a t INNER JOIN b u ON u.id = t.id WHERE u.y > 5; SELECT @@ROWCOUNT")), "2");
    db.exec("UPDATE a SET x = x + b.y FROM a JOIN b ON b.id = a.id");
    db.exec("UPDATE a SET x = -1 FROM b WHERE b.id = a.id + 5");
    CHECK_EQ(flatten(db.exec("SELECT id, x FROM a ORDER BY id")), "1|20;2|40;3|0;4|-1");
    CHECK_EQ(only(db.exec("DELETE t FROM a t JOIN b ON b.id = t.id WHERE b.y = 20; SELECT @@ROWCOUNT")), "1");
    db.exec("DELETE FROM a FROM a JOIN b ON b.y = 90 WHERE a.id = 4");
    CHECK_EQ(flatten(db.exec("SELECT id FROM a ORDER BY id")), "1;3");
    db.exec("UPDATE TOP (1) a SET tag = 'top'");
    db.exec("DELETE TOP (1) FROM a WHERE tag <> 'top'");
    CHECK_EQ(flatten(db.exec("SELECT id, tag FROM a")), "1|top");
    CHECK_THROWS(db.exec("UPDATE t SET x = 1 FROM a t LEFT JOIN b ON b.id = t.id"), ErrorCode::Unsupported);
}

TEST(formatsAndStyles)
{
    tst::Scratch scratch("tsql-format");
    Database db = scratch.open();
    CHECK_EQ(flatten(db.exec("SELECT FORMAT(1234567.891, 'N2'), FORMAT(5, 'D3'), FORMAT(0.256, 'P1'), FORMAT(1234.5, '#,##0.00'), "
                             "FORMAT(7, '000'), FORMAT(-12.5, 'C'), FORMAT(0.5, '0.###'), FORMAT(255, 'X')")),
             "1,234,567.89|005|25.6%|1,234.50|007|-$12.50|0.5|FF");
    CHECK_EQ(flatten(db.exec("SELECT FORMAT('2024-07-04 15:05:09', 'yyyy-MM-dd HH:mm:ss'), "
                             "FORMAT('2024-07-04 15:05:09', 'dddd, MMMM d, yyyy h:mm tt'), FORMAT('2024-07-04', 'd')")),
             "2024-07-04 15:05:09|Thursday, July 4, 2024 3:05 PM|7/4/2024");
    CHECK_EQ(flatten(db.exec("SELECT CONVERT(VARCHAR(10), '2024-07-04 15:05:09', 103), CONVERT(VARCHAR, '2024-07-04 15:05:09', 112), "
                             "CONVERT(VARCHAR(19), '2024-07-04 15:05:09', 120), CONVERT(CHAR(8), '2024-07-04 15:05:09', 108), "
                             "CONVERT(VARCHAR(30), '2024-07-04 15:05:09', 126)")),
             "04/07/2024|20240704|2024-07-04 15:05:09|15:05:09|2024-07-04T15:05:09.000");
    CHECK_EQ(flatten(db.exec("SELECT CONVERT(DATE, '04/07/2024', 103), CAST('20240704' AS DATE), CAST('7/4/2024 10:00' AS DATETIME), "
                             "YEAR('20240704'), DATEADD(day, 1, '20240704'), ISDATE('20240229'), ISDATE('no')")),
             "2024-07-04|2024-07-04|2024-07-04 10:00:00.000|2024|2024-07-05|1|0");
    CHECK_EQ(flatten(db.exec("SELECT PATINDEX('%[0-9]%', 'abc123'), PATINDEX('%ter%', 'interesting'), PATINDEX('a_c', 'ABC'), "
                             "PATINDEX('%[^a-z]%', 'abc d'), PATINDEX('%z%', 'abc')")),
             "4|3|1|4|0");
    CHECK_EQ(flatten(db.exec("SELECT '[' + STR(123.456, 8, 2) + ']', STR(12345678901, 5), TRANSLATE('2*[3+4]', '[]', '()'), "
                             "LOG(EXP(2)), LOG(8, 2), DATEFROMPARTS(2024, 2, 29), CURRENT_USER, JSON_VALUE('{\"a\":{\"b\":5}}', '$.a.b')")),
             "[  123.46]|*****|2*(3+4)|2|3|2024-02-29|dbo|5");
}

int main()
{
    return tst::runAll("tsql");
}

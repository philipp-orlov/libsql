// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The Transact-SQL dialect (SQL_DIALECT=mssql): queries, batches with variables and control flow, stored
// procedures and functions.

#include <chrono>
#include <exception>
#include <string>
#include <thread>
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
    CHECK_EQ(only(db.exec("SELECT EOMONTH('2024-02-10', 0)")), "2024-02-29");
    CHECK_EQ(only(db.exec("SELECT EOMONTH('2024-02-10', 1)")), "2024-03-31");
    CHECK_EQ(only(db.exec("SELECT EOMONTH('2024-02-10', -1)")), "2024-01-31");
    CHECK_EQ(only(db.exec("SELECT EOMONTH('2024-02-10', -14)")), "2022-12-31");
    CHECK_EQ(flatten(db.exec("SELECT EOMONTH('2024-02-10', NULL)")), "NULL");
    CHECK_EQ(flatten(db.exec("DECLARE @n INT; SELECT EOMONTH('2024-02-10', @n)")), "NULL");
    CHECK_EQ(flatten(db.exec("SELECT EOMONTH(NULL)")), "NULL");
    CHECK_EQ(flatten(db.exec("SELECT EOMONTH(NULL, 1)")), "NULL");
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
    // The spaces at the end do not count, in a comparison and in an index.
    CHECK_EQ(flatten(db.exec("SELECT CASE WHEN 'a' = 'A  ' THEN 1 ELSE 0 END, CASE WHEN ' a' = 'a' THEN 1 ELSE 0 END, "
                             "CASE WHEN 'a' = 'a ' COLLATE BINARY THEN 1 ELSE 0 END")),
             "1|0|0");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Users WHERE City = 'OSLO   ' AND Login IN ('ann ', 'BOB')")), "2");
    CHECK_THROWS(db.exec("INSERT INTO Users VALUES ('ann  ', 'Rome', 'z')"), ErrorCode::ConstraintViolation);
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

TEST(tableValuedFunctions)
{
    tst::Scratch scratch("tsql-tvf");
    {
        Database db = scratch.open();
        db.exec("CREATE TABLE Orders (Id INT PRIMARY KEY, Customer VARCHAR(20), Amount DECIMAL(10, 2))");
        db.exec("INSERT INTO Orders VALUES (1, 'ann', 10), (2, 'ann', 25), (3, 'bob', 7), (4, 'cid', 100)");
        // An inline function: the columns are the columns of its SELECT.
        db.exec("CREATE FUNCTION dbo.OrdersOf (@c VARCHAR(20), @min DECIMAL(10, 2)) RETURNS TABLE AS\n"
                "RETURN (SELECT Id, Amount AS Total FROM Orders WHERE Customer = @c AND Amount >= @min)");
        CHECK_EQ(flatten(db.exec("SELECT * FROM dbo.OrdersOf('ANN', 5) ORDER BY Id")), "1|10;2|25");
        CHECK_EQ(flatten(db.exec("SELECT o.Total, x.Id FROM OrdersOf('ann', 20) AS o JOIN Orders x ON x.Id = o.Id")), "25|2");
        // A function with a body: it fills the table that it returns.
        db.exec("CREATE FUNCTION Split2 (@s VARCHAR(100), @sep CHAR(1)) RETURNS @parts TABLE (pos INT, item VARCHAR(100)) AS\n"
                "BEGIN\n"
                "    DECLARE @i INT = 1, @at INT\n"
                "    WHILE LEN(@s) > 0\n"
                "    BEGIN\n"
                "        SET @at = CHARINDEX(@sep, @s)\n"
                "        IF @at = 0 BEGIN INSERT INTO @parts VALUES (@i, @s); BREAK END\n"
                "        INSERT @parts (item, pos) SELECT LEFT(@s, @at - 1), @i\n"
                "        SET @s = SUBSTRING(@s, @at + 1, 100)\n"
                "        SET @i += 1\n"
                "    END\n"
                "    RETURN\n"
                "END");
        CHECK_EQ(flatten(db.exec("SELECT pos, item FROM dbo.Split2('a,bb,ccc', ',') ORDER BY pos DESC")), "3|ccc;2|bb;1|a");
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Split2('x y z', ' ') s JOIN Split2('z y', ' ') t ON t.item = s.item")), "2");
        // APPLY: the function reads the row on the left.
        CHECK_EQ(flatten(db.exec("SELECT c.Customer, o.Id FROM (SELECT DISTINCT Customer FROM Orders) c "
                                 "CROSS APPLY dbo.OrdersOf(c.Customer, 8) o ORDER BY o.Id")),
                 "ann|1;ann|2;cid|4");
        CHECK_EQ(flatten(db.exec("SELECT c.Customer, o.Id FROM (SELECT DISTINCT Customer FROM Orders) c "
                                 "OUTER APPLY dbo.OrdersOf(c.Customer, 20) o ORDER BY c.Customer")),
                 "ann|2;bob|NULL;cid|4");
        CHECK_EQ(flatten(db.exec("SELECT o.Id, s.value FROM Orders o CROSS APPLY STRING_SPLIT('x,y', ',') s WHERE o.Id = 1")),
                 "1|x;1|y");
        // The function goes on after a change of the schema, and after ALTER.
        db.exec("CREATE TABLE Other (a INT)");
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM OrdersOf('ann', 0)")), "2");
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Split2('1-2-3-4', '-')")), "4");
        db.exec("ALTER FUNCTION OrdersOf (@c VARCHAR(20), @min DECIMAL(10, 2)) RETURNS TABLE AS RETURN SELECT Id FROM Orders "
                "WHERE Customer = @c");
        CHECK_EQ(flatten(db.exec("SELECT * FROM OrdersOf('bob', 0)")), "3");
        CHECK_THROWS(db.exec("SELECT dbo.OrdersOf('a', 1)"), ErrorCode::Runtime);
        CHECK_THROWS(db.exec("SELECT * FROM OrdersOf('a')"), ErrorCode::InvalidArgument);
    }
    Database db = scratch.open();
    CHECK_EQ(flatten(db.exec("SELECT item FROM Split2('p|q', '|') ORDER BY pos")), "p;q");
    db.exec("DROP FUNCTION OrdersOf");
    CHECK_THROWS(db.exec("SELECT * FROM OrdersOf('bob', 0)"), ErrorCode::NoSuchTable);
}

TEST(mergeStatement)
{
    tst::Scratch scratch("tsql-merge");
    Database db = scratch.open();
    db.exec("CREATE TABLE Stock (Sku VARCHAR(10) PRIMARY KEY, Qty INT, Note VARCHAR(20))");
    db.exec("INSERT INTO Stock VALUES ('a', 5, ''), ('b', 1, ''), ('c', 9, '')");
    db.exec("CREATE TABLE Delta (Sku VARCHAR(10), Change INT)");
    db.exec("INSERT INTO Delta VALUES ('A', 3), ('b', -1), ('d', 7)");
    db.exec("MERGE INTO Stock AS t USING Delta AS s ON t.Sku = s.Sku\n"
            "WHEN MATCHED AND t.Qty + s.Change <= 0 THEN DELETE\n"
            "WHEN MATCHED THEN UPDATE SET t.Qty = t.Qty + s.Change, Note = 'upd'\n"
            "WHEN NOT MATCHED BY TARGET THEN INSERT (Sku, Qty, Note) VALUES (s.Sku, s.Change, 'new')\n"
            "WHEN NOT MATCHED BY SOURCE THEN UPDATE SET Note = 'old';");
    CHECK_EQ(flatten(db.exec("SELECT Sku, Qty, Note FROM Stock ORDER BY Sku")), "a|8|upd;c|9|old;d|7|new");
    // A derived table with the names of its columns as the source.
    db.exec("MERGE Stock t USING (VALUES ('a', 100), ('z', 1)) AS s (Sku, Qty) ON t.Sku = s.Sku\n"
            "WHEN MATCHED THEN UPDATE SET Qty = s.Qty\n"
            "WHEN NOT MATCHED THEN INSERT (Sku, Qty) VALUES (s.Sku, s.Qty);");
    CHECK_EQ(flatten(db.exec("SELECT Sku, Qty FROM Stock ORDER BY Sku")), "a|100;c|9;d|7;z|1");
    // The usual procedure that adds a row or changes it.
    db.exec("CREATE PROCEDURE Put @sku VARCHAR(10), @n INT AS\n"
            "MERGE Stock AS t USING (SELECT @sku AS Sku, @n AS Qty) AS s ON t.Sku = s.Sku\n"
            "WHEN MATCHED THEN UPDATE SET Qty = t.Qty + s.Qty\n"
            "WHEN NOT MATCHED THEN INSERT (Sku, Qty) VALUES (s.Sku, s.Qty);");
    db.exec("EXEC Put 'q', 4; EXEC Put 'Q', 4");
    CHECK_EQ(only(db.exec("SELECT Qty FROM Stock WHERE Sku = 'q'")), "8");
    CHECK_EQ(flatten(db.exec("SELECT x.a, x.b FROM (SELECT 1, 'p' UNION ALL SELECT 2, 'q') AS x (a, b) ORDER BY a DESC")), "2|q;1|p");
    CHECK_THROWS(db.exec("MERGE Stock t USING Delta s ON t.Sku = s.Sku WHEN MATCHED THEN INSERT (Sku) VALUES (s.Sku);"),
                 ErrorCode::SyntaxError);
    // Each row takes the clause its values select before any change: an UPDATE does not send the row to a later
    // clause, nor make its source row one that matches nothing.
    db.exec("CREATE TABLE K (Id INT PRIMARY KEY, V VARCHAR(5))");
    db.exec("INSERT INTO K VALUES (1, 'a'), (2, 'b')");
    db.exec("MERGE K USING (VALUES (1, 'x')) AS s (Id, V) ON K.Id = s.Id\n"
            "WHEN MATCHED THEN UPDATE SET Id = 100\n"
            "WHEN NOT MATCHED THEN INSERT VALUES (s.Id, s.V);");
    CHECK_EQ(flatten(db.exec("SELECT Id, V FROM K ORDER BY Id")), "2|b;100|a");
    db.exec("MERGE K USING (VALUES (2), (100)) AS s (Id) ON K.Id = s.Id\n"
            "WHEN MATCHED AND K.V = 'b' THEN UPDATE SET V = 'a'\n"
            "WHEN MATCHED THEN DELETE;");
    CHECK_EQ(flatten(db.exec("SELECT Id, V FROM K ORDER BY Id")), "2|a");
    CHECK_EQ(only(db.exec("MERGE K USING (VALUES (2, 'z'), (3, 'y')) AS s (Id, V) ON K.Id = s.Id\n"
                          "WHEN MATCHED THEN UPDATE SET V = s.V WHEN NOT MATCHED THEN INSERT VALUES (s.Id, s.V);\n"
                          "SELECT @@ROWCOUNT")),
             "2");
    CHECK_THROWS(db.exec("MERGE K USING (VALUES (2), (2)) AS s (Id) ON K.Id = s.Id WHEN MATCHED THEN DELETE;"),
                 ErrorCode::Runtime);
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM K")), "2");
}

TEST(catalogViewsAndAllResultSets)
{
    tst::Scratch scratch("tsql-catalog");
    Database db = scratch.open();
    db.exec("CREATE TABLE Orders (Id INT IDENTITY PRIMARY KEY, Customer VARCHAR(20) NOT NULL, Amount DECIMAL(10, 2) DEFAULT 0)");
    db.exec("CREATE VIEW V1 AS SELECT Id FROM Orders");
    db.exec("CREATE PROCEDURE P1 AS BEGIN SELECT 1 AS a; SELECT 2 AS b, 3 AS c END");
    db.exec("CREATE FUNCTION F1 () RETURNS INT AS BEGIN RETURN 1 END");
    db.exec("CREATE FUNCTION T1 () RETURNS TABLE AS RETURN SELECT 1 AS a");
    CHECK_EQ(flatten(db.exec("SELECT name, type FROM sys.objects ORDER BY object_id")), "Orders|U;V1|V;P1|P;F1|FN;T1|IF");
    CHECK_EQ(flatten(db.exec("SELECT c.name, c.is_nullable, c.is_identity FROM sys.columns c JOIN sys.tables t "
                             "ON t.object_id = c.object_id WHERE t.name = 'orders' ORDER BY c.column_id")),
             "Id|0|1;Customer|0|0;Amount|1|0");
    CHECK_EQ(flatten(db.exec("SELECT TABLE_NAME, TABLE_TYPE FROM INFORMATION_SCHEMA.TABLES ORDER BY TABLE_NAME")),
             "Orders|BASE TABLE;V1|VIEW");
    CHECK_EQ(flatten(db.exec("SELECT COLUMN_NAME, DATA_TYPE, CHARACTER_MAXIMUM_LENGTH, IS_NULLABLE FROM INFORMATION_SCHEMA.COLUMNS "
                             "WHERE TABLE_NAME = 'Orders' AND COLUMN_NAME = 'customer'")),
             "Customer|varchar|20|NO");
    CHECK_EQ(flatten(db.exec("SELECT ROUTINE_NAME, ROUTINE_TYPE FROM INFORMATION_SCHEMA.ROUTINES ORDER BY 1")),
             "F1|FUNCTION;P1|PROCEDURE;T1|FUNCTION");
    // The usual start of a script that makes a procedure again.
    db.exec("IF EXISTS (SELECT * FROM sys.objects WHERE object_id = OBJECT_ID(N'[dbo].[F1]') AND type IN (N'FN', N'IF')) "
            "DROP FUNCTION [dbo].[F1]");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM sys.objects WHERE type = 'FN'")), "0");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM mydb.dbo.Orders")), "0");
    CHECK_EQ(only(db.exec("CREATE TABLE #t (a INT); SELECT CASE WHEN OBJECT_ID('tempdb..#t') IS NOT NULL THEN 'yes' END")), "yes");
    // All result sets of a batch.
    const std::vector<Result> all = db.execAll("SELECT 'first'; EXEC P1; INSERT INTO Orders (Customer) VALUES ('x'); SELECT COUNT(*) FROM Orders");
    CHECK_EQ(all.size(), std::size_t(4));
    CHECK_EQ(flatten(all[0]), "first");
    CHECK_EQ(flatten(all[1]), "1");
    CHECK_EQ(flatten(all[2]), "2|3");
    CHECK_EQ(flatten(all[3]), "1");
    CHECK_EQ(flatten(db.exec("EXEC P1")), "2|3");
}

TEST(triggers)
{
    tst::Scratch scratch("tsql-triggers");
    {
        Database db = scratch.open();
        db.exec("CREATE TABLE Acc (Id INT IDENTITY PRIMARY KEY, Owner VARCHAR(20), Bal INT)");
        db.exec("CREATE TABLE Log (What VARCHAR(10), Id INT, Old INT, New INT)");
        db.exec("CREATE TRIGGER trAcc ON dbo.Acc AFTER INSERT, UPDATE, DELETE AS\n"
                "BEGIN\n"
                "    SET NOCOUNT ON\n"
                "    IF @@ROWCOUNT = 0 RETURN\n"
                "    INSERT INTO Log SELECT CASE WHEN d.Id IS NULL THEN 'ins' ELSE 'upd' END, i.Id, d.Bal, i.Bal\n"
                "        FROM inserted i LEFT JOIN deleted d ON d.Id = i.Id\n"
                "    INSERT INTO Log SELECT 'del', d.Id, d.Bal, NULL FROM deleted d\n"
                "        WHERE NOT EXISTS (SELECT 1 FROM inserted WHERE inserted.Id = d.Id)\n"
                "END");
        // The trigger runs one time for a statement, with all rows of the statement.
        db.exec("INSERT INTO Acc (Owner, Bal) VALUES ('ann', 10), ('bob', 20)");
        db.exec("UPDATE Acc SET Bal = Bal + 5 WHERE Owner = 'ann'");
        db.exec("DELETE FROM Acc WHERE Owner = 'bob'");
        CHECK_EQ(flatten(db.exec("SELECT * FROM Log")), "ins|1|NULL|10;ins|2|NULL|20;upd|1|10|15;del|2|20|NULL");
        // @@ROWCOUNT of the statement stays after the trigger.
        CHECK_EQ(only(db.exec("UPDATE Acc SET Bal = Bal; SELECT @@ROWCOUNT")), "1");
        // An error in a trigger undoes the statement.
        db.exec("CREATE TRIGGER trNeg ON Acc FOR UPDATE AS\n"
                "IF UPDATE(Bal) AND EXISTS (SELECT 1 FROM inserted WHERE Bal < 0) THROW 50001, 'negative', 1");
        CHECK_THROWS(db.exec("UPDATE Acc SET Bal = -1"), ErrorCode::Runtime);
        CHECK_EQ(only(db.exec("SELECT Bal FROM Acc")), "15");
        db.exec("UPDATE Acc SET Owner = 'Ann'");
        CHECK_EQ(only(db.exec("BEGIN TRANSACTION; UPDATE Acc SET Bal = 99;\n"
                              "BEGIN TRY UPDATE Acc SET Bal = -1 END TRY BEGIN CATCH PRINT ERROR_MESSAGE() END CATCH\n"
                              "COMMIT; SELECT Bal FROM Acc")),
                 "99");
        // ROLLBACK in a trigger ends the transaction and the batch.
        db.exec("CREATE TRIGGER trKeep ON Log FOR DELETE AS BEGIN RAISERROR('the log stays', 16, 1); ROLLBACK TRANSACTION END");
        const std::string logged = only(db.exec("SELECT COUNT(*) FROM Log"));
        CHECK_THROWS(db.exec("BEGIN TRANSACTION; INSERT INTO Acc (Owner, Bal) VALUES ('cid', 1); DELETE FROM Log; COMMIT"),
                     ErrorCode::Runtime);
        CHECK_EQ(flatten(db.exec("SELECT @@TRANCOUNT, (SELECT COUNT(*) FROM Acc)")), "0|1");
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Log")), logged);
        // A statement of a procedure, a prepared statement and a transaction of the caller fire the trigger too.
        db.exec("CREATE PROCEDURE AddAcc @o VARCHAR(20) AS INSERT INTO Acc (Owner, Bal) VALUES (@o, 0)");
        db.exec("EXEC AddAcc 'dan'");
        Statement st = db.prepare("INSERT INTO Acc (Owner, Bal) VALUES (@o, 1)");
        st.bind("@o", "eve");
        st.exec();
        {
            Transaction tx = db.begin();
            tx.exec("INSERT INTO Acc (Owner, Bal) VALUES ('fay', 2)");
            tx.commit();
        }
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Log WHERE What = 'ins'")), "5");
        // A trigger that changes its own table does not start again; a trigger on another table does.
        db.exec("CREATE TABLE Total (N INT)");
        db.exec("INSERT INTO Total VALUES (0)");
        db.exec("CREATE TRIGGER trLog ON Log AFTER INSERT AS BEGIN UPDATE Total SET N = N + (SELECT COUNT(*) FROM inserted);\n"
                "INSERT INTO Log VALUES ('seen', 0, 0, 0) END");
        db.exec("INSERT INTO Acc (Owner, Bal) VALUES ('gus', 3), ('hal', 4)");
        CHECK_EQ(only(db.exec("SELECT N FROM Total")), "2");
        CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Log WHERE What = 'seen'")), "1");
        CHECK_EQ(flatten(db.exec("SELECT name FROM sys.triggers ORDER BY name")), "trAcc;trKeep;trLog;trNeg");
        db.exec("ALTER TRIGGER trNeg ON Acc FOR UPDATE AS RETURN");
        db.exec("UPDATE Acc SET Bal = -1 WHERE Owner = 'gus'");
        db.exec("CREATE OR ALTER TRIGGER trNeg ON Acc FOR UPDATE AS THROW 50002, 'no updates', 1");
        CHECK_THROWS(db.exec("CREATE TRIGGER trNeg ON Acc FOR UPDATE AS RETURN"), ErrorCode::InvalidArgument);
        CHECK_THROWS(db.exec("CREATE TRIGGER trV ON Acc INSTEAD OF INSERT AS RETURN"), ErrorCode::Unsupported);
    }
    // The catalog keeps the trigger; a change of the table changes inserted and deleted.
    Database db = scratch.open();
    CHECK_THROWS(db.exec("UPDATE Acc SET Bal = 0"), ErrorCode::Runtime);
    db.exec("DROP TRIGGER trNeg");
    db.exec("ALTER TABLE Acc ADD Note VARCHAR(10)");
    db.exec("CREATE TRIGGER trNote ON Acc AFTER UPDATE AS INSERT INTO Log SELECT Note, Id, 0, 0 FROM inserted WHERE UPDATE(Note)");
    db.exec("UPDATE Acc SET Note = 'n' WHERE Owner = 'gus'; UPDATE Acc SET Bal = 7 WHERE Owner = 'gus'");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM Log WHERE What = 'n'")), "1");
    db.exec("DROP TABLE Acc");
    CHECK_EQ(flatten(db.exec("SELECT name FROM sys.triggers ORDER BY name")), "trKeep;trLog");
    // The SQLite form stays.
    db.exec("CREATE TABLE A (x INT)");
    db.exec("CREATE TRIGGER trA AFTER INSERT ON A BEGIN UPDATE Total SET N = NEW.x; END");
    db.exec("INSERT INTO A VALUES (41)");
    CHECK_EQ(only(db.exec("SELECT N FROM Total")), "41");
}

TEST(gotoWaitforFetchAndOutputDeleted)
{
    tst::Scratch scratch("tsql-goto");
    Database db = scratch.open();
    CHECK_EQ(only(db.exec("DECLARE @i INT = 0, @s VARCHAR(50) = ''\n"
                          "again:\n"
                          "SET @i += 1\n"
                          "IF @i % 2 = 0 GOTO skip\n"
                          "SET @s = @s + CAST(@i AS VARCHAR(5)) + ','\n"
                          "skip:\n"
                          "IF @i < 7 GOTO again\n"
                          "SELECT @s")),
             "1,3,5,7,");
    CHECK_EQ(only(db.exec("BEGIN TRY SELECT 1; GOTO done; SELECT 2; done: SELECT 3 END TRY BEGIN CATCH SELECT 4 END CATCH")), "3");
    CHECK_THROWS(db.exec("GOTO nowhere"), ErrorCode::SyntaxError);
    CHECK_THROWS(db.exec("x: x: SELECT 1"), ErrorCode::SyntaxError);
    CHECK_EQ(only(db.exec("DECLARE @t DATETIME2 = SYSDATETIME(); WAITFOR DELAY '00:00:00.050';\n"
                          "SELECT CASE WHEN DATEDIFF(millisecond, @t, SYSDATETIME()) >= 40 THEN 'waited' ELSE 'no' END")),
             "waited");
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v INT, n VARCHAR(10))");
    db.exec("INSERT INTO t VALUES (1, 10, 'a'), (2, 20, 'b')");
    // FETCH without INTO gives the row as a result set.
    const std::vector<Result> rows = db.execAll("DECLARE c CURSOR FOR SELECT id, n FROM t ORDER BY id; OPEN c; FETCH NEXT FROM c; "
                                                "FETCH NEXT FROM c; FETCH NEXT FROM c; CLOSE c; DEALLOCATE c");
    CHECK_EQ(rows.size(), std::size_t(2));
    CHECK_EQ(flatten(rows[0]), "1|a");
    CHECK_EQ(flatten(rows[1]), "2|b");
    // OUTPUT of an UPDATE reads the row before the change and after it.
    CHECK_EQ(flatten(db.exec("UPDATE t SET v = v * 2, n = UPPER(n) OUTPUT deleted.v AS old, inserted.v, deleted.n, n, "
                             "inserted.v - deleted.v WHERE id = 1")),
             "10|20|a|A|10");
    CHECK_EQ(flatten(db.exec("UPDATE t SET v = v + 1 OUTPUT deleted.*, inserted.* WHERE id = 2")), "2|20|b|2|21|b");
    db.exec("CREATE TABLE h (id INT, was INT, now INT)");
    db.exec("UPDATE t SET v = 5 OUTPUT inserted.id, deleted.v, inserted.v INTO h");
    CHECK_EQ(flatten(db.exec("SELECT * FROM h ORDER BY id")), "1|20|5;2|21|5");
    // RAISERROR with no TRY block: the batch goes on, and the error comes at its end.
    CHECK_THROWS(db.exec("RAISERROR('first', 16, 1); INSERT INTO h VALUES (9, 9, 9)"), ErrorCode::Runtime);
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM h WHERE id = 9")), "1");
    CHECK_EQ(only(db.exec("BEGIN TRY RAISERROR('x %d', 16, 1, 7); SELECT 'not here' END TRY BEGIN CATCH SELECT ERROR_MESSAGE() END CATCH")),
             "x 7");
}

TEST(tableVariablesInFunctions)
{
    tst::Scratch scratch("tsql-memtables");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    db.exec("INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)");
    // A function cannot write, so its table variables are in memory.
    db.exec("CREATE FUNCTION Top2 () RETURNS INT AS BEGIN\n"
            "    DECLARE @x TABLE (id INT, v VARCHAR(10))\n"
            "    INSERT INTO @x SELECT id, v FROM t WHERE v >= 20\n"
            "    INSERT @x (v, id) VALUES ('7', 9)\n"
            "    DECLARE @s INT\n"
            "    SELECT @s = SUM(x.id) FROM @x x JOIN t ON t.id = x.id\n"
            "    RETURN @s + (SELECT COUNT(*) FROM @x WHERE v = '7')\n"
            "END");
    CHECK_EQ(flatten(db.exec("SELECT dbo.Top2(), dbo.Top2()")), "6|6");
    // The body reads the table that the function returns.
    db.exec("CREATE FUNCTION Uniq (@s VARCHAR(100)) RETURNS @r TABLE (item VARCHAR(20), n INT) AS BEGIN\n"
            "    DECLARE @p TABLE (item VARCHAR(20))\n"
            "    INSERT INTO @p SELECT value FROM STRING_SPLIT(@s, ',')\n"
            "    INSERT INTO @r SELECT item, COUNT(*) FROM @p GROUP BY item\n"
            "    IF NOT EXISTS (SELECT 1 FROM @r WHERE item = 'zz') INSERT INTO @r VALUES ('zz', 0)\n"
            "    RETURN\n"
            "END");
    CHECK_EQ(flatten(db.exec("SELECT item, n FROM dbo.Uniq('a,b,A,c') ORDER BY item")), "a|2;b|1;c|1;zz|0");
    CHECK_EQ(flatten(db.exec("SELECT t.id, u.n FROM t CROSS APPLY dbo.Uniq('x,x') u WHERE u.item = 'x' ORDER BY t.id")),
             "1|2;2|2;3|2");
    // Each call has tables of its own.
    db.exec("CREATE FUNCTION Rec (@n INT) RETURNS INT AS BEGIN DECLARE @x TABLE (a INT); INSERT INTO @x VALUES (@n);\n"
            "IF @n > 0 RETURN dbo.Rec(@n - 1) + (SELECT a FROM @x); RETURN 0 END");
    CHECK_EQ(only(db.exec("SELECT dbo.Rec(4)")), "10");
    CHECK_THROWS(db.exec("CREATE FUNCTION Bad () RETURNS INT AS BEGIN DECLARE @x TABLE (a INT); DELETE FROM @x; RETURN 1 END"),
                 ErrorCode::Unsupported);
}

TEST(openJson)
{
    tst::Scratch scratch("tsql-openjson");
    Database db = scratch.open();
    CHECK_EQ(flatten(db.exec("SELECT [key], value, type FROM OPENJSON('{\"a\":1,\"b\":\"x\",\"c\":[1,2],\"d\":null,\"e\":true,\"f\":{\"g\":1.5}}')")),
             "a|1|2;b|x|1;c|[1,2]|4;d|NULL|0;e|true|3;f|{\"g\":1.5}|5");
    CHECK_EQ(flatten(db.exec("SELECT [key], value FROM OPENJSON('{\"list\":[10,\"t\"]}', '$.list')")), "0|10;1|t");
    CHECK_EQ(flatten(db.exec("DECLARE @j NVARCHAR(MAX) = N'[{\"id\":1,\"name\":\"Ann\",\"tags\":[\"x\"],\"info\":{\"age\":30}},{\"id\":2,\"name\":\"Bob\"}]'\n"
                             "SELECT id, name, age, tags FROM OPENJSON(@j) WITH (id INT, name VARCHAR(20) '$.name', "
                             "age INT 'strict $.info.age', tags NVARCHAR(MAX) AS JSON) ORDER BY id DESC")),
             "2|Bob|NULL|NULL;1|Ann|30|[\"x\"]");
    db.exec("CREATE TABLE docs (k INT, doc VARCHAR(200))");
    db.exec("INSERT INTO docs VALUES (1, '[{\"n\":\"a\"},{\"n\":\"b\"}]'), (2, '{\"n\":\"single\"}')");
    CHECK_EQ(flatten(db.exec("SELECT d.k, j.n FROM docs d CROSS APPLY OPENJSON(d.doc) WITH (n VARCHAR(10)) AS j ORDER BY d.k, j.n")),
             "1|a;1|b;2|single");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM OPENJSON(NULL)")), "0");
}

int main()
{
    return tst::runAll("tsql");
}

TEST(execAllGivesEachResultSetToAConsumer)
{
    tst::Scratch scratch("tsql-consumer");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (id INT PRIMARY KEY, n NVARCHAR(10))");
    struct Log final : ResultConsumer
    {
        std::string text;
        void begin(const ResultShape& shape) override
        {
            text += "[";
            for (std::size_t i = 0; i < shape.names.size(); ++i)
                text += shape.names[i] + ":" + shape.declTypes[i] + " ";
        }
        bool row(const RowView& row) override
        {
            text += row[0].toText() + " ";
            return true;
        }
        void end(std::uint64_t changes, std::int64_t) override { text += "end" + std::to_string(changes) + "] "; }
    } log;
    CHECK_EQ(db.execAll("INSERT INTO t VALUES (1, 'a'), (2, 'b'); SELECT id FROM t; PRINT 'x'; SELECT n, 7 AS k FROM t",
                        Params{}, log),
             std::uint64_t(0));
    CHECK_EQ(log.text, std::string("[id:INT 1 2 end0] [n:NVARCHAR(10) k: a b end0] "));

    Log one;
    db.execAll("SELECT id FROM t WHERE id = 2", Params{}, one);
    CHECK_EQ(one.text, std::string("[id:INT 2 end0] "));
    Log none;
    CHECK_EQ(db.execAll("DECLARE @a INT = 1; UPDATE t SET n = 'c' WHERE id = @a", Params{}, none), std::uint64_t(1));
    CHECK_EQ(none.text, std::string("end1] "));
}

TEST(batchThatReadsThenWritesWaitsForTheWriter)
{
    tst::Scratch scratch("tsql-writer");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (a INT)");
    db.exec("CREATE PROCEDURE ReadSlow AS BEGIN SELECT COUNT(*) FROM t; WAITFOR DELAY '00:00:00.500' END");
    Database first = db.openHandle(), second = db.openHandle();
    // The batch of `first` reads, waits, then writes. A writer of `second` commits while it waits. The batch took the
    // writer slot at its start, so `second` waits for it, and neither fails with Busy.
    const auto race = [&](const char* batch) {
        std::exception_ptr failed;
        std::thread one([&] {
            try {
                first.exec(batch);
            } catch (...) {
                failed = std::current_exception();
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        bool wrote = true;
        try {
            second.exec("INSERT INTO t VALUES (1)");
        } catch (const Error&) {
            wrote = false;
        }
        one.join();
        CHECK(wrote);
        CHECK(!failed);
    };
    race("DECLARE @n INT; SELECT @n = COUNT(*) FROM t; WAITFOR DELAY '00:00:00.300'; INSERT INTO t VALUES (@n + 100)");
    race("BEGIN TRAN; DECLARE @n INT; SELECT @n = COUNT(*) FROM t; WAITFOR DELAY '00:00:00.300';\n"
         "UPDATE t SET a = a + @n; COMMIT");
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "3");
    // A procedure that only reads does not take the writer slot: a writer does not wait for it (after its first call,
    // which compiles it).
    first.exec("EXEC ReadSlow");
    std::thread reader([&] { first.exec("EXEC ReadSlow"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto start = std::chrono::steady_clock::now();
    second.exec("INSERT INTO t VALUES (2)");
    const auto waited = std::chrono::steady_clock::now() - start;
    reader.join();
    CHECK(waited < std::chrono::milliseconds(300));
}

TEST(transactionThatReadsThenWritesInALaterBatchSeesTheNewestData)
{
    tst::Scratch scratch("tsql-later-write");
    Database db = scratch.open();
    db.exec("CREATE TABLE t (a INT)");
    Database first = db.openHandle(), second = db.openHandle();
    // READ COMMITTED: the transaction of `first` has only read when `second` commits, so its write does not fail with
    // Busy, and its statements from there on read the newest data.
    first.exec("BEGIN TRAN; SELECT COUNT(*) FROM t");
    second.exec("INSERT INTO t VALUES (1)");
    first.exec("INSERT INTO t SELECT COUNT(*) + 10 FROM t");
    CHECK(first.holdsWriter());
    CHECK_EQ(only(first.exec("SELECT MAX(a) FROM t")), "11");
    first.exec("COMMIT");
    CHECK(!first.holdsWriter());
    CHECK_EQ(only(db.exec("SELECT COUNT(*) FROM t")), "2");
}

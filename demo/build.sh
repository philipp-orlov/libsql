#!/usr/bin/env bash
# Rebuilds sales_demo.sqldb from sales_demo.sql (which generate.py writes), and, given a sql tool built with
# SQL_DIALECT=mssql, sales_demo_mssql.sqldb from sales_demo_mssql.sql (the same data in Transact-SQL), and given one
# built with SQL_DIALECT=postgresql, sales_demo_postgresql.sqldb from sales_demo_postgresql.sql.
# Usage: ./build.sh path/to/sql [path/to/mssql/sql] [path/to/postgresql/sql]
set -euo pipefail
sql="${1:?usage: build.sh path/to/sql [path/to/mssql/sql] [path/to/postgresql/sql]}"
mssql="${2:-}"
postgresql="${3:-}"
cd "$(dirname "${BASH_SOURCE[0]}")"
python3 generate.py > sales_demo.sql
python3 generate.py --dialect mssql > sales_demo_mssql.sql
python3 generate.py --dialect postgresql > sales_demo_postgresql.sql
rm -f sales_demo.sqldb
"$sql" sales_demo.sqldb -f sales_demo.sql
ls -l sales_demo.sqldb
if [ -n "$mssql" ]; then
    rm -f sales_demo_mssql.sqldb
    "$mssql" sales_demo_mssql.sqldb -f sales_demo_mssql.sql
    ls -l sales_demo_mssql.sqldb
fi
if [ -n "$postgresql" ]; then
    rm -f sales_demo_postgresql.sqldb
    "$postgresql" sales_demo_postgresql.sqldb -f sales_demo_postgresql.sql
    ls -l sales_demo_postgresql.sqldb
fi

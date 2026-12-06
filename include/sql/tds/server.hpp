// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libsql -- a database served over TDS (docs/mssql.md, "The TDS server"), compatible with SQL Server clients
// (Microsoft.Data.SqlClient, python-tds, System.Data.SqlClient and sqlcmd are tested). A build for the
// Transact-SQL dialect (SQL_DIALECT=mssql) only.
//
//     sql::Database db("app.sqldb");
//     sql::tds::ServerOptions options;
//     options.port = 1433;
//     sql::tds::Server server(db, options);
//     server.start();   // serves on a thread of its own until stop()
//
// Each connection gets a handle of its own on the database (Database::openHandle): its own transactions, temporary
// tables and variables. Without a password the server accepts every login: keep it on a trusted network. Without a
// certificate the connections are not encrypted, and a client must allow that (Encrypt=false).
#pragma once

#if !SQL_DIALECT_MSSQL
#error "the TDS server needs a build for the Transact-SQL dialect (SQL_DIALECT=mssql)"
#endif

#include <cstdint>
#include <memory>
#include <string>

#include "sql/sql.hpp"

namespace sql::tds {

struct ServerOptions
{
    std::string host = "127.0.0.1";  ///< the address to listen on
    std::uint16_t port = 1433;       ///< 0: the system picks one (see Server::port)
    bool readOnly = false;           ///< every connection gets a read-only handle
    std::string password;            ///< when not empty, a login must give it (any user name)
    /// Threads that run requests; 0: the number of processors, at least 4. The connection whose transaction holds the
    /// writer slot runs its requests on threads of their own, so workers that wait for the slot cannot hang it.
    unsigned workers = 0;
    /// A certificate chain and its private key (PEM files): the server then encrypts the connections of the clients
    /// that ask for it (Encrypt=true), and the login of the others. Needs a build with TLS (SQL_WITH_TLS).
    std::string tlsCertificate, tlsKey;
    std::string serverName = "libsql";
};

class Server
{
public:
    /// `db` must stay open while the server runs.
    Server(Database& db, ServerOptions options);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    /// Binds the socket and starts to serve on a thread of its own. Throws std::system_error when the address
    /// cannot be bound, and std::runtime_error for a certificate or a key that cannot be used.
    void start();
    /// Stops the statements that run, closes the connections and joins the threads.
    void stop();
    /// The port that the server listens on: the one that the system picked when ServerOptions::port was 0.
    std::uint16_t port() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace sql::tds

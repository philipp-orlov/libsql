// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// sql -- command line front end for a libsql database.
//
//   sql <database> [-c SQL] [-f FILE] [options]
//
// With no -c and no -f it reads statements from stdin, which makes it both a
// prompt to poke at a database with and a pipe to feed a schema through.
// With --listen it serves a browser front end for the database instead.
// With --import and --export it reads and writes SQLite 3 database files.

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define SQL_ISATTY _isatty(_fileno(stdin))
#else
#include <cerrno>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#define SQL_ISATTY isatty(fileno(stdin))
#endif

#include "sql/sql.hpp"
#include "sqlite_file.hpp"

#ifdef SQL_TOOL_WEB
#include "web_server.hpp"
#endif
#ifdef SQL_TOOL_TDS
#include <memory>
#include <thread>

#include "sql/tds/server.hpp"
#endif

namespace {

using namespace sql;

#ifdef SQL_TOOL_TDS
#define SQL_TDS_USAGE \
    "  --tds PORT    serve the database to SQL Server clients (TDS) on PORT, after any -c or -f; --host,\n" \
    "                --token (the password of a login) and --readonly apply\n"
#else
#define SQL_TDS_USAGE ""
#endif

constexpr const char* kUsage =
    "sql -- libsql command line\n"
    "\n"
    "usage:\n"
    "  sql <database> [options]\n"
    "  sql ws://host:port/path [options]     a database served by another program\n"
    "  sql unix:///path/to.sock [options]    the same, on this machine, through shared memory\n"
    "\n"
    "options:\n"
    "  -c SQL        run SQL, then exit; may be repeated\n"
    "  -f FILE       run the statements in FILE; may be repeated\n"
    "  -i            keep reading stdin after any -c or -f\n"
    "  --mode M      output as table (default), csv or list\n"
    "  --no-header   leave the column names out\n"
    "  --readonly    open an existing database and refuse to write to it\n"
    "  --import FILE load the SQLite 3 database FILE into the database, before any -c or -f\n"
    "  --export FILE write the database as the SQLite 3 database FILE, after any -c or -f; FILE must not exist\n"
    "  --listen PORT serve a web interface on PORT, after any -c or -f\n"
    SQL_TDS_USAGE
    "  --host ADDR   with --listen, bind to ADDR (default 127.0.0.1; use --token when it is not loopback)\n"
    "  --public DIR  with --listen, serve the files of DIR instead of the built-in page\n"
    "  --token T     with --listen, the WebSocket route (/api/v1/ws/sql) needs T; with a ws:// URL, the\n"
    "                token to present\n"
    "  --auth VALUE  with a ws:// URL, sent as the Authorization header (\"Bearer abc\")\n"
    "  --unix PATH   with --listen, also serve the database to local programs on this Unix socket (sql unix://PATH)\n"
    "  --statement-timeout S  with --listen, interrupt a request running longer than S seconds (default 300; 0 = no limit)\n"
    "  --reports DIR with --listen, keep report definitions (one JSON file each) in DIR (default: <database>.reports)\n"
    "  --ws-path P   with --listen, the WebSocket route (default /api/v1/ws/sql; the page looks for that one)\n"
    "  --tls-cert F  with --listen, serve https and wss with this certificate (PEM); needs --tls-key\n"
    "  --tls-key F   the private key (PEM) of --tls-cert\n"
    "  --daemon      with --listen or --tds, serve in the background: exit once the server listens, and print its\n"
    "                process id (stop it with kill); for systemd's Type=forking\n"
    "  --pid-file F  with --listen or --tds, write the server's process id to F once it listens; removed on exit\n"
    "                (systemd: Type=notify needs neither option: the tool tells NOTIFY_SOCKET when it is ready)\n"
    "  --ca FILE     with a wss:// URL, trust the certificates in FILE (PEM) instead of the system's\n"
    "  --insecure    with a wss:// URL, accept any certificate (testing only)\n"
    "  -h, --help    this text\n"
    "\n"
    "dot commands, when reading statements from stdin:\n"
    "  .tables               names of the tables\n"
    "  .schema [TABLE]       the CREATE statements, as they were written\n"
    "  .dump [TABLE]         a script that rebuilds the schema and the rows\n"
    "  .indexes [TABLE]      indexes, with the columns they cover\n"
    "  .mode table|csv|list  change the output format\n"
    "  .headers on|off       show or hide the column names\n"
    "  .help                 this text\n"
    "  .quit                 leave\n"
    "\n"
    "exit status: 0 ok, 1 bad usage, 2 statement or store error\n";

constexpr int kOk = 0;
constexpr int kUsageError = 1;
constexpr int kStatementError = 2;

enum class Mode
{
    Table,
    Csv,
    List,
};

struct Settings
{
    Mode mode = Mode::Table;
    bool headers = true;
};

// ------------------------------------------------------------- printing ---

std::string cell(const Value& v, Mode mode)
{
    if (v.isNull())
        return mode == Mode::Table ? "NULL" : "";
    return v.toText();
}

std::string csvField(const std::string& s)
{
    if (s.find_first_of(",\"\n\r") == std::string::npos)
        return s;
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"')
            out += "\"\"";
        else
            out += c;
    }
    return out + "\"";
}

void printSeparated(const Result& r, const Settings& settings, char sep, bool quote)
{
    auto emit = [&](const std::string& s) { return quote ? csvField(s) : s; };
    if (settings.headers) {
        for (std::size_t i = 0; i < r.columns().size(); ++i) {
            if (i)
                std::putchar(sep);
            std::fputs(emit(r.columns()[i]).c_str(), stdout);
        }
        std::putchar('\n');
    }
    for (const Row& row : r) {
        for (std::size_t i = 0; i < row.size(); ++i) {
            if (i)
                std::putchar(sep);
            std::fputs(emit(cell(row[i], settings.mode)).c_str(), stdout);
        }
        std::putchar('\n');
    }
}

void printTable(const Result& r, const Settings& settings)
{
    const std::size_t columns = r.columns().size();
    std::vector<std::size_t> width(columns, 0);
    for (std::size_t i = 0; i < columns; ++i)
        width[i] = settings.headers ? r.columns()[i].size() : 0;

    std::vector<std::vector<std::string>> text;
    text.reserve(r.size());
    for (const Row& row : r) {
        std::vector<std::string> line;
        line.reserve(columns);
        for (std::size_t i = 0; i < columns && i < row.size(); ++i) {
            line.push_back(cell(row[i], settings.mode));
            width[i] = std::max(width[i], line.back().size());
        }
        text.push_back(std::move(line));
    }

    auto rule = [&] {
        std::putchar('+');
        for (std::size_t i = 0; i < columns; ++i) {
            for (std::size_t k = 0; k < width[i] + 2; ++k)
                std::putchar('-');
            std::putchar('+');
        }
        std::putchar('\n');
    };
    auto line = [&](const std::vector<std::string>& fields) {
        std::putchar('|');
        for (std::size_t i = 0; i < columns; ++i) {
            const std::string& s = i < fields.size() ? fields[i] : std::string();
            std::printf(" %-*s |", int(width[i]), s.c_str());
        }
        std::putchar('\n');
    };

    if (columns == 0)
        return;
    rule();
    if (settings.headers) {
        line(r.columns());
        rule();
    }
    for (const auto& row : text)
        line(row);
    rule();
}

void report(const Result& r, const Settings& settings)
{
    if (!r.columns().empty()) {
        switch (settings.mode) {
            case Mode::Table: printTable(r, settings); break;
            case Mode::Csv: printSeparated(r, settings, ',', true); break;
            case Mode::List: printSeparated(r, settings, '|', false); break;
        }
        std::printf("%zu row%s\n", r.size(), r.size() == 1 ? "" : "s");
    } else if (r.changes() != 0) {
        std::printf("%llu row%s changed\n", (unsigned long long)r.changes(),
                    r.changes() == 1 ? "" : "s");
    }
}

// -------------------------------------------------------- dot commands ----

std::string quoteName(const std::string& name)
{
    std::string out = "\"";
    for (const char c : name) {
        if (c == '"')
            out += '"';
        out += c;
    }
    return out + "\"";
}

/// Runs `text`, binding `name` to ?1 when the text uses it.
Result query(Database& db, const char* text, const std::string& name)
{
    Statement s = db.prepare(text);
    if (s.parameters() > 0)
        s.bind(1, Value(name));
    return s.exec();
}

/// The CREATE statements exactly as they were written, in creation order.
void printSchema(Database& db, const std::string& only)
{
    const Result r = only.empty()
        ? query(db, "SELECT sql FROM sqlite_schema WHERE sql IS NOT NULL", only)
        : query(db, "SELECT sql FROM sqlite_schema WHERE sql IS NOT NULL AND tbl_name = ?1 COLLATE NOCASE",
                only);
    for (const Row& row : r)
        std::printf("%s;\n", row[0].toText().c_str());
}

/// Writes a script that rebuilds the database: tables and their rows first,
/// then indexes, views and triggers, all inside one transaction.
void dump(Database& db, const std::string& only)
{
    std::printf("BEGIN TRANSACTION;\n");
    const char* tablesSql = only.empty()
        ? "SELECT name, sql FROM sqlite_schema WHERE type = 'table' AND sql IS NOT NULL"
        : "SELECT name, sql FROM sqlite_schema WHERE type = 'table' AND sql IS NOT NULL AND name = ?1 "
          "COLLATE NOCASE";
    for (const Row& table : query(db, tablesSql, only)) {
        const std::string name = table[0].toText();
        std::printf("%s;\n", table[1].toText().c_str());
        const TableInfo info = db.table(name);
        std::string columns, values;
        for (const ColumnInfo& c : info.columns) {
            if (c.generated)
                continue;
            if (!columns.empty()) {
                columns += ',';
                values += "||','||";
            }
            columns += quoteName(c.name);
            values += "quote(" + quoteName(c.name) + ")";
        }
        if (columns.empty())
            continue;
        const std::string prefix = "INSERT INTO " + quoteName(name) + "(" + columns + ") VALUES(";
        const Result rows = db.exec("SELECT " + values + " FROM " + quoteName(name));
        for (const Row& row : rows)
            std::printf("%s%s);\n", prefix.c_str(), row[0].toText().c_str());
    }
    const char* restSql = only.empty()
        ? "SELECT sql FROM sqlite_schema WHERE type <> 'table' AND sql IS NOT NULL"
        : "SELECT sql FROM sqlite_schema WHERE type <> 'table' AND sql IS NOT NULL AND tbl_name = ?1 "
          "COLLATE NOCASE";
    for (const Row& row : query(db, restSql, only))
        std::printf("%s;\n", row[0].toText().c_str());
    std::printf("COMMIT;\n");
}

/// Returns false when the command asked to quit.
bool dotCommand(Database& db, Settings& settings, std::string_view line)
{
    std::vector<std::string> words;
    for (std::size_t i = 0; i < line.size();) {
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])))
            ++i;
        const std::size_t start = i;
        while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i])))
            ++i;
        if (i > start)
            words.emplace_back(line.substr(start, i - start));
    }
    if (words.empty())
        return true;

    const std::string& command = words[0];
    const std::string argument = words.size() > 1 ? words[1] : std::string();

    if (command == ".quit" || command == ".exit")
        return false;
    if (command == ".help") {
        std::fputs(kUsage, stdout);
    } else if (command == ".tables") {
        for (const std::string& name : db.tables())
            std::printf("%s\n", name.c_str());
    } else if (command == ".schema") {
        printSchema(db, argument);
    } else if (command == ".dump") {
        dump(db, argument);
    } else if (command == ".indexes") {
        for (const IndexInfo& ix : db.indexes(argument)) {
            std::printf("%s on %s (", ix.name.c_str(), ix.table.c_str());
            for (std::size_t i = 0; i < ix.columns.size(); ++i)
                std::printf("%s%s", i ? ", " : "", ix.columns[i].c_str());
            std::printf(")%s\n", ix.unique ? " unique" : "");
        }
    } else if (command == ".mode") {
        if (argument == "table")
            settings.mode = Mode::Table;
        else if (argument == "csv")
            settings.mode = Mode::Csv;
        else if (argument == "list")
            settings.mode = Mode::List;
        else
            std::fprintf(stderr, "sql: .mode wants table, csv or list\n");
    } else if (command == ".headers") {
        settings.headers = argument != "off";
    } else {
        std::fprintf(stderr, "sql: unknown command '%s'; try .help\n", command.c_str());
    }
    return true;
}

// --------------------------------------------------------------- input ----

bool blank(std::string_view text)
{
    for (const char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

/// Runs one batch and prints whatever it produced. Returns false on error.
bool run(Database& db, const Settings& settings, const std::string& text)
{
    try {
        // All result sets of a batch (a build for the Transact-SQL dialect); other builds give one result.
        for (const Result& r : db.execAll(text))
            report(r, settings);
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "sql: %s\n", e.what());
        return false;
    }
}

/// Imports the SQLite file into db, or exports db to it. An empty name does nothing. Returns false on error.
bool convert(Database& db, const std::string& sqliteFile, bool import)
{
    if (sqliteFile.empty())
        return true;
    const auto warn = [](const std::string& text) { std::fprintf(stderr, "sql: warning: %s\n", text.c_str()); };
    try {
        if (import)
            sqlitefile::importFile(db, sqliteFile, warn);
        else
            sqlitefile::exportFile(db, sqliteFile, warn);
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "sql: %s\n", e.what());
        return false;
    }
}

bool readAll(const char* path, std::string& out)
{
    std::FILE* f = std::fopen(path, "rb");
    if (!f)
        return false;
    char buffer[8192];
    std::size_t n;
    while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0)
        out.append(buffer, n);
    std::fclose(f);
    return true;
}

int prompt(Database& db, Settings& settings)
{
    const bool tty = SQL_ISATTY != 0;
    std::string pending;
    char line[4096];

    // In the Transact-SQL dialect a line with GO runs the batch, as in sqlcmd: a procedure has many statements.
    const bool batches = std::string_view(dialect()) == "mssql";
    if (tty)
        std::printf("libsql %s -- .help for commands, .quit to leave%s\n", version(),
                    batches ? "; GO on a line runs the batch" : "");
    for (;;) {
        if (tty) {
            std::printf("%s ", pending.empty() ? "sql>" : "...>");
            std::fflush(stdout);
        }
        if (!std::fgets(line, sizeof line, stdin))
            break;

        if (pending.empty() && line[0] == '.') {
            try {
                if (!dotCommand(db, settings, line))
                    break;
            } catch (const std::exception& e) {
                std::fprintf(stderr, "sql: %s\n", e.what());
            }
            continue;
        }
        if (batches) {
            std::string_view word(line);
            while (!word.empty() && (word.back() == '\n' || word.back() == '\r' || word.back() == ' ' || word.back() == '\t'))
                word.remove_suffix(1);
            while (!word.empty() && (word.front() == ' ' || word.front() == '\t'))
                word.remove_prefix(1);
            if (word.size() != 2 || (word[0] != 'G' && word[0] != 'g') || (word[1] != 'O' && word[1] != 'o')) {
                pending += line;
                continue;
            }
        } else {
            pending += line;
            if (!sql::complete(pending))
                continue;
        }
        if (!blank(pending))
            run(db, settings, pending);
        pending.clear();
    }
    if (!blank(pending))
        run(db, settings, pending);
    return kOk;
}

#if defined(SQL_TOOL_WEB) || defined(SQL_TOOL_TDS)
volatile std::sig_atomic_t stopRequested = 0;

void requestStop(int)
{
    stopRequested = 1;
}

/// --daemon: the pipe on which the background process tells the waiting parent that it serves; -1 otherwise.
int daemonPipe = -1;
/// --pid-file.
std::string pidFile;

/// Tells systemd (Type=notify) how the service is, when it started this process with NOTIFY_SOCKET set.
void notifySystemd(const std::string& state)
{
#ifdef __linux__
    const char* socketPath = std::getenv("NOTIFY_SOCKET");
    if (!socketPath || (socketPath[0] != '/' && socketPath[0] != '@'))
        return;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::size_t length = std::strlen(socketPath);
    if (length >= sizeof(address.sun_path))
        return;
    std::memcpy(address.sun_path, socketPath, length);
    if (address.sun_path[0] == '@')
        address.sun_path[0] = '\0';  // an abstract socket
    const int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    (void)!sendto(fd, state.data(), state.size(), 0, reinterpret_cast<const sockaddr*>(&address),
                  socklen_t(offsetof(sockaddr_un, sun_path) + length));
    close(fd);
#else
    (void)state;
#endif
}

/// How the serving lines say to stop the server.
std::string howToStop()
{
#ifndef _WIN32
    if (daemonPipe >= 0)
        return "kill " + std::to_string(getpid()) + " to stop";
#endif
    return "Ctrl-C to stop";
}

/// Called once every server listens: writes --pid-file, tells systemd, and with --daemon lets the parent exit and
/// lets go of the terminal. Output that goes elsewhere (the journal, under systemd) stays.
void serving()
{
    if (!pidFile.empty()) {
        if (std::FILE* f = std::fopen(pidFile.c_str(), "w")) {
#ifdef _WIN32
            std::fprintf(f, "%d\n", _getpid());
#else
            std::fprintf(f, "%d\n", int(getpid()));
#endif
            std::fclose(f);
        } else {
            std::fprintf(stderr, "sql: --pid-file: cannot write %s\n", pidFile.c_str());
        }
    }
#ifndef _WIN32
    std::fflush(stdout);
    std::fflush(stderr);
    notifySystemd("READY=1\nMAINPID=" + std::to_string(getpid()));
    if (daemonPipe < 0)
        return;
    const char ready = 0;
    (void)!write(daemonPipe, &ready, 1);
    close(daemonPipe);
    daemonPipe = -1;
    const int null = open("/dev/null", O_RDWR);
    if (null >= 0) {
        dup2(null, STDIN_FILENO);
        for (const int fd : {STDOUT_FILENO, STDERR_FILENO})
            if (isatty(fd))
                dup2(null, fd);
        if (null > STDERR_FILENO)
            close(null);
    }
#endif
}

/// Called when the servers stop.
void stopping()
{
    notifySystemd("STOPPING=1");
    if (!pidFile.empty())
        std::remove(pidFile.c_str());
}

#ifndef _WIN32
/// Forks for --daemon, before the database opens (its locks belong to the process that holds them) and before any
/// thread starts. Returns -1 in the background process, which starts a session of its own. The parent waits until
/// that process serves and returns 0, or returns its exit status when it fails first.
int daemonize()
{
    int fds[2];
    if (pipe(fds) != 0) {
        std::fprintf(stderr, "sql: --daemon: %s\n", std::strerror(errno));
        return kStatementError;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    const pid_t pid = fork();
    if (pid < 0) {
        std::fprintf(stderr, "sql: --daemon: %s\n", std::strerror(errno));
        return kStatementError;
    }
    if (pid == 0) {
        close(fds[0]);
        setsid();
        daemonPipe = fds[1];
        return -1;
    }
    close(fds[1]);
    char ready = 1;
    ssize_t n;
    while ((n = read(fds[0], &ready, 1)) < 0 && errno == EINTR) {
    }
    close(fds[0]);
    if (n == 1 && ready == 0) {
        std::printf("sql: serving in the background as process %d\n", int(pid));
        return kOk;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) != kOk ? WEXITSTATUS(status) : kStatementError;
}
#endif
#endif

#ifdef SQL_TOOL_WEB

int serve(Database& db, sqlweb::WebOptions options)
{
    try {
        sqlweb::WebServer server(db, options);
        std::signal(SIGINT, requestStop);
        std::signal(SIGTERM, requestStop);
        // Said once the sockets are bound: scripts wait for this line before they connect.
        server.run([] { return stopRequested != 0; }, [&] {
            std::printf("sql: serving %s on %s://%s:%u/ (%s)\n", db.path().string().c_str(),
                        options.tlsCertificate.empty() ? "http" : "https", options.host.c_str(), unsigned(options.port),
                        howToStop().c_str());
            if (options.token.empty() && options.host != "127.0.0.1" && options.host != "localhost" && options.host != "::1")
                std::printf(
                    "sql: warning: no --token is set; anyone who can reach this address can change the data\n");
            std::fflush(stdout);
            serving();
        });
    } catch (const std::exception& e) {
        std::fprintf(stderr, "sql: %s\n", e.what());
        return kStatementError;
    }
    return kOk;
}
#endif

}  // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    // The manifest (sql.manifest) makes UTF-8 the code page of the process. The console reads and shows UTF-8 too,
    // until the tool ends.
    static const UINT inputCodePage = GetConsoleCP(), outputCodePage = GetConsoleOutputCP();
    if (inputCodePage != 0) {
        SetConsoleCP(CP_UTF8);
        SetConsoleOutputCP(CP_UTF8);
        std::atexit([] {
            SetConsoleCP(inputCodePage);
            SetConsoleOutputCP(outputCodePage);
        });
    }
#endif
    Settings settings;
    std::string path;
    std::vector<std::string> batches;
    bool interactive = false;
    bool readOnly = false;
    bool modeGiven = false;
    int listenPort = 0;
    int tdsPort = 0;
    std::string host = "127.0.0.1";
    std::string publicDir;
    std::string token, authorization, socketPath = "/api/v1/ws/sql", unixSocket, reportsDir;
    std::string tlsCertificate, tlsKey, caFile;
    std::string importFile, exportFile;
    bool insecure = false;
    bool daemon = false;
    long statementTimeoutSeconds = 300;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto value = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "sql: %s needs a value\n", flag);
                std::exit(kUsageError);
            }
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            std::fputs(kUsage, stdout);
            return kOk;
        } else if (arg == "-c") {
            batches.emplace_back(value("-c"));
        } else if (arg == "-f") {
            const char* file = value("-f");
            std::string text;
            if (!readAll(file, text)) {
                std::fprintf(stderr, "sql: cannot read %s\n", file);
                return kUsageError;
            }
            batches.push_back(std::move(text));
        } else if (arg == "-i") {
            interactive = true;
        } else if (arg == "--mode") {
            const std::string_view mode = value("--mode");
            modeGiven = true;
            if (mode == "table")
                settings.mode = Mode::Table;
            else if (mode == "csv")
                settings.mode = Mode::Csv;
            else if (mode == "list")
                settings.mode = Mode::List;
            else {
                std::fprintf(stderr, "sql: --mode wants table, csv or list\n");
                return kUsageError;
            }
        } else if (arg == "--no-header") {
            settings.headers = false;
        } else if (arg == "--readonly") {
            readOnly = true;
        } else if (arg == "--import") {
            importFile = value("--import");
        } else if (arg == "--export") {
            exportFile = value("--export");
        } else if (arg == "--listen") {
            const std::string_view text = value("--listen");
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), listenPort);
            if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() ||
                listenPort < 1 || listenPort > 65535) {
                std::fprintf(stderr, "sql: --listen wants a port from 1 to 65535\n");
                return kUsageError;
            }
        } else if (arg == "--tds") {
            const std::string_view text = value("--tds");
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), tdsPort);
            if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || tdsPort < 1 || tdsPort > 65535) {
                std::fprintf(stderr, "sql: --tds wants a port from 1 to 65535\n");
                return kUsageError;
            }
        } else if (arg == "--host") {
            host = value("--host");
        } else if (arg == "--public") {
            publicDir = value("--public");
        } else if (arg == "--token") {
            token = value("--token");
        } else if (arg == "--auth") {
            authorization = value("--auth");
        } else if (arg == "--ws-path") {
            socketPath = value("--ws-path");
        } else if (arg == "--unix") {
            unixSocket = value("--unix");
        } else if (arg == "--statement-timeout") {
            const std::string_view text = value("--statement-timeout");
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), statementTimeoutSeconds);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || statementTimeoutSeconds < 0) {
                std::fprintf(stderr, "sql: --statement-timeout wants a number of seconds, 0 or more\n");
                return kUsageError;
            }
        } else if (arg == "--reports") {
            reportsDir = value("--reports");
#ifdef SQL_TOOL_WEB
            if (!sqlweb::hasReports()) {
                std::fprintf(stderr, "sql: this build has no report features (SQL_WITH_REPORTS is off)\n");
                return kUsageError;
            }
#endif
        } else if (arg == "--tls-cert") {
            tlsCertificate = value("--tls-cert");
        } else if (arg == "--tls-key") {
            tlsKey = value("--tls-key");
        } else if (arg == "--ca") {
            caFile = value("--ca");
        } else if (arg == "--insecure") {
            insecure = true;
        } else if (arg == "--daemon") {
            daemon = true;
        } else if (arg == "--pid-file") {
#if defined(SQL_TOOL_WEB) || defined(SQL_TOOL_TDS)
            pidFile = value("--pid-file");
#else
            value("--pid-file");
            std::fprintf(stderr, "sql: this build serves nothing (--pid-file)\n");
            return kUsageError;
#endif
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "sql: unknown option: %s\n\n", argv[i]);
            std::fputs(kUsage, stderr);
            return kUsageError;
        } else if (path.empty()) {
            path = arg;
        } else {
            std::fprintf(stderr, "sql: unexpected argument: %s\n", argv[i]);
            return kUsageError;
        }
    }

    if (path.empty()) {
        std::fputs(kUsage, stderr);
        return kUsageError;
    }
#ifndef SQL_TOOL_WEB
    if (listenPort != 0) {
        std::fprintf(stderr, "sql: this build has no web interface\n");
        return kUsageError;
    }
#endif
#ifndef SQL_TOOL_TDS
    if (tdsPort != 0) {
        std::fprintf(stderr, "sql: this build has no TDS server (it needs SQL_DIALECT=mssql)\n");
        return kUsageError;
    }
#endif
    // Piped batches default to something a script can parse.
    if (!modeGiven && !batches.empty())
        settings.mode = Mode::List;

    if (tlsCertificate.empty() != tlsKey.empty()) {
        std::fprintf(stderr, "sql: --tls-cert and --tls-key go together\n");
        return kUsageError;
    }
    const bool remote = path.rfind("ws://", 0) == 0 || path.rfind("wss://", 0) == 0 || path.rfind("unix://", 0) == 0;
    if (remote && listenPort != 0) {
        std::fprintf(stderr, "sql: --listen serves a database file; %s is a remote database\n", path.c_str());
        return kUsageError;
    }
    if (remote && tdsPort != 0) {
        std::fprintf(stderr, "sql: --tds serves a database file; %s is a remote database\n", path.c_str());
        return kUsageError;
    }
    if (remote && !(importFile.empty() && exportFile.empty())) {
        std::fprintf(stderr, "sql: --import and --export need a database file; %s is a remote database\n", path.c_str());
        return kUsageError;
    }
#if defined(SQL_TOOL_WEB) || defined(SQL_TOOL_TDS)
    if (!pidFile.empty() && listenPort == 0 && tdsPort == 0) {
        std::fprintf(stderr, "sql: --pid-file needs --listen or --tds\n");
        return kUsageError;
    }
    // Relative to the directory the tool started in, as the other paths are.
    if (!pidFile.empty() && std::filesystem::path(pidFile).is_relative())
        pidFile = (std::filesystem::current_path() / pidFile).string();
#endif
    if (daemon) {
#if defined(_WIN32) || !(defined(SQL_TOOL_WEB) || defined(SQL_TOOL_TDS))
        std::fprintf(stderr, "sql: this build cannot serve in the background (--daemon)\n");
        return kUsageError;
#else
        if (listenPort == 0 && tdsPort == 0) {
            std::fprintf(stderr, "sql: --daemon needs --listen or --tds\n");
            return kUsageError;
        }
        if (interactive) {
            std::fprintf(stderr, "sql: --daemon and -i do not go together\n");
            return kUsageError;
        }
        const int parent = daemonize();
        if (parent != -1)
            return parent;
#endif
    }
    Database db;
    try {
        if (remote) {
            RemoteOptions options;
            options.readOnly(readOnly).token(token).authorization(authorization).caFile(caFile).insecureSkipVerify(insecure);
            db = Database::connect(path, options);
        } else {
            db = Database::configure().readOnly(readOnly).createIfMissing(!readOnly).allowAttach(listenPort == 0 && tdsPort == 0).open(path);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "sql: %s\n", e.what());
        return kStatementError;
    }

    int status = kOk;
    if (!convert(db, importFile, true))
        return kStatementError;
    for (const std::string& batch : batches) {
        if (!run(db, settings, batch))
            status = kStatementError;
    }
    if (!convert(db, exportFile, false))
        return kStatementError;
#ifdef SQL_TOOL_TDS
    std::unique_ptr<tds::Server> tdsServer;
    if (tdsPort != 0) {
        tds::ServerOptions options;
        options.host = host;
        options.port = static_cast<std::uint16_t>(tdsPort);
        options.readOnly = readOnly;
        options.password = token;
        options.tlsCertificate = tlsCertificate;
        options.tlsKey = tlsKey;
        try {
            tdsServer = std::make_unique<tds::Server>(db, options);
            tdsServer->start();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "sql: --tds: %s\n", e.what());
            return kStatementError;
        }
        std::signal(SIGINT, requestStop);
        std::signal(SIGTERM, requestStop);
        // Said once the socket is bound: scripts wait for this line before they connect.
        std::printf("sql: serving %s over TDS on %s:%u (%s)\n", db.path().string().c_str(), host.c_str(),
                    unsigned(tdsServer->port()), howToStop().c_str());
        if (token.empty() && host != "127.0.0.1" && host != "localhost" && host != "::1")
            std::printf("sql: warning: no --token is set; anyone who can reach this address can change the data\n");
        std::fflush(stdout);
        if (listenPort == 0) {
            serving();
            while (stopRequested == 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            stopping();
            tdsServer->stop();
            return status;
        }
    }
#endif
#ifdef SQL_TOOL_WEB
    if (listenPort != 0) {
        sqlweb::WebOptions options;
        options.host = host;
        options.port = static_cast<std::uint16_t>(listenPort);
        options.readOnly = readOnly;
        options.socketPath = socketPath;
        options.unixSocket = unixSocket;
        options.reportsDir = reportsDir;
        options.statementTimeout = std::chrono::seconds(statementTimeoutSeconds);
        options.tlsCertificate = tlsCertificate;
        options.tlsKey = tlsKey;
        options.token = token;
#ifdef SQL_TOOL_TDS
        if (tdsServer) {
            options.tdsPort = tdsServer->port();
            options.tdsTls = !tlsCertificate.empty();
        }
#endif
        if (!publicDir.empty()) {
            options.publicDir = publicDir;
            options.publicDirOverridden = true;
        }
        const int served = serve(db, std::move(options));
        stopping();
        return served != kOk ? served : status;
    }
#endif
    if ((batches.empty() && importFile.empty() && exportFile.empty()) || interactive)
        prompt(db, settings);
    return status;
}

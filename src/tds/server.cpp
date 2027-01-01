// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libsql -- the TDS server (include/sql/tds/server.hpp). The connections live on one net::IoLoop thread; a request
// runs on a worker of a sched::ThreadPool with the handle of its connection, and its reply goes back to the loop. The
// requests of a connection whose transaction holds the writer slot run on threads of their own (see Lane).

#include "sql/tds/server.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "net/io_loop.hpp"
#include "sched/thread_pool.hpp"
#include "sql/error.hpp"
#include "sys/net.hpp"
#include "tds/protocol.hpp"

#if SQL_TDS_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "http/internal/tls_stream.hpp"
#endif

namespace sql::tds {

namespace {

/// The largest request that a client may send: a bigger one closes the connection.
constexpr std::size_t kMaxRequest = 64u << 20;
/// Requests that may wait while one runs (a client sends one at a time): more close the connection.
constexpr std::size_t kMaxWaiting = 16;

/// CurCmd of a DONE token for a SELECT.
constexpr std::uint16_t kSelectCommand = 0xC1;

struct Message
{
    std::uint8_t type = 0;
    std::uint8_t status = 0;  ///< of the first packet: RESETCONNECTION
    std::vector<std::uint8_t> payload;
};

/// A parameter of a declaration list: "@a INT, @b NVARCHAR(10) OUTPUT".
struct Declared
{
    std::string name, type;
    bool output = false;
};

std::string lower(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string_view trim(std::string_view s)
{
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.remove_suffix(1);
    return s;
}

std::vector<Declared> parseDeclarations(std::string_view text)
{
    std::vector<Declared> out;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const char c = i < text.size() ? text[i] : ',';
        if (c == '(')
            ++depth;
        else if (c == ')')
            --depth;
        if (c != ',' || depth > 0)
            continue;
        std::string_view part = trim(text.substr(start, i - start));
        start = i + 1;
        if (part.empty())
            continue;
        Declared d;
        std::size_t space = 0;
        while (space < part.size() && !std::isspace(static_cast<unsigned char>(part[space])))
            ++space;
        d.name = std::string(part.substr(0, space));
        std::string_view type = trim(part.substr(space));
        for (const char* word : {"output", "out"}) {
            const std::size_t n = std::strlen(word);
            if (type.size() > n && lower(type.substr(type.size() - n)) == word &&
                std::isspace(static_cast<unsigned char>(type[type.size() - n - 1]))) {
                d.output = true;
                type = trim(type.substr(0, type.size() - n));
                break;
            }
        }
        d.type = std::string(type);
        out.push_back(std::move(d));
    }
    return out;
}

/// The name of a procedure without brackets and in lower case: "[dbo].[sp_executesql]" -> "dbo.sp_executesql".
std::string procedureKey(std::string_view name)
{
    std::string out;
    for (const char c : name) {
        if (c != '[' && c != ']')
            out += char(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

/// True when `key` names the system procedure `name`, alone or with a schema or database.
bool isSystem(const std::string& key, std::string_view name)
{
    return key == name || (key.size() > name.size() && key.compare(key.size() - name.size(), name.size(), name) == 0 &&
                           key[key.size() - name.size() - 1] == '.');
}

/// A procedure name that can go into the text of a batch as it is.
bool plainName(std::string_view name)
{
    if (name.empty() || name.size() > 512)
        return false;
    for (const char c : name) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '[' || c == ']' ||
              c == '#' || c == '@' || c == '$' || c == ' ' || static_cast<unsigned char>(c) >= 0x80))
            return false;
    }
    return true;
}

struct ErrorInfo
{
    std::int32_t number = 50000;
    std::uint8_t severity = 16;
    std::string message;
};

/// The Transact-SQL number of an error, as the engine's TRY ... CATCH gives it (scriptError in tsql_script.inc).
ErrorInfo errorInfo(const std::exception& e)
{
    ErrorInfo info;
    info.message = e.what();
    if (const auto* error = dynamic_cast<const Error*>(&e)) {
        switch (error->code()) {
            case ErrorCode::ConstraintViolation:
                info.number = error->constraint() == Constraint::NotNull ? 515
                              : error->constraint() == Constraint::PrimaryKey || error->constraint() == Constraint::Unique
                                  ? 2627
                                  : 547;
                break;
            case ErrorCode::NoSuchTable: info.number = 208; break;
            case ErrorCode::NoSuchColumn: info.number = 207; break;
            case ErrorCode::SyntaxError: info.number = 102; break;
            case ErrorCode::TypeMismatch: info.number = 245; break;
            case ErrorCode::Interrupted: info.number = 3617; break;
            default: break;
        }
    }
    if (info.number == 50000 && info.message.rfind("Divide by zero", 0) == 0)
        info.number = 8134;
    return info;
}

#if SQL_TDS_TLS
/// TLS over memory: the bytes from the client go in, and the bytes for the client come out. In TDS 7 the handshake
/// travels inside PRELOGIN packets, so no socket can be handed to the TLS layer.
class Tls
{
public:
    /// `strict`: TDS 8.0, where TLS comes first and wraps every byte; else the handshake of TDS 7 in PRELOGIN.
    Tls(SSL_CTX* context, bool strict) : ssl_(SSL_new(context), SSL_free)
    {
        BIO* input = BIO_new(BIO_s_mem());
        BIO* output = BIO_new(BIO_s_mem());
        BIO_set_mem_eof_return(input, -1);
        BIO_set_mem_eof_return(output, -1);
        SSL_set_bio(ssl_.get(), input, output);
        // TDS 7: TLS 1.2. Its clients do not expect what TLS 1.3 sends after the handshake (session tickets).
        if (!strict) {
            SSL_set_max_proto_version(ssl_.get(), TLS1_2_VERSION);
            SSL_set_options(ssl_.get(), SSL_OP_NO_TICKET);
        }
        SSL_set_accept_state(ssl_.get());
    }

    void put(const std::uint8_t* data, std::size_t size)
    {
        if (size)
            BIO_write(SSL_get_rbio(ssl_.get()), data, int(size));
    }
    /// 1 when the handshake is complete, 0 when it needs more bytes, -1 when it failed.
    int handshake()
    {
        const int result = SSL_do_handshake(ssl_.get());
        if (result == 1)
            return 1;
        const int error = SSL_get_error(ssl_.get(), result);
        ERR_clear_error();
        return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ? 0 : -1;
    }
    /// The bytes that wait for the client.
    void take(std::vector<std::uint8_t>& out)
    {
        BIO* output = SSL_get_wbio(ssl_.get());
        const std::size_t pending = BIO_ctrl_pending(output);
        const std::size_t at = out.size();
        out.resize(at + pending);
        const int n = pending ? BIO_read(output, out.data() + at, int(pending)) : 0;
        out.resize(at + std::size_t(n > 0 ? n : 0));
    }
    /// Decrypts what put() gave into ¤plain¤. False when the stream is broken or closed.
    bool decrypt(std::vector<std::uint8_t>& plain)
    {
        std::uint8_t buffer[16384];
        for (;;) {
            const int n = SSL_read(ssl_.get(), buffer, int(sizeof buffer));
            if (n > 0) {
                plain.insert(plain.end(), buffer, buffer + n);
                continue;
            }
            const int error = SSL_get_error(ssl_.get(), n);
            ERR_clear_error();
            return error == SSL_ERROR_WANT_READ;
        }
    }
    std::vector<std::uint8_t> encrypt(const std::vector<std::uint8_t>& plain)
    {
        std::vector<std::uint8_t> out;
        if (!plain.empty() && SSL_write(ssl_.get(), plain.data(), int(plain.size())) <= 0)
            ERR_clear_error();
        take(out);
        return out;
    }

private:
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl_;
};

/// ALPN: "tds/8.0" when the client offers it (TDS 8.0), else none.
int selectTds(SSL*, const unsigned char** out, unsigned char* outLength, const unsigned char* in, unsigned inLength, void*)
{
    static const unsigned char kTds8[] = {7, 't', 'd', 's', '/', '8', '.', '0'};
    unsigned char* selected = nullptr;
    if (SSL_select_next_proto(&selected, outLength, kTds8, sizeof kTds8, in, inLength) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_NOACK;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}
#else
class Tls
{
};
#endif

/// Threads for the requests of the connections whose transaction holds the writer slot. All workers of the pool can
/// wait for that slot, and it frees only when the next request of its holder commits or rolls back. A request here
/// takes an idle thread or a new one, so it never waits behind a request that waits for the slot.
class Lane
{
public:
    ~Lane() { shutdown(); }

    void post(std::function<void()> task)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
        // A libnosql store has a single writer slot, so one worker thread suffices
        // and avoids the unlocked-window thread-spawn race.
        if (threads_.empty())
            threads_.emplace_back([this] { work(); });
        else
            wake_.notify_one();
    }

    /// Runs the tasks that wait, then joins the threads. Call from the owning thread.
    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_)
            t.join();
        threads_.clear();
    }

private:
    void work()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (!tasks_.empty()) {
                std::function<void()> task = std::move(tasks_.front());
                tasks_.pop_front();
                lock.unlock();
                task();
                lock.lock();
            } else if (stopping_) {
                return;
            } else {
                ++idle_;
                wake_.wait(lock);
                --idle_;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> threads_;
    std::size_t idle_ = 0;
    bool stopping_ = false;
};

}  // namespace

struct Session;

struct Server::Impl
{
    Impl(Database& database, ServerOptions o) : db(database), options(std::move(o)) {}

    Database& db;
    ServerOptions options;
    std::string databaseName;
    net::IoLoop loop;
    std::thread thread;
    std::unique_ptr<sched::ThreadPool> pool;
    std::unique_ptr<Lane> lane;
    std::unique_ptr<net::TcpListener> listener;
    std::unordered_set<std::shared_ptr<Session>> sessions;  ///< loop thread only
#if SQL_TDS_TLS
    http::internal::TlsContext tls;
#endif
    std::uint16_t nextSpid = 51;
    std::uint16_t port = 0;
    bool running = false;
};

/// One connection. The loop thread owns it, except for the fields of a request (see busy), which the worker owns while
/// it runs.
struct Session : std::enable_shared_from_this<Session>
{
    enum class State
    {
        Prelogin,
        Login,
        Ready,
    };

    Session(Server::Impl& s, std::shared_ptr<net::TcpConnection> c, std::uint16_t id)
        : server(s), conn(std::move(c)), spid(id)
    {}

    Server::Impl& server;
    std::shared_ptr<net::TcpConnection> conn;
    const std::uint16_t spid;
    State state = State::Prelogin;
    std::size_t packetSize = 4096;

    // Encryption: none, the handshake (in PRELOGIN packets), or every byte through TLS.
    enum class Crypt
    {
        None,
        Handshake,
        Active,
    };
    Crypt crypt = Crypt::None;
    bool loginOnly = false;  ///< the client asked for no encryption: TLS ends after LOGIN7
    bool switched = false;   ///< the handshake ended: the bytes after its last packet are TLS records
    std::unique_ptr<Tls> tls;

    // Reading.
    std::vector<std::uint8_t> in;  ///< bytes not yet framed into packets
    Message partial;               ///< the packets of a message so far
    bool assembling = false;
    std::deque<Message> waiting;   ///< messages that came while a request ran

    // Writing.
    std::deque<std::vector<std::uint8_t>> out;
    bool writing = false;
    bool closeAfterWrite = false;
    bool closed = false;

    // The request. While busy, the worker owns these.
    bool busy = false;
    std::atomic<bool> attention{false};
    Database db;
    Message request;
    std::vector<std::string> messages;  ///< PRINT and RAISERROR below severity 11
    struct Prepared
    {
        std::string text, declarations;
    };
    std::unordered_map<std::int32_t, Prepared> prepared;
    std::int32_t nextHandle = 1;
    std::uint64_t transaction = 0;  ///< the descriptor of the transaction that the client was told about
    std::size_t lastDone = SIZE_MAX;  ///< where the last DONE token of the reply starts

    // ------------------------------------------------------------ loop thread ---

    void read()
    {
        auto self = shared_from_this();
        conn->asyncRead(nullptr, 0, [self](net::IoResult r) {
            if (self->closed)
                return;
            if (!r.ok || r.bytes == 0) {
                self->close();
                return;
            }
            if (!self->receive(r.data, r.bytes)) {
                self->close();
                return;
            }
            if (!self->closed)
                self->read();
        });
    }

    /// Bytes from the socket. False for a broken stream.
    bool receive(const std::uint8_t* data, std::size_t size)
    {
#if SQL_TDS_TLS
        if (state == State::Prelogin && crypt == Crypt::None && server.tls && in.empty() && size && data[0] == 0x16) {
            // A TLS record (a handshake) where a PRELOGIN packet would be: TDS 8.0, TLS first.
            tls = std::make_unique<Tls>(server.tls.get(), true);
            crypt = Crypt::Active;
        }
        if (crypt == Crypt::Active) {
            tls->put(data, size);
            const bool ok = tls->decrypt(in);
            // The records that reading made: the handshake of TDS 8.0, an alert.
            std::vector<std::uint8_t> records;
            tls->take(records);
            if (!records.empty()) {
                out.push_back(std::move(records));
                flush();
            }
            return ok && frame();
        }
#endif
        in.insert(in.end(), data, data + size);
        return frame();
    }

    /// Takes the complete packets out of `in`. False for a stream that is not TDS.
    bool frame()
    {
        std::size_t at = 0;
        while (in.size() - at >= kHeaderSize) {
            const std::uint8_t* h = in.data() + at;
            const std::size_t length = std::size_t(h[2]) << 8 | h[3];
            if (length < kHeaderSize)
                return false;
            if (in.size() - at < length)
                break;
            const std::uint8_t type = h[0], status = h[1];
            if (type == kAttention) {
                onAttention();
            } else {
                if (!assembling) {
                    partial = Message();
                    partial.type = type;
                    partial.status = status;
                    assembling = true;
                }
                if (partial.payload.size() + length > kMaxRequest)
                    return false;
                partial.payload.insert(partial.payload.end(), h + kHeaderSize, h + length);
                if (status & kEndOfMessage) {
                    assembling = false;
                    if (!(status & kIgnore))
                        dispatch(std::move(partial));
                    if (closed)
                        return true;
                }
            }
            at += length;
#if SQL_TDS_TLS
            if (switched) {
                // The handshake is complete: what follows its last packet is encrypted.
                switched = false;
                std::vector<std::uint8_t> rest(in.begin() + std::ptrdiff_t(at), in.end());
                in.clear();
                at = 0;
                tls->put(rest.data(), rest.size());
                if (!tls->decrypt(in))
                    return false;
            }
#endif
        }
        in.erase(in.begin(), in.begin() + std::ptrdiff_t(at));
        return true;
    }

    void dispatch(Message m)
    {
        if (busy || !waiting.empty()) {
            if (waiting.size() >= kMaxWaiting) {
                close();
                return;
            }
            waiting.push_back(std::move(m));
        } else
            process(std::move(m));
    }

    void onAttention()
    {
        if (busy) {
            attention = true;
            db.interrupt();
            return;
        }
        std::vector<std::uint8_t> reply;
        TokenWriter(reply).done(kDone, kDoneAttention, 0, 0);
        send(reply);
    }

    void process(Message m)
    {
        switch (state) {
            case State::Prelogin:
                if (m.type == kPrelogin) {
                    Prelogin p;
                    if (!parsePrelogin(m.payload.data(), m.payload.size(), p)) {
                        close();
                        return;
                    }
                    state = State::Login;
#if SQL_TDS_TLS
                    if (crypt == Crypt::Active) {
                        // TDS 8.0: the connection is encrypted already.
                        send(preloginReply(kEncryptNotSupported));
                        return;
                    }
                    if (server.tls && p.encryption != kEncryptNotSupported) {
                        // A client that asks for no encryption still encrypts its login (ENCRYPT_OFF).
                        send(preloginReply(p.encryption == kEncryptOff ? kEncryptOff : kEncryptOn));
                        tls = std::make_unique<Tls>(server.tls.get(), false);
                        crypt = Crypt::Handshake;
                        loginOnly = p.encryption == kEncryptOff;
                        return;
                    }
#endif
                    send(preloginReply(kEncryptNotSupported));
                    return;
                }
                if (m.type == kLogin7) {
                    login(m);
                    return;
                }
                close();
                return;
            case State::Login:
#if SQL_TDS_TLS
                if (crypt == Crypt::Handshake && m.type == kPrelogin) {
                    handshake(m);
                    return;
                }
#endif
                if (m.type == kLogin7 && crypt != Crypt::Handshake)
                    login(m);
                else
                    close();
                return;
            case State::Ready:
                if (m.type == kSqlBatch || m.type == kRpc || m.type == kTransaction || m.type == kBulkLoad) {
                    run(std::move(m));
                    return;
                }
                close();
                return;
        }
    }

#if SQL_TDS_TLS
    /// A part of the TLS handshake, which travels in PRELOGIN packets both ways.
    void handshake(const Message& m)
    {
        tls->put(m.payload.data(), m.payload.size());
        const int result = tls->handshake();
        std::vector<std::uint8_t> records;
        tls->take(records);
        if (!records.empty()) {
            std::vector<std::uint8_t> packets;
            appendPackets(packets, kPrelogin, records.data(), records.size(), packetSize, spid);
            out.push_back(std::move(packets));
            flush();
        }
        if (result < 0) {
            closeAfterWrite = true;
            flush();
        } else if (result == 1) {
            crypt = Crypt::Active;
            switched = true;
        }
    }
#endif

    void refuseLogin(std::int32_t number, const std::string& text)
    {
        std::vector<std::uint8_t> reply;
        TokenWriter w(reply);
        w.message(true, number, 1, 14, text, server.options.serverName);
        w.done(kDone, kDoneError, 0, 0);
        closeAfterWrite = true;  // before send(): a write can complete inside it
        send(reply);
    }

    void login(const Message& m)
    {
        Login7 l;
        if (!parseLogin7(m.payload.data(), m.payload.size(), l)) {
            close();
            return;
        }
        if (loginOnly) {
            // The reply, and all that follows, is not encrypted.
            crypt = Crypt::None;
            tls.reset();
        }
        if (l.tdsVersion == kTds80)
            l.tdsVersion = kTds74;
        if (l.tdsVersion < kTds72) {
            refuseLogin(18456, "The server speaks TDS 7.2 and later: the client asked for an older version.");
            return;
        }
        if (l.integratedSecurity) {
            refuseLogin(18452, "Login failed. The server does not accept Windows authentication: use a SQL login.");
            return;
        }
        if (!server.options.password.empty() && l.password != server.options.password) {
            refuseLogin(18456, "Login failed for user '" + l.userName + "'.");
            return;
        }
        try {
            db = server.options.readOnly ? server.db.openReader() : server.db.openHandle();
        } catch (const std::exception& e) {
            refuseLogin(4060, std::string("Cannot open the database: ") + e.what());
            return;
        }
        hookMessages();
        const std::uint32_t version = std::min(l.tdsVersion, kTds74);
        packetSize = l.packetSize == 0 ? 4096 : std::clamp<std::size_t>(l.packetSize, kMinPacketSize, kMaxPacketSize);

        std::vector<std::uint8_t> reply;
        TokenWriter w(reply);
        w.envChange(kEnvDatabase, server.databaseName, "master");
        w.message(false, 5701, 2, 0, "Changed database context to '" + server.databaseName + "'.",
                  server.options.serverName);
        w.envChangeBinary(kEnvCollation, kCollation, sizeof kCollation, nullptr, 0);
        w.envChange(kEnvLanguage, "us_english", "");
        w.loginAck(version, "Microsoft SQL Server");
        w.envChange(kEnvPacketSize, std::to_string(packetSize), std::to_string(packetSize));
        if (l.featureExtension)
            w.featureExtAck();
        w.done(kDone, kDoneFinal, 0, 0);
        send(reply);
        state = State::Ready;
    }

    void hookMessages()
    {
        db.setMessageHook([this](std::string_view text) { messages.emplace_back(text); });
    }

    void run(Message m)
    {
        busy = true;
        request = std::move(m);
        auto self = shared_from_this();
        if (db.holdsWriter()) {
            server.lane->post([self] { self->execute(); });
            return;
        }
        if (!server.pool->tryEnqueue([self] { self->execute(); })) {
            busy = false;
            std::vector<std::uint8_t> reply;
            TokenWriter w(reply);
            w.message(true, 50000, 1, 16, "The server is busy: too many requests wait.", server.options.serverName);
            w.done(kDone, kDoneError, 0, 0);
            send(reply);
        }
    }

    /// The reply of the request has come from the worker.
    void finished(std::vector<std::uint8_t> reply)
    {
        busy = false;
        if (closed)
            return;
        if (attention.exchange(false)) {
            reply.clear();
            TokenWriter(reply).done(kDone, kDoneAttention, 0, 0);
        }
        send(reply);
        while (!busy && !closed && !waiting.empty()) {
            Message m = std::move(waiting.front());
            waiting.pop_front();
            process(std::move(m));
        }
    }

    void send(const std::vector<std::uint8_t>& payload)
    {
        std::vector<std::uint8_t> packets;
        packets.reserve(payload.size() + (payload.size() / (packetSize - kHeaderSize) + 1) * kHeaderSize);
        appendPackets(packets, kReply, payload.data(), payload.size(), packetSize, spid);
#if SQL_TDS_TLS
        if (crypt == Crypt::Active)
            packets = tls->encrypt(packets);
#endif
        out.push_back(std::move(packets));
        flush();
    }

    void flush()
    {
        if (writing || closed)
            return;
        if (out.empty()) {
            if (closeAfterWrite)
                close();
            return;
        }
        writing = true;
        auto self = shared_from_this();
        const std::vector<std::uint8_t>& front = out.front();
        conn->asyncWrite(front.data(), front.size(), [self](net::IoResult r) {
            self->writing = false;
            if (self->closed)
                return;
            self->out.pop_front();
            if (!r.ok) {
                self->close();
                return;
            }
            self->flush();
        });
    }

    void close()
    {
        if (closed)
            return;
        closed = true;
        if (busy)
            db.interrupt();
        conn->close();
        server.sessions.erase(shared_from_this());
    }

    // ---------------------------------------------------------- worker thread ---

    void execute()
    {
        std::vector<std::uint8_t> reply;
        TokenWriter w(reply);
        lastDone = SIZE_MAX;
        try {
            if (request.status & (kResetConnection | kResetConnectionSkipTran))
                reset(w);
            switch (request.type) {
                case kSqlBatch: {
                    std::string text;
                    if (!parseSqlBatch(request.payload.data(), request.payload.size(), text))
                        fail(w, 50000, "The SQL batch is malformed.");
                    else
                        batch(w, text, {}, kDone);
                    break;
                }
                case kRpc: rpc(w); break;
                case kTransaction: transactionRequest(w); break;
                default: fail(w, 50000, "The server does not take bulk loads: use INSERT."); break;
            }
        } catch (const std::exception& e) {
            const ErrorInfo info = errorInfo(e);
            fail(w, info.number, info.message);
        }
        // The last DONE of the reply has no MORE.
        if (lastDone == SIZE_MAX)
            w.done(kDone, kDoneFinal, 0, 0);
        else
            reply[lastDone + 1] = std::uint8_t(reply[lastDone + 1] & ~kDoneMore);
        request.payload = std::vector<std::uint8_t>();
        auto self = shared_from_this();
        if (!server.loop.tryPost([self, reply = std::move(reply)]() mutable { self->finished(std::move(reply)); }))
            server.loop.postControl([self, reply = std::move(reply)]() mutable { self->finished(std::move(reply)); });
    }

    /// A DONE token with MORE: execute() takes MORE away from the last one.
    void done(TokenWriter& w, std::uint8_t token, std::uint16_t status, std::uint16_t command, std::uint64_t rows)
    {
        lastDone = w.size();
        w.done(token, std::uint16_t(status | kDoneMore), command, rows);
    }

    void fail(TokenWriter& w, std::int32_t number, const std::string& text)
    {
        flushMessages(w);
        w.message(true, number, 1, 16, text, server.options.serverName);
        done(w, kDone, kDoneError, 0, 0);
    }

    void flushMessages(TokenWriter& w)
    {
        for (const std::string& m : messages)
            w.message(false, 0, 1, 0, m, server.options.serverName);
        messages.clear();
    }

    /// ENVCHANGE for a transaction that began or ended in the request.
    void transactionChange(TokenWriter& w, bool before, bool rolledBack)
    {
        const bool after = db.inTransaction();
        std::uint8_t descriptor[8];
        if (before && !after) {
            std::memcpy(descriptor, &transaction, 8);
            w.envChangeBinary(rolledBack ? kEnvRollbackTransaction : kEnvCommitTransaction, nullptr, 0, descriptor, 8);
        } else if (!before && after) {
            ++transaction;
            std::memcpy(descriptor, &transaction, 8);
            w.envChangeBinary(kEnvBeginTransaction, descriptor, 8, nullptr, 0);
        }
    }

    /// Runs `text` and writes its result sets. False when it failed (the error is written).
    bool batch(TokenWriter& w, std::string_view text, const NamedParams& params, std::uint8_t doneToken,
               std::vector<Result>* all = nullptr)
    {
        const bool before = db.inTransaction();
        std::vector<Result> results;
        try {
            results = db.execAll(text, params);
        } catch (const Error& e) {
            // A batch of statements that the engine reads with no effect (USE, SET NOCOUNT ON), or of none: SQL Server
            // runs it without a result, and clients send such batches when they connect.
            if (!(e.code() == ErrorCode::SyntaxError && std::string_view(e.what()) == "no statement to run")) {
                transactionChange(w, before, true);
                const ErrorInfo info = errorInfo(e);
                fail(w, info.number, info.message);
                return false;
            }
        } catch (const std::exception& e) {
            transactionChange(w, before, true);
            const ErrorInfo info = errorInfo(e);
            fail(w, info.number, info.message);
            return false;
        }
        flushMessages(w);
        transactionChange(w, before, false);
        if (all) {
            *all = std::move(results);
            return true;
        }
        write(w, results, results.size(), doneToken);
        return true;
    }

    void write(TokenWriter& w, const std::vector<Result>& results, std::size_t count, std::uint8_t doneToken)
    {
        for (std::size_t i = 0; i < count; ++i) {
            const Result& r = results[i];
            if (!r.columns().empty()) {
                const std::vector<Column> columns = describe(r);
                w.colMetadata(columns);
                for (const Row& row : r)
                    w.row(columns, row.begin(), row.size());
                done(w, doneToken, kDoneCount, kSelectCommand, r.size());
            } else {
                done(w, doneToken, r.changes() ? kDoneCount : kDoneFinal, 0, r.changes());
            }
        }
    }

    void reset(TokenWriter& w)
    {
        db = server.options.readOnly ? server.db.openReader() : server.db.openHandle();
        hookMessages();
        prepared.clear();
        w.envChangeBinary(kEnvResetConnection, nullptr, 0, nullptr, 0);
    }

    void transactionRequest(TokenWriter& w)
    {
        TransactionRequest t;
        if (!parseTransactionRequest(request.payload.data(), request.payload.size(), t)) {
            fail(w, 50000, "The transaction request is malformed.");
            return;
        }
        auto quoted = [](const std::string& name) {
            std::string result = " [";
            for (const char c : name) {
                result += c;
                if (c == ']')
                    result += ']';
            }
            return result + "]";
        };
        const std::string name = t.name.empty() ? std::string() : quoted(t.name);
        std::string text;
        switch (t.type) {
            case kTmBegin: text = "BEGIN TRANSACTION" + name; break;
            case kTmCommit: text = "COMMIT TRANSACTION"; break;
            case kTmRollback: text = "ROLLBACK TRANSACTION" + name; break;
            case kTmSave: text = "SAVE TRANSACTION" + name; break;
            default: fail(w, 50000, "The server does not take part in distributed transactions."); return;
        }
        const bool before = db.inTransaction();
        try {
            db.execAll(text);
        } catch (const std::exception& e) {
            transactionChange(w, before, true);
            const ErrorInfo info = errorInfo(e);
            fail(w, info.number, info.message);
            return;
        }
        transactionChange(w, before, t.type == kTmRollback);
        if (t.beginAfter)
            batch(w, "BEGIN TRANSACTION", {}, kDone);
        else
            done(w, kDone, kDoneFinal, 0, 0);
    }

    // ------------------------------------------------------------------- RPC ---

    void rpc(TokenWriter& w)
    {
        std::vector<RpcCall> calls;
        std::string error;
        if (!parseRpc(request.payload.data(), request.payload.size(), calls, error)) {
            fail(w, 8016, error);
            return;
        }
        for (RpcCall& call : calls) {
            if (!this->call(w, call))
                break;
        }
    }

    static std::string text(const Param* p)
    {
        return p && !p->value.isNull() ? p->value.toText() : std::string();
    }

    /// One call of an RPC message. False after an error that ends the message.
    bool call(TokenWriter& w, RpcCall& c)
    {
        std::uint16_t id = c.procId;
        const std::string key = procedureKey(c.name);
        if (!c.name.empty()) {
            const std::pair<const char*, std::uint16_t> known[] = {{"sp_executesql", kSpExecuteSql},
                                                                   {"sp_prepare", kSpPrepare},
                                                                   {"sp_execute", kSpExecute},
                                                                   {"sp_prepexec", kSpPrepExec},
                                                                   {"sp_unprepare", kSpUnprepare}};
            for (const auto& [name, procId] : known) {
                if (isSystem(key, name))
                    id = procId;
            }
            if (isSystem(key, "sp_reset_connection")) {
                reset(w);
                done(w, kDoneProc, kDoneFinal, 0, 0);
                return true;
            }
        }
        std::vector<Param>& p = c.params;
        auto param = [&](std::size_t i) -> Param* { return i < p.size() ? &p[i] : nullptr; };
        switch (id) {
            case 0: return procedure(w, c);
            case kSpExecuteSql: {
                // @stmt, then @params when it is there, then the values.
                const std::string statement = text(param(0));
                std::size_t first = 1;
                std::string declarations;
                if (p.size() > 1 && (p[1].name.empty() || lower(p[1].name) == "@params") &&
                    p[1].value.type() == Type::Text) {
                    declarations = text(param(1));
                    first = 2;
                }
                return executeSql(w, statement, declarations, p, first, nullptr);
            }
            case kSpPrepare:
            case kSpPrepExec: {
                // @handle OUTPUT, @params, @stmt, [@options | the values].
                if (p.size() < 3) {
                    fail(w, 201, "The procedure expects the parameters @handle, @params and @stmt.");
                    return false;
                }
                const std::int32_t handle = nextHandle++;
                prepared[handle] = Prepared{text(param(2)), text(param(1))};
                Param* handleParam = &p[0];
                handleParam->value = Value(std::int64_t(handle));
                if (id == kSpPrepare) {
                    w.returnStatus(0);
                    w.returnValue(0, handleParam->name, handleParam->type, handleParam->value);
                    done(w, kDoneProc, kDoneFinal, 0, 0);
                    return true;
                }
                return executeSql(w, prepared[handle].text, prepared[handle].declarations, p, 3, handleParam);
            }
            case kSpExecute: {
                const Param* h = param(0);
                const auto it = h && !h->value.isNull() ? prepared.find(std::int32_t(h->value.toInteger())) : prepared.end();
                if (it == prepared.end()) {
                    fail(w, 8179, "Could not find prepared statement with handle " + text(h) + ".");
                    return false;
                }
                const Prepared statement = it->second;
                return executeSql(w, statement.text, statement.declarations, p, 1, nullptr);
            }
            case kSpUnprepare: {
                const Param* h = param(0);
                if (h && !h->value.isNull())
                    prepared.erase(std::int32_t(h->value.toInteger()));
                w.returnStatus(0);
                done(w, kDoneProc, kDoneFinal, 0, 0);
                return true;
            }
            default:
                fail(w, 50000, "The server does not run the system procedure " + std::to_string(id) +
                                   " (server cursors and the like).");
                return false;
        }
    }

    /// sp_executesql, sp_prepexec and sp_execute: `statement` with the values p[first...]. `handle`: a parameter to
    /// give back as the first OUTPUT value (sp_prepexec).
    bool executeSql(TokenWriter& w, const std::string& statement, const std::string& declarations,
                    std::vector<Param>& p, std::size_t first, Param* handle)
    {
        const std::vector<Declared> declared = parseDeclarations(declarations);
        // Values by position take the names of the declarations.
        std::vector<std::size_t> outputs;
        NamedParams values;
        for (std::size_t i = first; i < p.size(); ++i) {
            if (p[i].name.empty() && i - first < declared.size())
                p[i].name = declared[i - first].name;
            if (p[i].name.empty()) {
                fail(w, 8178, "A parameter has no name and no declaration.");
                return false;
            }
            if (p[i].output)
                outputs.push_back(i);
            else
                values.emplace_back(p[i].name, p[i].value);
        }
        if (outputs.empty()) {
            const bool ok = batch(w, statement, values, kDoneInProc);
            if (ok) {
                w.returnStatus(0);
                if (handle)
                    w.returnValue(0, handle->name, handle->type, handle->value);
                done(w, kDoneProc, kDoneFinal, 0, 0);
            }
            return ok;
        }
        // OUTPUT values: the statement runs through sp_executesql in a batch that declares a variable for each, and
        // a last SELECT gives their values.
        NamedParams bound;
        bound.emplace_back("@__tds_statement", Value(statement));
        bound.emplace_back("@__tds_declarations", Value(declarations));
        std::string head, call = "EXEC sp_executesql @__tds_statement, @__tds_declarations", tail = "SELECT 0";
        for (std::size_t i = first; i < p.size(); ++i) {
            const std::string bind = "@__tds_" + std::to_string(i);
            bound.emplace_back(bind, p[i].value);
            if (p[i].output) {
                std::string type = sqlTypeName(p[i].type);
                for (const Declared& d : declared) {
                    if (lower(d.name) == lower(p[i].name))
                        type = d.type;
                }
                const std::string variable = "@__tds_out" + std::to_string(i);
                head += "DECLARE " + variable + " " + type + " = " + bind + ";\n";
                call += ", " + p[i].name + " = " + variable + " OUTPUT";
                tail += ", " + variable;
            } else {
                call += ", " + p[i].name + " = " + bind;
            }
        }
        return withOutputs(w, head + call + ";\n" + tail + ";", bound, p, outputs, handle, false);
    }

    /// A stored procedure by name: EXEC with a return status and the OUTPUT values.
    bool procedure(TokenWriter& w, RpcCall& c)
    {
        if (!plainName(c.name)) {
            fail(w, 2812, "Could not find stored procedure '" + c.name + "'.");
            return false;
        }
        NamedParams bound;
        std::vector<std::size_t> outputs;
        std::string head = "DECLARE @__tds_status INT;\n", call = "EXEC @__tds_status = " + c.name,
                    tail = "SELECT @__tds_status";
        for (std::size_t i = 0; i < c.params.size(); ++i) {
            const Param& p = c.params[i];
            const std::string bind = "@__tds_" + std::to_string(i);
            bound.emplace_back(bind, p.value);
            call += i == 0 ? " " : ", ";
            if (!p.name.empty())
                call += p.name + " = ";
            if (p.output) {
                const std::string variable = "@__tds_out" + std::to_string(i);
                head += "DECLARE " + variable + " " + sqlTypeName(p.type) + " = " + bind + ";\n";
                call += variable + " OUTPUT";
                tail += ", " + variable;
                outputs.push_back(i);
            } else {
                call += bind;
            }
        }
        return withOutputs(w, head + call + ";\n" + tail + ";", bound, c.params, outputs, nullptr, true);
    }

    /// Runs a batch whose last result set holds the return status and the OUTPUT values, and writes the other result
    /// sets, the status and the values.
    bool withOutputs(TokenWriter& w, const std::string& text, const NamedParams& bound, const std::vector<Param>& p,
                     const std::vector<std::size_t>& outputs, const Param* handle, bool status)
    {
        std::vector<Result> all;
        if (!batch(w, text, bound, kDoneInProc, &all))
            return false;
        if (all.empty() || all.back().size() != 1 || all.back().columns().size() != outputs.size() + 1) {
            fail(w, 50000, "The procedure gave no OUTPUT values.");
            return false;
        }
        write(w, all, all.size() - 1, kDoneInProc);
        const Row& last = all.back()[0];
        w.returnStatus(status && !last[0].isNull() ? std::int32_t(last[0].toInteger()) : 0);
        if (handle)
            w.returnValue(0, handle->name, handle->type, handle->value);
        for (std::size_t k = 0; k < outputs.size(); ++k) {
            const Param& param = p[outputs[k]];
            w.returnValue(std::uint16_t(outputs[k]), param.name, param.type, last[k + 1]);
        }
        done(w, kDoneProc, kDoneFinal, 0, 0);
        return true;
    }
};

Server::Server(Database& db, ServerOptions options) : impl_(std::make_unique<Impl>(db, std::move(options)))
{
    impl_->databaseName = db.path().stem().string();
    if (impl_->databaseName.empty())
        impl_->databaseName = "libsql";
}

Server::~Server()
{
    stop();
}

std::uint16_t Server::port() const noexcept
{
    return impl_->port;
}

void Server::start()
{
    Impl& s = *impl_;
    if (s.running)
        return;
    if (!s.options.tlsCertificate.empty() || !s.options.tlsKey.empty()) {
#if SQL_TDS_TLS
        s.tls = http::internal::makeTlsContext(s.options.tlsCertificate, s.options.tlsKey);
        SSL_CTX_set_alpn_select_cb(s.tls.get(), selectTds, nullptr);
#else
        throw std::runtime_error("this build has no TLS: the TDS server cannot encrypt");
#endif
    }
    sched::ThreadPoolOptions pool;
    pool.threads = s.options.workers ? s.options.workers : std::max(4u, std::thread::hardware_concurrency());
    pool.namePrefix = "tds";
    s.pool = std::make_unique<sched::ThreadPool>(pool);
    s.lane = std::make_unique<Lane>();
    s.thread = std::thread([&s] { s.loop.run(); });
    s.running = true;
    std::promise<std::exception_ptr> bound;
    s.loop.post([&s, &bound] {
        try {
            s.listener = std::make_unique<net::TcpListener>(s.loop, s.options.host, s.options.port, false);
            s.port = s.listener->localPort();
            s.listener->asyncAccept([&s](net::socket_t fd) {
                sys::setTcpNoDelay(fd);
                auto session = std::make_shared<Session>(s, std::make_shared<net::TcpConnection>(s.loop, fd),
                                                         s.nextSpid++);
                if (s.nextSpid == 0)
                    s.nextSpid = 51;
                s.sessions.insert(session);
                session->read();
            });
            bound.set_value(nullptr);
        } catch (...) {
            bound.set_value(std::current_exception());
        }
    });
    if (const std::exception_ptr error = bound.get_future().get()) {
        stop();
        std::rethrow_exception(error);
    }
}

void Server::stop()
{
    Impl& s = *impl_;
    if (!s.running)
        return;
    s.running = false;
    std::promise<void> closed;
    s.loop.post([&s, &closed] {
        if (s.listener) {
            s.listener->close();
            s.listener.reset();
        }
        const auto sessions = s.sessions;
        for (const auto& session : sessions)
            session->close();
        closed.set_value();
    });
    closed.get_future().wait();
    s.pool->shutdown();  // the requests that still run end (interrupted) and post their replies
    s.lane->shutdown();
    s.loop.stop();
    s.thread.join();
    s.pool.reset();
    s.lane.reset();
}

}  // namespace sql::tds

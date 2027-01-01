// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The public surface: opening stores, connection state, transactions (the
// C++ API's and SQL's BEGIN/COMMIT/SAVEPOINT), prepared statements, and owned
// results.

#include <new>
#include <thread>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <list>
#include <mutex>
#include <random>

#include "internal/catalog.hpp"
#include "internal/lexer.hpp"
#include "internal/params.hpp"
#include "internal/parser.hpp"
#include "mem/arena.hpp"
#include "mem/size_class_pool.hpp"
#include "remote/client.hpp"
#include "internal/raise.hpp"
#include "internal/stmt.hpp"
#include "internal/util.hpp"
#include "sys/proc.hpp"

#ifdef _WIN32
#include <process.h>
#define LIBSQL_GETPID _getpid
#else
#include <unistd.h>
#define LIBSQL_GETPID getpid
#endif

namespace sql {

namespace internal {

// ---------------------------------------------------------------- stores --

struct StoreHandle
{
    std::string name;
    std::filesystem::path path;
    std::string displayPath;  ///< what PRAGMA database_list shows
    nosql::Env env;
    std::shared_ptr<SchemaCache> schema = std::make_shared<SchemaCache>();
    bool readOnly = false;
    bool scratch = false;  ///< temp/:memory: store: deleted on close

    ~StoreHandle()
    {
        if (!scratch)
            return;
        env.close();
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct OpenOptions
{
    std::uint64_t maxSize = 64ull << 30;
    nosql::Durability durability = nosql::Durability::Safe;
    bool flushDriveCache = true;
    bool cacheReads = true;
    std::chrono::milliseconds revalidate{60000};
    std::size_t statementCache = 32;
    bool allowAttach = true;
    std::size_t arenaBlock = 4096;
    /// libnosql settings passed through when set (kUnset or negative: its own
    /// default).
    static constexpr std::uint64_t kUnset = ~std::uint64_t(0);
    std::chrono::milliseconds syncInterval{-1};
    std::uint64_t pageSize = kUnset;
    std::uint64_t initialSize = kUnset;
    std::uint64_t growthStep = kUnset;
    std::uint64_t bufferCache = kUnset;
    std::uint64_t dirtyLimit = kUnset;
};

std::filesystem::path scratchPath()
{
    static std::atomic<std::uint64_t> counter{0};
    static const std::uint64_t salt = std::random_device{}();
    const std::string name = "libsql-" + std::to_string(LIBSQL_GETPID()) + "-" + std::to_string(salt % 1000000) +
                             "-" + std::to_string(counter.fetch_add(1)) + ".db";
    return std::filesystem::temp_directory_path() / name;
}

std::unique_ptr<StoreHandle> openScratch(const std::string& name, const OpenOptions& o)
{
    auto h = std::make_unique<StoreHandle>();
    h->name = name;
    h->path = scratchPath();
    h->scratch = true;
    h->env = nosql::Env::configure()
                 .maxSize(o.maxSize)
                 .maxDbs(512)
                 .createIfMissing(true)
                 .errorIfExists(true)
                 .preallocate(false)
                 .sync(nosql::Durability::None)
                 // libnosql spills dirty pages by default; the documented limit
                 // is OutOfMemory, and spilled slices may change under a reader.
                 .spillDirtyPages(false)
                 .open(h->path);
    return h;
}

std::unique_ptr<StoreHandle> openFile(const std::string& name, const std::filesystem::path& path,
                                      const OpenOptions& o, bool readOnly, bool create)
{
    const std::string p = path.string();
    if (p.empty() || p == ":memory:") {
        auto h = openScratch(name, o);
        h->displayPath = "";
        return h;
    }
    auto h = std::make_unique<StoreHandle>();
    h->name = name;
    h->path = path;
    h->displayPath = std::filesystem::absolute(path).string();
    h->readOnly = readOnly;
    nosql::Env::Options eo = nosql::Env::configure()
                                 .maxSize(o.maxSize)
                                 .maxDbs(512)
                                 .readOnly(readOnly)
                                 .createIfMissing(create)
                                 .sync(o.durability)
                                 .flushDriveCache(o.flushDriveCache)
                                 .cacheReadChecksums(o.cacheReads)
                                 .revalidateAfter(o.revalidate)
                                 .spillDirtyPages(false);
    if (o.syncInterval.count() >= 0)
        eo.syncInterval(o.syncInterval);
    if (o.pageSize != OpenOptions::kUnset)
        eo.pageSize(std::size_t(o.pageSize));
    if (o.initialSize != OpenOptions::kUnset)
        eo.initialSize(o.initialSize);
    if (o.growthStep != OpenOptions::kUnset)
        eo.growthStep(o.growthStep);
    if (o.bufferCache != OpenOptions::kUnset)
        eo.bufferCache(std::size_t(o.bufferCache));
    if (o.dirtyLimit != OpenOptions::kUnset)
        eo.dirtyLimit(o.dirtyLimit);
    h->env = eo.open(path);
    return h;
}

// --------------------------------------------------------- batches -------

struct StatementMeta
{
    bool mutating = false;
    bool control = false;
    bool connection = false;  ///< ATTACH, DETACH, VACUUM
    bool writesPragma = false;
};

/// A parsed batch and its compiled programs, planned lazily statement by
/// statement and re-planned when the schema they were planned against moves.
struct Batch
{
    std::string text;
    std::vector<std::string> parameterNames;
    std::vector<StatementMeta> meta;
    std::vector<std::unique_ptr<StatementNode>> fresh;  ///< unplanned trees, consumed by the first plan
    std::vector<std::unique_ptr<Program>> programs;
    bool anyControl = false;
    bool anyConnection = false;
    bool needsWrite = false;
    /// needsWrite, or the batch runs a text (EXEC (text), sp_executesql): its transaction starts as a writer.
    bool mayWrite = false;
    bool calls = false;  ///< the batch calls a procedure (EXEC name)
    std::size_t parameters = 0;
    // Transact-SQL (see tsql_script.inc).
    std::vector<std::unique_ptr<ScriptStep>> steps;         ///< by statement; null for a plain statement
    std::vector<std::unique_ptr<TransactionStmt>> controls;  ///< by statement; set for transaction control
    bool script = false;       ///< the batch has steps or transaction control: the script runner runs it
    std::size_t required = 0;  ///< the parameters the caller binds: the slots up to the last that is no variable

    BodyKind bodyKind;         ///< the text is the body of a table-valued function

    std::size_t arenaBlock = 4096;  ///< for the statements' parse arenas

    /// Parses with this batch's arena block size, restoring the thread's.
    template <class F>
    auto parsing(F&& f)
    {
        struct Restore
        {
            std::size_t saved = arenaBlockSize();
            ~Restore() { setArenaBlockSize(saved); }
        } restore;
        setArenaBlockSize(arenaBlock);
        return f();
    }

    Batch(std::string_view sql, std::size_t block, const BodyKind* body = nullptr) : text(sql), arenaBlock(block)
    {
        if (body)
            bodyKind = *body;
        ParsedBatch parsed = parsing([&] { return parse(text, &bodyKind); });
        parameterNames = std::move(parsed.parameterNames);
        parameters = parameterNames.size();
        required = parameters;
        while (required > 0 && required <= parsed.variables.size() && parsed.variables[required - 1])
            --required;
        for (StatementNode& node : parsed.statements) {
            StatementMeta m;
            m.mutating = mutates(node);
            m.control = controlsTransaction(node);
            m.connection = std::holds_alternative<AttachStmt>(node.body) ||
                           std::holds_alternative<DetachStmt>(node.body) ||
                           std::holds_alternative<VacuumStmt>(node.body);
            if (const auto* pr = std::get_if<PragmaStmt>(&node.body)) {
                m.writesPragma = pr->value && (equalsNoCase(pr->name, "user_version") ||
                                               equalsNoCase(pr->name, "application_id"));
            }
            anyControl = anyControl || m.control;
            anyConnection = anyConnection || m.connection;
            needsWrite = needsWrite || m.mutating || m.writesPragma;
            if (m.control) {
                if (controls.size() <= meta.size())
                    controls.resize(meta.size() + 1);
                controls[meta.size()] = std::make_unique<TransactionStmt>(std::get<TransactionStmt>(node.body));
            }
            if (kScripts) {
                script = script || node.step || m.control;
                mayWrite = mayWrite || m.mutating || m.writesPragma ||
                           (node.step && node.step->kind == ScriptStep::Kind::ExecSql);
                calls = calls || (node.step && node.step->kind == ScriptStep::Kind::Exec);
                steps.push_back(std::move(node.step));
            }
            meta.push_back(m);
            fresh.push_back(std::make_unique<StatementNode>(std::move(node)));
        }
        programs.resize(meta.size());
    }

    bool running = false;  ///< re-entrancy guard when TxnImpl shares DatabaseImpl::cache

    std::unique_ptr<StatementNode> freshNode(std::size_t k)
    {
        if (fresh[k])
            return std::move(fresh[k]);
        ParsedBatch again = parsing([&] { return parse(text, &bodyKind); });
        for (std::size_t i = 0; i < again.statements.size() && i < fresh.size(); ++i) {
            if (!fresh[i])
                fresh[i] = std::make_unique<StatementNode>(std::move(again.statements[i]));
        }
        return std::move(fresh[k]);
    }
};

// ----------------------------------------------------------- connection --

/// A small most-recently-used cache of parsed and planned texts.
/// Recently run one-off texts, most recent first, so `exec` of the same text
/// in a loop parses and plans once. Entries are shared: a batch that is
/// running stays alive when something it runs evicts it or clears the cache
/// (DETACH).
struct BatchCache
{
    using Entry = std::shared_ptr<Batch>;
    std::list<Entry> entries;
    std::unordered_map<std::string_view, std::list<Entry>::iterator> index;
    std::size_t capacity = 32;
    std::size_t arenaBlock = 4096;

    Entry get(std::string_view text)
    {
        if (const auto it = index.find(text); it != index.end()) {
            if (it->second->get()->running)
                return std::make_shared<Batch>(text, arenaBlock);
            if (it->second != entries.begin())
                entries.splice(entries.begin(), entries, it->second);
            return entries.front();
        }
        auto fresh = std::make_shared<Batch>(text, arenaBlock);
        if (capacity == 0)
            return fresh;
        entries.push_front(fresh);
        index.emplace(std::string_view(fresh->text), entries.begin());
        while (entries.size() > capacity) {
            index.erase(std::string_view(entries.back()->text));
            entries.pop_back();
        }
        return fresh;
    }
    void clear()
    {
        index.clear();
        entries.clear();
    }
    void configure(const OpenOptions& o)
    {
        capacity = o.statementCache;
        arenaBlock = o.arenaBlock;
    }
};

/// The batches of prepared statements that were discarded, most recent last,
/// so that preparing a text again takes over its parsed and planned batch
/// instead of parsing it: what a plan cache keyed by statement text does in a
/// server engine. A batch in here belongs to no statement and prepare() takes
/// it out, so two live statements never share one. Statements end on any
/// thread, hence the lock.
struct StatementPool
{
    /// A text longer than this is not worth keeping for the chance of a repeat.
    static constexpr std::size_t kMaxText = std::size_t(64) << 10;

    std::mutex mutex;
    std::vector<std::unique_ptr<Batch>> idle;
    std::size_t capacity = 32;

    std::unique_ptr<Batch> take(std::string_view text)
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (std::size_t i = idle.size(); i-- > 0;) {
            if (idle[i]->text == text) {
                std::unique_ptr<Batch> found = std::move(idle[i]);
                idle.erase(idle.begin() + std::ptrdiff_t(i));
                return found;
            }
        }
        return nullptr;
    }
    void give(std::unique_ptr<Batch> batch) noexcept
    {
        std::unique_ptr<Batch> dropped;  // freed outside the lock
        std::lock_guard<std::mutex> lock(mutex);
        if (capacity == 0 || batch->text.size() > kMaxText) {
            dropped = std::move(batch);
            return;
        }
        if (idle.size() >= capacity) {
            dropped = std::move(idle.front());
            idle.erase(idle.begin());
        }
        idle.push_back(std::move(batch));  // within the reserved capacity
    }
    void clear()
    {
        std::vector<std::unique_ptr<Batch>> dropped;
        std::lock_guard<std::mutex> lock(mutex);
        dropped.swap(idle);
        idle.reserve(capacity);
    }
    void configure(const OpenOptions& o)
    {
        std::lock_guard<std::mutex> lock(mutex);
        capacity = o.statementCache;
        idle.reserve(capacity);
    }
};

struct TxnImpl;

/// A stored procedure or a function, ready to run.
struct CompiledRoutine
{
    std::uint64_t id = 0;  ///< of the catalog's object: a new id means a new text
    std::string name;
    std::string body;
    RoutineDef def;
    std::vector<int> slots;       ///< the slot of each parameter in the body, -1 when the body does not read it
    std::vector<Value> defaults;  ///< by parameter
    /// Bodies that no call runs now. A call inside a call of the same routine takes another.
    std::vector<std::unique_ptr<Batch>> idle;
    /// The body can write, or it calls a procedure: a batch that calls this one starts its transaction as a writer.
    bool mayWrite = true;
};

struct DatabaseImpl
{
    std::vector<std::unique_ptr<StoreHandle>> stores;  ///< 0 main, 1 temp (may be null), 2.. attached
    bool readOnly = false;
    OpenOptions options;
    ConnectionState conn;
    FuncContext fctx;
    std::shared_ptr<TxnImpl> sqlTxn;  ///< opened by BEGIN or SAVEPOINT
    /// Statements of this connection running now (on the one thread that runs it). While one runs, its transaction may
    /// not end: COMMIT, ROLLBACK and a RELEASE that would end it are refused, as in SQLite ("SQL statements in progress").
    int running = 0;
    std::atomic<bool> interrupted{false};
    /// Transactions with store transactions open. TxnImpl::roots and catalogs are indexed by store
    /// position, so the set of stores must not change while one is live.
    std::atomic<int> liveTxns{0};
    /// Recently run one-off texts, so `exec` in a loop plans once. Used by
    /// Database::exec only; transactions have their own.
    BatchCache cache;
    std::shared_ptr<Batch> cached(std::string_view text) { return cache.get(text); }
    /// What Database::prepare starts from when the text was prepared before.
    StatementPool statements;
    /// Transact-SQL: the stored procedures and functions made ready to run, by lowercase name.
    std::unordered_map<std::string, std::shared_ptr<CompiledRoutine>> routines;
    /// The columns of the inserted and deleted tables of each Transact-SQL trigger that ran.
    std::unordered_map<std::string, std::string> triggerTables;
    /// The table-valued functions that a statement used, by name in lower case, with the id of the routine. A plan
    /// keeps a pointer to the definition, so a definition stays until the connection closes.
    std::unordered_map<std::string, std::pair<std::uint64_t, const TableFunctionDef*>> tableRoutines;
    std::vector<std::unique_ptr<TableFunctionDef>> tableDefs;
    /// Finished transactions waiting to be reused.
    std::mutex poolMutex;
    std::vector<std::shared_ptr<TxnImpl>> pool;
    static constexpr std::size_t kPoolSize = 4;
};

/// A nesting level inside a transaction: a savepoint, or one statement.
struct Level
{
    std::string name;
    bool savepoint = false;
    std::vector<nosql::Txn> txns;  ///< per store; invalid where not nested
    std::int64_t deferredFk = 0;
};

/// One transaction. These are pooled per Database and reused, so that a
/// statement in its own transaction allocates nothing for the transaction's
/// bookkeeping once the pool is warm. Each carries its own function scratch
/// and text cache, because transactions of one Database may run on
/// different threads.
struct TxnImpl
{
    std::shared_ptr<DatabaseImpl> db;
    bool readOnly = false;  ///< may never write (beginRead, reader handles)
    bool sql = false;       ///< opened by SQL BEGIN/SAVEPOINT
    bool bySavepoint = false;
    bool started = false;   ///< store transactions open
    bool writer = false;    ///< the main store's transaction writes
    bool doomed = false;    ///< a ROLLBACK conflict or a broken write ended it
    std::vector<nosql::Txn> roots;
    std::vector<std::unique_ptr<Catalog>> catalogPool;  ///< kept across uses
    std::vector<Catalog*> catalogs;                     ///< open ones, by store
    std::vector<std::unique_ptr<Level>> levels;
    std::vector<std::unique_ptr<Level>> levelPool;  ///< ended levels, for reuse
    Session session;
    FuncContext fctx;

    /// Ends whatever is open, children first: a parent cannot end while a
    /// child is open.
    void release()
    {
        while (!levels.empty()) {
            for (auto it = levels.back()->txns.rbegin(); it != levels.back()->txns.rend(); ++it)
                it->abort();
            levels.pop_back();
        }
        for (Catalog*& c : catalogs) {
            if (c)
                c->close();
            c = nullptr;
        }
        for (nosql::Txn& t : roots)
            t.abort();
        if (started)
            db->liveTxns.fetch_sub(1);
        if (started && writer && db->conn.rollbackHook) {
            try {
                db->conn.rollbackHook();
            } catch (...) {
                // release() also runs in the destructor, and a rollback has no way to fail
            }
        }
        const bool ended = started;
        started = false;
        writer = false;
        session.beginAtomic = nullptr;
        if (ended && db->conn.anyPendingDurability.load(std::memory_order_relaxed))
            applyPendingDurability();
    }

    /// PRAGMA synchronous asked for another durability. The store changes here, where this
    /// transaction holds nothing. A store whose write slot is not free keeps the request for
    /// the next transaction that ends.
    void applyPendingDurability() noexcept
    {
        ConnectionState& conn = db->conn;
        std::lock_guard<std::mutex> lock(conn.pendingMutex);
        const std::int64_t busy = conn.busyTimeout.load();
        for (auto it = conn.pendingDurability.begin(); it != conn.pendingDurability.end();) {
            bool done = true;
            if (it->first < db->stores.size() && db->stores[it->first]) {
                try {
                    db->stores[it->first]->env.setDurability(nosql::Durability(it->second), true,
                                                             std::chrono::milliseconds(busy > 0 ? busy : 1000));
                } catch (const nosql::Error& e) {
                    done = e.code() != nosql::ErrorCode::Busy;
                } catch (...) {
                }
            }
            it = done ? conn.pendingDurability.erase(it) : it + 1;
        }
        conn.anyPendingDurability.store(!conn.pendingDurability.empty());
    }

    ~TxnImpl() { release(); }
};

int Session::storeIndex(std::string_view name) const
{
    for (std::size_t i = 0; i < stores.size(); ++i) {
        if (equalsNoCase(stores[i].name, name))
            return int(i);
    }
    if (equalsNoCase(name, "temp"))
        return 1;
    return -1;
}

namespace {

DatabaseImpl& open(const std::shared_ptr<DatabaseImpl>& impl)
{
    if (!impl)
        throw Error(ErrorCode::InvalidArgument, "the database is not open");
    return *impl;
}

TxnImpl& live(const std::shared_ptr<TxnImpl>& impl)
{
    if (!impl)
        throw Error(ErrorCode::BadTransaction, "the transaction has already finished");
    return *impl;
}

void refreshSession(TxnImpl& t)
{
    DatabaseImpl& db = *t.db;
    Session& s = t.session;
    s.conn = &db.conn;
    s.writable = t.writer;
    s.interrupt = &db.interrupted;
    s.explicitTxn = t.sql || !t.levels.empty();
    s.stores.resize(db.stores.size());
    for (std::size_t i = 0; i < db.stores.size(); ++i) {
        SessionStore& ss = s.stores[i];
        ss.name = i == 0 ? std::string_view("main")
                  : i == 1 ? std::string_view("temp")
                           : (db.stores[i] ? std::string_view(db.stores[i]->name) : std::string_view());
        ss.path = db.stores[i] ? std::string_view(db.stores[i]->displayPath) : std::string_view();
        ss.env = db.stores[i] ? &db.stores[i]->env : nullptr;
        ss.txn = i < t.roots.size() && t.roots[i].valid() ? &t.roots[i] : nullptr;
        ss.catalog = i < t.catalogs.size() ? t.catalogs[i] : nullptr;
    }
}

/// The writer slot of store `h`, waited for as long as busy_timeout allows.
nosql::Txn writerOf(DatabaseImpl& db, StoreHandle& h)
{
    const std::int64_t ms = db.conn.busyTimeout.load(std::memory_order_relaxed);
    try {
        return ms > 0 ? h.env.writeTxn(std::chrono::milliseconds(ms)) : h.env.writeTxn();
    } catch (const nosql::Error& e) {
        if (e.code() == nosql::ErrorCode::Busy)
            throw Error(ErrorCode::Busy, "database is locked");
        throw;
    }
}

void openStore(TxnImpl& t, std::size_t i)
{
    DatabaseImpl& db = *t.db;
    if (t.roots.size() < db.stores.size())
        t.roots.resize(db.stores.size());
    if (t.catalogs.size() < db.stores.size())
        t.catalogs.resize(db.stores.size(), nullptr);
    if (t.catalogPool.size() < db.stores.size())
        t.catalogPool.resize(db.stores.size());
    StoreHandle& h = *db.stores[i];
    const bool write = i == 1 ? true : (t.writer && !h.readOnly);
    t.roots[i] = write ? writerOf(db, h) : h.env.readTxn();
    if (!t.catalogPool[i])
        t.catalogPool[i] = std::make_unique<Catalog>();
    t.catalogPool[i]->open(t.roots[i], *h.schema);
    t.catalogs[i] = t.catalogPool[i].get();
}

void start(TxnImpl& t, bool write)
{
    DatabaseImpl& db = *t.db;
    t.writer = write;
    t.roots.resize(db.stores.size());
    t.catalogs.assign(db.stores.size(), nullptr);
    for (std::size_t i = 0; i < db.stores.size(); ++i) {
        if (db.stores[i])
            openStore(t, i);
    }
    t.started = true;
    db.liveTxns.fetch_add(1);
    refreshSession(t);
    TxnImpl* self = &t;
    t.session.openTempArg = self;
    t.session.openTemp = [](void* arg) {
        auto* s = static_cast<TxnImpl*>(arg);
        DatabaseImpl& d = *s->db;
        if (!d.stores[1])
            d.stores[1] = openScratch("temp", d.options);
        openStore(*s, 1);
        refreshSession(*s);
    };
}

/// Opens nested store transactions for a new level.
void pushLevel(TxnImpl& t, std::string name, bool savepoint)
{
    std::unique_ptr<Level> level;
    if (!t.levelPool.empty()) {
        level = std::move(t.levelPool.back());
        t.levelPool.pop_back();
    } else {
        level = std::make_unique<Level>();
    }
    level->name = std::move(name);
    level->savepoint = savepoint;
    level->deferredFk = t.session.deferredFkViolations;
    level->txns.resize(t.roots.size());
    if (t.started) {
        for (std::size_t i = 0; i < t.roots.size(); ++i) {
            if (!t.catalogs[i] || t.roots[i].isReadOnly())
                continue;
            // Rowid marks so far belong to the parent: an abort of this
            // level must not lose them (Catalog::flush).
            t.catalogs[i]->flush();
            level->txns[i] = t.catalogs[i]->txn().nested();
            t.catalogs[i]->pushLevel(level->txns[i]);
        }
    }
    t.levels.push_back(std::move(level));
    refreshSession(t);
}

void popLevel(TxnImpl& t, bool commit)
{
    std::unique_ptr<Level> level = std::move(t.levels.back());
    t.levels.pop_back();
    for (std::size_t i = level->txns.size(); i-- > 0;) {
        nosql::Txn& child = level->txns[i];
        if (!child.valid())
            continue;
        if (commit)
            child.commit();
        else
            child.abort();
        if (i < t.catalogs.size() && t.catalogs[i])
            t.catalogs[i]->popLevel(commit);
    }
    if (!commit)
        t.session.deferredFkViolations = level->deferredFk;
    refreshSession(t);
    t.levelPool.push_back(std::move(level));
}

/// Turns a reading transaction into a writing one (SQL BEGIN DEFERRED), if no
/// other writer has committed since its snapshot; otherwise Busy. In Transact-SQL
/// (READ COMMITTED) each statement reads the newest committed data: the transaction
/// has written nothing yet, so it continues on the writer's snapshot.
void upgrade(TxnImpl& t)
{
    DatabaseImpl& db = *t.db;
    if (t.readOnly || db.readOnly)
        throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
    std::vector<std::unique_ptr<Level>> markers = std::move(t.levels);
    t.levels.clear();
    try {
    if (!t.started) {
        start(t, true);
    } else if (!t.writer) {
        const std::uint64_t snapshot = t.roots[0].id();
        nosql::Txn w = writerOf(db, *db.stores[0]);
        if (!kScripts && w.id() - 1 != snapshot) {
            w.abort();
            t.levels = std::move(markers);
            throw Error(ErrorCode::Busy, "database is locked");
        }
        t.catalogs[0]->close();
        t.roots[0].abort();
        t.roots[0] = std::move(w);
        t.catalogs[0]->open(t.roots[0], *db.stores[0]->schema);
        t.writer = true;
        for (std::size_t i = 2; i < db.stores.size(); ++i) {
            if (!db.stores[i] || db.stores[i]->readOnly || !t.catalogs[i])
                continue;
            t.catalogs[i]->close();
            t.roots[i].abort();
            openStore(t, i);
        }
        refreshSession(t);
    }
    } catch (...) {
        t.levels = std::move(markers);  // Busy leaves the savepoints where they were
        throw;
    }
    // Savepoints made while reading become real nested transactions now.
    for (auto& m : markers)
        pushLevel(t, m->name, m->savepoint);
}

void commit(TxnImpl& t)
{
    if (t.session.deferredFkViolations > 0)
        throw Error(ErrorCode::ConstraintViolation, Constraint::ForeignKey, t.session.takeFkMessage(true));
    while (!t.levels.empty())
        popLevel(t, true);
    if (!t.started)
        return;
    if (t.writer && t.db->conn.commitHook && !t.db->conn.commitHook()) {
        t.release();
        throw Error(ErrorCode::ConstraintViolation, "the commit hook turned the commit into a rollback");
    }
    for (std::size_t i = 0; i < t.roots.size(); ++i) {
        nosql::Txn& txn = t.roots[i];
        if (!txn.valid())
            continue;
        if (txn.isReadOnly()) {
            txn.abort();
            continue;
        }
        if (t.catalogs[i])
            t.catalogs[i]->flush();
        const std::uint64_t id = txn.id();
        txn.commit();
        if (t.catalogs[i])
            t.catalogs[i]->committed(id);
    }
    t.writer = false;  // committed: release() must not report a rollback
    t.release();
}

void ensureStarted(TxnImpl& t, bool write)
{
    if (!t.started && !(write && !t.readOnly && !t.levels.empty()))
        start(t, write && !t.readOnly);
    if (write && !t.writer)
        upgrade(t);
}

/// A transaction that has not started yet starts as a writer: it waits for the writer slot now, and so its writes
/// apply to the same snapshot that its earlier statements read.
void startAsWriter(TxnImpl& t)
{
    if (!t.started && !t.readOnly && t.levels.empty())
        start(t, true);
}

// ---------------------------------------------------------------- run ----

void ensurePlanned(Batch& b, std::size_t k, Session& s)
{
    if (b.programs[k] && planCurrent(*b.programs[k], s))
        return;
    auto fresh = std::make_unique<Program>();
    fresh->text = b.text;
    fresh->node = b.freshNode(k);
    planStatement(*fresh, s, nullptr);
    b.programs[k] = std::move(fresh);
}

void checkWritable(DatabaseImpl& db, const StatementMeta& m, const TxnImpl* t)
{
    if (!(m.mutating || m.writesPragma))
        return;
    if (db.readOnly || (t && t->readOnly) || db.conn.queryOnly)
        throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
}

const FunctionDef* routineFunction(Session& s, std::string_view name, int argc);
const TableFunctionDef* routineTableFunction(Session& s, std::string_view name);
void fireScriptTriggers(DatabaseImpl& db, TxnImpl& t);

/// Runs statement k of `b` in `t`. With `atomic`, a writing statement runs in
/// a nested level of its own so that a failure undoes it alone; DML opens
/// that level only when it has to (see Session::beginAtomic).
Result runOne(Batch& b, std::size_t k, TxnImpl& t, const std::vector<Value>& params, bool atomic,
              const RowVisitor* each = nullptr, Result* into = nullptr, ResultConsumer* consumer = nullptr)
{
    DatabaseImpl& db = *t.db;
    struct Running
    {
        int& n;
        explicit Running(int& count) : n(count) { ++n; }
        ~Running() { --n; }
    } running(db.running);
    const StatementMemoryScope memory(db.conn.statementMemory.load(std::memory_order_relaxed));
    const StatementMeta& m = b.meta[k];
    checkWritable(db, m, &t);
    ensureStarted(t, m.mutating || m.writesPragma);
    // A store added since the transaction began (a temp table, an ATTACH from another
    // connection state) has no root yet; give it one before the session indexes it.
    if (t.started)
        for (std::size_t i = 0; i < db.stores.size(); ++i)
            if (db.stores[i] && (i >= t.roots.size() || !t.roots[i].valid()))
                openStore(t, i);
    refreshSession(t);
    if (kScripts) {
        // The planner asks the connection for the functions of the database.
        db.conn.tsql.owner = &db;
        db.conn.tsql.findFunction = &routineFunction;
        db.conn.tsql.findTableFunction = &routineTableFunction;
    }
    ensurePlanned(b, k, t.session);
    Program& p = *b.programs[k];
    db.interrupted.store(false, std::memory_order_relaxed);
    Result fresh;
    ResultBuilder out(into ? *into : fresh);
    out.each = each;
    out.consumer = consumer;
    const bool guarded = atomic && (m.mutating || m.writesPragma) && t.writer;
    struct Nesting
    {
        TxnImpl& t;
        bool nested = false;
        static void begin(void* self)
        {
            Nesting& n = *static_cast<Nesting*>(self);
            if (!n.nested) {
                pushLevel(n.t, std::string(), false);
                n.nested = true;
            }
        }
    } nesting{t};
    bool& nested = nesting.nested;
    void (*const outerBegin)(void*) = atomic ? nullptr : t.session.beginAtomic;
    void* const outerBeginArg = atomic ? nullptr : t.session.beginAtomicArg;
    if (guarded) {
        t.session.beginAtomic = &Nesting::begin;
        t.session.beginAtomicArg = &nesting;
        const StatementBody& body = p.node->body;
        const bool dml = std::holds_alternative<InsertStmt>(body) || std::holds_alternative<UpdateStmt>(body) ||
                         std::holds_alternative<DeleteStmt>(body);
        if (!dml)
            t.session.ensureAtomic();
    }
    // A row callback may not run the statement it is called from: the plan
    // and its scratch are in use.
    if (p.active)
        throw Error(ErrorCode::InvalidArgument, "statement is already running");
    struct Reset
    {
        Session& s;
        Program& p;
        // A statement of a function's body ends inside the statement that calls the function.
        void (*begin)(void*);
        void* beginArg;
        ~Reset()
        {
            s.beginAtomic = begin;
            s.beginAtomicArg = beginArg;
            p.active = false;
        }
    } reset{t.session, p, outerBegin, outerBeginArg};
    p.active = true;
    struct Running2
    {
        ConnectionState::Tsql& ts;
        Session* session;
        void* txn;
        ~Running2()
        {
            ts.session = session;
            ts.txn = txn;
        }
    } current{db.conn.tsql, db.conn.tsql.session, db.conn.tsql.txn};
    if (kScripts) {
        db.conn.tsql.session = &t.session;
        db.conn.tsql.txn = &t;
    }
    // The rows that a failed statement kept for the Transact-SQL triggers go away with it.
    struct Kept
    {
        std::vector<ConnectionState::Tsql::Changed>& changed;
        std::size_t before;
        ~Kept()
        {
            if (changed.size() > before)
                changed.erase(changed.begin() + std::ptrdiff_t(before), changed.end());
        }
    } kept{db.conn.tsql.changed, db.conn.tsql.changed.size()};
    try {
        runProgram(p, t.session, params, out, t.fctx);
        if (kScripts && !each && !consumer)
            db.conn.tsql.rowCount = (into ? *into : fresh).columns().empty() ? std::int64_t((into ? *into : fresh).changes())
                                                                             : std::int64_t((into ? *into : fresh).size());
        // The Transact-SQL triggers run in the nested level of the statement: an error undoes the two together.
        if (kScripts && !db.conn.tsql.changed.empty())
            fireScriptTriggers(db, t);
    } catch (const RollbackError&) {
        if (nested)
            popLevel(t, false);
        t.doomed = true;
        throw;
    } catch (const FailError&) {
        if (nested)
            popLevel(t, true);
        throw;
    } catch (const Error&) {
        if (nested)
            popLevel(t, false);
        throw;
    } catch (...) {
        // A storage failure: undone if the statement had its own level.
        // Without one (a single-row write that skipped it) the store may hold
        // part of the row, so the transaction must not commit.
        if (nested)
            popLevel(t, false);
        else if (guarded)
            t.doomed = true;
        throw;
    }
    if (nested)
        popLevel(t, true);
    return fresh;
}

std::shared_ptr<TxnImpl> newTxn(const std::shared_ptr<DatabaseImpl>& db, bool readOnly)
{
    std::shared_ptr<TxnImpl> t;
    {
        std::lock_guard<std::mutex> lk(db->poolMutex);
        if (!db->pool.empty()) {
            t = std::move(db->pool.back());
            db->pool.pop_back();
        }
    }
    if (!t) {
        t = std::make_shared<TxnImpl>();
    }
    t->db = db;
    t->readOnly = readOnly;
    t->sql = false;
    t->bySavepoint = false;
    t->doomed = false;
    t->session.deferredFkViolations = 0;
    t->session.immediateFkViolations = 0;
    t->session.immediateFkMessage.clear();
    t->session.deferredFkMessage.clear();
    return t;
}

/// Makes `t` the SQL transaction of `db`. Its link back does not own `db`, so closing the
/// handle with BEGIN open frees both and rolls the transaction back.
void adoptSqlTxn(DatabaseImpl& db, std::shared_ptr<TxnImpl>&& t)
{
    t->db = std::shared_ptr<DatabaseImpl>(std::shared_ptr<DatabaseImpl>(), &db);
    db.sqlTxn = std::move(t);
}

/// Ends `t` (aborting whatever it still holds) and returns it to the pool.
void park(std::shared_ptr<TxnImpl>&& owner)
{
    std::shared_ptr<TxnImpl> t = std::move(owner);  // the caller's handle is gone either way
    if (!t)
        return;
    t->release();
    std::shared_ptr<DatabaseImpl> db = std::move(t->db);  // no cycle while pooled
    if (!db || t.use_count() != 1)
        return;
    std::lock_guard<std::mutex> lk(db->poolMutex);
    if (db->pool.size() < DatabaseImpl::kPoolSize)
        db->pool.push_back(std::move(t));
}

/// Owns a transaction for the length of a call and parks it at the end.
struct Parked
{
    std::shared_ptr<TxnImpl> t;
    ~Parked() { park(std::move(t)); }
};

/// SAVEPOINT / RELEASE / ROLLBACK TO inside a transaction.
void savepointControl(TxnImpl& t, const TransactionStmt& st, bool& finished)
{
    finished = false;
    switch (st.kind) {
        case TransactionStmt::Kind::Savepoint: pushLevel(t, st.name, true); return;
        case TransactionStmt::Kind::Release:
        case TransactionStmt::Kind::RollbackTo: {
            std::size_t at = t.levels.size();
            bool found = false;
            while (at-- > 0) {
                if (t.levels[at]->savepoint && equalsNoCase(t.levels[at]->name, st.name)) {
                    found = true;
                    break;
                }
            }
            if (!found)
                throw Error(ErrorCode::Runtime, "no such savepoint: " + st.name);
            if (st.kind == TransactionStmt::Kind::Release) {
                if (at == 0 && t.bySavepoint) {
                    commit(t);
                    finished = true;
                    return;
                }
                while (t.levels.size() > at)
                    popLevel(t, true);
                return;
            }
            const std::string name = t.levels[at]->name;
            while (t.levels.size() > at)
                popLevel(t, false);
            pushLevel(t, name, true);
            return;
        }
        default: break;
    }
}

Value evalConstant(DatabaseImpl& db, Expr& e, const std::vector<Value>& params)
{
    if (e.kind == ExprKind::Column && e.table.empty())
        return Value(e.name);
    Program p;
    Session s;
    s.conn = &db.conn;
    Planner pl(p, s);
    Scope scope;
    ExprPtr holder(&e);
    try {
        pl.resolve(holder, scope, kNoSubquery);
    } catch (...) {
        (void)holder.release();
        throw;
    }
    Expr* resolved = holder.release();
    p.frame.resize(p.frameSize);
    Ctx c;
    c.slots = p.frame.data();
    c.params = &params;
    c.session = &s;
    c.fctx = &db.fctx;
    return eval(*resolved, c);
}

void copyStore(nosql::Env& from, const std::filesystem::path& to)
{
    if (std::filesystem::exists(to))
        throw Error(ErrorCode::Runtime, "output file already exists");
    static std::atomic<std::uint64_t> tmpSeq{0};
    const std::filesystem::path tmpPath(
        to.string() + ".tmp-" + std::to_string(LIBSQL_GETPID()) + "-" +
        std::to_string(tmpSeq.fetch_add(1, std::memory_order_relaxed)));
    struct TmpGuard
    {
        std::filesystem::path path;
        bool active = true;
        ~TmpGuard()
        {
            if (active) {
                std::error_code ec;
                std::filesystem::remove(path, ec);
            }
        }
    } guard{tmpPath};
    nosql::Env out = nosql::Env::configure()
                         .maxDbs(512)
                         .pageSize(from.pageSize())
                         .bufferCache(4u << 20)
                         .dirtyLimit(32ull << 20)
                         .spillDirtyPages(true)
                         .preallocate(false)
                         .createIfMissing(true)
                         .errorIfExists(true)
                         .sync(nosql::Durability::None)
                         .open(tmpPath);
    nosql::Txn src = from.readTxn();
    nosql::Txn dst = out.writeTxn();
    constexpr std::uint64_t kBatchBytes = 4u << 20;
    std::uint64_t batchBytes = 0;
    auto copyDb = [&](const nosql::Db& a, bool isMain, const std::string& name) {
        const nosql::DbFlags flags = a.flags() | nosql::DbFlags::Create;
        nosql::Db b = isMain ? dst.mainDb() : dst.db(nosql::Slice(name), flags);
        nosql::Cursor cur = a.cursor();
        nosql::Slice k, v;
        for (bool ok = cur.first(k, v); ok; ok = cur.next(k, v)) {
            b.put(k, v, nosql::PutMode::Append);
            batchBytes += k.size() + v.size() + 32;
            if (batchBytes >= kBatchBytes) {
                dst.commit();
                dst = out.writeTxn();
                b = isMain ? dst.mainDb() : dst.db(nosql::Slice(name), flags);
                batchBytes = 0;
            }
        }
    };
    copyDb(src.mainDb(), true, {});
    for (const std::string& name : src.listDbs())
        copyDb(src.db(nosql::Slice(name)), false, name);
    dst.commit();
    src.abort();
    out.shrink();
    out.sync(true);
    out.close();
    if (std::filesystem::exists(to))
        throw Error(ErrorCode::Runtime, "output file already exists");
    std::filesystem::rename(tmpPath, to);
    guard.active = false;
}

/// ATTACH, DETACH, VACUUM: only outside a transaction.
Result connectionStatement(DatabaseImpl& db, StatementNode& node, const std::vector<Value>& params)
{
    if (std::holds_alternative<AttachStmt>(node.body) || std::holds_alternative<DetachStmt>(node.body))
        if (db.liveTxns.load() > 0)
            throw Error(ErrorCode::Runtime, "cannot ATTACH or DETACH a database within a transaction");
    if (auto* a = std::get_if<AttachStmt>(&node.body)) {
        if (!db.options.allowAttach)
            throw Error(ErrorCode::Runtime, "ATTACH is not allowed on this database");
        const Value file = evalConstant(db, *a->file, params);
        const Value name = evalConstant(db, *a->schema, params);
        std::string fname, sname;
        appendText(file, fname);
        appendText(name, sname);
        if (sname.empty())
            throw Error(ErrorCode::Runtime, "invalid database name");
        if (equalsNoCase(sname, "main") || equalsNoCase(sname, "temp"))
            throw Error(ErrorCode::Runtime, "database " + sname + " is already in use");
        for (std::size_t i = 2; i < db.stores.size(); ++i) {
            if (db.stores[i] && equalsNoCase(db.stores[i]->name, sname))
                throw Error(ErrorCode::Runtime, "database " + sname + " is already in use");
        }
        if (db.stores.size() >= 12)
            throw Error(ErrorCode::Runtime, "too many attached databases - max 10");
        db.stores.push_back(openFile(sname, fname, db.options, db.readOnly, !db.readOnly));
        return Result();
    }
    if (auto* d = std::get_if<DetachStmt>(&node.body)) {
        const Value name = evalConstant(db, *d->schema, params);
        std::string sname;
        appendText(name, sname);
        if (equalsNoCase(sname, "main") || equalsNoCase(sname, "temp"))
            throw Error(ErrorCode::Runtime, "cannot detach database " + sname);
        for (std::size_t i = 2; i < db.stores.size(); ++i) {
            if (db.stores[i] && equalsNoCase(db.stores[i]->name, sname)) {
                db.stores.erase(db.stores.begin() + std::ptrdiff_t(i));
                db.cache.clear();
                db.statements.clear();
                return Result();
            }
        }
        throw Error(ErrorCode::Runtime, "no such database: " + sname);
    }
    auto& v = std::get<VacuumStmt>(node.body);
    std::size_t store = 0;
    if (!v.schema.empty()) {
        bool found = false;
        for (std::size_t i = 0; i < db.stores.size(); ++i) {
            const std::string n = i == 0 ? "main" : (i == 1 ? "temp" : (db.stores[i] ? db.stores[i]->name : ""));
            if (equalsNoCase(n, v.schema) && db.stores[i]) {
                store = i;
                found = true;
            }
        }
        if (!found)
            throw Error(ErrorCode::Runtime, "unknown database " + v.schema);
    }
    if (v.into) {
        if (!db.options.allowAttach)
            throw Error(ErrorCode::Runtime, "VACUUM INTO is not allowed on this database");
        const Value file = evalConstant(db, *v.into, params);
        std::string fname;
        appendText(file, fname);
        copyStore(db.stores[store]->env, fname);
    } else if (!db.stores[store]->readOnly) {
        // In place: libnosql reuses freed pages by itself; what VACUUM adds is giving the free tail back
        // to the filesystem. Like any other file-level statement it is not for a database served to others.
        if (!db.options.allowAttach)
            throw Error(ErrorCode::Runtime, "VACUUM is not allowed on this database");
        // It takes the writer slot, so it waits no longer than a writer does.
        const std::int64_t ms = db.conn.busyTimeout.load(std::memory_order_relaxed);
        try {
            if (ms > 0)
                db.stores[store]->env.shrink(std::chrono::milliseconds(ms));
            else
                db.stores[store]->env.shrink();
        } catch (const nosql::Error& e) {
            if (e.code() == nosql::ErrorCode::Busy)
                throw Error(ErrorCode::Busy, "database is locked");
            throw;
        }
    }
    return Result();
}

/// Tells a consumer its statement is done. A last statement that never reached
/// it (transaction control, ATTACH) still ends it, so it always sees an end().
void finish(ResultConsumer* consumer, const Result& last)
{
    if (consumer)
        consumer->end(last.changes(), last.lastInsertId());
}

#include "tsql_script.inc"

/// Runs a whole batch the way Database::exec and Statement::exec do.
///
/// With a `consumer`, the last statement's rows go to it and it is told when
/// the batch is done; `each` is for every statement.
Result execBatch(const std::shared_ptr<DatabaseImpl>& dbp, Batch& b,
                 const std::vector<Value>& params, const RowVisitor* each = nullptr,
                 ResultConsumer* consumer = nullptr, Result* into = nullptr)
{
    DatabaseImpl& db = *dbp;
    struct RunningGuard
    {
        bool& flag;
        explicit RunningGuard(bool& f) : flag(f) { flag = true; }
        ~RunningGuard() { flag = false; }
    } runningGuard{b.running};
    if (b.script) {
        Result r = execScript(dbp, nullptr, b, params, each, consumer);
        if (into)
            *into = std::move(r);
        return r;
    }
    Result last;
    const std::size_t n = b.meta.size();
    if (n == 0 && into)
        ResultBuilder reset(*into);
    if (!db.sqlTxn && !b.anyControl && !b.anyConnection) {
        // One transaction for the whole batch (libsql's contract, V4).
        for (std::size_t k = 0; k < n; ++k)
            checkWritable(db, b.meta[k], nullptr);
        Parked held{newTxn(dbp, db.readOnly)};
        std::shared_ptr<TxnImpl>& t = held.t;
        start(*t, b.needsWrite);
        // The results before the last are dropped where they are made; the last is returned with no move.
        for (std::size_t k = 0; k + 1 < n; ++k)
            (void)runOne(b, k, *t, params, false, each, nullptr, nullptr);
        Result one = n ? runOne(b, n - 1, *t, params, false, each, into, consumer) : Result();
        commit(*t);
        finish(consumer, one);
        return one;
    }
    for (std::size_t k = 0; k < n; ++k) {
        const StatementMeta& m = b.meta[k];
        if (m.control) {
            const TransactionStmt& st = *b.controls[k];
            switch (st.kind) {
                case TransactionStmt::Kind::Begin: {
                    if (db.sqlTxn)
                        throw Error(ErrorCode::Runtime, "cannot start a transaction within a transaction");
                    auto t = newTxn(dbp, db.readOnly);
                    t->sql = true;
                    if (st.mode != 0) {
                        if (db.readOnly)
                            throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
                        start(*t, true);
                    }
                    adoptSqlTxn(db, std::move(t));
                    break;
                }
                case TransactionStmt::Kind::Commit:
                    if (!db.sqlTxn)
                        throw Error(ErrorCode::Runtime, "cannot commit - no transaction is active");
                    if (db.running)
                        throw Error(ErrorCode::Busy, "cannot commit transaction - SQL statements in progress");
                    commit(*db.sqlTxn);
                    park(std::move(db.sqlTxn));
                    break;
                case TransactionStmt::Kind::Rollback:
                    if (!db.sqlTxn)
                        throw Error(ErrorCode::Runtime, "cannot rollback - no transaction is active");
                    if (db.running)
                        throw Error(ErrorCode::Busy, "cannot rollback transaction - SQL statements in progress");
                    park(std::move(db.sqlTxn));
                    break;
                case TransactionStmt::Kind::Savepoint: {
                    if (!db.sqlTxn) {
                        auto t = newTxn(dbp, db.readOnly);
                        t->sql = true;
                        t->bySavepoint = true;
                        adoptSqlTxn(db, std::move(t));
                    }
                    bool done = false;
                    savepointControl(*db.sqlTxn, st, done);
                    break;
                }
                case TransactionStmt::Kind::Release:
                case TransactionStmt::Kind::RollbackTo: {
                    if (!db.sqlTxn)
                        throw Error(ErrorCode::Runtime, "no such savepoint: " + st.name);
                    if (db.running)
                        throw Error(ErrorCode::Busy, "cannot release savepoint - SQL statements in progress");
                    bool done = false;
                    savepointControl(*db.sqlTxn, st, done);
                    if (done)
                        park(std::move(db.sqlTxn));
                    break;
                }
            }
            last = Result();
            continue;
        }
        if (m.connection) {
            std::unique_ptr<StatementNode> node = b.freshNode(k);
            if (db.sqlTxn)
                throw Error(ErrorCode::Runtime, std::holds_alternative<VacuumStmt>(node->body)
                                                    ? "cannot VACUUM from within a transaction"
                                                    : "cannot ATTACH database within transaction");
            last = connectionStatement(db, *node, params);
            continue;
        }
        if (db.sqlTxn) {
            // No count of the transaction for the run: while a statement runs, nothing may end it (db.running).
            TxnImpl& t = *db.sqlTxn;
            if (kScripts && b.needsWrite)
                startAsWriter(t);
            try {
                if (n == 1) {
                    // No Result moved into `last` and dropped.
                    Result one = runOne(b, k, t, params, true, each, into, consumer);
                    finish(consumer, one);
                    return one;
                }
                last = runOne(b, k, t, params, true, each, k + 1 == n ? into : nullptr,
                              k + 1 == n ? consumer : nullptr);
            } catch (...) {
                if (t.doomed)
                    park(std::move(db.sqlTxn));
                throw;
            }
            continue;
        }
        Parked held{newTxn(dbp, db.readOnly)};
        start(*held.t, m.mutating || m.writesPragma);
        last = runOne(b, k, *held.t, params, false, each, k + 1 == n ? into : nullptr,
                      k + 1 == n ? consumer : nullptr);
        commit(*held.t);
    }
    finish(consumer, last);
    return last;
}

/// One-off text run with positional values must supply every parameter it
/// uses; a prepared statement instead leaves unbound ones NULL, as SQLite does.
void checkCount(const Batch& b, const std::vector<Value>& params)
{
    if (params.size() < (kScripts ? b.required : b.parameters))
        throw Error(ErrorCode::InvalidArgument, "statement wants " + std::to_string(b.parameters) +
                                                    " parameters, " + std::to_string(params.size()) +
                                                    " were bound");
}

std::vector<Value> bindNamed(const Batch& b, const NamedParams& named)
{
    std::vector<Value> out(b.parameters);
    for (const auto& [name, v] : named) {
        bool found = false;
        for (std::size_t i = 0; i < b.parameterNames.size(); ++i) {
            if (parameterMatches(b.parameterNames[i], name)) {
                out[i] = v;
                found = true;
            }
        }
        if (!found)
            throw Error(ErrorCode::InvalidArgument, "no parameter named " + name);
    }
    return out;
}

}  // namespace

struct StatementImpl
{
    std::shared_ptr<DatabaseImpl> db;
    std::unique_ptr<Batch> batch;
    Params bound;

    StatementImpl() = default;
    StatementImpl(const StatementImpl&) = delete;
    StatementImpl& operator=(const StatementImpl&) = delete;
    /// The batch outlives the statement: the next prepare of its text takes it.
    ~StatementImpl()
    {
        if (batch && db)
            db->statements.give(std::move(batch));
    }
};

}  // namespace internal

// ------------------------------------------------------------ accessors ---

namespace {

int columnIndex(const ColumnNames* names, std::size_t size, std::string_view column) noexcept
{
    if (!names)
        return -1;
    for (std::size_t i = 0; i < names->names.size() && i < size; ++i) {
        if (internal::equalsNoCase(names->names[i], column))
            return int(i);
    }
    for (std::size_t i = 0; i < names->qualified.size() && i < size; ++i) {
        if (!names->qualified[i].empty() && internal::equalsNoCase(names->qualified[i], column))
            return int(i);
    }
    return -1;
}

}  // namespace

namespace internal {

/// Slab-backed storage owned by a Result: all Value cells live in pool chunks
/// (64 -> 4096 values) and all non-inline TEXT/BLOB bytes live in a retained
/// mem::Arena with trailing '\0'. Rewinding on execInto keeps warm chunks in
/// place for zero-allocation steady-state execution.
struct ResultStorage
{
    struct CellChunk
    {
        mem::SizeClassPool::Block block{};
        std::size_t capacity = 0;  ///< in Value units
    };

    mem::Arena bytes{mem::Arena::Options{nullptr, 16u << 10, 8}};
    std::vector<CellChunk> chunks;
    std::size_t chunkIdx = 0;
    std::size_t usedInChunk = 0;

    ~ResultStorage()
    {
        mem::SizeClassPool& pool = mem::SizeClassPool::global();
        for (const CellChunk& c : chunks) {
            if (c.block.data)
                pool.release(c.block);
        }
    }

    Value* allocateCells(std::size_t count)
    {
        if (count == 0)
            return nullptr;
        while (chunkIdx < chunks.size() && chunks[chunkIdx].capacity - usedInChunk < count) {
            ++chunkIdx;
            usedInChunk = 0;
        }
        if (chunkIdx == chunks.size()) {
            const std::size_t prev = chunks.empty() ? 0 : chunks.back().capacity;
            const std::size_t target = prev == 0 ? 64 : std::min<std::size_t>(prev * 2, 4096);
            const std::size_t n = std::max(target, count);
            const std::size_t reqBytes = n * sizeof(Value);
            mem::SizeClassPool::Block blk = mem::SizeClassPool::global().acquire(reqBytes);
            chunks.push_back(CellChunk{blk, blk.capacity / sizeof(Value)});
            usedInChunk = 0;
        }
        Value* at = static_cast<Value*>(chunks[chunkIdx].block.data) + usedInChunk;
        usedInChunk += count;
        return at;
    }

    void copyCellInto(Value& dst, const Value& src)
    {
        const Type t = src.type();
        if (t == Type::Text || t == Type::Blob) {
            const std::string_view b = src.bytes();
            if (b.size() > Value::kInlineBytes) {
                char* mem = static_cast<char*>(bytes.allocate(b.size() + 1, 1));
                if (!b.empty())
                    std::memcpy(mem, b.data(), b.size());
                mem[b.size()] = '\0';
                new (&dst) Value();
                dst.setArenaBytes(t, mem, std::uint32_t(b.size()), src.subtype());
                return;
            }
        }
        new (&dst) Value(src);
    }

    void rewind() noexcept
    {
        bytes.reset();
        chunkIdx = 0;
        usedInChunk = 0;
    }
};

}  // namespace internal

Values::Values(const Value* first, std::size_t count) : size_(std::uint32_t(count))
{
    if (count == 0)
        return;
    data_ = static_cast<Value*>(::operator new(count * sizeof(Value)));
    std::size_t built = 0;
    try {
        for (; built < count; ++built)
            new (data_ + built) Value(first[built]);
    } catch (...) {
        size_ = std::uint32_t(built);
        release();
        throw;
    }
}

void Values::fill(Value* first, std::size_t count, bool move, Value* cells)
{
    release();
    if (count == 0)
        return;
    const bool borrow = cells != nullptr;
    Value* data = borrow ? cells : static_cast<Value*>(::operator new(count * sizeof(Value)));
    std::size_t built = 0;
    try {
        for (; built < count; ++built) {
            if (move) {
                first[built].own();
                new (data + built) Value(std::move(first[built]));
            } else {
                new (data + built) Value(first[built]);
            }
        }
    } catch (...) {
        for (std::size_t i = 0; i < built; ++i)
            data[i].~Value();
        if (!borrow)
            ::operator delete(data);
        throw;
    }
    data_ = data;
    size_ = std::uint32_t(count);
    borrowed_ = borrow;
}

Values::Values(std::vector<Value>&& values) : size_(std::uint32_t(values.size()))
{
    if (size_ == 0)
        return;
    data_ = static_cast<Value*>(::operator new(std::size_t(size_) * sizeof(Value)));
    for (std::size_t i = 0; i < size_; ++i)
        new (data_ + i) Value(std::move(values[i]));
}

Values& Values::operator=(const Values& other)
{
    if (this != &other) {
        Values copy(other);
        release();
        take(copy);
    }
    return *this;
}

Values& Values::operator=(Values&& other) noexcept
{
    if (this != &other) {
        release();
        take(other);
    }
    return *this;
}

void Values::take(Values& other) noexcept
{
    data_ = other.data_;
    size_ = other.size_;
    borrowed_ = other.borrowed_;
    other.data_ = nullptr;
    other.size_ = 0;
    other.borrowed_ = false;
}

void Values::release() noexcept
{
    if (!data_)
        return;
    for (std::size_t i = 0; i < size_; ++i)
        data_[i].~Value();
    if (!borrowed_)
        ::operator delete(data_);
    data_ = nullptr;
    size_ = 0;
    borrowed_ = false;
}

std::uintptr_t Row::retainNames(const ColumnNames* names)
{
    if (!names)
        return 0;
    auto* sp = new std::shared_ptr<const ColumnNames>(names->shared_from_this());
    return reinterpret_cast<std::uintptr_t>(sp) | 1u;
}

const ColumnNames* Row::namesPtr() const noexcept
{
    if (names_ & 1u) {
        auto* sp = reinterpret_cast<const std::shared_ptr<const ColumnNames>*>(names_ & ~std::uintptr_t(1));
        return sp ? sp->get() : nullptr;
    }
    return reinterpret_cast<const ColumnNames*>(names_);
}

void Row::releaseNames() noexcept
{
    if (names_ & 1u) {
        auto* sp = reinterpret_cast<std::shared_ptr<const ColumnNames>*>(names_ & ~std::uintptr_t(1));
        delete sp;
    }
    names_ = 0;
}

Row::Row(const Row& other) : names_(retainNames(other.namesPtr())), values_(other.values_) {}

Row& Row::operator=(const Row& other)
{
    if (this != &other) {
        Row copy(other);
        *this = std::move(copy);
    }
    return *this;
}

Row& Row::operator=(Row&& other) noexcept
{
    if (this != &other) {
        releaseNames();
        names_ = other.names_;
        values_ = std::move(other.values_);
        other.names_ = 0;
    }
    return *this;
}

internal::ResultStorage& Result::ensureStorage()
{
    if (!store_)
        store_ = std::make_unique<internal::ResultStorage>();
    return *store_;
}

void Result::rewindStorage()
{
    rows_.clear();
    if (store_)
        store_->rewind();
}

void Result::appendRow(Value* values, std::size_t count, bool)
{
    if (count == 0) {
        rows_.push_back(Row(names_.get(), Values()));
        return;
    }
    internal::ResultStorage& st = ensureStorage();
    Value* dst = st.allocateCells(count);
    std::size_t built = 0;
    try {
        for (; built < count; ++built)
            st.copyCellInto(dst[built], values[built]);
    } catch (...) {
        for (std::size_t i = 0; i < built; ++i)
            dst[i].~Value();
        throw;
    }
    Values v;
    v.attachBorrowed(dst, count);
    rows_.push_back(Row(names_.get(), std::move(v)));
}

Result::Result() = default;

Result::Result(const Result& other)
    : names_(other.names_), changes_(other.changes_), lastInsertId_(other.lastInsertId_)
{
    if (other.rows_.empty())
        return;
    rows_.reserve(other.rows_.size());
    internal::ResultStorage& st = ensureStorage();
    for (const Row& srcRow : other.rows_) {
        const std::size_t count = srcRow.size();
        if (count == 0) {
            rows_.push_back(Row(names_.get(), Values()));
            continue;
        }
        Value* dst = st.allocateCells(count);
        for (std::size_t i = 0; i < count; ++i)
            st.copyCellInto(dst[i], srcRow[i]);
        Values v;
        v.attachBorrowed(dst, count);
        rows_.push_back(Row(names_.get(), std::move(v)));
    }
}

Result& Result::operator=(const Result& other)
{
    if (this != &other) {
        Result copy(other);
        *this = std::move(copy);
    }
    return *this;
}

Result::Result(Result&& other) noexcept
    : names_(std::move(other.names_)),
      store_(std::move(other.store_)),
      rows_(std::move(other.rows_)),
      changes_(other.changes_),
      lastInsertId_(other.lastInsertId_)
{
    other.changes_ = 0;
    other.lastInsertId_ = 0;
}

Result& Result::operator=(Result&& other) noexcept
{
    if (this != &other) {
        // Destroy rows before store_ releases the cell chunks.
        rows_.clear();
        store_ = std::move(other.store_);
        names_ = std::move(other.names_);
        rows_ = std::move(other.rows_);
        changes_ = other.changes_;
        lastInsertId_ = other.lastInsertId_;
        other.changes_ = 0;
        other.lastInsertId_ = 0;
    }
    return *this;
}

Result::~Result()
{
    // Destroy rows before store_ releases the cell chunks.
    rows_.clear();
}

const Value& RowView::at(std::size_t i) const
{
    if (i >= size_)
        throw Error(ErrorCode::InvalidArgument, "column " + std::to_string(i) + " is out of range");
    return values_[i];
}

const Value& RowView::at(std::string_view column) const
{
    const int i = columnIndex(names_->get(), size_, column);
    if (i < 0)
        throw Error(ErrorCode::NoSuchColumn, "no such result column: " + std::string(column));
    return values_[std::size_t(i)];
}

const std::vector<std::string>& RowView::columns() const
{
    static const std::vector<std::string> kNone;
    return *names_ ? (*names_)->names : kNone;
}

Row RowView::row() const
{
    Row r;
    r.names_ = Row::retainNames(names_->get());
    r.values_ = Values(values_, size_);
    return r;
}

const Value& Row::at(std::size_t i) const
{
    if (i >= values_.size())
        throw Error(ErrorCode::InvalidArgument, "column " + std::to_string(i) + " is out of range");
    return values_[i];
}

bool Row::has(std::string_view column) const noexcept
{
    return columnIndex(namesPtr(), values_.size(), column) >= 0;
}

const Value& Row::at(std::string_view column) const
{
    const int i = columnIndex(namesPtr(), values_.size(), column);
    if (i < 0)
        throw Error(ErrorCode::NoSuchColumn, "no such result column: " + std::string(column));
    return values_[std::size_t(i)];
}

const std::vector<std::string>& Result::columns() const
{
    static const std::vector<std::string> kNone;
    return names_ ? names_->names : kNone;
}

const std::vector<std::string>& Result::qualifiedColumns() const
{
    static const std::vector<std::string> kNone;
    return names_ ? names_->qualified : kNone;
}

const std::vector<std::string>& Result::declaredTypes() const
{
    static const std::vector<std::string> kNone;
    return names_ ? names_->types : kNone;
}

const Row& Result::at(std::size_t i) const
{
    if (i >= rows_.size())
        throw Error(ErrorCode::InvalidArgument, "row " + std::to_string(i) + " is out of range");
    return rows_[i];
}

// ---------------------------------------------------------- transaction ---

Transaction::Transaction(Transaction&&) noexcept = default;
Transaction& Transaction::operator=(Transaction&&) noexcept = default;

Transaction::~Transaction()
{
    internal::park(std::move(impl_));
}

Result Transaction::exec(std::string_view text, const NamedParams& params)
{
    if (remote_)
        return internal::remoteExec(*remote_->session, text, nullptr, &params, remote_.get(), nullptr, nullptr);
    internal::TxnImpl& t = internal::live(impl_);
    const std::shared_ptr<internal::Batch> held = t.db->cache.get(text);
    return exec(text, internal::bindNamed(*held, params));
}

Result Transaction::exec(std::string_view text, const Params& params)
{
    return run(text, params, nullptr);
}

std::uint64_t Transaction::exec(std::string_view text, const Params& params, ResultConsumer& consumer)
{
    return run(text, params, &consumer).changes();
}

std::uint64_t Transaction::exec(std::string_view text, const NamedParams& params, ResultConsumer& consumer)
{
    if (remote_)
        return internal::remoteExec(*remote_->session, text, nullptr, &params, remote_.get(), &consumer, nullptr).changes();
    internal::TxnImpl& t = internal::live(impl_);
    const std::shared_ptr<internal::Batch> held = t.db->cache.get(text);
    return run(text, internal::bindNamed(*held, params), &consumer).changes();
}

Result Transaction::run(std::string_view text, const Params& params, ResultConsumer* consumer)
{
    if (remote_)
        return internal::remoteExec(*remote_->session, text, &params, nullptr, remote_.get(), consumer, nullptr);
    internal::TxnImpl& t = internal::live(impl_);
    const std::shared_ptr<internal::Batch> held = t.db->cache.get(text);
    internal::Batch& b = *held;
    struct RunningGuard
    {
        bool& flag;
        explicit RunningGuard(bool& f) : flag(f) { flag = true; }
        ~RunningGuard() { flag = false; }
    } runningGuard{b.running};
    internal::checkCount(b, params);
    if (b.script) {
        try {
            return internal::execScript(t.db, &t, b, params, nullptr, consumer);
        } catch (...) {
            if (t.doomed)
                internal::park(std::move(impl_));
            throw;
        }
    }
    Result last;
    for (std::size_t k = 0; k < b.meta.size(); ++k) {
        const internal::StatementMeta& m = b.meta[k];
        if (m.connection)
            throw Error(ErrorCode::Runtime, "cannot ATTACH database within transaction");
        if (m.control) {
            const internal::TransactionStmt& st = *b.controls[k];
            if (st.kind == internal::TransactionStmt::Kind::Begin)
                throw Error(ErrorCode::Runtime, "cannot start a transaction within a transaction");
            if (st.kind == internal::TransactionStmt::Kind::Commit ||
                st.kind == internal::TransactionStmt::Kind::Rollback)
                throw Error(ErrorCode::BadTransaction, "use Transaction::commit() or rollback()");
            bool done = false;
            internal::savepointControl(t, st, done);
            last = Result();
            continue;
        }
        try {
            last = internal::runOne(b, k, t, params, true, nullptr, nullptr,
                                    k + 1 == b.meta.size() ? consumer : nullptr);
        } catch (...) {
            if (t.doomed)
                internal::park(std::move(impl_));
            throw;
        }
    }
    internal::finish(consumer, last);
    return last;
}

void Transaction::commit()
{
    if (remote_) {
        internal::remoteFinishTxn(*remote_, true);
        return;
    }
    internal::TxnImpl& t = internal::live(impl_);
    internal::commit(t);
    internal::park(std::move(impl_));
}

void Transaction::rollback()
{
    if (remote_) {
        internal::remoteFinishTxn(*remote_, false);
        return;
    }
    internal::park(std::move(impl_));
}

bool Transaction::latest() const
{
    if (remote_ || !impl_)
        return false;
    const internal::TxnImpl& t = *impl_;
    if (!t.started || !t.levels.empty())
        return false;
    for (const nosql::Txn& root : t.roots) {
        if (root.valid() && !root.isLatest())
            return false;
    }
    return true;
}

nosql::Txn& Transaction::txn()
{
    if (remote_)
        throw Error(ErrorCode::Unsupported, "txn() is local-only: a remote transaction has no libnosql transaction here");
    internal::TxnImpl& t = internal::live(impl_);
    if (!t.levels.empty()) {
        for (auto it = t.levels.rbegin(); it != t.levels.rend(); ++it) {
            if (!(*it)->txns.empty() && (*it)->txns[0].valid())
                return (*it)->txns[0];
        }
    }
    return t.roots[0];
}

// ----------------------------------------------------- prepared statement --

namespace {

[[noreturn]] [[gnu::cold]] void notPrepared()
{
    throw Error(ErrorCode::InvalidArgument, "the statement is not prepared");
}

/// Called on every bind and run: in line, with its error out of the way.
inline internal::StatementImpl& live(const std::shared_ptr<internal::StatementImpl>& impl)
{
    if (SQL_UNLIKELY(!impl))
        notPrepared();
    return *impl;
}

/// Binds every parameter into the statement's own cells, which keep their
/// buffers; a borrowing value stays a borrow, as bind(index, value) keeps it.
void bindInPlace(internal::StatementImpl& s, std::initializer_list<Value> params)
{
    if (params.size() != s.bound.size())
        throw Error(ErrorCode::InvalidArgument,
                    "statement takes " + std::to_string(s.bound.size()) + " parameters, " +
                        std::to_string(params.size()) + " were given");
    Value* cell = s.bound.data();
    for (const Value& v : params) {
        if (v.borrowed())
            cell->borrow(v);
        else
            *cell = v;
        ++cell;
    }
}

/// bindInPlace for a remote statement.
void bindRemote(internal::RemoteStatement& s, std::initializer_list<Value> params)
{
    if (params.size() != s.bound.size())
        throw Error(ErrorCode::InvalidArgument,
                    "statement takes " + std::to_string(s.bound.size()) + " parameters, " +
                        std::to_string(params.size()) + " were given");
    std::size_t i = 0;
    for (const Value& v : params)
        s.bound[i++] = v;
}

/// Statement::each over a remote statement: the callback as a consumer.
struct VisitorConsumer final : ResultConsumer
{
    explicit VisitorConsumer(const RowVisitor& f) : fn(f) {}
    void begin(const ResultShape&) override {}
    bool row(const RowView& r) override { return fn(r); }
    void end(std::uint64_t, std::int64_t) override {}
    const RowVisitor& fn;
};

}  // namespace

Statement::Statement(Statement&&) noexcept = default;
Statement& Statement::operator=(Statement&&) noexcept = default;
Statement::~Statement() = default;

const std::string& Statement::sql() const
{
    if (remote_)
        return remote_->info.sql;
    return live(impl_).batch->text;
}

std::size_t Statement::parameters() const
{
    if (remote_)
        return remote_->bound.size();
    return live(impl_).bound.size();
}

std::size_t Statement::parameterIndex(std::string_view name) const
{
    if (remote_) {
        for (std::size_t i = 0; i < remote_->info.names.size(); ++i)
            if (internal::parameterMatches(remote_->info.names[i], name))
                return i + 1;
        return 0;
    }
    const internal::Batch& b = *live(impl_).batch;
    for (std::size_t i = 0; i < b.parameterNames.size(); ++i) {
        if (internal::parameterMatches(b.parameterNames[i], name))
            return i + 1;
    }
    return 0;
}

std::string Statement::parameterName(std::size_t index) const
{
    if (remote_) {
        if (index < 1 || index > remote_->info.names.size())
            return {};
        return remote_->info.names[index - 1];
    }
    const internal::Batch& b = *live(impl_).batch;
    if (index < 1 || index > b.parameterNames.size())
        return {};
    return b.parameterNames[index - 1];
}

bool Statement::writes() const
{
    if (remote_)
        return remote_->info.writes;
    return live(impl_).batch->needsWrite;
}

std::vector<std::string> Statement::columnNames()
{
    if (remote_)
        return remote_->info.columns;
    internal::StatementImpl& s = live(impl_);
    internal::Batch& b = *s.batch;
    if (b.meta.empty() || b.meta.back().control || b.meta.back().connection)
        return {};
    const std::size_t k = b.meta.size() - 1;
    internal::Parked held{internal::newTxn(s.db, true)};
    internal::start(*held.t, false);
    internal::ensurePlanned(b, k, held.t->session);
    internal::Program& p = *b.programs[k];
    if (p.select)
        return std::get<internal::SelectStmt>(p.node->body).forJson ? std::vector<std::string>{"json"}
                                                                     : p.select->names;
    if (p.exec)
        if (const std::vector<std::string>* names = p.exec->returningNames())
            return *names;
    return {};
}

namespace {
[[noreturn]] [[gnu::cold]] [[gnu::noinline]] void noParameter(std::size_t index, std::size_t count)
{
    throw Error(ErrorCode::InvalidArgument,
                "no parameter " + std::to_string(index) + "; the statement has " + std::to_string(count));
}
}  // namespace

Statement& Statement::bind(std::size_t index, Value value)
{
    if (SQL_UNLIKELY(remote_)) {
        if (index < 1 || index > remote_->bound.size())
            noParameter(index, remote_->bound.size());
        remote_->bound[index - 1] = std::move(value);
        return *this;
    }
    internal::StatementImpl& s = live(impl_);
    if (SQL_UNLIKELY(index < 1 || index > s.bound.size()))
        noParameter(index, s.bound.size());
    s.bound[index - 1] = std::move(value);
    return *this;
}

Value& Statement::parameter(std::size_t index)
{
    if (SQL_UNLIKELY(remote_)) {
        if (index < 1 || index > remote_->bound.size())
            noParameter(index, remote_->bound.size());
        return remote_->bound[index - 1];
    }
    internal::StatementImpl& s = live(impl_);
    if (SQL_UNLIKELY(index < 1 || index > s.bound.size()))
        noParameter(index, s.bound.size());
    return s.bound[index - 1];
}

Statement& Statement::bind(std::string_view name, Value value)
{
    const std::size_t i = parameterIndex(name);
    if (i == 0)
        throw Error(ErrorCode::InvalidArgument, "no parameter named " + std::string(name));
    return bind(i, std::move(value));
}

Statement& Statement::bind(const Params& params)
{
    if (remote_) {
        if (params.size() != remote_->bound.size())
            throw Error(ErrorCode::InvalidArgument, "statement takes " + std::to_string(remote_->bound.size()) +
                                                        " parameters, " + std::to_string(params.size()) + " were given");
        remote_->bound = params;
        return *this;
    }
    internal::StatementImpl& s = live(impl_);
    if (params.size() != s.bound.size())
        throw Error(ErrorCode::InvalidArgument, "statement takes " + std::to_string(s.bound.size()) +
                                                    " parameters, " + std::to_string(params.size()) +
                                                    " were given");
    s.bound = params;
    return *this;
}

Statement& Statement::bind(const NamedParams& params)
{
    for (const auto& [name, v] : params)
        bind(std::string_view(name), v);
    return *this;
}

Statement& Statement::clear()
{
    if (remote_) {
        remote_->bound.assign(remote_->bound.size(), Value());
        return *this;
    }
    internal::StatementImpl& s = live(impl_);
    for (Value& v : s.bound)
        v.clearKeepCapacity();
    return *this;
}

Result Statement::exec()
{
    if (remote_)
        return internal::remoteExecStatement(*remote_, nullptr, nullptr, nullptr);
    internal::StatementImpl& s = live(impl_);
    return internal::execBatch(s.db, *s.batch, s.bound);
}

Result Statement::exec(Transaction& txn)
{
    if (remote_)
        return internal::remoteExecStatement(*remote_, txn.remote_.get(), nullptr, nullptr);
    return run(txn, nullptr);
}

Result Statement::exec(std::initializer_list<Value> params)
{
    if (remote_) {
        bindRemote(*remote_, params);
        return exec();
    }
    bindInPlace(live(impl_), params);
    return exec();
}

Result Statement::exec(Transaction& txn, std::initializer_list<Value> params)
{
    if (remote_) {
        bindRemote(*remote_, params);
        return exec(txn);
    }
    bindInPlace(live(impl_), params);
    return exec(txn);
}

Result& Statement::execInto(Result& out)
{
    if (remote_) {
        internal::remoteExecStatement(*remote_, nullptr, nullptr, &out);
        return out;
    }
    internal::StatementImpl& s = live(impl_);
    internal::execBatch(s.db, *s.batch, s.bound, nullptr, nullptr, &out);
    return out;
}

Result& Statement::execInto(Transaction& txn, Result& out)
{
    if (remote_) {
        internal::remoteExecStatement(*remote_, txn.remote_.get(), nullptr, &out);
        return out;
    }
    run(txn, nullptr, &out);
    return out;
}

std::uint64_t Statement::each(const RowCallback& fn)
{
    return eachRow(nullptr, RowVisitor(fn));
}

std::uint64_t Statement::each(Transaction& txn, const RowCallback& fn)
{
    return eachRow(&txn, RowVisitor(fn));
}

std::uint64_t Statement::eachRow(Transaction* txn, RowVisitor fn)
{
    if (remote_) {
        VisitorConsumer consumer{fn};
        return internal::remoteExecStatement(*remote_, txn ? txn->remote_.get() : nullptr, &consumer, nullptr).changes();
    }
    if (txn)
        return run(*txn, &fn).changes();
    internal::StatementImpl& s = live(impl_);
    return internal::execBatch(s.db, *s.batch, s.bound, &fn).changes();
}

std::uint64_t Statement::exec(ResultConsumer& consumer)
{
    if (remote_)
        return internal::remoteExecStatement(*remote_, nullptr, &consumer, nullptr).changes();
    internal::StatementImpl& s = live(impl_);
    return internal::execBatch(s.db, *s.batch, s.bound, nullptr, &consumer).changes();
}

std::uint64_t Statement::exec(Transaction& txn, ResultConsumer& consumer)
{
    if (remote_)
        return internal::remoteExecStatement(*remote_, txn.remote_.get(), &consumer, nullptr).changes();
    return run(txn, nullptr, nullptr, &consumer).changes();
}

Result Statement::run(Transaction& txn, const RowVisitor* each, Result* into, ResultConsumer* consumer)
{
    internal::StatementImpl& s = live(impl_);
    internal::TxnImpl& t = internal::live(txn.impl_);
    internal::Batch& b = *s.batch;
    if (b.anyControl || b.anyConnection)
        throw Error(ErrorCode::BadTransaction, "transaction control inside a Transaction; use its methods");
    if (b.script) {
        try {
            Result r = internal::execScript(t.db, &t, b, s.bound, each, consumer);
            if (into)
                *into = r;
            return r;
        } catch (...) {
            if (t.doomed)
                internal::park(std::move(txn.impl_));
            throw;
        }
    }
    const std::size_t n = b.meta.size();
    // The results before the last are dropped where they are made; the last is returned with no move.
    const auto one = [&](std::size_t k) {
        try {
            return internal::runOne(b, k, t, s.bound, true, each, into, k + 1 == n ? consumer : nullptr);
        } catch (...) {
            if (t.doomed)
                internal::park(std::move(txn.impl_));
            throw;
        }
    };
    for (std::size_t k = 0; k + 1 < n; ++k)
        (void)one(k);
    Result last = n ? one(n - 1) : Result();
    internal::finish(consumer, last);
    return last;
}

// ------------------------------------------------------------- database ---

Database Database::Options::open(const std::filesystem::path& path) const
{
    auto impl = std::make_shared<internal::DatabaseImpl>();
    impl->options.maxSize = maxSize_;
    impl->options.flushDriveCache = flushDriveCache_;
    impl->options.durability = durabilitySet_
                                   ? durability_
                                   : (durable_ ? nosql::Durability::Safe : nosql::Durability::None);
    impl->options.cacheReads = cacheReads_;
    impl->options.allowAttach = allowAttach_;
    impl->options.revalidate = revalidateAfter_;
    impl->options.syncInterval = syncInterval_;
    impl->options.pageSize = pageSize_;
    impl->options.initialSize = initialSize_;
    impl->options.growthStep = growthStep_;
    impl->options.bufferCache = bufferCache_;
    impl->options.dirtyLimit = dirtyLimit_;
    impl->conn.busyTimeout = busyTimeout_.count();
    struct Preset
    {
        std::uint64_t statements, scratch, sort, arena;
    };
    static constexpr Preset kPresets[] = {
        {8, 64ull << 10, 8ull << 20, 1024},      // Compact
        {32, 2ull << 20, 64ull << 20, 4096},     // Balanced
        {128, 16ull << 20, 256ull << 20, 16384}, // Throughput
    };
    const Preset& preset = kPresets[static_cast<int>(profile_)];
    auto pick = [](std::uint64_t set, std::uint64_t fallback) { return set == kUnset ? fallback : set; };
    impl->conn.sortMemory = pick(sortMemory_, preset.sort);
    impl->conn.statementMemory = pick(statementMemory_, profile_ == MemoryProfile::Compact ? 128ull << 20 : 0);
    impl->conn.scratchRetain = pick(scratchRetain_, preset.scratch);
    impl->options.statementCache = std::size_t(pick(statementCache_, preset.statements));
    impl->options.arenaBlock = std::size_t(pick(arenaBlock_, preset.arena));
    impl->cache.configure(impl->options);
    impl->statements.configure(impl->options);
    impl->readOnly = readOnly_;
    impl->stores.push_back(internal::openFile("main", path, impl->options, readOnly_, create_));
    impl->stores.emplace_back();  // temp, opened on first use
    Database db;
    db.impl_ = std::move(impl);
    return db;
}

Database::~Database() = default;

const std::filesystem::path& Database::path() const
{
    if (remote_)
        return internal::remotePath(*remote_);
    return internal::open(impl_).stores[0]->path;
}

Result Database::exec(std::string_view text, const Params& params)
{
    if (remote_)
        return internal::remoteExec(*remote_, text, &params, nullptr, nullptr, nullptr, nullptr);
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    internal::checkCount(*b, params);
    return internal::execBatch(impl_, *b, params);
}

Result Database::exec(std::string_view text, const NamedParams& params)
{
    if (remote_)
        return internal::remoteExec(*remote_, text, nullptr, &params, nullptr, nullptr, nullptr);
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    return internal::execBatch(impl_, *b, internal::bindNamed(*b, params));
}

std::vector<Result> Database::execAll(std::string_view text, const Params& params)
{
    std::vector<Result> all;
    if (remote_ || !internal::kScripts) {
        all.push_back(exec(text, params));
        return all;
    }
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    internal::checkCount(*b, params);
    Result last = internal::execScript(impl_, nullptr, *b, params, nullptr, nullptr, &all);
    if (all.empty())
        all.push_back(std::move(last));
    return all;
}

std::vector<Result> Database::execAll(std::string_view text, const NamedParams& params)
{
    std::vector<Result> all;
    if (remote_ || !internal::kScripts) {
        all.push_back(exec(text, params));
        return all;
    }
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    Result last = internal::execScript(impl_, nullptr, *b, internal::bindNamed(*b, params), nullptr, nullptr, &all);
    if (all.empty())
        all.push_back(std::move(last));
    return all;
}

std::uint64_t Database::execAll(std::string_view text, const Params& params, ResultConsumer& consumer)
{
    if (remote_ || !internal::kScripts)
        return exec(text, params, consumer);
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    internal::checkCount(*b, params);
    const Params& bound = params;
    if (!b->script)
        return internal::execBatch(impl_, *b, bound, nullptr, &consumer).changes();
    std::vector<Result> all;
    Result last = internal::execScript(impl_, nullptr, *b, bound, nullptr, nullptr, &all);
    if (all.empty())
        all.push_back(std::move(last));
    for (const Result& r : all)
        internal::replay(consumer, r);
    return all.back().changes();
}

std::uint64_t Database::execAll(std::string_view text, const NamedParams& params, ResultConsumer& consumer)
{
    if (remote_ || !internal::kScripts)
        return exec(text, params, consumer);
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    const std::vector<Value> bound = internal::bindNamed(*b, params);
    if (!b->script)
        return internal::execBatch(impl_, *b, bound, nullptr, &consumer).changes();
    std::vector<Result> all;
    Result last = internal::execScript(impl_, nullptr, *b, bound, nullptr, nullptr, &all);
    if (all.empty())
        all.push_back(std::move(last));
    for (const Result& r : all)
        internal::replay(consumer, r);
    return all.back().changes();
}

std::uint64_t Database::exec(std::string_view text, const Params& params, ResultConsumer& consumer)
{
    if (remote_)
        return internal::remoteExec(*remote_, text, &params, nullptr, nullptr, &consumer, nullptr).changes();
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    internal::checkCount(*b, params);
    return internal::execBatch(impl_, *b, params, nullptr, &consumer).changes();
}

std::uint64_t Database::exec(std::string_view text, const NamedParams& params, ResultConsumer& consumer)
{
    if (remote_)
        return internal::remoteExec(*remote_, text, nullptr, &params, nullptr, &consumer, nullptr).changes();
    internal::DatabaseImpl& db = internal::open(impl_);
    const std::shared_ptr<internal::Batch> b = db.cached(text);
    return internal::execBatch(impl_, *b, internal::bindNamed(*b, params), nullptr, &consumer).changes();
}

Statement Database::prepare(std::string_view text)
{
    if (remote_)
        return Statement(internal::remotePrepare(remote_, text));
    internal::DatabaseImpl& db = internal::open(impl_);
    auto stmt = std::make_shared<internal::StatementImpl>();
    stmt->db = impl_;
    stmt->batch = db.statements.take(text);
    if (!stmt->batch)
        stmt->batch = std::make_unique<internal::Batch>(text, db.options.arenaBlock);
    for (const internal::StatementMeta& m : stmt->batch->meta) {
        if ((m.mutating || m.writesPragma) && db.readOnly)
            throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
    }
    stmt->bound.assign(stmt->batch->parameters, Value());
    return Statement(std::move(stmt));
}

Transaction Database::begin()
{
    if (remote_)
        return Transaction(internal::remoteBegin(remote_, false));
    internal::DatabaseImpl& db = internal::open(impl_);
    if (db.sqlTxn)
        throw Error(ErrorCode::BadTransaction, "a transaction opened with BEGIN is active");
    auto t = internal::newTxn(impl_, db.readOnly);
    internal::start(*t, !db.readOnly);
    return Transaction(std::move(t));
}

Transaction Database::beginRead() const
{
    if (remote_)
        return Transaction(internal::remoteBegin(remote_, true));
    internal::DatabaseImpl& db = internal::open(impl_);
    if (db.sqlTxn)
        throw Error(ErrorCode::BadTransaction, "a transaction opened with BEGIN is active");
    auto t = internal::newTxn(impl_, true);
    internal::start(*t, false);
    return Transaction(std::move(t));
}

namespace {
/// Another handle on the store `source` has open: shares the file, mapping and
/// lock (no second open) but has its own schema cache, statements, transactions
/// and counters.
Database siblingOf(internal::DatabaseImpl& source, bool readOnly, std::shared_ptr<internal::DatabaseImpl>& out)
{
    auto impl = std::make_shared<internal::DatabaseImpl>();
    impl->options = source.options;
    impl->conn.sortMemory = source.conn.sortMemory.load(std::memory_order_relaxed);
    impl->conn.statementMemory = source.conn.statementMemory.load(std::memory_order_relaxed);
    impl->conn.scratchRetain = source.conn.scratchRetain.load(std::memory_order_relaxed);
    impl->conn.busyTimeout = source.conn.busyTimeout.load(std::memory_order_relaxed);
    impl->cache.configure(impl->options);
    impl->statements.configure(impl->options);
    impl->readOnly = readOnly || source.readOnly;
    auto main = std::make_unique<internal::StoreHandle>();
    main->name = "main";
    main->path = source.stores[0]->path;
    main->displayPath = source.stores[0]->displayPath;
    main->env = source.stores[0]->env.share();
    main->schema = source.stores[0]->schema;
    main->readOnly = readOnly || source.stores[0]->readOnly;
    impl->stores.push_back(std::move(main));
    impl->stores.emplace_back();
    out = std::move(impl);
    return Database();
}
}  // namespace

Database Database::openReader() const
{
    if (remote_) {
        Database db;
        db.remote_ = internal::remoteSibling(*remote_, true);
        return db;
    }
    std::shared_ptr<internal::DatabaseImpl> impl;
    Database db = siblingOf(internal::open(impl_), true, impl);
    db.impl_ = std::move(impl);
    return db;
}

Database Database::openHandle() const
{
    if (remote_) {
        Database db;
        db.remote_ = internal::remoteSibling(*remote_, false);
        return db;
    }
    std::shared_ptr<internal::DatabaseImpl> impl;
    Database db = siblingOf(internal::open(impl_), false, impl);
    db.impl_ = std::move(impl);
    return db;
}

std::int64_t Database::changes() const
{
    if (remote_)
        return internal::remoteChanges(*remote_);
    return internal::open(impl_).conn.changes;
}

std::int64_t Database::totalChanges() const
{
    if (remote_)
        return internal::remoteTotalChanges(*remote_);
    return internal::open(impl_).conn.totalChanges;
}

std::int64_t Database::lastInsertRowid() const
{
    if (remote_)
        return internal::remoteLastInsertRowid(*remote_);
    return internal::open(impl_).conn.lastInsertRowid;
}

bool Database::inTransaction() const
{
    if (remote_)
        return internal::remoteInTransaction(*remote_);
    return internal::open(impl_).sqlTxn != nullptr;
}

bool Database::holdsWriter() const
{
    if (remote_)
        return false;
    const internal::TxnImpl* t = internal::open(impl_).sqlTxn.get();
    return t && t->started && t->writer;
}

std::chrono::milliseconds Database::busyTimeout() const
{
    if (remote_)
        return std::chrono::milliseconds(0);
    return std::chrono::milliseconds(internal::open(impl_).conn.busyTimeout.load());
}

void Database::setBusyTimeout(std::chrono::milliseconds wait)
{
    if (!remote_)
        internal::open(impl_).conn.busyTimeout.store(wait.count());
}

namespace {

internal::DatabaseImpl& functionsOf(const std::shared_ptr<internal::DatabaseImpl>& impl, bool remote, std::string_view name,
                                    int argCount)
{
    if (remote)
        throw Error(ErrorCode::Unsupported, "a remote database runs no functions of the caller's");
    internal::DatabaseImpl& d = internal::open(impl);
    if (name.empty() || argCount < -1 || argCount > 127)
        throw Error(ErrorCode::InvalidArgument, "a function needs a name and -1 to 127 arguments");
    if (d.running > 0)
        throw Error(ErrorCode::Busy, "unable to delete/modify user-function due to active statements");
    return d;
}

}  // namespace

void Database::createFunction(std::string_view name, int argCount, ScalarFunction fn, FunctionOptions options)
{
    internal::DatabaseImpl& d = functionsOf(impl_, bool(remote_), name, argCount);
    if (!fn)
        throw Error(ErrorCode::InvalidArgument, "createFunction needs a function");
    auto user = std::make_shared<internal::UserFunction>();
    user->scalar = std::move(fn);
    internal::addUserFunction(d.conn, name, argCount, std::move(user),
                              (options.deterministic ? internal::kDeterministic : 0u) | (options.directOnly ? internal::kDirectOnly : 0u));
}

void Database::createAggregate(std::string_view name, int argCount, AggregateFactory make, FunctionOptions options)
{
    internal::DatabaseImpl& d = functionsOf(impl_, bool(remote_), name, argCount);
    if (!make)
        throw Error(ErrorCode::InvalidArgument, "createAggregate needs a factory");
    auto user = std::make_shared<internal::UserFunction>();
    user->aggregate = std::move(make);
    internal::addUserFunction(d.conn, name, argCount, std::move(user),
                              (options.deterministic ? internal::kDeterministic : 0u) | (options.directOnly ? internal::kDirectOnly : 0u) |
                                  (options.window ? internal::kInvertible : internal::kNoWindow));
}

bool Database::removeFunction(std::string_view name, int argCount)
{
    return internal::removeUserFunction(functionsOf(impl_, bool(remote_), name, argCount).conn, name, argCount);
}

void Database::createCollation(std::string_view name, CollationFunction compare)
{
    internal::registerCollation(name, std::move(compare));
}

bool Database::removeCollation(std::string_view name)
{
    return internal::unregisterCollation(name);
}

void Database::setUpdateHook(UpdateHook hook)
{
    internal::ConnectionState& c = internal::open(impl_).conn;
    if (!hook) {
        c.updateHook = nullptr;
        return;
    }
    c.updateHook = [hook = std::move(hook)](int op, std::string_view schema, std::string_view table, std::int64_t rowid) {
        hook(RowChange(op), schema, table, rowid);
    };
}

void Database::setMessageHook(std::function<void(std::string_view)> hook)
{
    internal::open(impl_).conn.tsql.onMessage = std::move(hook);
}

void Database::setCommitHook(std::function<bool()> hook)
{
    internal::open(impl_).conn.commitHook = std::move(hook);
}

void Database::setRollbackHook(std::function<void()> hook)
{
    internal::open(impl_).conn.rollbackHook = std::move(hook);
}

std::uint64_t Database::statementMemoryLimit() const
{
    return remote_ ? 0 : internal::open(impl_).conn.statementMemory.load();
}

void Database::setStatementMemoryLimit(std::uint64_t bytes)
{
    if (!remote_)
        internal::open(impl_).conn.statementMemory.store(bytes);
}

void Database::allowFileStatements(bool on)
{
    if (!remote_)
        internal::open(impl_).options.allowAttach = on;
}

bool Database::pristine() const
{
    if (remote_)
        return false;
    const internal::DatabaseImpl& d = internal::open(impl_);
    const internal::ConnectionState& c = d.conn;
    return d.stores.size() == 2 && !d.stores[1] && !d.sqlTxn && c.foreignKeys == internal::kPostgresql && !c.recursiveTriggers &&
           c.caseSensitiveLike == internal::kLikeHonorsCase && !c.deferForeignKeys && !c.ignoreCheckConstraints && !c.queryOnly &&
           !c.reverseUnorderedSelects && !c.legacyAlterTable && c.cacheSize == -2000 && c.tempStore == 0;
}

void Database::interrupt()
{
    if (remote_) {
        internal::remoteInterrupt(*remote_);
        return;
    }
    internal::open(impl_).interrupted.store(true, std::memory_order_relaxed);
}

namespace {

template <class Fn>
auto withSchema(const std::shared_ptr<internal::DatabaseImpl>& impl, Fn&& fn)
{
    internal::DatabaseImpl& db = internal::open(impl);
    nosql::Txn t = db.stores[0]->env.readTxn();
    internal::Catalog cat(t, *db.stores[0]->schema);
    auto r = fn(cat);
    t.abort();
    return r;
}

ColumnInfo columnInfo(const internal::Table& t, std::size_t i)
{
    const internal::Column& c = t.columns[i];
    ColumnInfo info;
    info.name = c.name;
    if (t.strict) {
        switch (c.strictType) {
            case internal::StrictType::Any: info.type = Type::Null; break;
            case internal::StrictType::Integer: info.type = Type::Integer; break;
            case internal::StrictType::Real: info.type = Type::Real; break;
            case internal::StrictType::Text: info.type = Type::Text; break;
            case internal::StrictType::Blob: info.type = Type::Blob; break;
            case internal::StrictType::Datetime: info.type = Type::Datetime; break;
        }
    }
    info.declaredType = c.declType;
    info.affinity = internal::toString(c.affinity);
    info.collation = internal::toString(c.collation);
    info.primaryKey = c.primaryKey;
    info.notNull = c.notNull;
    info.hasDefault = c.hasDefault;
    if (c.hasDefault && c.defaultConstant)
        info.defaultValue = c.defaultValue;
    info.defaultSql = c.defaultSql;
    info.generated = c.generated;
    for (const internal::Index* ix : t.indexes) {
        if (ix->unique && ix->parts.size() == 1 && ix->parts[0].column == int(i) && ix->whereSql.empty())
            info.unique = true;
    }
    if (t.primaryKey.size() == 1 && t.primaryKey[0] == int(i))
        info.unique = true;
    return info;
}

}  // namespace

std::vector<std::string> Database::tables() const
{
    if (remote_)
        return internal::remoteTables(*remote_);
    return withSchema(impl_, [](internal::Catalog& cat) {
        std::vector<std::string> out;
        for (const auto& t : cat.schema().tables) {
            if (t->name.size() >= 7 && internal::equalsNoCase(t->name.substr(0, 7), "sqlite_"))
                continue;
            out.push_back(t->name);
        }
        return out;
    });
}

TableInfo Database::table(std::string_view name) const
{
    if (remote_)
        return internal::remoteTable(*remote_, name);
    const std::string wanted(name);
    return withSchema(impl_, [&](internal::Catalog& cat) {
        const internal::Table* t = cat.findTable(wanted);
        if (!t)
            throw Error(ErrorCode::NoSuchTable, "no such table: " + wanted);
        TableInfo info;
        info.name = t->name;
        for (std::size_t i = 0; i < t->columns.size(); ++i)
            info.columns.push_back(columnInfo(*t, i));
        info.primaryKey = t->primaryKey;
        info.strict = t->strict;
        info.withoutRowid = t->withoutRowid;
        info.sql = t->sql;
        return info;
    });
}

std::vector<IndexInfo> Database::indexes(std::string_view table) const
{
    if (remote_)
        return internal::remoteIndexes(*remote_, table);
    const std::string wanted(table);
    return withSchema(impl_, [&](internal::Catalog& cat) {
        std::vector<IndexInfo> out;
        for (const auto& ix : cat.schema().indexes) {
            if (!wanted.empty() && !internal::equalsNoCase(ix->table, wanted))
                continue;
            const internal::Table* t = cat.findTable(ix->table);
            IndexInfo info;
            info.name = ix->name;
            info.table = ix->table;
            info.unique = ix->unique;
            info.partial = !ix->whereSql.empty();
            info.sql = ix->sql;
            for (const internal::IndexPart& p : ix->parts) {
                if (p.column >= 0)
                    info.columns.push_back(t->columns[std::size_t(p.column)].name);
                else if (p.column == -2)
                    info.columns.push_back("rowid");
                else
                    info.columns.push_back(p.exprSql);
            }
            out.push_back(std::move(info));
        }
        return out;
    });
}

nosql::Env& Database::env() const
{
    if (remote_)
        throw Error(ErrorCode::Unsupported, "env() is local-only: a remote database has no libnosql store here");
    return internal::open(impl_).stores[0]->env;
}

Database Database::connect(std::string_view url, const RemoteOptions& options)
{
    Database db;
    db.remote_ = internal::remoteConnect(url, options);
    return db;
}

void Database::releaseMemory()
{
    if (!impl_ || remote_)
        return;
    impl_->cache.clear();
    impl_->statements.clear();
    {
        std::lock_guard<std::mutex> lk(impl_->poolMutex);
        impl_->pool.clear();
    }
    mem::SizeClassPool::global().trim(true);
    sys::trimHeap();
}

void Database::close()
{
    if (remote_) {
        internal::remoteClose(*remote_);
        remote_.reset();
        return;
    }
    impl_.reset();
}

const char* version() noexcept
{
    return "1.0.26.1206";
}

const char* dialect() noexcept
{
    return internal::dialectName(internal::kDialect);
}

bool complete(std::string_view text)
{
    return internal::isCompleteStatement(text);
}

}  // namespace sql

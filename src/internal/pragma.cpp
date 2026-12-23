// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// PRAGMA statements, the pragma_* table-valued functions, and the schema
// tables sqlite_schema (sqlite_master), sqlite_temp_schema and
// sqlite_sequence.

#include <algorithm>
#include <functional>

#include "internal/dml.hpp"
#include "internal/encoding.hpp"
#include "internal/func.hpp"
#include "internal/parser.hpp"
#include "internal/stmt.hpp"
#include "internal/util.hpp"

namespace sql::internal {

namespace {

const char* const kPragmas[] = {
    "analysis_limit",   "application_id",   "auto_vacuum",      "automatic_index",
    "busy_timeout",     "cache_size",       "cache_spill",      "case_sensitive_like",
    "cell_size_check",  "checkpoint_fullfsync", "collation_list", "compile_options",
    "count_changes",    "data_version",     "database_list",    "default_cache_size",
    "defer_foreign_keys", "empty_result_callbacks", "encoding", "foreign_key_check",
    "foreign_key_list", "foreign_keys",     "freelist_count",   "full_column_names",
    "fullfsync",        "function_list",    "hard_heap_limit",  "ignore_check_constraints",
    "incremental_vacuum", "index_info",     "index_list",       "index_xinfo",
    "integrity_check",  "journal_mode",     "journal_size_limit", "legacy_alter_table",
    "locking_mode",     "max_page_count",   "mmap_size",        "module_list",
    "optimize",         "page_count",       "page_size",        "pragma_list",
    "query_only",       "quick_check",      "read_uncommitted", "recursive_triggers",
    "reverse_unordered_selects", "schema_version", "secure_delete", "short_column_names",
    "shrink_memory",    "soft_heap_limit",  "synchronous",      "table_info",
    "table_list",       "table_xinfo",      "temp_store",       "temp_store_directory",
    "threads",          "trusted_schema",   "user_version",     "wal_autocheckpoint",
    "wal_checkpoint",   "writable_schema",
};

bool flagValue(const Value& v)
{
    if (v.type() == Type::Text) {
        const std::string_view s = v.text();
        if (equalsNoCase(s, "on") || equalsNoCase(s, "yes") || equalsNoCase(s, "true"))
            return true;
        if (equalsNoCase(s, "off") || equalsNoCase(s, "no") || equalsNoCase(s, "false") ||
            equalsNoCase(s, "none"))
            return false;
        if (equalsNoCase(s, "full") || equalsNoCase(s, "normal") || equalsNoCase(s, "extra"))
            return true;
    }
    return toInt64(v) != 0;
}

std::string text(const Value& v)
{
    std::string s;
    appendText(v, s);
    return s;
}

const char* actionName(FkAction a)
{
    switch (a) {
        case FkAction::NoAction: return "NO ACTION";
        case FkAction::Restrict: return "RESTRICT";
        case FkAction::SetNull: return "SET NULL";
        case FkAction::SetDefault: return "SET DEFAULT";
        case FkAction::Cascade: return "CASCADE";
    }
    return "NO ACTION";
}

/// Finds a table (any store, or `schema`) for a pragma argument.
const Table* pragmaTable(Session& s, const std::string& schema, const std::string& name, std::size_t& store)
{
    for (std::size_t i = 0; i < s.stores.size(); ++i) {
        const std::size_t k = i == 0 && s.stores.size() > 1 ? 1 : (i == 1 ? 0 : i);
        if (!s.stores[k].catalog)
            continue;
        if (!schema.empty() && !equalsNoCase(s.stores[k].name, schema))
            continue;
        if (const Table* t = s.catalog(k).findTable(name)) {
            store = k;
            return t;
        }
    }
    return nullptr;
}

std::vector<std::string> viewColumns(Session& s, const View& v)
{
    Program probe;
    probe.text = v.sql;
    probe.node = std::make_unique<StatementNode>(parseOne(v.sql));
    auto& def = std::get<CreateViewStmt>(probe.node->body);
    Planner pl(probe, s);
    auto sp = pl.planSelect(*def.select, nullptr, probe.text, nullptr);
    return def.columns.empty() ? sp->subNames : def.columns;
}

void foreignKeyCheck(Session& s, const std::string& only, PragmaResult& r)
{
    for (std::size_t i = 0; i < s.stores.size(); ++i) {
        if (!s.stores[i].catalog)
            continue;
        Catalog& cat = s.catalog(i);
        for (const auto& tp : cat.schema().tables) {
            const Table& t = *tp;
            if (!only.empty() && !equalsNoCase(t.name, only))
                continue;
            for (std::size_t f = 0; f < t.foreignKeys.size(); ++f) {
                const ForeignKey& fk = t.foreignKeys[f];
                std::size_t pstore = 0;
                const Table* parent = pragmaTable(s, "", fk.parentTable, pstore);
                std::vector<int> pcols;
                if (parent) {
                    if (fk.parentColumns.empty()) {
                        pcols = parent->primaryKey;
                        if (pcols.empty())
                            pcols.push_back(int(parent->columns.size()));
                    } else {
                        for (const std::string& n : fk.parentColumns)
                            pcols.push_back(parent->find(n));
                    }
                }
                // Scan the child; probe the parent by scanning (correctness first).
                nosql::Cursor cur = cat.rows(t).cursor();
                std::vector<Value> row(t.width());
                for (bool ok = cur.first(); ok; ok = cur.next()) {
                    std::string_view payload = viewOf(cur.value());
                    std::int64_t rowid = 0;
                    if (t.payloadRowid()) {
                        const std::uint64_t z = getVarint(payload);
                        rowid = std::int64_t((z >> 1) ^ (0 - (z & 1)));
                    } else if (t.keyedByRowid()) {
                        std::string_view k = viewOf(cur.key());
                        rowid = readRowidKey(k);
                    }
                    decodeRowInto(payload, row.data(), t.columns.size());
                    if (t.rowidAlias >= 0)
                        row[std::size_t(t.rowidAlias)] = Value(rowid);
                    bool anyNull = false;
                    for (const int c : fk.columns)
                        anyNull = anyNull || row[std::size_t(c)].isNull();
                    if (anyNull)
                        continue;
                    bool found = false;
                    if (parent && pcols.size() == fk.columns.size()) {
                        nosql::Cursor pc = s.catalog(pstore).rows(*parent).cursor();
                        std::vector<Value> prow(parent->width());
                        for (bool pk = pc.first(); pk && !found; pk = pc.next()) {
                            std::string_view pp = viewOf(pc.value());
                            std::int64_t prowid = 0;
                            if (parent->payloadRowid()) {
                                const std::uint64_t z = getVarint(pp);
                                prowid = std::int64_t((z >> 1) ^ (0 - (z & 1)));
                            } else if (parent->keyedByRowid()) {
                                std::string_view k = viewOf(pc.key());
                                prowid = readRowidKey(k);
                            }
                            decodeRowInto(pp, prow.data(), parent->columns.size());
                            if (parent->hasRowid())
                                prow[parent->columns.size()] = Value(prowid);
                            if (parent->rowidAlias >= 0)
                                prow[std::size_t(parent->rowidAlias)] = Value(prowid);
                            bool match = true;
                            for (std::size_t k = 0; k < pcols.size() && match; ++k) {
                                if (pcols[k] < 0) {
                                    match = false;
                                    break;
                                }
                                Value cv = row[std::size_t(fk.columns[k])];
                                if (std::size_t(pcols[k]) < parent->columns.size())
                                    applyAffinity(cv, parent->columns[std::size_t(pcols[k])].affinity);
                                match = compareValues(cv, prow[std::size_t(pcols[k])]) == 0;
                            }
                            found = match;
                        }
                    }
                    if (!found)
                        r.rows.push_back({Value(t.name), t.hasRowid() ? Value(rowid) : Value(),
                                          Value(fk.parentTable), Value(std::int64_t(f))});
                }
            }
        }
    }
}

void integrityCheck(Session& s, PragmaResult& r, bool quick)
{
    // Every index must hold exactly the entries its table's rows imply: each
    // row's entry is looked up, then the counts are compared so that stray
    // entries are caught too. quick_check only walks the trees.
    // The store itself first: its trees, free list and page accounting.
    for (std::size_t i = 0; i < s.stores.size(); ++i) {
        if (!s.stores[i].txn)
            continue;
        try {
            nosql::checkIntegrity(*s.stores[i].txn);
        } catch (const nosql::Error& e) {
            if (r.rows.size() < 100)
                r.rows.push_back({Value("store " + std::string(s.stores[i].name) + ": " + e.what())});
        }
    }
    for (std::size_t i = 0; i < s.stores.size(); ++i) {
        if (!s.stores[i].catalog)
            continue;
        Catalog& cat = s.catalog(i);
        for (const auto& owned : cat.schema().tables) {
            const Table& t = *owned;
            (void)cat.rows(t).count();
            if (quick || t.indexes.empty())
                continue;
            Program prog;
            Planner pl(prog, s);
            Writer w(pl, prog);
            TablePlan& tp = w.plan(t, i);
            prog.frame.resize(prog.frameSize);
            FuncContext fctx;
            fctx.conn = s.conn;
            Ctx c;
            c.slots = prog.frame.data();
            c.session = &s;
            c.fctx = &fctx;
            for (const Index* ix : t.indexes) {
                const std::uint64_t expected = w.verifyEntries(tp, c, *ix, [&](std::int64_t row) {
                    if (r.rows.size() < 100)
                        r.rows.push_back({Value("row " + std::to_string(row) + " missing from index " + ix->name)});
                });
                if (cat.entries(*ix).count() != expected && r.rows.size() < 100)
                    r.rows.push_back({Value("wrong # of entries in index " + ix->name)});
            }
        }
    }
    if (r.rows.empty())
        r.rows.push_back({Value("ok")});
}

}  // namespace

std::vector<std::string> pragmaColumns(const std::string& name)
{
    const std::string n = toLower(name);
    if (n == "table_info")
        return {"cid", "name", "type", "notnull", "dflt_value", "pk"};
    if (n == "table_xinfo")
        return {"cid", "name", "type", "notnull", "dflt_value", "pk", "hidden"};
    if (n == "index_list")
        return {"seq", "name", "unique", "origin", "partial"};
    if (n == "index_info")
        return {"seqno", "cid", "name"};
    if (n == "index_xinfo")
        return {"seqno", "cid", "name", "desc", "coll", "key"};
    if (n == "foreign_key_list")
        return {"id", "seq", "table", "from", "to", "on_update", "on_delete", "match"};
    if (n == "table_list")
        return {"schema", "name", "type", "ncol", "wr", "strict"};
    if (n == "database_list")
        return {"seq", "name", "file"};
    if (n == "collation_list")
        return {"seq", "name"};
    if (n == "function_list")
        return {"name", "builtin", "type", "enc", "narg", "flags"};
    if (n == "foreign_key_check")
        return {"table", "rowid", "parent", "fkid"};
    if (n == "wal_checkpoint")
        return {"busy", "log", "checkpointed"};
    if (n == "busy_timeout")
        return {"timeout"};
    if (n == "pragma_list" || n == "module_list")
        return {"name"};
    if (isStoragePragma(n))
        return storagePragmaColumns(n);
    return {n};
}

PragmaResult runPragma(Session& s, const std::string& schema, const std::string& rawName, const Value* value,
                       bool call)
{
    (void)call;
    PragmaResult r;
    const std::string name = toLower(rawName);
    ConnectionState& conn = *s.conn;
    std::size_t storeIdx = 0;
    if (!schema.empty()) {
        const int i = s.storeIndex(schema);
        if (i < 0)
            throw Error(ErrorCode::Runtime, "unknown database " + schema);
        storeIdx = std::size_t(i);
    }
    auto single = [&](Value v) {
        r.columns = pragmaColumns(name);
        r.rows.push_back({std::move(v)});
    };
    auto boolPragma = [&](bool& flag, bool allowSet = true) {
        if (value) {
            if (allowSet)
                flag = flagValue(*value);
            return;
        }
        single(Value(std::int64_t(flag)));
    };
    const std::string arg = value ? text(*value) : std::string();

    if (name == "foreign_keys") {
        if (value && s.explicitTxn)
            return r;  // a no-op inside a transaction, as in SQLite
        boolPragma(conn.foreignKeys);
        return r;
    }
    if (name == "recursive_triggers") {
        boolPragma(conn.recursiveTriggers);
        return r;
    }
    if (name == "case_sensitive_like") {
        if (value)
            conn.caseSensitiveLike = flagValue(*value);
        return r;
    }
    if (name == "defer_foreign_keys") {
        boolPragma(conn.deferForeignKeys);
        return r;
    }
    if (name == "ignore_check_constraints") {
        boolPragma(conn.ignoreCheckConstraints);
        return r;
    }
    if (name == "query_only") {
        boolPragma(conn.queryOnly);
        return r;
    }
    if (name == "reverse_unordered_selects") {
        boolPragma(conn.reverseUnorderedSelects);
        return r;
    }
    if (name == "legacy_alter_table") {
        boolPragma(conn.legacyAlterTable);
        return r;
    }
    if (name == "busy_timeout") {
        if (value)
            conn.busyTimeout = std::max<std::int64_t>(0, toInt64(*value));
        single(Value(conn.busyTimeout.load()));
        return r;
    }
    if (name == "cache_size" || name == "default_cache_size") {
        if (value)
            conn.cacheSize = toInt64(*value);
        else
            single(Value(conn.cacheSize));
        return r;
    }
    if (name == "user_version" || name == "application_id") {
        if (!s.stores[storeIdx].catalog) {
            single(Value(std::int64_t(0)));
            return r;
        }
        Catalog& cat = s.catalog(storeIdx);
        if (value) {
            if (cat.readOnly())
                throw Error(ErrorCode::ReadOnly, "attempt to write a readonly database");
            const std::int64_t v = std::int64_t(std::int32_t(toInt64(*value)));
            if (name == "user_version")
                cat.setUserVersion(v);
            else
                cat.setApplicationId(v);
            return r;
        }
        single(Value(name == "user_version" ? cat.schema().userVersion : cat.schema().applicationId));
        return r;
    }
    if (name == "schema_version") {
        if (value)
            throw Error(ErrorCode::Unsupported, "PRAGMA schema_version cannot be set");
        single(Value(std::int64_t(s.stores[storeIdx].catalog ? s.catalog(storeIdx).schema().version : 0)));
        return r;
    }
    if (name == "data_version") {
        single(Value(std::int64_t(s.stores[storeIdx].env ? s.stores[storeIdx].env->commitGeneration() + 1 : 1)));
        return r;
    }
    if (name == "encoding") {
        single(Value("UTF-8"));
        return r;
    }
    if (name == "journal_mode") {
        single(Value("wal"));
        return r;
    }
    if (name == "locking_mode") {
        single(Value("normal"));
        return r;
    }
    if (name == "fullfsync") {
        // Whether a commit empties the drive's own cache (macOS), for the store and all its handles.
        nosql::Env* env = s.stores[storeIdx].env;
        if (!value)
            single(Value(std::int64_t(env && env->flushDriveCache() ? 1 : 0)));
        else if (env && !conn.queryOnly)
            env->setFlushDriveCache(flagValue(*value));
        return r;
    }
    if (name == "synchronous") {
        // FULL and EXTRA: each commit is flushed (Safe). NORMAL and OFF: commits are flushed
        // together, one time in each sync interval (Lazy). A store opened with another mode
        // (durable(false), NoMetaSync) keeps it.
        nosql::Env* env = s.stores[storeIdx].env;
        int mode = env ? int(env->durability()) : int(nosql::Durability::Safe);
        {
            std::lock_guard<std::mutex> lock(conn.pendingMutex);
            for (const auto& p : conn.pendingDurability)
                if (p.first == storeIdx)
                    mode = p.second;
        }
        const bool changes = mode == int(nosql::Durability::Safe) || mode == int(nosql::Durability::Lazy);
        if (value) {
            if (!env || !changes || conn.queryOnly)
                return r;
            std::int64_t level;
            if (value->type() == Type::Text) {
                const std::string_view word = value->text();
                level = equalsNoCase(word, "off") ? 0 : equalsNoCase(word, "normal") ? 1 : equalsNoCase(word, "extra") ? 3 : 2;
            } else {
                level = toInt64(*value);
            }
            const int want = int(level == 0 || level == 1 ? nosql::Durability::Lazy : nosql::Durability::Safe);
            // The change needs the write slot. With no transaction open on the store it is made now;
            // else when this statement's transaction has ended.
            const nosql::Txn* open = s.stores[storeIdx].txn;
            if (!open || !open->valid()) {
                const std::int64_t busy = conn.busyTimeout.load();
                try {
                    env->setDurability(nosql::Durability(want), true,
                                       busy > 0 ? std::chrono::milliseconds(busy) : std::chrono::milliseconds::max());
                } catch (const nosql::Error& e) {
                    if (e.code() != nosql::ErrorCode::InvalidArgument)  // a read-only store has none to set
                        throw;
                }
                return r;
            }
            std::lock_guard<std::mutex> lock(conn.pendingMutex);
            bool found = false;
            for (auto& p : conn.pendingDurability) {
                if (p.first == storeIdx) {
                    p.second = want;
                    found = true;
                }
            }
            if (!found)
                conn.pendingDurability.emplace_back(storeIdx, want);
            conn.anyPendingDurability.store(true);
            return r;
        }
        single(Value(std::int64_t(mode == int(nosql::Durability::Safe) ? 2 : mode == int(nosql::Durability::None) ? 0 : 1)));
        return r;
    }
    if (name == "page_size" || name == "page_count" || name == "freelist_count" || name == "max_page_count" ||
        name == "mmap_size") {
        if (value && name != "max_page_count" && name != "mmap_size")
            return r;
        nosql::Env* env = s.stores[storeIdx].env;
        if (!env) {
            single(Value(std::int64_t(0)));
            return r;
        }
        const nosql::EnvStats st = env->stats();
        std::int64_t v = 0;
        if (name == "page_size")
            v = st.pageSize;
        else if (name == "page_count")
            v = std::int64_t(st.usedPages);
        else if (name == "freelist_count")
            v = std::int64_t(st.freePages);
        else if (name == "max_page_count")
            v = st.pageSize ? std::int64_t(st.mapSize / st.pageSize) : 0;
        else
            v = std::int64_t(st.mapSize);
        single(Value(v));
        return r;
    }
    if (name == "temp_store") {
        if (value) {
            int v = -1;
            if (value->type() == Type::Text) {
                const std::string_view t = value->text();
                if (equalsNoCase(t, "default"))
                    v = 0;
                else if (equalsNoCase(t, "file"))
                    v = 1;
                else if (equalsNoCase(t, "memory"))
                    v = 2;
            }
            if (v < 0) {
                const std::int64_t n = toInt64(*value);
                v = n >= 0 && n <= 2 ? int(n) : 0;
            }
            conn.tempStore = v;
        } else {
            single(Value(std::int64_t(conn.tempStore.load())));
        }
        return r;
    }
    if (name == "auto_vacuum" || name == "secure_delete" ||
        name == "cell_size_check" || name == "checkpoint_fullfsync" || name == "count_changes" || name == "empty_result_callbacks" || name == "full_column_names" ||
        name == "read_uncommitted" || name == "writable_schema") {
        if (name == "writable_schema" && value && flagValue(*value))
            throw Error(ErrorCode::Unsupported, "PRAGMA writable_schema is not supported");
        if (!value)
            single(Value(std::int64_t(0)));
        return r;
    }
    if (name == "automatic_index" || name == "short_column_names" || name == "trusted_schema" ||
        name == "cache_spill") {
        if (!value)
            single(Value(std::int64_t(1)));
        return r;
    }
    if (name == "hard_heap_limit" || name == "soft_heap_limit") {
        if (value) {
            // SQLite's rule: a hard limit, once set, can be lowered but not raised or removed. The soft
            // limit is advisory there and changes nothing here.
            if (name == "hard_heap_limit") {
                const std::uint64_t wanted = std::uint64_t(std::max<std::int64_t>(toInt64(*value), 0));
                const std::uint64_t current = conn.statementMemory.load();
                if (current == 0 || (wanted != 0 && wanted < current))
                    conn.statementMemory = wanted;
            }
        } else
            single(Value(std::int64_t(conn.statementMemory.load())));
        return r;
    }
    if (name == "journal_size_limit" ||
        name == "threads" || name == "wal_autocheckpoint" || name == "analysis_limit") {
        if (!value)
            single(Value(std::int64_t(name == "journal_size_limit" ? -1 : (name == "wal_autocheckpoint" ? 1000 : 0))));
        return r;
    }
    if (name == "temp_store_directory" || name == "incremental_vacuum" || name == "shrink_memory")
        return r;
    if (name == "wal_checkpoint") {
        // There is no log to copy. What a checkpoint promises is that the commits are on the disk.
        if (nosql::Env* env = s.stores[storeIdx].env)
            env->sync(false);  // does nothing in a read-only store
        r.columns = pragmaColumns(name);
        r.rows.push_back({Value(std::int64_t(0)), Value(std::int64_t(0)), Value(std::int64_t(0))});
        return r;
    }
    if (name == "optimize") {
        return r;
    }
    if (name == "integrity_check" || name == "quick_check") {
        r.columns = {name};
        integrityCheck(s, r, name == "quick_check");
        return r;
    }
    if (isStoragePragma(name)) {
        runStoragePragma(s, storeIdx, name, value, r);
        return r;
    }
    if (name == "compile_options") {
        r.columns = {"compile_options"};
        for (const char* o : {"DQS=0", "ENABLE_MATH_FUNCTIONS", "LIBSQL", "OMIT_LOAD_EXTENSION", "SOUNDEX",
                              "THREADSAFE=0"})
            r.rows.push_back({Value(o)});
        return r;
    }
    if (name == "collation_list") {
        r.columns = pragmaColumns(name);
        const char* names[] = {"RTRIM", "NOCASE", "BINARY"};
        std::int64_t seq = 0;
        for (const std::string& custom : customCollationNames())
            r.rows.push_back({Value(seq++), Value(custom)});
        for (std::int64_t i = 0; i < 3; ++i)
            r.rows.push_back({Value(seq++), Value(names[i])});
        return r;
    }
    if (name == "pragma_list") {
        r.columns = pragmaColumns(name);
        for (const char* p : kPragmas)
            r.rows.push_back({Value(p)});
        for (const char* p : storagePragmaNames())
            r.rows.push_back({Value(p)});
        return r;
    }
    if (name == "module_list") {
        r.columns = pragmaColumns(name);
        for (const TableFunctionDef& t : FunctionRegistry::builtins().tables())
            r.rows.push_back({Value(t.name)});
        return r;
    }
    if (name == "function_list") {
        r.columns = pragmaColumns(name);
        if (s.conn) {
            for (const auto& f : s.conn->functions)
                if (f->user)
                    r.rows.push_back({Value(f->name), Value(std::int64_t(0)), Value(!f->aggregate ? "s" : (f->flags & kNoWindow) ? "a" : "w"),
                                      Value("utf8"), Value(std::int64_t(f->maxArgs)),
                                      Value(std::int64_t((f->flags & kDeterministic) ? 0x800 : 0))});
        }
        for (const FunctionDef& f : FunctionRegistry::builtins().all())
            r.rows.push_back({Value(f.name), Value(std::int64_t(1)), Value(f.aggregate ? "a" : "s"),
                              Value("utf8"), Value(std::int64_t(f.maxArgs < 0 ? -1 : f.maxArgs)),
                              Value(std::int64_t((f.flags & kDeterministic) ? 0x800 : 0))});
        return r;
    }
    if (name == "database_list") {
        r.columns = pragmaColumns(name);
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog && i == 1)
                continue;
            r.rows.push_back({Value(std::int64_t(i)), Value(s.stores[i].name), Value(s.stores[i].path)});
        }
        return r;
    }
    if (name == "table_list") {
        r.columns = pragmaColumns(name);
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog) {
                if (i == 1)
                    r.rows.push_back({Value("temp"), Value("sqlite_temp_schema"), Value("table"),
                                      Value(std::int64_t(5)), Value(std::int64_t(0)), Value(std::int64_t(0))});
                continue;
            }
            if (!schema.empty() && i != storeIdx)
                continue;
            const Schema& sc = s.catalog(i).schema();
            for (const auto& t : sc.tables) {
                if (!arg.empty() && !equalsNoCase(arg, t->name))
                    continue;
                r.rows.push_back({Value(s.stores[i].name), Value(t->name), Value("table"),
                                  Value(std::int64_t(t->columns.size())), Value(std::int64_t(t->withoutRowid)),
                                  Value(std::int64_t(t->strict))});
            }
            for (const auto& v : sc.views) {
                if (!arg.empty() && !equalsNoCase(arg, v->name))
                    continue;
                r.rows.push_back({Value(s.stores[i].name), Value(v->name), Value("view"),
                                  Value(std::int64_t(viewColumns(s, *v).size())), Value(std::int64_t(0)),
                                  Value(std::int64_t(0))});
            }
            if (arg.empty() || equalsNoCase(arg, i == 1 ? "sqlite_temp_schema" : "sqlite_schema"))
                r.rows.push_back({Value(s.stores[i].name), Value(i == 1 ? "sqlite_temp_schema" : "sqlite_schema"),
                                  Value("table"), Value(std::int64_t(5)), Value(std::int64_t(0)),
                                  Value(std::int64_t(0))});
        }
        return r;
    }
    if (name == "foreign_key_check") {
        r.columns = pragmaColumns(name);
        foreignKeyCheck(s, arg, r);
        return r;
    }
    if (name == "table_info" || name == "table_xinfo") {
        r.columns = pragmaColumns(name);
        if (!value)
            return r;
        std::size_t store = 0;
        const Table* t = pragmaTable(s, schema, arg, store);
        if (!t) {
            for (std::size_t i = 0; i < s.stores.size(); ++i) {
                if (!s.stores[i].catalog)
                    continue;
                if (const View* v = s.catalog(i).findView(arg)) {
                    std::int64_t cid = 0;
                    for (const std::string& n : viewColumns(s, *v)) {
                        std::vector<Value> row{Value(cid++), Value(n), Value(""), Value(std::int64_t(0)), Value(),
                                               Value(std::int64_t(0))};
                        if (name == "table_xinfo")
                            row.push_back(Value(std::int64_t(0)));
                        r.rows.push_back(std::move(row));
                    }
                    return r;
                }
            }
            return r;
        }
        std::int64_t cid = 0;
        for (std::size_t i = 0; i < t->columns.size(); ++i) {
            const Column& c = t->columns[i];
            if (c.generated && name == "table_info")
                continue;
            std::int64_t pk = 0;
            for (std::size_t k = 0; k < t->primaryKey.size(); ++k) {
                if (t->primaryKey[k] == int(i))
                    pk = std::int64_t(k + 1);
            }
            Value dflt;
            if (c.hasDefault)
                dflt = Value(c.defaultSql);
            std::vector<Value> row{Value(cid++), Value(c.name), Value(c.declType),
                                   Value(std::int64_t(c.declaredNotNull)),
                                   dflt, Value(pk)};
            if (name == "table_xinfo")
                row.push_back(Value(std::int64_t(c.generated == 1 ? 2 : (c.generated == 2 ? 3 : 0))));
            r.rows.push_back(std::move(row));
        }
        return r;
    }
    if (name == "index_list") {
        r.columns = pragmaColumns(name);
        if (!value)
            return r;
        std::size_t store = 0;
        const Table* t = pragmaTable(s, schema, arg, store);
        if (!t)
            return r;
        std::vector<const Index*> list(t->indexes.begin(), t->indexes.end());
        std::reverse(list.begin(), list.end());
        std::int64_t seq = 0;
        for (const Index* ix : list) {
            r.rows.push_back({Value(seq++), Value(ix->name), Value(std::int64_t(ix->unique)),
                              Value(ix->origin == 0 ? "c" : (ix->origin == 1 ? "u" : "pk")),
                              Value(std::int64_t(!ix->whereSql.empty()))});
        }
        return r;
    }
    if (name == "index_info" || name == "index_xinfo") {
        r.columns = pragmaColumns(name);
        if (!value)
            return r;
        for (std::size_t i = 0; i < s.stores.size(); ++i) {
            if (!s.stores[i].catalog)
                continue;
            if (!schema.empty() && i != storeIdx)
                continue;
            const Index* ix = s.catalog(i).findIndex(arg);
            if (!ix)
                continue;
            const Table* t = s.catalog(i).findTable(ix->table);
            std::int64_t seq = 0;
            for (const IndexPart& p : ix->parts) {
                const std::int64_t cid = p.column == -2 ? -1 : (p.column == -1 ? -2 : p.column);
                Value nm = p.column >= 0 ? Value(t->columns[std::size_t(p.column)].name) : Value();
                std::vector<Value> row{Value(seq++), Value(cid), nm};
                if (name == "index_xinfo") {
                    row.push_back(Value(std::int64_t(p.desc)));
                    row.push_back(Value(toString(p.collation)));
                    row.push_back(Value(std::int64_t(1)));
                }
                r.rows.push_back(std::move(row));
            }
            if (name == "index_xinfo") {
                if (t->hasRowid()) {
                    r.rows.push_back({Value(seq++), Value(std::int64_t(-1)), Value(), Value(std::int64_t(0)),
                                      Value("BINARY"), Value(std::int64_t(0))});
                } else {
                    for (const int pk : t->primaryKey)
                        r.rows.push_back({Value(seq++), Value(std::int64_t(pk)),
                                          Value(t->columns[std::size_t(pk)].name), Value(std::int64_t(0)),
                                          Value("BINARY"), Value(std::int64_t(0))});
                }
            }
            return r;
        }
        return r;
    }
    if (name == "foreign_key_list") {
        r.columns = pragmaColumns(name);
        if (!value)
            return r;
        std::size_t store = 0;
        const Table* t = pragmaTable(s, schema, arg, store);
        if (!t)
            return r;
        std::int64_t id = 0;
        for (std::size_t f = t->foreignKeys.size(); f-- > 0;) {
            const ForeignKey& fk = t->foreignKeys[f];
            for (std::size_t k = 0; k < fk.columns.size(); ++k) {
                Value to = k < fk.parentColumns.size() ? Value(fk.parentColumns[k]) : Value();
                r.rows.push_back({Value(id), Value(std::int64_t(k)), Value(fk.parentTable),
                                  Value(t->columns[std::size_t(fk.columns[k])].name), to,
                                  Value(actionName(fk.onUpdate)), Value(actionName(fk.onDelete)), Value("NONE")});
            }
            ++id;
        }
        return r;
    }
    // Unknown pragmas are ignored, as SQLite ignores them.
    return r;
}

// --------------------------------------------------------- schema tables -

void schemaRows(Session& s, std::size_t i, RowStore& out)
{
    if (!s.stores[i].catalog)
        return;
    const Schema& sc = s.catalog(i).schema();
    // In creation order (ids), as SQLite lists them.
    struct Item
    {
        std::uint64_t id;
        const char* type;
        std::string name, table, sql;
    };
    std::vector<Item> items;
    for (const auto& t : sc.tables)
        items.push_back({t->id, "table", t->name, t->name, t->sql});
    for (const auto& ix : sc.indexes)
        items.push_back({ix->id, "index", ix->name, ix->table, ix->sql});
    for (const auto& v : sc.views)
        items.push_back({v->id, "view", v->name, v->name, v->sql});
    for (const auto& t : sc.triggers)
        items.push_back({t->id, "trigger", t->name, t->table, t->sql});
    for (const auto& r : sc.routines)
        items.push_back({r->id, r->function ? "function" : "procedure", r->name, r->name, r->sql});
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.id < b.id; });
    for (const Item& it : items) {
        Value* row = out.append();
        row[0] = Value(it.type);
        row[1] = Value(it.name);
        row[2] = Value(it.table);
        row[3] = Value(std::int64_t(std::string(it.type) == "table" || std::string(it.type) == "index" ? it.id : 0));
        row[4] = it.sql.empty() ? Value() : Value(it.sql);
    }
}

namespace {

std::unique_ptr<SelectPlan> shapeOf(const std::vector<std::string>& names)
{
    auto sp = std::make_unique<SelectPlan>();
    sp->columns = names.size();
    sp->names = names;
    sp->subNames = names;
    sp->qualified.assign(names.size(), std::string());
    sp->affinity.assign(names.size(), Affinity::Blob);
    sp->hasAffinity.assign(names.size(), false);
    sp->collation.assign(names.size(), Collation::Binary);
    sp->collationStrength.assign(names.size(), 0);
    sp->declTypes.assign(names.size(), std::string());
    return sp;
}

}  // namespace

// The catalog views of SQL Server that programs read most: sys.objects and its relatives, and INFORMATION_SCHEMA.
// They show the main database.

struct CatalogView
{
    const char* schema;
    const char* name;
    std::vector<std::string> columns;
    void (*rows)(const Schema&, RowStore&);
};

Value* catalogRow(RowStore& out, std::initializer_list<Value> values)
{
    Value* row = out.append();
    std::size_t i = 0;
    for (const Value& v : values)
        row[i++] = v;
    return row;
}

const char* routineType(const Routine& r, bool description)
{
    if (!r.function)
        return description ? "SQL_STORED_PROCEDURE" : "P";
    const RoutineDef d = parseRoutine(r.sql);
    if (!d.table)
        return description ? "SQL_SCALAR_FUNCTION" : "FN";
    return d.body.inlineTable ? (description ? "SQL_INLINE_TABLE_VALUED_FUNCTION" : "IF")
                              : (description ? "SQL_TABLE_VALUED_FUNCTION" : "TF");
}

void objectRows(const Schema& sc, RowStore& out, char only)
{
    const auto add = [&](std::uint64_t id, const std::string& name, const char* type, const char* description,
                         std::uint64_t parent) {
        if (only && type[0] != only)
            return;
        catalogRow(out, {Value(name), Value(std::int64_t(id)), Value(std::int64_t(1)), Value(std::int64_t(parent)), Value(type),
                         Value(description)});
    };
    for (const auto& t : sc.tables)
        add(t->id, t->name, "U", "USER_TABLE", 0);
    for (const auto& v : sc.views)
        add(v->id, v->name, "V", "VIEW", 0);
    for (const auto& r : sc.routines)
        add(r->id, r->name, routineType(*r, false), routineType(*r, true), 0);
    for (const auto& g : sc.triggers) {
        const Table* t = sc.findTable(g->table);
        add(g->id, g->name, "TR", "SQL_TRIGGER", t ? t->id : 0);
    }
}

/// The name of a declared type without its length, in lower case, and the length of a character type (-1: none).
std::string typeName(const std::string& declared, std::int64_t& length)
{
    length = -1;
    const std::size_t paren = declared.find('(');
    std::string name = toLower(declared.substr(0, paren));
    while (!name.empty() && name.back() == ' ')
        name.pop_back();
    if (paren != std::string::npos && name.find("char") != std::string::npos)
        length = equalsNoCase(declared.substr(paren + 1, 3), "max") ? -1 : std::atoll(declared.c_str() + paren + 1);
    return name;
}

const std::vector<CatalogView>& catalogViews()
{
    static const std::vector<CatalogView> views = {
        {"sys", "objects", {"name", "object_id", "schema_id", "parent_object_id", "type", "type_desc"},
         [](const Schema& sc, RowStore& out) { objectRows(sc, out, 0); }},
        {"sys", "tables", {"name", "object_id", "schema_id", "parent_object_id", "type", "type_desc"},
         [](const Schema& sc, RowStore& out) { objectRows(sc, out, 'U'); }},
        {"sys", "views", {"name", "object_id", "schema_id", "parent_object_id", "type", "type_desc"},
         [](const Schema& sc, RowStore& out) { objectRows(sc, out, 'V'); }},
        {"sys", "procedures", {"name", "object_id", "schema_id", "parent_object_id", "type", "type_desc"},
         [](const Schema& sc, RowStore& out) { objectRows(sc, out, 'P'); }},
        {"sys", "triggers", {"name", "object_id", "schema_id", "parent_id", "type", "type_desc"},
         [](const Schema& sc, RowStore& out) { objectRows(sc, out, 'T'); }},
        {"sys", "schemas", {"name", "schema_id"},
         [](const Schema&, RowStore& out) { catalogRow(out, {Value("dbo"), Value(std::int64_t(1))}); }},
        {"sys", "columns", {"object_id", "name", "column_id", "is_nullable", "is_identity", "is_computed"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables) {
                 for (std::size_t i = 0; i < t->columns.size(); ++i) {
                     const Column& c = t->columns[i];
                     catalogRow(out, {Value(std::int64_t(t->id)), Value(c.name), Value(std::int64_t(i + 1)),
                                      Value(std::int64_t(c.notNull || c.primaryKey ? 0 : 1)),
                                      Value(std::int64_t(t->autoincrement && t->rowidAlias == int(i) ? 1 : 0)),
                                      Value(std::int64_t(c.generated ? 1 : 0))});
                 }
             }
         }},
        {"sys", "indexes", {"object_id", "name", "index_id", "is_unique", "is_primary_key"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables) {
                 std::int64_t n = 1;
                 for (const Index* ix : t->indexes)
                     catalogRow(out, {Value(std::int64_t(t->id)), Value(ix->name), Value(++n),
                                      Value(std::int64_t(ix->unique ? 1 : 0)), Value(std::int64_t(ix->origin == 2 ? 1 : 0))});
             }
         }},
        {"sys", "sql_modules", {"object_id", "definition"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& v : sc.views)
                 catalogRow(out, {Value(std::int64_t(v->id)), Value(v->sql)});
             for (const auto& r : sc.routines)
                 catalogRow(out, {Value(std::int64_t(r->id)), Value(r->sql)});
             for (const auto& g : sc.triggers)
                 catalogRow(out, {Value(std::int64_t(g->id)), Value(g->sql)});
         }},
        {"information_schema", "tables", {"TABLE_CATALOG", "TABLE_SCHEMA", "TABLE_NAME", "TABLE_TYPE"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables)
                 catalogRow(out, {Value("main"), Value("dbo"), Value(t->name), Value("BASE TABLE")});
             for (const auto& v : sc.views)
                 catalogRow(out, {Value("main"), Value("dbo"), Value(v->name), Value("VIEW")});
         }},
        {"information_schema", "columns",
         {"TABLE_CATALOG", "TABLE_SCHEMA", "TABLE_NAME", "COLUMN_NAME", "ORDINAL_POSITION", "COLUMN_DEFAULT", "IS_NULLABLE",
          "DATA_TYPE", "CHARACTER_MAXIMUM_LENGTH"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables) {
                 for (std::size_t i = 0; i < t->columns.size(); ++i) {
                     const Column& c = t->columns[i];
                     std::int64_t length = -1;
                     const std::string type = typeName(c.declType, length);
                     catalogRow(out, {Value("main"), Value("dbo"), Value(t->name), Value(c.name), Value(std::int64_t(i + 1)),
                                      c.hasDefault ? Value(c.defaultSql) : Value(), Value(c.notNull || c.primaryKey ? "NO" : "YES"),
                                      Value(type),
                                      length < 0 ? Value() : Value(length)});
                 }
             }
         }},
        {"information_schema", "views", {"TABLE_CATALOG", "TABLE_SCHEMA", "TABLE_NAME", "VIEW_DEFINITION"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& v : sc.views)
                 catalogRow(out, {Value("main"), Value("dbo"), Value(v->name), Value(v->sql)});
         }},
        {"information_schema", "routines",
         {"ROUTINE_CATALOG", "ROUTINE_SCHEMA", "ROUTINE_NAME", "ROUTINE_TYPE", "ROUTINE_DEFINITION"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& r : sc.routines)
                 catalogRow(out, {Value("main"), Value("dbo"), Value(r->name), Value(r->function ? "FUNCTION" : "PROCEDURE"),
                                  Value(r->sql)});
         }},
    };
    return views;
}

/// PostgreSQL: the data_type information_schema gives a column, and its udt_name.
std::pair<std::string, std::string> pgDataType(const Column& c)
{
    const PgStoreType& t = c.pgStore;
    if (c.userType && c.userType->isEnum)
        return {"USER-DEFINED", c.userType->name};
    std::string decl = toLower(c.userType ? c.userType->baseType : c.declType);
    const std::size_t paren = decl.find('(');
    if (paren != std::string::npos)
        decl = decl.substr(0, paren);
    while (!decl.empty() && decl.back() == ' ')
        decl.pop_back();
    switch (t.kind) {
        case PgStoreType::Int16: return {"smallint", "int2"};
        case PgStoreType::Int32: return {"integer", "int4"};
        case PgStoreType::Int64: return {"bigint", "int8"};
        case PgStoreType::Numeric: return {"numeric", "numeric"};
        case PgStoreType::Float:
            return decl == "real" || decl == "float4" ? std::pair<std::string, std::string>{"real", "float4"}
                                                      : std::pair<std::string, std::string>{"double precision", "float8"};
        case PgStoreType::Text:
            if (t.fixed)
                return {"character", "bpchar"};
            if (t.n >= 0 || decl.find("var") != std::string::npos)
                return {"character varying", "varchar"};
            return {"text", "text"};
        case PgStoreType::Bool: return {"boolean", "bool"};
        case PgStoreType::Date: return {"date", "date"};
        case PgStoreType::Timestamp: return {"timestamp without time zone", "timestamp"};
        case PgStoreType::Timestamptz: return {"timestamp with time zone", "timestamptz"};
        case PgStoreType::Time: return {"time without time zone", "time"};
        case PgStoreType::Interval: return {"interval", "interval"};
        case PgStoreType::Uuid: return {"uuid", "uuid"};
        case PgStoreType::Json: return {"json", "json"};
        case PgStoreType::Jsonb: return {"jsonb", "jsonb"};
        case PgStoreType::Bytea: return {"bytea", "bytea"};
        case PgStoreType::Array: {
            Column element;
            element.declType = decl.substr(0, decl.find('['));
            if (element.declType.size() > 6 && element.declType.compare(element.declType.size() - 6, 6, " array") == 0)
                element.declType.resize(element.declType.size() - 6);
            element.pgStore = pgStoreTypeOf(element.declType);
            return {"ARRAY", "_" + pgDataType(element).second};
        }
        default: return {decl, decl};
    }
}

Value pgInt(std::int64_t v)
{
    return Value(v);
}

/// PostgreSQL's catalog views that programs read most: information_schema and pg_catalog's pg_tables and its
/// relatives. They show the main database, as the schema public.
const std::vector<CatalogView>& pgCatalogViews()
{
    static const std::vector<CatalogView> views = {
        {"information_schema", "tables", {"table_catalog", "table_schema", "table_name", "table_type"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables)
                 catalogRow(out, {Value("main"), Value("public"), Value(t->name), Value("BASE TABLE")});
             for (const auto& v : sc.views)
                 catalogRow(out, {Value("main"), Value("public"), Value(v->name), Value("VIEW")});
         }},
        {"information_schema", "columns",
         {"table_catalog", "table_schema", "table_name", "column_name", "ordinal_position", "column_default",
          "is_nullable", "data_type", "character_maximum_length", "numeric_precision", "numeric_scale", "udt_name",
          "domain_name", "is_identity"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables) {
                 for (std::size_t i = 0; i < t->columns.size(); ++i) {
                     const Column& c = t->columns[i];
                     const auto [type, udt] = pgDataType(c);
                     const PgStoreType& st = c.pgStore;
                     const bool domain = c.userType && !c.userType->isEnum;
                     catalogRow(out, {Value("main"), Value("public"), Value(t->name), Value(c.name),
                                      pgInt(std::int64_t(i + 1)),
                                      c.hasDefault ? Value(c.defaultSql)
                                      : domain && !c.userType->defaultSql.empty() ? Value(c.userType->defaultSql)
                                                                                    : Value(),
                                      Value(c.notNull || c.primaryKey || (domain && c.userType->notNull) ? "NO" : "YES"),
                                      Value(type), st.kind == PgStoreType::Text && st.n >= 0 ? pgInt(st.n) : Value(),
                                      st.kind == PgStoreType::Int16   ? pgInt(16)
                                      : st.kind == PgStoreType::Int32 ? pgInt(32)
                                      : st.kind == PgStoreType::Int64 ? pgInt(64)
                                      : st.kind == PgStoreType::Numeric && st.precision >= 0 ? pgInt(st.precision)
                                                                                             : Value(),
                                      st.kind == PgStoreType::Numeric && st.scale >= 0 ? pgInt(st.scale)
                                      : st.kind >= PgStoreType::Int16 && st.kind <= PgStoreType::Int64 ? pgInt(0)
                                                                                                       : Value(),
                                      Value(udt), domain ? Value(c.userType->name) : Value(),
                                      Value(t->autoincrement && t->rowidAlias == int(i) &&
                                                    toLower(c.declType).find("serial") == std::string::npos
                                                ? "YES"
                                                : "NO")});
                 }
             }
         }},
        {"information_schema", "views", {"table_catalog", "table_schema", "table_name", "view_definition"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& v : sc.views)
                 catalogRow(out, {Value("main"), Value("public"), Value(v->name), Value(v->sql)});
         }},
        {"information_schema", "routines",
         {"routine_catalog", "routine_schema", "routine_name", "routine_type", "routine_definition"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& r : sc.routines)
                 catalogRow(out, {Value("main"), Value("public"), Value(r->name),
                                  Value(r->function ? "FUNCTION" : "PROCEDURE"), Value(r->sql)});
         }},
        {"information_schema", "schemata", {"catalog_name", "schema_name"},
         [](const Schema&, RowStore& out) {
             for (const char* n : {"public", "pg_catalog", "information_schema"})
                 catalogRow(out, {Value("main"), Value(n)});
         }},
        {"information_schema", "sequences",
         {"sequence_catalog", "sequence_schema", "sequence_name", "data_type", "start_value", "minimum_value",
          "maximum_value", "increment", "cycle_option"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& q : sc.sequences)
                 catalogRow(out, {Value("main"), Value("public"), Value(q->name),
                                  Value(q->bits == 16 ? "smallint" : q->bits == 32 ? "integer" : "bigint"),
                                  Value(std::to_string(q->start)), Value(std::to_string(q->minValue)),
                                  Value(std::to_string(q->maxValue)), Value(std::to_string(q->increment)),
                                  Value(q->cycle ? "YES" : "NO")});
         }},
        {"", "pg_tables", {"schemaname", "tablename", "tableowner", "hasindexes"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.tables)
                 catalogRow(out, {Value("public"), Value(t->name), Value("postgres"),
                                  pgInt(t->indexes.empty() ? 0 : 1)});
         }},
        {"", "pg_views", {"schemaname", "viewname", "viewowner", "definition"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& v : sc.views)
                 catalogRow(out, {Value("public"), Value(v->name), Value("postgres"), Value(v->sql)});
         }},
        {"", "pg_indexes", {"schemaname", "tablename", "indexname", "indexdef"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& ix : sc.indexes)
                 catalogRow(out, {Value("public"), Value(ix->table), Value(ix->name),
                                  ix->sql.empty() ? Value() : Value(ix->sql)});
         }},
        {"", "pg_sequences",
         {"schemaname", "sequencename", "data_type", "start_value", "min_value", "max_value", "increment_by", "cycle"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& q : sc.sequences)
                 catalogRow(out, {Value("public"), Value(q->name),
                                  Value(q->bits == 16 ? "smallint" : q->bits == 32 ? "integer" : "bigint"),
                                  pgInt(q->start), pgInt(q->minValue), pgInt(q->maxValue), pgInt(q->increment),
                                  pgInt(q->cycle ? 1 : 0)});
         }},
        {"", "pg_type", {"oid", "typname", "typtype", "typnamespace"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.types)
                 catalogRow(out, {pgInt(std::int64_t(t->id)), Value(t->name), Value(t->isEnum ? "e" : "d"),
                                  pgInt(2200)});
         }},
        {"", "pg_enum", {"enumtypid", "enumsortorder", "enumlabel"},
         [](const Schema& sc, RowStore& out) {
             for (const auto& t : sc.types)
                 for (std::size_t k = 0; t->isEnum && k < t->labels.size(); ++k)
                     catalogRow(out, {pgInt(std::int64_t(t->id)), Value(double(k + 1)), Value(t->labels[k])});
         }},
    };
    return views;
}

SubqueryPlan* Planner::planSchemaTable(std::string_view schema, std::string_view name)
{
    if (kPostgresql && (schema.empty() || equalsNoCase(schema, "information_schema"))) {
        for (const CatalogView& v : pgCatalogViews()) {
            if (!equalsNoCase(schema, v.schema) || !equalsNoCase(name, v.name))
                continue;
            SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
            sub->select = shapeOf(v.columns);
            sub->width = v.columns.size();
            sub->generator = [rows = v.rows](Ctx& c, RowStore& out) {
                if (!c.session->stores.empty() && c.session->stores[0].catalog)
                    rows(c.session->catalog(0).schema(), out);
            };
            return sub;
        }
        if (!schema.empty())
            return nullptr;
    }
    if (kMssql && (equalsNoCase(schema, "sys") || equalsNoCase(schema, "information_schema"))) {
        for (const CatalogView& v : catalogViews()) {
            if (!equalsNoCase(schema, v.schema) || !equalsNoCase(name, v.name))
                continue;
            SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
            sub->select = shapeOf(v.columns);
            sub->width = v.columns.size();
            sub->generator = [rows = v.rows](Ctx& c, RowStore& out) {
                if (!c.session->stores.empty() && c.session->stores[0].catalog)
                    rows(c.session->catalog(0).schema(), out);
            };
            return sub;
        }
        return nullptr;
    }
    int store = -1;
    const bool master = equalsNoCase(name, "sqlite_schema") || equalsNoCase(name, "sqlite_master");
    const bool tempMaster = equalsNoCase(name, "sqlite_temp_schema") || equalsNoCase(name, "sqlite_temp_master");
    if (master) {
        store = schema.empty() ? 0 : session_.storeIndex(schema);
    } else if (tempMaster) {
        store = 1;
    } else if (equalsNoCase(name, "sqlite_sequence")) {
        SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
        sub->select = shapeOf({"name", "seq"});
        sub->width = 2;
        const int si = schema.empty() ? 0 : session_.storeIndex(schema);
        if (si < 0)
            return nullptr;
        bool any = false;
        if (session_.stores[std::size_t(si)].catalog) {
            for (const auto& t : session_.catalog(std::size_t(si)).schema().tables)
                any = any || t->autoincrement;
        }
        if (!any)
            return nullptr;
        sub->generator = [this, si](Ctx& c, RowStore& out) {
            Session& s = *c.session;
            if (!s.stores[std::size_t(si)].catalog)
                return;
            Catalog& cat = s.catalog(std::size_t(si));
            for (const auto& t : cat.schema().tables) {
                if (!t->autoincrement)
                    continue;
                const std::int64_t seq = cat.sequence(*t);
                if (seq == 0)
                    continue;
                Value* row = out.append();
                row[0] = Value(t->name);
                row[1] = Value(seq);
            }
        };
        return sub;
    }
    if (store < 0)
        return nullptr;
    SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
    sub->select = shapeOf({"type", "name", "tbl_name", "rootpage", "sql"});
    sub->width = 5;
    const std::size_t si = std::size_t(store);
    sub->generator = [si](Ctx& c, RowStore& out) { schemaRows(*c.session, si, out); };
    return sub;
}

SubqueryPlan* Planner::planPragmaFunction(std::string_view pragma, std::vector<ExprPtr>& args, Scope& scope)
{
    const std::string name = toLower(pragma);
    bool known = isStoragePragma(name);
    for (const char* p : kPragmas)
        known = known || name == p;
    if (!known)
        throw Error(ErrorCode::NoSuchTable, "no such table: pragma_" + name);
    std::vector<std::string> cols = pragmaColumns(name);
    cols.push_back("arg");
    cols.push_back("schema");
    SubqueryPlan* sub = newSubquery(SubqueryPlan::Kind::Rows);
    sub->select = shapeOf(cols);
    sub->width = cols.size();
    sub->correlated = true;
    std::vector<Expr*> argExprs;
    for (ExprPtr& a : args) {
        resolve(a, scope, 0);
        argExprs.push_back(a.get());
    }
    if (argExprs.size() > 2)
        throw Error(ErrorCode::Runtime, "too many arguments on pragma_" + name + "() - max 2");
    const std::size_t width = cols.size();
    sub->generator = [name, argExprs, width](Ctx& c, RowStore& out) {
        Value arg, schema;
        if (!argExprs.empty())
            arg = eval(*argExprs[0], c);
        if (argExprs.size() > 1)
            schema = eval(*argExprs[1], c);
        const std::string sch = schema.isNull() ? std::string() : text(schema);
        PragmaResult r = runPragma(*c.session, sch, name, argExprs.empty() ? nullptr : &arg, true);
        for (auto& row : r.rows) {
            Value* o = out.append();
            for (std::size_t i = 0; i < width - 2 && i < row.size(); ++i)
                o[i] = row[i];
            o[width - 2] = arg;
            o[width - 1] = schema;
        }
    };
    return sub;
}

}  // namespace sql::internal

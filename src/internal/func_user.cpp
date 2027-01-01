// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Functions of the caller's: how a connection finds them, and how the engine calls them.
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "internal/exec.hpp"
#include "internal/func.hpp"
#include "internal/util.hpp"
#include "sql/sql.hpp"

namespace sql::internal {

namespace {

void callScalar(FuncContext& ctx, int argc, Args argv, Value& out)
{
    // Only a UserFunctionDef has this function as its scalar.
    const UserFunction* fn = ctx.def ? static_cast<const UserFunctionDef*>(ctx.def)->user.get() : nullptr;
    if (!fn)
        ctx.error("the function was removed");
    out.setNull();
    fn->scalar(argv, argc, out);
}

class UserAggregate final : public AggregateState
{
public:
    explicit UserAggregate(std::shared_ptr<const UserFunction> fn) : fn_(std::move(fn)) {}
    void step(FuncContext&, int argc, Args argv) override { run().step(argv, argc); }
    void inverse(FuncContext&, int argc, Args argv) override { run().inverse(argv, argc); }
    void value(FuncContext&, Value& out) override
    {
        out.setNull();
        run().result(out);
    }
    void reset() override { run_.reset(); }

private:
    Aggregate& run()
    {
        if (!run_ && !(run_ = fn_->aggregate()))
            throw Error(ErrorCode::Runtime, "the aggregate function gave no state");
        return *run_;
    }
    std::shared_ptr<const UserFunction> fn_;
    std::unique_ptr<Aggregate> run_;
};

/// Marks a definition as an aggregate for the planner; makeAggregate() makes the state.
std::unique_ptr<AggregateState> noState()
{
    return nullptr;
}

/// How many functions of the caller's, on all connections, have each name.
struct Names
{
    std::mutex mtx;
    std::unordered_map<std::string, int> count;
};
std::atomic<std::size_t> gTotalUserFunctions{0};

Names& names()
{
    static Names* n = new Names;  // never destroyed: connections may close while the process ends
    return *n;
}

void countName(const std::string& name, int by)
{
    Names& n = names();
    std::lock_guard<std::mutex> lock(n.mtx);
    if ((n.count[name] += by) <= 0)
        n.count.erase(name);
    if (by > 0)
        gTotalUserFunctions.fetch_add(std::size_t(by), std::memory_order_release);
    else
        gTotalUserFunctions.fetch_sub(std::size_t(-by), std::memory_order_release);
}

const FunctionDef* findUser(const ConnectionState* conn, std::string_view name, int argc)
{
    if (!conn)
        return nullptr;
    for (const auto& f : conn->functions)
        if (f->user && f->maxArgs == argc && equalsNoCase(f->name, name))
            return f.get();
    return nullptr;
}

}  // namespace

const FunctionDef* findFunction(const ConnectionState* conn, std::string_view name, int argc)
{
    if (!conn || conn->functions.empty())
        return FunctionRegistry::builtins().find(name, argc);
    if (const FunctionDef* f = findUser(conn, name, argc))
        return f;
    const FunctionDef* builtin = FunctionRegistry::builtins().find(name, argc);
    if (builtin && builtin->minArgs == builtin->maxArgs)
        return builtin;
    if (const FunctionDef* f = findUser(conn, name, -1))
        return f;
    return builtin;
}

bool hasFunction(const ConnectionState* conn, std::string_view name)
{
    if (conn)
        for (const auto& f : conn->functions)
            if (f->user && equalsNoCase(f->name, name))
                return true;
    return FunctionRegistry::builtins().hasName(name);
}

std::unique_ptr<AggregateState> makeAggregate(const FunctionDef& def)
{
    if (def.aggregate != noState)
        return def.aggregate();
    const auto& user = static_cast<const UserFunctionDef&>(def).user;  // only a UserFunctionDef has noState
    if (!user)
        throw Error(ErrorCode::Runtime, "the function was removed");
    return std::make_unique<UserAggregate>(user);
}

void addUserFunction(ConnectionState& conn, std::string_view name, int argc, std::shared_ptr<const UserFunction> fn,
                     unsigned flags)
{
    removeUserFunction(conn, name, argc);
    auto def = std::make_unique<UserFunctionDef>();
    def->name = toLower(name);
    def->minArgs = argc < 0 ? 0 : argc;
    def->maxArgs = argc;
    def->flags = flags;
    if (fn->scalar)
        def->scalar = callScalar;
    else
        def->aggregate = noState;
    def->user = std::move(fn);
    countName(def->name, +1);
    conn.functions.push_back(std::move(def));
    ++conn.functionStamp;
}

bool removeUserFunction(ConnectionState& conn, std::string_view name, int argc)
{
    for (auto& f : conn.functions) {
        if (f->user && f->maxArgs == argc && equalsNoCase(f->name, name)) {
            f->user.reset();
            countName(f->name, -1);
            ++conn.functionStamp;
            return true;
        }
    }
    return false;
}

bool userFunctionName(std::string_view name)
{
    if (gTotalUserFunctions.load(std::memory_order_acquire) == 0)
        return false;
    Names& n = names();
    std::lock_guard<std::mutex> lock(n.mtx);
    return !n.count.empty() && n.count.count(toLower(name)) != 0;
}

ConnectionState::~ConnectionState()
{
    for (const auto& f : functions)
        if (f->user)
            countName(f->name, -1);
}

}  // namespace sql::internal

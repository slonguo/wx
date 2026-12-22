#ifndef UTILS_CONN_POOL_HPP
#define UTILS_CONN_POOL_HPP

#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <set>
#include <utility>
#include <chrono>
#include <stdexcept>

#include "apps/3rd/sql/mysqlplus.h"
#include "apps/3rd/loguru.hpp"
#include "apps/utils/conn_options_jsonify.hpp"
#include "apps/utils/pool_stats.hpp"

// reference:
// https://github.com/active911/connection-pool

namespace utils
{
using daotk::mysql::connect_options;
using daotk::mysql::connection;
using std::condition_variable;
using std::deque;
using std::function;
using std::make_shared;
using std::mutex;
using std::scoped_lock;
using std::set;
using std::shared_ptr;
using std::unique_lock;

using utils::DBConfig;
struct ConnectionPoolFull : std::exception
{
    char const *what() const noexcept override
    {
        return "connection pool full";
    };
};

struct ConnectionAllocationFail : std::exception
{
    char const *what() const noexcept override
    {
        return "connection allocation fail";
    };
};

// ---------------------------------------------------------------------------
// ResourcePool: everything the connection pool does that has nothing to do
// with MySQL - blocking for a free slot, the acquire timeout, handing one back,
// and reclaiming a resource whose borrower vanished.
//
// It is a template over the resource handle so that it can be unit tested with
// a stand-in: daotk::mysql::connection cannot be constructed without a
// database, which is exactly why these paths - the ones that decide whether a
// saturated pool blocks or errors, and whether a lost connection is ever
// recovered - had no coverage at all (docs/issues.md issue 8, "still
// uncovered"). ConnPool below is the MySQL instantiation the Dao uses; the
// tests drive this template with a fake resource instead.
//
// A Resource is a smart pointer whose pointee has an `operator bool` saying
// whether it is usable (connection does).
// ---------------------------------------------------------------------------
template <typename Resource>
class ResourcePool
{
public:
    using value_type = Resource;
    using factory_type = function<Resource()>;

    // how long get() waits for a resource to be returned before giving up
    static constexpr std::chrono::seconds kAcquireTimeout{2};

    ResourcePool() = default;
    explicit ResourcePool(factory_type factory) : factory_(std::move(factory)) {}

    ResourcePool(const ResourcePool &) = delete;
    ResourcePool &operator=(const ResourcePool &) = delete;

    // The default suits a request path that would rather fail fast than stall
    // a gRPC handler; it is settable so the blocking/timeout behaviour can be
    // tested without each test paying two seconds, and so a deployment can
    // dial it in.
    void SetAcquireTimeout(std::chrono::milliseconds timeout) { acquireTimeout_ = timeout; }
    std::chrono::milliseconds acquireTimeout() const { return acquireTimeout_; }

    // Create resources until the pool holds `size` of them, leaving whatever
    // succeeded in place and reporting false on the first one that did not
    // (the behaviour ConnPool::Init has always had). Created outside the lock,
    // since opening a connection is the slow thing here.
    bool populate(size_t size)
    {
        while (true)
        {
            {
                scoped_lock<mutex> lock(mutex_);
                if (pool_.size() >= size)
                {
                    return true;
                }
            }

            Resource resource = make();
            if (!resource || !*resource)
            {
                scoped_lock<mutex> lock(mutex_);
                LOG_F(ERROR, "resource creation failed: pool has %zu of %zu", pool_.size(), size);
                return false;
            }

            scoped_lock<mutex> lock(mutex_);
            pool_.push_back(resource);
        }
    }

    // Blocks on a condition variable until a resource is returned or
    // kAcquireTimeout expires; the old code threw ConnectionPoolFull the
    // instant the pool drained, turning normal transient saturation into
    // errors. On timeout it first tries to salvage a resource whose borrower
    // has vanished, then throws - the RPC handler wrappers turn that into
    // Status::INTERNAL.
    Resource get()
    {
        unique_lock<mutex> lock(mutex_);
        if (!cv_.wait_for(lock, acquireTimeout_, [this] { return !pool_.empty(); }))
        {
            return salvageLocked();
        }

        Resource resource = pool_.front();
        pool_.pop_front();
        borrowed_.insert(resource);
        return resource;
    }

    void release(Resource resource)
    {
        {
            scoped_lock<mutex> lock(mutex_);
            pool_.push_back(resource);
            borrowed_.erase(resource);
        }
        cv_.notify_all();
    }

    // Both numbers under one lock, so `inspect` cannot report a snapshot that
    // never existed (an idle slot mid-handover)
    std::pair<size_t, size_t> counts()
    {
        scoped_lock<mutex> lock(mutex_);
        return {pool_.size(), borrowed_.size()};
    }

protected:
    void SetFactory(factory_type factory) { factory_ = std::move(factory); }

    Resource make()
    {
        if (!factory_)
        {
            LOG_F(ERROR, "no resource factory set");
            throw ConnectionAllocationFail();
        }
        return factory_();
    }

private:
    // Take back a borrowed resource that nobody holds any more: a borrower
    // that died without releasing it used to drain the pool permanently.
    // Caller holds mutex_.
    Resource salvageLocked()
    {
        for (auto it = borrowed_.begin(); it != borrowed_.end(); ++it)
        {
            // seems redundant. in normal cases this won't be executed
            // unique() is to be deprecated in c++ 20, use use_count
            // https://zh.cppreference.com/w/cpp/memory/shared_ptr/use_count
            if (it->use_count() != 1)
            {
                continue;
            }

            LOG_F(INFO, "use_count=1 for pointer");
            if (*it->get())
            {
                // still usable: it goes straight back out, and stays in
                // borrowed_ because the caller is now its borrower
                return *it;
            }

            // dead connection: replace it so the next borrower does not keep
            // being handed a broken one
            try
            {
                Resource replacement = make();
                if (!replacement || !*replacement)
                {
                    throw ConnectionAllocationFail();
                }
                borrowed_.erase(it);
                borrowed_.insert(replacement);
                return replacement;
            }
            catch (const std::exception &e)
            {
                // flattened to ConnectionPoolFull because that is what the
                // caller can act on, but the two failures are different
                // problems and the log keeps them apart
                LOG_F(ERROR, "could not replace a dead resource: %s", e.what());
                throw ConnectionPoolFull();
            }
        }

        throw ConnectionPoolFull();
    }

protected:
    factory_type factory_;
    deque<Resource> pool_;
    set<Resource> borrowed_;
    mutex mutex_;
    condition_variable cv_;
    std::chrono::milliseconds acquireTimeout_{kAcquireTimeout};
};

// The MySQL instantiation: a pool of daotk::mysql::connections built from the
// configured connect options.
class ConnPool : public ResourcePool<shared_ptr<connection>>
{
public:
    ConnPool() = default;
    ConnPool(const ConnPool &) = delete;
    ConnPool &operator=(const ConnPool &) = delete;

    bool Init(DBConfig dc)
    {
        conf_ = dc;
        SetFactory([dc] { return make_shared<connection>(dc.conn); });
        return populate(dc.pool_size);
    }

    PoolStats getStats()
    {
        const auto [idle, borrowed] = counts();
        return PoolStats{idle, borrowed};
    }

private:
    DBConfig conf_;
};

// RAII handle for a checked-out connection: releases it back to the pool at
// scope exit, including when mysqlplus throws mid-method. A raw
// get()/release() pair instead leaves the connection in borrowed_ forever on
// any SQL error and permanently drains the pool.
//
// Templatized on the pool so the release-on-exception behaviour - the whole
// reason it exists - can be tested against a stand-in resource.
template <typename Pool>
class BasicConnGuard
{
public:
    explicit BasicConnGuard(Pool &pool) : pool_(pool), conn_(pool.get()) {}

    ~BasicConnGuard()
    {
        // Move the handle out before handing it back: once the pool can see
        // the connection another thread may borrow it immediately, and this
        // guard must not still be holding it at that point. The pool's
        // "nobody holds this any more" salvage check keys off exactly this
        // reference count, so the order matters.
        typename Pool::value_type conn = std::move(conn_);
        if (conn)
        {
            pool_.release(std::move(conn));
        }
    }

    BasicConnGuard(const BasicConnGuard &) = delete;
    BasicConnGuard &operator=(const BasicConnGuard &) = delete;

    auto operator->() const { return conn_.get(); }
    decltype(auto) operator*() const { return *conn_; }

    const typename Pool::value_type &handle() const { return conn_; }

private:
    Pool &pool_;
    typename Pool::value_type conn_;
};

using ConnGuard = BasicConnGuard<ConnPool>;

// RAII transaction over an already-checked-out connection.
//
// Some Dao methods are a unit of work spread over several statements (register
// writes user_secure_tab, user_basic_tab and user_register_tab): with
// autocommit on, a failure half way through left half a user behind, and the
// unique keys then blocked every retry (docs/issues.md issue 5).
//
// Commit on the success path, roll back on every other exit - including a
// mysqlplus throw - and always put autocommit back before the destructor
// chain hands the connection to ConnGuard and back into the pool.
class TransactionGuard
{
public:
    explicit TransactionGuard(connection &c) : conn_(c)
    {
        if (!conn_.set_autocommit(false))
        {
            throw std::runtime_error("begin transaction failed");
        }
    }

    TransactionGuard(const TransactionGuard &) = delete;
    TransactionGuard &operator=(const TransactionGuard &) = delete;

    // A failed commit is not swallowed: the caller's "it worked" would be a
    // lie, and the destructor still rolls the transaction back.
    void commit()
    {
        if (!active_)
        {
            return;
        }
        if (!conn_.commit())
        {
            throw std::runtime_error("commit failed");
        }
        active_ = false;
    }

    ~TransactionGuard()
    {
        if (!active_)
        {
            return;
        }
        // Runs while an exception may be in flight, so nothing here may throw
        if (!conn_.rollback())
        {
            LOG_F(ERROR, "transaction rollback failed");
        }
        if (!conn_.set_autocommit(true))
        {
            LOG_F(ERROR, "restoring autocommit failed");
        }
    }

private:
    connection &conn_;
    bool active_ = true;
};

} // namespace utils

#endif

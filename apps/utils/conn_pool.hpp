#ifndef UTILS_CONN_POOL_HPP
#define UTILS_CONN_POOL_HPP

#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <utility>
#include <chrono>
#include <stdexcept>
#include <string>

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
using std::owner_less;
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
    // borrowed_ tracks weak references: "the borrower is gone" then means
    // expired() - a fact about the handle - instead of the use_count()==1
    // guess about who else might still hold it (docs/issues.md leftover)
    using weak_type = typename Resource::weak_type;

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
        capacity_ = size; // also the target for salvage()'s refill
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
    // the acquire timeout expires; the old code threw ConnectionPoolFull the
    // instant the pool drained, turning normal transient saturation into
    // errors. On timeout it first tries to salvage a resource whose borrower
    // has vanished, then throws - the RPC handler wrappers turn that into
    // Status::INTERNAL.
    //
    // Liveness probe at hand-off (docs/issues.md, ConnPool todo): a pooled
    // connection that died while idle - the DB was restarted; autoreconnect
    // is off on purpose, a silent reconnect would reset the session under
    // TransactionGuard - used to be handed out as-is and the first SQL threw,
    // so every RPC failed with INTERNAL until the process was restarted:
    // nothing ever removed the dead connections. `*resource` is mysql_ping
    // on the MySQL instantiation (see connection::is_open), and it runs
    // OUTSIDE the pool mutex: a ping against a hung peer blocks until the TCP
    // timeout, and it must not park release()/counts() meanwhile. A resource
    // fresh from the factory is trusted without a ping - a successful
    // connect is itself the check.
    Resource get()
    {
        const auto deadline = std::chrono::steady_clock::now() + acquireTimeout_;
        unique_lock<mutex> lock(mutex_);
        while (true)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                lock.unlock();
                return salvage();
            }
            // +1ms ceiling: duration_cast truncates, and stealing up to a
            // millisecond from the advertised acquire timeout is not free
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) +
                std::chrono::milliseconds(1);
            if (!cv_.wait_for(lock, remaining, [this] { return !pool_.empty(); }))
            {
                lock.unlock();
                return salvage();
            }

            Resource resource = pool_.front();
            pool_.pop_front();

            // probe (and recreate, if needed) without holding mutex_
            lock.unlock();
            const bool alive = static_cast<bool>(resource && *resource);
            Resource replacement;
            if (!alive)
            {
                try
                {
                    replacement = make();
                    if (replacement && !static_cast<bool>(*replacement))
                    {
                        replacement.reset(); // the factory produced a dud
                    }
                }
                catch (const std::exception &e)
                {
                    LOG_F(ERROR, "could not replace a dead pooled resource: %s", e.what());
                    replacement.reset();
                }
            }
            lock.lock();

            if (alive)
            {
                borrowed_.insert(resource);
                return resource;
            }
            if (replacement)
            {
                LOG_F(INFO, "discarded a dead pooled resource and handed out a fresh one");
                borrowed_.insert(replacement);
                return replacement;
            }
            // Dead resource and the DB is unreachable right now. Do NOT keep
            // eating corpses: one per acquire, so a pool full of them during
            // an outage drains a connection at a time instead of all ten in
            // the first call, and the survivors are still there to be
            // replaced once the DB is back. salvage() gets the last shot: a
            // stranded slot, a full refill if the DB became reachable
            // again, or the usual throw.
            lock.unlock();
            return salvage();
        }
    }

    void release(Resource resource)
    {
        {
            scoped_lock<mutex> lock(mutex_);
            // erase-first doubles as the ownership check: a resource the
            // pool never handed out (or handed out twice by a double
            // release) must not be pushed into pool_ - that would
            // manufacture a second live copy of one connection
            if (borrowed_.erase(resource) == 0)
            {
                LOG_F(WARNING, "release of a resource this pool never handed out; ignored");
                return;
            }
            pool_.push_back(resource);
        }
        cv_.notify_all();
    }

    // Both numbers under one lock, so `inspect` cannot report a snapshot that
    // never existed (an idle slot mid-handover). Borrowers that vanished
    // without releasing are not counted: their weak entries are pruned here
    // (the salvage path recovers the slots themselves).
    std::pair<size_t, size_t> counts()
    {
        scoped_lock<mutex> lock(mutex_);
        pruneExpiredLocked();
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
    // Drop the tracking entries whose borrowers died without releasing.
    // An expired weak_ptr means the last shared_ptr is gone, so the
    // resource itself is already destructed - there is no connection left
    // to hand out, only a slot to account for. Caller holds mutex_.
    size_t pruneExpiredLocked()
    {
        size_t pruned = 0;
        for (auto it = borrowed_.begin(); it != borrowed_.end();)
        {
            if (it->expired())
            {
                it = borrowed_.erase(it);
                ++pruned;
            }
            else
            {
                ++it;
            }
        }
        return pruned;
    }

    // Take back a borrowed resource that nobody holds any more (a borrower
    // that died without releasing it used to drain the pool permanently) and
    // refill the pool when the database becomes reachable again.
    //
    // No factory call may run while mutex_ is held: opening a connection can
    // block for the connect timeout, and doing it under the pool lock parks
    // release()/counts()/other borrowers behind a dead database. Reclaiming
    // expired entries and taking an idle resource are pure bookkeeping under
    // the lock; creating connections happens outside it, with a reservation
    // (creating_) keeping pool + borrowed + in-flight creations within
    // capacity_.
    Resource salvage()
    {
        // Anything idle can be taken immediately; prune vanished borrowers
        // first so their slots are accounted for. Lock released on return.
        {
            unique_lock<mutex> lock(mutex_);
            const size_t pruned = pruneExpiredLocked();
            if (pruned > 0)
            {
                LOG_F(INFO, "reclaimed %zu pooled resource slot(s) whose borrowers vanished without releasing them",
                      pruned);
            }
            if (!pool_.empty())
            {
                Resource resource = pool_.front();
                pool_.pop_front();
                borrowed_.insert(resource);
                return resource;
            }
        }

        // Nothing idle. Refill toward capacity from the factory, one reserved
        // slot at a time and outside the lock. A single acquire heals the
        // whole pool after an outage; a still-unreachable database fails the
        // first creation and stops immediately (one bad slot per acquire).
        bool createdAny = false;
        while (true)
        {
            {
                unique_lock<mutex> lock(mutex_);
                pruneExpiredLocked();
                if (pool_.size() + borrowed_.size() + creating_ >= capacity_)
                {
                    break;
                }
                ++creating_;
            }

            Resource fresh;
            bool ok = false;
            std::string failReason;
            try
            {
                fresh = make();
                ok = fresh && static_cast<bool>(*fresh);
                if (!ok)
                {
                    fresh.reset();
                }
            }
            catch (const std::exception &e)
            {
                failReason = e.what();
            }

            {
                unique_lock<mutex> lock(mutex_);
                --creating_;
                if (ok)
                {
                    pool_.push_back(fresh);
                    createdAny = true;
                }
            }
            if (!ok)
            {
                if (!failReason.empty())
                {
                    // the two failures are different problems; the caller
                    // still gets ConnectionPoolFull below but the log keeps
                    // them apart
                    LOG_F(ERROR, "could not refill the pool: %s", failReason.c_str());
                }
                break;
            }
        }

        {
            unique_lock<mutex> lock(mutex_);
            pruneExpiredLocked();
            if (!pool_.empty())
            {
                Resource resource = pool_.front();
                pool_.pop_front();
                borrowed_.insert(resource);
                if (createdAny)
                {
                    LOG_F(INFO, "refilled the pool after an outage and handed out a fresh resource");
                }
                return resource;
            }
        }

        if (!factory_)
        {
            throw ConnectionAllocationFail();
        }
        throw ConnectionPoolFull();
    }

protected:
    factory_type factory_;
    deque<Resource> pool_;
    // weak on purpose: an expired entry *is* "the borrower vanished", no
    // reference counting to guess with; pruneExpiredLocked()/salvage()
    // recover the slots
    set<weak_type, owner_less<weak_type>> borrowed_;
    size_t capacity_ = 0; // what populate() last aimed for; refill target
    size_t creating_ = 0; // slots reserved for factory calls in flight
    mutex mutex_;
    condition_variable cv_;
    std::chrono::milliseconds acquireTimeout_{kAcquireTimeout};
};

// The MySQL instantiation: a pool of daotk::mysql::connections built from the
// configured connect options.
class ConnPool : public ResourcePool<shared_ptr<connection>>
{
public:
    // Cap on how long one network phase (connect/read/write, and the ping
    // behind the liveness probe at hand-off) may block. The DB is in docker
    // on localhost; five seconds is orders of magnitude past any healthy
    // operation, and without it a half-open socket after a DB restart hangs
    // in TCP retransmission for minutes and parks the gRPC handler there.
    static constexpr unsigned int kIoTimeoutSec = 5;

    ConnPool() = default;
    ConnPool(const ConnPool &) = delete;
    ConnPool &operator=(const ConnPool &) = delete;

    bool Init(DBConfig dc)
    {
        conf_ = dc;
        conf_.conn.read_timeout = kIoTimeoutSec;
        conf_.conn.write_timeout = kIoTimeoutSec;
        SetFactory([dc = conf_] { return make_shared<connection>(dc.conn); });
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
        // "borrower is gone" salvage check keys off the weak_ptr expiring,
        // i.e. no strong reference left, so the order matters.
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
// chain hands the connection to ConnGuard and back into the pool. That
// includes the success path: committing ends the transaction but leaves the
// session's autocommit mode off, and the next borrower on this pooled
// connection would silently open an uncommitted transaction of its own.
//
// Templated on the connection so the commit/rollback + autocommit restoration
// can be unit tested with a stand-in (daotk::mysql::connection cannot be
// constructed without a database).
template <typename Conn>
class BasicTransactionGuard
{
public:
    explicit BasicTransactionGuard(Conn &c) : conn_(c)
    {
        if (!conn_.set_autocommit(false))
        {
            throw std::runtime_error("begin transaction failed");
        }
        autocommitOff_ = true;
    }

    BasicTransactionGuard(const BasicTransactionGuard &) = delete;
    BasicTransactionGuard &operator=(const BasicTransactionGuard &) = delete;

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
        restoreAutocommit();
    }

    ~BasicTransactionGuard()
    {
        if (active_)
        {
            // Runs while an exception may be in flight, so nothing here may throw
            if (!conn_.rollback())
            {
                LOG_F(ERROR, "transaction rollback failed");
            }
            active_ = false;
        }
        restoreAutocommit();
    }

private:
    void restoreAutocommit()
    {
        if (!autocommitOff_)
        {
            return;
        }
        if (!conn_.set_autocommit(true))
        {
            LOG_F(ERROR, "restoring autocommit failed");
        }
        autocommitOff_ = false;
    }

    Conn &conn_;
    bool active_ = true;
    bool autocommitOff_ = false;
};

using TransactionGuard = BasicTransactionGuard<connection>;

} // namespace utils

#endif

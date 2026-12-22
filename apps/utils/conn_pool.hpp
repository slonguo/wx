#ifndef UTILS_CONN_POOL_HPP
#define UTILS_CONN_POOL_HPP

#include <mutex>
#include <condition_variable>
#include <deque>
#include <set>
#include <chrono>

#include "apps/3rd/sql/mysqlplus.h"
#include "apps/3rd/loguru.hpp"

// reference:
// https://github.com/active911/connection-pool

namespace utils
{
using daotk::mysql::connect_options;
using daotk::mysql::connection;
using std::condition_variable;
using std::deque;
using std::make_shared;
using std::mutex;
using std::scoped_lock;
using std::set;
using std::shared_ptr;
using std::unique_lock;

using utils::DBConfig;
struct ConnectionPoolFull : std::exception
{
    char const *what() const noexcept
    {
        return "connection pool full";
    };
};

struct ConnectionAllocationFail : std::exception
{
    char const *what() const noexcept
    {
        return "connection allocation fail";
    };
};

struct PoolStats
{
    size_t poolSize;
    size_t borrowedSize;
};

class ConnPool
{
public:
    // how long get() waits for a free connection before giving up
    static constexpr std::chrono::seconds kAcquireTimeout{2};

    ConnPool(){};
    ConnPool(const ConnPool &) = delete;
    ConnPool &operator=(ConnPool &) = delete;

    bool Init(DBConfig dc)
    {
        conf_ = dc;
        while (pool_.size() < conf_.pool_size)
        {
            shared_ptr<connection> c = make_shared<connection>(dc.conn);
            if (!*c.get())
            {
                // seems brutal
                return false;
            }

            pool_.push_back(c);
        }
        return true;
    }

    PoolStats getStats()
    {
        scoped_lock lock(mutex_);
        PoolStats stats;
        stats.poolSize = pool_.size();
        stats.borrowedSize = borrowed_.size();
        return stats;
    }

    // Blocks on a condition variable until a connection is returned or
    // kAcquireTimeout expires; the old code threw ConnectionPoolFull the
    // instant the pool drained, turning normal transient saturation into
    // errors. On timeout it first tries to salvage connections whose
    // borrower has vanished, then throws — the RPC handler wrappers turn
    // that into Status::INTERNAL.
    shared_ptr<connection> get()
    {
        unique_lock<mutex> lock(mutex_);
        if (!cv_.wait_for(lock, kAcquireTimeout, [this] { return !pool_.empty(); }))
        {
            for (auto it = borrowed_.begin(); it != borrowed_.end(); ++it)
            {
                // seems redundant. in normal cases this won't be executed
                // unique() is to be deprecated in c++ 20, use use_count
                // https://zh.cppreference.com/w/cpp/memory/shared_ptr/use_count
                if (it->use_count() == 1)
                {
                    LOG_F(INFO, "use_count=1 for pointer");
                    if (*it->get())
                    {
                        return *it;
                    }

                    try
                    {
                        shared_ptr<connection> c = make_shared<connection>(conf_.conn);
                        if (!*c.get())
                        {
                            throw ConnectionAllocationFail();
                        }
                        borrowed_.erase(it);
                        borrowed_.insert(c);
                        return c;
                    }
                    catch (const std::exception &e)
                    {
                        throw ConnectionPoolFull();
                    }
                }
            }

            throw ConnectionPoolFull();
        }
        auto c = pool_.front();
        pool_.pop_front();
        borrowed_.insert(c);

        return c;
    }

    void release(shared_ptr<connection> c)
    {
        {
            scoped_lock lock(mutex_);
            pool_.push_back(c);
            borrowed_.erase(c);
        }
        cv_.notify_all();
    }

private:
    DBConfig conf_;
    deque<shared_ptr<connection>> pool_;
    set<shared_ptr<connection>> borrowed_;
    mutex mutex_;
    condition_variable cv_;
};

// RAII handle for a checked-out connection: releases it back to the pool at
// scope exit, including when mysqlplus throws mid-method. A raw
// get()/release() pair instead leaves the connection in borrowed_ forever on
// any SQL error and permanently drains the pool.
class ConnGuard
{
public:
    explicit ConnGuard(ConnPool &pool) : pool_(pool), conn_(pool.get()) {}

    ~ConnGuard()
    {
        if (conn_)
        {
            pool_.release(conn_);
        }
    }

    ConnGuard(const ConnGuard &) = delete;
    ConnGuard &operator=(const ConnGuard &) = delete;

    connection *operator->() const { return conn_.get(); }
    connection &operator*() const { return *conn_; }

private:
    ConnPool &pool_;
    shared_ptr<connection> conn_;
};

} // namespace utils

#endif
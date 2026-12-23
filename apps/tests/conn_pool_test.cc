// Tests for utils::ResourcePool / utils::ConnPool and utils::BasicConnGuard.
//
// The pool is the part of the data path that decides what happens when every
// connection is checked out: whether a request waits, errors, or - before the
// RAII guard and the reclaim path existed - leaked a connection permanently
// (docs/issues.md issue 2). Those paths could not be tested while the pool
// constructed daotk::mysql::connection itself, since that needs a database, so
// the bookkeeping lives in a template over the resource handle (see the note in
// apps/utils/conn_pool.hpp) and these tests drive it with a fake.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "apps/utils/conn_pool.hpp"

using std::chrono::milliseconds;
using utils::BasicTransactionGuard;
using std::shared_ptr;
using std::weak_ptr;
using std::make_shared;
using utils::BasicConnGuard;
using utils::ConnectionAllocationFail;
using utils::ConnectionPoolFull;
using utils::ResourcePool;

namespace
{

// Stand-in for daotk::mysql::connection: the pool only ever asks whether it is
// usable, which is what `explicit operator bool` reports.
struct FakeConn
{
    explicit FakeConn(int id, bool alive = true) : id(id), alive(alive) {}

    explicit operator bool() const { return alive; }

    void kill() { alive = false; }

    // Direct ownership oracle for the contention test: a connection handed to
    // two borrowers at once trips it. (Counting shared_ptr::use_count for that
    // does not work - a thread mid-release legitimately leaves an extra
    // reference on its own stack while the connection is already in the pool.)
    bool claim()
    {
        int free = 0;
        return inUse.compare_exchange_strong(free, 1);
    }
    void unclaim() { inUse.store(0); }

    int id = 0;
    bool alive = true;
    std::atomic<int> inUse{0};
};

using Conn = shared_ptr<FakeConn>;
using Pool = ResourcePool<Conn>;

// A pool whose factory hands out numbered fakes and counts how often it was
// called, so "was a dead connection replaced?" is observable.
class TestPool : public Pool
{
public:
    explicit TestPool(size_t size, bool allAlive = true, long acquireTimeoutMs = 60)
        : ResourcePool<Conn>([this] {
             ++created_;
             return make_shared<FakeConn>(created_, createsAlive_.load());
         }),
          createsAlive_(allAlive)
    {
        SetAcquireTimeout(milliseconds(acquireTimeoutMs));
        populated_ = populate(size);
    }

    bool populated() const { return populated_; }
    int created() const { return created_; }

    // simulate "the database is down and stays down": the factory's next
    // creations come back dead, the way a fresh connect attempt fails while
    // the server is unreachable
    void setCreatesAlive(bool alive) { createsAlive_.store(alive); }

    // A checked-out handle whose borrower dies without releasing it: the
    // pool's weak tracking entry expires, which is the situation
    // salvage exists for.
    void strandOne()
    {
        Conn lost = get();
        stranded_ = weak_ptr<FakeConn>(lost);
        lost.reset(); // no release(): the borrower vanished
    }

    weak_ptr<FakeConn> stranded() const { return stranded_; }

private:
    int created_ = 0;
    bool populated_ = false;
    std::atomic<bool> createsAlive_{true};
    weak_ptr<FakeConn> stranded_;
};

constexpr milliseconds kUnit{20};

// Stand-in for daotk::mysql::connection's transaction surface. The important
// state is autocommit: setting it off starts the transaction, and only the
// guard's destructor/commit path is responsible for turning it back on.
struct FakeTransactionConnection
{
    bool set_autocommit(bool enable)
    {
        autocommitCalls.push_back(enable);
        if (!setAutocommitSucceeds)
        {
            return false;
        }
        autocommit = enable;
        return true;
    }

    bool commit()
    {
        ++commits;
        return commitSucceeds;
    }

    bool rollback()
    {
        ++rollbacks;
        return rollbackSucceeds;
    }

    bool autocommit = true;
    bool setAutocommitSucceeds = true;
    bool commitSucceeds = true;
    bool rollbackSucceeds = true;
    int commits = 0;
    int rollbacks = 0;
    std::vector<bool> autocommitCalls;
};

} // namespace

TEST(ConnPoolTest, PopulateCreatesExactlyTheRequestedNumber)
{
    TestPool pool(4);
    EXPECT_TRUE(pool.populated());
    EXPECT_EQ(4, pool.created());
    const auto [idle, borrowed] = pool.counts();
    EXPECT_EQ(4u, idle);
    EXPECT_EQ(0u, borrowed);

    TestPool none(0);
    EXPECT_TRUE(none.populated()); // an empty pool is not a failure
    EXPECT_EQ(0, none.created());
}

TEST(ConnPoolTest, PopulateReportsFalseWhenAResourceComesBackDead)
{
    Pool pool([] {
        static int n = 0;
        ++n;
        return make_shared<FakeConn>(n, n != 2); // the second one fails to open
    });
    EXPECT_FALSE(pool.populate(3));

    // Creating stops at the first failure and whatever did open stays
    // available - the behaviour ConnPool::Init has always had.
    const auto [idle, borrowed] = pool.counts();
    EXPECT_EQ(1u, idle);
    EXPECT_EQ(0u, borrowed);
}

TEST(ConnPoolTest, GetMovesAResourceFromIdleToBorrowedAndBack)
{
    TestPool pool(2);

    Conn first = pool.get();
    ASSERT_TRUE(first != nullptr);
    EXPECT_EQ(1u, pool.counts().first);
    EXPECT_EQ(1u, pool.counts().second);

    Conn second = pool.get();
    EXPECT_EQ(0u, pool.counts().first);
    EXPECT_EQ(2u, pool.counts().second);
    EXPECT_NE(first->id, second->id);

    pool.release(first);
    EXPECT_EQ(1u, pool.counts().first);
    EXPECT_EQ(1u, pool.counts().second);

    // the released one is handed out again rather than recreated
    const int releasedId = first->id;
    Conn again = pool.get();
    EXPECT_EQ(releasedId, again->id);
    EXPECT_EQ(2, pool.created());
}

TEST(ConnPoolTest, GetThrowsWhenNothingIsEverReturned)
{
    TestPool pool(1);
    Conn held = pool.get();

    const auto started = std::chrono::steady_clock::now();
    EXPECT_THROW(pool.get(), ConnectionPoolFull);
    const auto elapsed = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - started);

    // it waited for a return (that is the point of the condition variable)
    // rather than failing instantly, and it did not wait forever
    EXPECT_GE(elapsed, pool.acquireTimeout());
    EXPECT_LT(elapsed, pool.acquireTimeout() * 20);
}

TEST(ConnPoolTest, GetBlocksUntilAnotherThreadReleases)
{
    TestPool pool(1);
    Conn held = pool.get();

    std::atomic<bool> got{false};
    std::thread waiter([&] {
        Conn acquired = pool.get();
        got = acquired != nullptr;
        pool.release(acquired);
    });

    // the waiter is parked; handing the connection back must wake it
    std::this_thread::sleep_for(kUnit);
    EXPECT_FALSE(got.load());
    pool.release(held);

    waiter.join();
    EXPECT_TRUE(got.load());
    EXPECT_EQ(1u, pool.counts().first);
    EXPECT_EQ(0u, pool.counts().second);
}

TEST(ConnPoolTest, AStrandedSlotIsSalvagedInsteadOfBlockingForever)
{
    // The borrower of one connection died without releasing it. The other is
    // still legitimately held, so its weak entry is alive and it must not be
    // handed out from under its owner.
    TestPool pool(2);
    Conn live = pool.get();
    const int liveId = live->id;
    pool.strandOne();
    // the pool keeps no strong reference on purpose: the abandoned
    // connection dies with its borrower instead of lingering on the DB
    // server until somebody salvages it
    ASSERT_TRUE(pool.stranded().expired());
    ASSERT_EQ(1u, pool.counts().second) << "the vanished borrower is still counted";
    const int createdBefore = pool.created();

    Conn salvaged = pool.get(); // nothing idle: this goes down the salvage path
    ASSERT_TRUE(salvaged != nullptr);
    EXPECT_NE(liveId, salvaged->id) << "the connection still in use was stolen";
    EXPECT_TRUE(bool(*salvaged));
    EXPECT_EQ(createdBefore + 1, pool.created()) << "the lost slot was not recreated";
}

TEST(ConnPoolTest, ADoubleReleaseDoesNotMintASecondCopy)
{
    // release() erases from borrowed_ first, and a miss means "this pool
    // never handed that out" - pushing it anyway would manufacture a second
    // live handle on one connection (the contention test's claim() oracle
    // is what such a bug trips)
    TestPool pool(1);
    Conn first = pool.get();
    pool.release(first);
    pool.release(first); // a double release must be ignored, not believed
    EXPECT_EQ(std::make_pair(size_t(1), size_t(0)), pool.counts());

    Conn again = pool.get();
    EXPECT_EQ(first->id, again->id);
    EXPECT_THROW(pool.get(), ConnectionPoolFull); // no ghost second copy
}

TEST(ConnPoolTest, ADeadStrandedConnectionIsReplacedWithAFreshOne)
{
    TestPool pool(1, /*allAlive=*/true);
    Conn doomed = pool.get();
    doomed->kill();          // the server went away
    const int deadId = doomed->id;
    doomed.reset();          // ...and the borrower vanished too
    const int createdBefore = pool.created();

    Conn replacement = pool.get();
    ASSERT_TRUE(replacement != nullptr);
    EXPECT_NE(deadId, replacement->id);
    EXPECT_TRUE(bool(*replacement)) << "a dead connection was handed out again";
    EXPECT_EQ(createdBefore + 1, pool.created()) << "no new connection was opened";
}

TEST(ConnPoolTest, AConnectionThatDiedWhileIdleIsReplacedAtAcquire)
{
    // docs/issues.md (ConnPool todo): after a DB restart the pool kept
    // handing out the corpses - nothing ever noticed them, so every RPC came
    // back INTERNAL until the process was restarted. get() now probes at
    // hand-off (mysql_ping on the real connection) and replaces a dead one
    // on the spot.
    TestPool pool(1);
    Conn first = pool.get();
    first->kill();       // the DB restarts while this one is checked out
    pool.release(first); // the guard hands it back like any other

    const int createdBefore = pool.created();
    Conn second = pool.get();
    EXPECT_TRUE(bool(*second)) << "a dead connection was handed out";
    EXPECT_NE(first, second);
    EXPECT_EQ(createdBefore + 1, pool.created()) << "the dead slot was recreated exactly once";
    EXPECT_EQ(std::make_pair(size_t(0), size_t(1)), pool.counts());
}

TEST(ConnPoolTest, DeadAtAcquireWithTheDatabaseDownTimesOutInsteadOfHandingItOut)
{
    // dead connection + a DB that is still unreachable: the corpse is
    // dropped, and get() follows the old timeout -> ConnectionPoolFull path
    // instead of handing the broken one out or growing unboundedly
    TestPool pool(1);
    Conn first = pool.get();
    first->kill();
    pool.release(first);
    pool.setCreatesAlive(false); // and the server stays unreachable

    EXPECT_THROW(pool.get(), ConnectionPoolFull);
    EXPECT_THROW(pool.get(), ConnectionPoolFull); // again: no accumulation
    EXPECT_EQ(std::make_pair(size_t(0), size_t(0)), pool.counts());
}

TEST(ConnPoolTest, SalvageDoesNotHoldThePoolMutexWhileCallingTheFactory)
{
    // Opening a connection must not freeze the rest of the pool: counts()
    // and release() must keep working while the factory is stuck in a connect
    // attempt. salvageLocked() used to call the factory under mutex_, so a
    // slow database parked every observer and every other borrower behind it.
    std::atomic<int> calls{0};
    std::atomic<bool> factoryEntered{false};
    std::mutex gateMutex;
    std::condition_variable gate;
    bool release = false;
    Pool pool([&] {
        if (++calls == 1)
        {
            return make_shared<FakeConn>(1, true); // populate()
        }
        factoryEntered = true;
        std::unique_lock<std::mutex> lock(gateMutex);
        gate.wait_for(lock, std::chrono::seconds(2), [&] { return release; });
        return make_shared<FakeConn>(2, true); // salvage refill
    });
    pool.SetAcquireTimeout(milliseconds(30));
    ASSERT_TRUE(pool.populate(1));

    // strand the only connection so the next get() has to salvage
    {
        Conn lost = pool.get();
        lost.reset();
    }

    auto acquire = std::async(std::launch::async, [&] { return pool.get(); });
    const auto waitUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!factoryEntered.load() && std::chrono::steady_clock::now() < waitUntil)
    {
        std::this_thread::sleep_for(kUnit);
    }
    ASSERT_TRUE(factoryEntered.load());

    auto counts = std::async(std::launch::async, [&] { return pool.counts(); });
    const bool countsReturned = counts.wait_for(milliseconds(500)) == std::future_status::ready;
    EXPECT_TRUE(countsReturned) << "the pool mutex was held across the factory call";

    {
        std::lock_guard<std::mutex> lock(gateMutex);
        release = true;
    }
    gate.notify_all();
    Conn acquired = acquire.get();
    counts.get(); // let a blocked counts() finish even when the assertion above fired
    ASSERT_TRUE(acquired != nullptr);
    EXPECT_TRUE(bool(*acquired));
    pool.release(acquired);
}

TEST(ConnPoolTest, AnEmptyPoolRefillsFromTheFactoryOnTheNextAcquire)
{
    // A full outage drains the pool - hand-off drops every corpse. The
    // first acquire that finds the DB reachable again must heal the pool in
    // one shot; without the refill the pool would trickle back one
    // connection per RPC and every other acquire would burn its timeout.
    TestPool pool(2, /*allAlive=*/false); // the DB is down for populate()
    EXPECT_FALSE(pool.populated());

    pool.setCreatesAlive(true); // and the DB is back
    Conn first = pool.get();
    ASSERT_TRUE(first != nullptr);
    EXPECT_TRUE(bool(*first));
    EXPECT_EQ(std::make_pair(size_t(1), size_t(1)), pool.counts())
        << "the pool was not refilled to capacity";
}

TEST(ConnPoolTest, SalvageStillRefusesToStealFromALivingBorrower)
{
    // Only borrowed entries whose borrower vanished (the weak_ptr expired)
    // are salvageable, so an exhausted pool whose connections are all really
    // in use must still report the pool as full rather than double-allocate.
    TestPool pool(2);
    Conn a = pool.get();
    Conn b = pool.get();
    EXPECT_THROW(pool.get(), ConnectionPoolFull);
    EXPECT_EQ(2, pool.created());
}

TEST(TransactionGuardTest, CommitRestoresAutocommitBeforeTheConnectionReturnsToThePool)
{
    FakeTransactionConnection conn;
    {
        BasicTransactionGuard<FakeTransactionConnection> txn(conn);
        EXPECT_FALSE(conn.autocommit);
        txn.commit();
        EXPECT_EQ(1, conn.commits);
        EXPECT_EQ(0, conn.rollbacks);
        EXPECT_TRUE(conn.autocommit) << "pooled connection left with autocommit off";
    }
    // the destructor after a successful commit must neither roll back nor
    // leave the connection in a non-autocommit state
    EXPECT_EQ(0, conn.rollbacks);
    EXPECT_TRUE(conn.autocommit);
    ASSERT_GE(conn.autocommitCalls.size(), 2u);
    EXPECT_FALSE(conn.autocommitCalls.front());
    EXPECT_TRUE(conn.autocommitCalls.back());
}

TEST(TransactionGuardTest, UncommittedScopeRollsBackAndRestoresAutocommit)
{
    FakeTransactionConnection conn;
    {
        BasicTransactionGuard<FakeTransactionConnection> txn(conn);
        EXPECT_FALSE(conn.autocommit);
    }
    EXPECT_EQ(0, conn.commits);
    EXPECT_EQ(1, conn.rollbacks);
    EXPECT_TRUE(conn.autocommit);
}

TEST(TransactionGuardTest, AFailedCommitStillRollsBackAndRestoresAutocommit)
{
    FakeTransactionConnection conn;
    conn.commitSucceeds = false;
    {
        BasicTransactionGuard<FakeTransactionConnection> txn(conn);
        EXPECT_THROW(txn.commit(), std::runtime_error);
    }
    EXPECT_EQ(1, conn.commits);
    EXPECT_EQ(1, conn.rollbacks);
    EXPECT_TRUE(conn.autocommit);
}

TEST(TransactionGuardTest, AFailedSetAutocommitDoesNotStartATransaction)
{
    FakeTransactionConnection conn;
    conn.setAutocommitSucceeds = false;
    EXPECT_THROW((BasicTransactionGuard<FakeTransactionConnection>(conn)), std::runtime_error);
    EXPECT_EQ(0, conn.rollbacks);
    EXPECT_EQ(0, conn.commits);
    EXPECT_TRUE(conn.autocommit);
}

TEST(ConnPoolTest, GuardReleasesTheConnectionAtScopeExit)
{
    TestPool pool(1);
    {
        BasicConnGuard<TestPool> guard(pool);
        EXPECT_TRUE(bool(*guard));
        EXPECT_EQ(0u, pool.counts().first);
        EXPECT_EQ(1u, pool.counts().second);
        // the guard is the sole owner - borrowed_ tracks weakly, so the
        // pool holding a strong reference is exactly what it must NOT do
        EXPECT_EQ(1L, guard.handle().use_count());
    }
    EXPECT_EQ(1u, pool.counts().first);
    EXPECT_EQ(0u, pool.counts().second);
}

TEST(ConnPoolTest, GuardReleasesEvenWhenTheBodyThrows)
{
    // This is the leak ConnGuard exists to prevent: mysqlplus throws
    // mid-method, and a hand-written release() never runs. Without the guard
    // the connection stays in borrowed_ forever and the pool drains for good.
    TestPool pool(2);

    for (int i = 0; i < 25; ++i)
    {
        EXPECT_THROW(
            [&] {
                BasicConnGuard<TestPool> guard(pool);
                throw std::runtime_error("simulated mysql_exception mid-query");
            }(),
            std::runtime_error);
    }

    const auto [idle, borrowed] = pool.counts();
    EXPECT_EQ(2u, idle) << "the pool drained after exceptions";
    EXPECT_EQ(0u, borrowed);

    // ...and it still serves
    EXPECT_NO_THROW([&] { BasicConnGuard<TestPool> guard(pool); }());
}

TEST(ConnPoolTest, ContentionAcrossThreadsNeitherLosesNorDuplicates)
{
    // 8 threads x 200 get/release round trips against a pool of 4, watched for
    // two failure modes: two borrowers holding one connection, and connections
    // that never come back. Run under --config=tsan for the locking.
    constexpr int kThreads = 8;
    constexpr int kRounds = 200;
    TestPool pool(4, /*allAlive=*/true, /*acquireTimeoutMs=*/10000);
    std::atomic<int> overlaps{0};

    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t)
    {
        workers.emplace_back([&] {
            for (int i = 0; i < kRounds; ++i)
            {
                BasicConnGuard<TestPool> guard(pool);
                // claim() fails only if someone else is holding this very
                // connection as a borrower right now
                if (!guard.handle()->claim())
                {
                    ++overlaps;
                }
                guard.handle()->unclaim();
            }
        });
    }
    for (auto &worker : workers)
    {
        worker.join();
    }

    EXPECT_EQ(0, overlaps.load()) << "one connection was handed to two borrowers";
    const auto [idle, borrowed] = pool.counts();
    EXPECT_EQ(0u, borrowed) << "connections were never returned";
    EXPECT_EQ(4u, idle);
    EXPECT_EQ(4, pool.created()) << "the pool grew connections it did not need";
}

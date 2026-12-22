// Tests for utils::BlockingQueue (apps/utils/blocking_queue.hpp), the queue
// every login stream is built on. pop_for() is what lets a handler notice a
// vanished client instead of blocking forever, so its timing behaviour is
// pinned here.

#include <atomic>
#include <chrono>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "apps/utils/blocking_queue.hpp"

using std::make_shared;
using std::shared_ptr;
using std::vector;
using utils::BlockingQueue;

namespace
{
using milliseconds = std::chrono::milliseconds;
}

TEST(BlockingQueueTest, PushThenPopReturnsItemsInOrder)
{
    BlockingQueue<int> q;
    q.push(1);
    q.push(2);
    q.push(3);

    for (int expected : {1, 2, 3})
    {
        int got = 0;
        q.pop(got);
        EXPECT_EQ(expected, got);
    }
}

TEST(BlockingQueueTest, PushAcceptsRvalues)
{
    BlockingQueue<shared_ptr<int>> q;
    q.push(make_shared<int>(42));
    shared_ptr<int> got;
    q.pop(got);
    ASSERT_TRUE(got != nullptr);
    EXPECT_EQ(42, *got);
}

TEST(BlockingQueueTest, PopBlocksUntilSomethingIsPushed)
{
    BlockingQueue<int> q;
    int got = 0;
    std::thread consumer([&] { q.pop(got); });

    std::this_thread::sleep_for(milliseconds(50));
    EXPECT_TRUE(consumer.joinable()); // still parked on the empty queue
    q.push(7);
    consumer.join();
    EXPECT_EQ(7, got);
}

TEST(BlockingQueueTest, PopForTimesOutOnAnEmptyQueue)
{
    BlockingQueue<int> q;
    int got = 1234;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(q.pop_for(got, milliseconds(120)));
    const auto elapsed = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start);

    EXPECT_GE(elapsed, milliseconds(100));  // it really waited
    EXPECT_LE(elapsed, milliseconds(1500)); // and it really came back
    EXPECT_EQ(1234, got);                   // left the value alone on timeout
}

TEST(BlockingQueueTest, PopForReturnsImmediatelyWhenAnItemIsWaiting)
{
    BlockingQueue<int> q;
    q.push(5);
    int got = 0;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(q.pop_for(got, milliseconds(1000)));
    EXPECT_LT(std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start),
              milliseconds(900));
    EXPECT_EQ(5, got);
}

TEST(BlockingQueueTest, PopForWakesWhenAnItemArrivesLate)
{
    BlockingQueue<int> q;
    std::thread producer([&] {
        std::this_thread::sleep_for(milliseconds(60));
        q.push(11);
    });

    int got = 0;
    EXPECT_TRUE(q.pop_for(got, milliseconds(3000))); // wakes on the push, not the timeout
    EXPECT_EQ(11, got);
    producer.join();
}

TEST(BlockingQueueTest, TimedOutPopsDoNotLoseItems)
{
    // the handler loop calls pop_for repeatedly with a 500 ms timeout while
    // watching for cancellation; an item pushed must survive any number of
    // timeouts before it is picked up
    BlockingQueue<int> q;
    for (int i = 0; i < 3; ++i)
    {
        int ignored = 0;
        EXPECT_FALSE(q.pop_for(ignored, milliseconds(5)));
    }
    q.push(99);
    int got = 0;
    ASSERT_TRUE(q.pop_for(got, milliseconds(100)));
    EXPECT_EQ(99, got);

    int ignored = 0;
    EXPECT_FALSE(q.pop_for(ignored, milliseconds(5)));
}

TEST(BlockingQueueTest, MultiProducerSingleConsumerLosesNothing)
{
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 1000;

    BlockingQueue<shared_ptr<int>> q;
    std::atomic<int> consumed{0};
    vector<shared_ptr<int>> seen;
    std::set<int> unique;

    vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
    {
        producers.emplace_back([&q, p] {
            for (int i = 0; i < kPerProducer; ++i)
            {
                q.push(make_shared<int>(p * kPerProducer + i));
            }
        });
    }

    std::thread consumer([&] {
        shared_ptr<int> item;
        while (consumed.load() < kProducers * kPerProducer)
        {
            if (q.pop_for(item, milliseconds(50)))
            {
                ++consumed;
                seen.push_back(item);
            }
        }
    });

    for (auto &t : producers)
    {
        t.join();
    }
    consumer.join();

    EXPECT_EQ(kProducers * kPerProducer, consumed.load());
    ASSERT_EQ(size_t(kProducers * kPerProducer), seen.size());
    for (const auto &item : seen)
    {
        ASSERT_TRUE(item != nullptr);
        unique.insert(*item);
    }
    // every value exactly once: no duplicate delivery, no lost item
    EXPECT_EQ(size_t(kProducers * kPerProducer), unique.size());
}

TEST(BlockingQueueTest, ConsumerThreadDoesNotSpinWhileWaiting)
{
    // pop_for must park on the condition variable; if it degraded into a
    // busy wait the handler threads would burn a core per connected user
    BlockingQueue<int> q;
    std::atomic<bool> stop{false};
    std::atomic<int> rounds{0};
    std::thread consumer([&] {
        int ignored = 0;
        while (!stop.load())
        {
            q.pop_for(ignored, milliseconds(50));
            ++rounds;
        }
    });

    std::this_thread::sleep_for(milliseconds(300));
    stop.store(true);
    q.push(0); // wake it for its last round
    consumer.join();

    // ~6 rounds in 300 ms for a 50 ms timeout; a spin loop would be orders of
    // magnitude higher
    EXPECT_LE(rounds.load(), 30);
    EXPECT_GE(rounds.load(), 3);
}

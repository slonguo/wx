#ifndef BLOCKING_QUEUE_HPP
#define BLOCKING_QUEUE_HPP

#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>

namespace utils
{

// a thread-safe blocking queue, optionally bounded.
// reference:
// https://gist.github.com/PolarNick239/f727c0cd923398dc397a05f515452123
// https://stackoverflow.com/questions/19143228/creating-a-standard-map-that-is-thread-safe
// https://stackoverflow.com/questions/30586932/unable-to-add-elements-to-thread-safe-locking-queue-of-shared-pointers
//
// Bounded use (docs/issues.md, BlockingQueue todo): a client that stops
// reading parks its handler in a blocked Write, and every AddMsg /
// Broadcast since then piles onto the queue - unbounded growth that the
// client controls. push() therefore enforces max_size by discarding the
// *newest* item (dropping the oldest would evict session-control
// messages, and a lost MT_KickedOut means a session that never ends).
// Messages that must land use push_forced() - there are only a handful
// per session (LoginSucceed/KickedOut/Logout), so they cannot be used
// to flood the queue. shutdown() closes the queue: waiters wake, the
// backlog is released, and later pushes are dropped outright.

using std::scoped_lock;
using std::unique_lock;
using std::mutex;
using std::condition_variable;
using std::chrono::milliseconds;

template <typename T, typename Container = std::queue<T>>
class BlockingQueue
{
public:
    using container_type = Container;
    using value_type = typename Container::value_type;
    using reference = typename Container::reference;
    using const_reference = typename Container::const_reference;
    using mutex_type = mutex;
    using cv_type = condition_variable;

public:
    // max_size == 0 means unbounded (the historical behaviour)
    explicit BlockingQueue(size_t max_size = 0) : max_size_(max_size) {}
    BlockingQueue(const BlockingQueue &) = delete;
    BlockingQueue &operator=(const BlockingQueue &) = delete;

    // blocks until an item arrives. Returns without touching `val` when
    // the queue was shut down empty (the shutdown flag makes the wait
    // predicate true, so this never parks a dead session forever).
    void pop(reference val)
    {
        unique_lock<mutex_type> lock(mutex_);
        cond_.wait(lock, [this] { return !queue_.empty() || shutdown_; });
        if (queue_.empty())
        {
            return; // shutdown
        }
        val = std::move(queue_.front());
        queue_.pop();
    }

    // timed variant of pop(): returns false if no item arrived within
    // the timeout - or the queue is shut down and empty, immediately.
    // lets a consumer wait on the queue while still
    // periodically regaining control (e.g. to poll for cancellation)
    bool pop_for(reference val, milliseconds timeout)
    {
        unique_lock<mutex_type> lock(mutex_);
        if (!cond_.wait_for(lock, timeout, [this] { return !queue_.empty() || shutdown_; }))
        {
            return false;
        }
        if (queue_.empty())
        {
            return false; // shutdown with an empty backlog
        }
        val = std::move(queue_.front());
        queue_.pop();
        return true;
    }

    // enqueue, honouring the capacity: returns false (item discarded,
    // dropped() incremented) when full, or when already shut down.
    bool push(const value_type &val)
    {
        return push_impl(val);
    }

    bool push(value_type &&val)
    {
        return push_impl(std::move(val));
    }

    // bypass the capacity - for the few session-control messages that
    // must never be lost to a data flood (a missed kick is a session
    // that never ends). Still refused after shutdown.
    void push_forced(value_type &&val)
    {
        push_impl(std::move(val), true);
    }

    void push_forced(const value_type &val)
    {
        push_impl(val, true);
    }

    // close the queue: wake every waiter, release the backlog, refuse
    // later pushes. Call it when the consumer is never coming back.
    void shutdown()
    {
        {
            scoped_lock<mutex_type> lock(mutex_);
            if (shutdown_)
            {
                return;
            }
            shutdown_ = true;
            while (!queue_.empty())
            {
                queue_.pop(); // release whatever the consumer will never read
            }
        }
        cond_.notify_all();
    }

    bool is_shutdown() const
    {
        scoped_lock<mutex_type> lock(mutex_);
        return shutdown_;
    }

    size_t size() const
    {
        scoped_lock<mutex_type> lock(mutex_);
        return queue_.size();
    }

    // items refused by a full queue (not pushes arriving after shutdown)
    size_t dropped() const
    {
        scoped_lock<mutex_type> lock(mutex_);
        return dropped_;
    }

private:
    template <typename U>
    bool push_impl(U &&val, bool forced = false)
    {
        {
            scoped_lock<mutex_type> lock(mutex_);
            if (shutdown_)
            {
                return false; // the consumer is gone; nothing to buffer
            }
            if (!forced && max_size_ != 0 && queue_.size() >= max_size_)
            {
                ++dropped_; // newest-out: the queued control messages stay
                return false;
            }
            queue_.push(std::forward<U>(val));
        }
        cond_.notify_one();
        return true;
    }

    Container queue_;
    size_t max_size_ = 0;
    size_t dropped_ = 0;
    bool shutdown_ = false;
    mutable mutex_type mutex_;
    cv_type cond_;
};

} // namespace utils

#endif //BLOCKING_QUEUE_HPP

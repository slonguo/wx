#ifndef LOGIN_STREAM_HPP
#define LOGIN_STREAM_HPP

#include <string>
#include <queue>
#include <chrono>

#include "defs.hpp"
#include "apps/utils/blocking_queue.hpp"

namespace login
{
using std::shared_ptr;
using std::string;
using utils::BlockingQueue;

class StreamItem
{
public:
    // sessionId is the user_login_tab row id of the login this stream
    // belongs to, so every logout stamp can be scoped to its own session
    StreamItem(const string name, uint64_t sessionId)
        : userName(name), sessionId_(sessionId), bq_(kMaxQueueSize) {}
    ~StreamItem() {}

    StreamItem(const StreamItem &) = delete;
    StreamItem &operator=(StreamItem &) = delete;

    uint64_t SessionId() const { return sessionId_; }

    // timed pop: returns false when no message arrived within the timeout,
    // letting the handler poll for client cancellation instead of blocking
    // forever on a vanished client
    bool GetMsgItem(shared_ptr<MsgItem> &out, std::chrono::milliseconds timeout)
    {
        return bq_.pop_for(out, timeout);
    }

    // Data messages (broadcasts, user-info pushes) obey the cap: a client
    // that stops reading parks the handler in Write, and without a bound
    // every AddMsg since then piles up here unboundedly (docs/issues.md).
    // The newest item is discarded when full - oldest-out would evict the
    // queued control messages. Returns false when discarded (check
    // Dropped() if you want to log it with any throttle).
    bool AddMsgItem(shared_ptr<MsgItem> item)
    {
        return bq_.push(std::move(item));
    }

    // Session-control messages (LoginSucceed / KickedOut / Logout) must
    // not lose to a data flood: a discarded MT_KickedOut means a session
    // that never ends. They are few per session, so bypassing the cap
    // cannot be used to grow the queue.
    void AddControlMsgItem(shared_ptr<MsgItem> item)
    {
        bq_.push_forced(std::move(item));
    }

    // the consumer (handler) is gone for good: wake anyone still waiting,
    // release the backlog nobody will read, refuse late pushes
    void Shutdown() { bq_.shutdown(); }

    // data messages discarded by the cap (admin `inspect` / tests)
    size_t Dropped() const { return bq_.dropped(); }

    // messages currently queued (tests / diagnostics)
    size_t Size() const { return bq_.size(); }

    // generous but finite: 1024 messages per stream bounds the memory one
    // non-reading client can pin. Payload sizes are not bounded here -
    // producers are admin-side until issue 7 puts a gate on them.
    static constexpr size_t kMaxQueueSize = 1024;

private:
    string userName;
    uint64_t sessionId_;

    // TODO(slonguo): We use an in-memory queue here for simplification.
    // we can use Redis BRPOPLPUSH command https://redis.io/commands/brpoplpush for decoupling, persistence and robustness etc.
    // Persistence and stability matters. Sophisticated queues are needed in production.
    BlockingQueue<shared_ptr<MsgItem>> bq_;
};
} // namespace login

#endif
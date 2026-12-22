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
    StreamItem(const string name, uint64_t sessionId) : userName(name), sessionId_(sessionId) {}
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

public:
    void AddMsgItem(shared_ptr<MsgItem> item)
    {
        bq_.push(item);
    }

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
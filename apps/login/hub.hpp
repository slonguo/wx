#ifndef LOGIN_HUB_HPP
#define LOGIN_HUB_HPP

#include <iostream>
#include <string>
#include <queue>
#include <thread>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include "defs.hpp"
#include "stream.hpp"

namespace login
{
using std::shared_lock;
using std::shared_mutex;
using std::shared_ptr;
using std::unique_lock;
using std::string;
using std::unordered_map;

struct HubStats
{
    size_t streamCount;
    // data messages discarded by the per-stream queue caps (see
    // StreamItem::AddMsgItem) - non-zero means some client is not
    // reading fast enough and the bound absorbed a flood
    size_t droppedMsgs;
};

// Hub is a singleton
class Hub
{
public:
    static Hub &Instance()
    {
        static Hub instance;
        return instance;
    }

    Hub(const Hub &) = delete;
    Hub &operator=(Hub &) = delete;

public:
    HubStats GetHubStats();

    void AddMsg(string, shared_ptr<MsgItem>);
    void Broadcast(shared_ptr<MsgItem>);
    shared_ptr<StreamItem> GetUser(string);
    // callers that pair this with GetUser must serialise the pair per user
    // name themselves - see the stripe lock in service.cc (issue 4); the
    // hub only guarantees each operation is individually consistent
    void AddUser(string, shared_ptr<StreamItem>);
    void DelUser(string);
    // erase only if the mapped stream is still `stream`; an old handler
    // draining after a kick must not evict the newer session's entry
    void DelUserIf(string, shared_ptr<StreamItem>);

    // public so tests can run against a Hub of their own instead of the
    // process-wide Instance() (servers built by different tests would
    // otherwise share mapper_); production code still uses Instance()
    Hub() {}

private:
    unordered_map<string, shared_ptr<StreamItem>> mapper_;
    shared_mutex mutex_;
};
} // namespace login

#endif
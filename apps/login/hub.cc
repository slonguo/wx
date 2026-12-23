#include "hub.hpp"

#include "apps/3rd/loguru.hpp"

namespace login
{
namespace
{
// Queue-full warnings are throttled per stream: first drop, then every
// 1000th, so a flood cannot spam the log. The streams themselves stay
// log-free (a data structure does not print; the producer does).
void warnDropped(const string &who, size_t dropped)
{
    if (dropped == 1 || dropped % 1000 == 0)
    {
        LOG_F(WARNING, "stream queue full for %s, dropped %zu data message(s) "
                       "(cap %zu): the client is not reading fast enough",
              who.c_str(), dropped, StreamItem::kMaxQueueSize);
    }
}
} // namespace

HubStats Hub::GetHubStats()
{
    shared_lock<shared_mutex> lock(mutex_);
    size_t dropped = 0;
    for (const auto &e : mapper_)
    {
        if (e.second != nullptr)
        {
            dropped += e.second->Dropped();
        }
    }
    return HubStats{mapper_.size(), dropped};
}

void Hub::AddMsg(string userName, shared_ptr<MsgItem> item)
{
    // mapper_ is only read here; the stream's own queue is thread-safe,
    // so a shared lock is enough
    shared_lock<shared_mutex> lock(mutex_);
    auto stream = mapper_.find(userName);
    if (stream != mapper_.end() && stream->second != nullptr)
    {
        if (!stream->second->AddMsgItem(item))
        {
            warnDropped(userName, stream->second->Dropped());
        }
    }
}

// broadcast global notifications
void Hub::Broadcast(shared_ptr<MsgItem> item)
{
    // mapper_ is only read here; the streams' own queues are thread-safe,
    // so a shared lock is enough
    shared_lock<shared_mutex> lock(mutex_);

    for (auto &e : mapper_)
    {
        if (e.second != nullptr)
        {
            if (!e.second->AddMsgItem(item))
            {
                warnDropped(e.first, e.second->Dropped());
            }
        }
    }
}

shared_ptr<StreamItem> Hub::GetUser(string userName)
{
    shared_lock<shared_mutex> lock(mutex_);

    auto iter = mapper_.find(userName);
    if (iter != mapper_.end())
    {
        return iter->second;
    }
    return nullptr;
}

void Hub::AddUser(string userName, shared_ptr<StreamItem> item)
{
    unique_lock<shared_mutex> lock(mutex_);
    mapper_[userName] = item;
}

void Hub::DelUser(string userName)
{
    unique_lock<shared_mutex> lock(mutex_);
    mapper_.erase(userName);
}

void Hub::DelUserIf(string userName, shared_ptr<StreamItem> stream)
{
    unique_lock<shared_mutex> lock(mutex_);
    auto iter = mapper_.find(userName);
    // compare stream identity: if a newer login already replaced the entry,
    // leave it alone for its own handler to clean up
    if (iter != mapper_.end() && iter->second == stream)
    {
        mapper_.erase(iter);
    }
}
} // namespace login
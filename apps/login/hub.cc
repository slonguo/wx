#include "hub.hpp"

namespace login
{
HubStats Hub::GetHubStats()
{
    shared_lock<shared_mutex> lock(mutex_);
    return HubStats{mapper_.size()};
}

void Hub::AddMsg(string userName, shared_ptr<MsgItem> item)
{
    // mapper_ is only read here; the stream's own queue is thread-safe,
    // so a shared lock is enough
    shared_lock<shared_mutex> lock(mutex_);
    auto stream = mapper_.find(userName);
    if (stream != mapper_.end() && stream->second != nullptr)
    {
        stream->second->AddMsgItem(item);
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
            e.second->AddMsgItem(item);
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
// Tests for apps/login/hub.{hpp,cc} and apps/login/stream.hpp: the registry
// of live login streams, the message routing that feeds them, and the
// identity-checked removal that keeps an old handler from evicting a newer
// session (docs/issues.md issue 3).

#include <chrono>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "apps/login/hub.hpp"
#include "apps/login/stream.hpp"

using std::make_shared;
using std::shared_ptr;
using std::string;
using std::vector;
using namespace login;

namespace
{
using milliseconds = std::chrono::milliseconds;

shared_ptr<MsgItem> msg(MsgType type, const string &content)
{
    return make_shared<MsgItem>(type, content);
}

// drain everything currently queued; returns false on the first timeout so
// the test cannot hang on a queue that never gets the item it waits for
vector<shared_ptr<MsgItem>> drain(StreamItem &stream, size_t expected,
                                 milliseconds timeout = milliseconds(3000))
{
    vector<shared_ptr<MsgItem>> out;
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (out.size() < expected)
    {
        shared_ptr<MsgItem> item;
        const auto left = std::max(milliseconds(1),
                                   std::chrono::duration_cast<milliseconds>(until - std::chrono::steady_clock::now()));
        if (!stream.GetMsgItem(item, left))
        {
            break;
        }
        out.push_back(item);
    }
    return out;
}

} // namespace

TEST(HubTest, AddUserThenGetUserReturnsTheSameStream)
{
    Hub hub;
    auto stream = make_shared<StreamItem>("alex", 7);
    EXPECT_TRUE(hub.GetUser("alex") == nullptr);

    hub.AddUser("alex", stream);
    EXPECT_EQ(stream, hub.GetUser("alex"));
    EXPECT_EQ(7u, hub.GetUser("alex")->SessionId());
    EXPECT_EQ(1u, hub.GetHubStats().streamCount);
}

TEST(HubTest, GetUserForUnknownUserIsNull)
{
    Hub hub;
    hub.AddUser("alex", make_shared<StreamItem>("alex", 1));
    EXPECT_TRUE(hub.GetUser("nobody") == nullptr);
}

TEST(HubTest, AddUserReplacesTheExistingEntry)
{
    Hub hub;
    auto first = make_shared<StreamItem>("alex", 1);
    auto second = make_shared<StreamItem>("alex", 2);

    hub.AddUser("alex", first);
    hub.AddUser("alex", second);

    EXPECT_EQ(1u, hub.GetHubStats().streamCount);
    EXPECT_EQ(second, hub.GetUser("alex"));
}

TEST(HubTest, DelUserRemovesTheEntry)
{
    Hub hub;
    hub.AddUser("alex", make_shared<StreamItem>("alex", 1));
    hub.DelUser("alex");
    EXPECT_TRUE(hub.GetUser("alex") == nullptr);
    EXPECT_EQ(0u, hub.GetHubStats().streamCount);

    hub.DelUser("alex"); // idempotent
}

TEST(HubTest, DelUserIfRemovesOnlyItsOwnStream)
{
    Hub hub;
    auto stream = make_shared<StreamItem>("alex", 1);
    auto other = make_shared<StreamItem>("alex", 2);
    hub.AddUser("alex", stream);

    // a stale handler (its stream has already been replaced, or it never
    // owned the entry) must not be able to evict someone else's session
    hub.DelUserIf("alex", other);
    EXPECT_EQ(stream, hub.GetUser("alex"));

    hub.DelUserIf("alex", stream);
    EXPECT_TRUE(hub.GetUser("alex") == nullptr);
}

TEST(HubTest, DelUserIfAfterAKickLeavesTheNewSessionAlone)
{
    // the exact sequence from the kick-old path: the new login replaces the
    // hub entry, then the kicked handler drains and cleans up
    Hub hub;
    auto oldStream = make_shared<StreamItem>("alex", 1);
    auto newStream = make_shared<StreamItem>("alex", 2);

    hub.AddUser("alex", oldStream);
    hub.AddUser("alex", newStream);
    hub.DelUserIf("alex", oldStream);

    EXPECT_EQ(newStream, hub.GetUser("alex"));
    EXPECT_EQ(1u, hub.GetHubStats().streamCount);

    hub.DelUserIf("alex", newStream);
    EXPECT_TRUE(hub.GetUser("alex") == nullptr);
}

TEST(HubTest, DelUserIfOnUnknownUserIsHarmless)
{
    Hub hub;
    hub.DelUserIf("nobody", make_shared<StreamItem>("nobody", 1));
    EXPECT_EQ(0u, hub.GetHubStats().streamCount);
}

TEST(HubTest, AddMsgReachesTheStream)
{
    Hub hub;
    auto stream = make_shared<StreamItem>("alex", 1);
    hub.AddUser("alex", stream);

    hub.AddMsg("alex", msg(MT_UserInfo, R"({"avatar":"a.png"})"));

    shared_ptr<MsgItem> item;
    ASSERT_TRUE(stream->GetMsgItem(item, milliseconds(1000)));
    ASSERT_TRUE(item != nullptr);
    EXPECT_EQ(MT_UserInfo, item->type);
    EXPECT_EQ(R"({"avatar":"a.png"})", item->content);
}

TEST(HubTest, AddMsgToUnknownOrEmptyUserIsIgnored)
{
    Hub hub;
    hub.AddMsg("nobody", msg(MT_Broadcast, "hello")); // no stream at all
    hub.AddUser("ghost", nullptr);                     // registered but empty
    hub.AddMsg("ghost", msg(MT_Broadcast, "hello"));
    EXPECT_EQ(1u, hub.GetHubStats().streamCount);
}

TEST(HubTest, BroadcastReachesEveryStream)
{
    Hub hub;
    auto a = make_shared<StreamItem>("alex", 1);
    auto b = make_shared<StreamItem>("bob", 2);
    hub.AddUser("alex", a);
    hub.AddUser("bob", b);
    hub.AddUser("ghost", nullptr); // must be skipped, not dereferenced

    hub.Broadcast(msg(MT_Broadcast, "maintenance in 5 minutes"));

    for (auto &stream : {a, b})
    {
        auto items = drain(*stream, 1);
        ASSERT_EQ(1u, items.size());
        EXPECT_EQ(MT_Broadcast, items[0]->type);
        EXPECT_EQ("maintenance in 5 minutes", items[0]->content);
    }
}

TEST(HubTest, StreamsAreIndependent)
{
    Hub hub;
    auto a = make_shared<StreamItem>("alex", 1);
    auto b = make_shared<StreamItem>("bob", 2);
    hub.AddUser("alex", a);
    hub.AddUser("bob", b);

    hub.AddMsg("alex", msg(MT_LoginSucceed, "for alex"));

    auto forA = drain(*a, 1);
    ASSERT_EQ(1u, forA.size());
    EXPECT_EQ("for alex", forA[0]->content);
    EXPECT_TRUE(drain(*b, 1, milliseconds(200)).empty()); // bob got nothing
}

TEST(StreamItemTest, TimedPopTimesOutOnAnEmptyStream)
{
    StreamItem stream("alex", 42);
    shared_ptr<MsgItem> item;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(stream.GetMsgItem(item, milliseconds(100)));
    EXPECT_GE(std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start),
              milliseconds(80));
    EXPECT_TRUE(item == nullptr);
    EXPECT_EQ(42u, stream.SessionId());
}

TEST(StreamItemTest, MessagesKeepTheirOrder)
{
    StreamItem stream("alex", 1);
    stream.AddMsgItem(msg(MT_LoginSucceed, "first"));
    stream.AddMsgItem(msg(MT_UserInfo, "second"));
    stream.AddMsgItem(msg(MT_Logout, "third"));

    const auto items = drain(stream, 3);
    ASSERT_EQ(3u, items.size());
    EXPECT_EQ(MT_LoginSucceed, items[0]->type);
    EXPECT_EQ(MT_UserInfo, items[1]->type);
    EXPECT_EQ(MT_Logout, items[2]->type);
}

TEST(StreamItemTest, ManyProducersAreAllDelivered)
{
    // the admin broadcast / kick paths push from other handler threads while
    // the stream's own handler drains it
    StreamItem stream("alex", 1);
    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;

    vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t)
    {
        producers.emplace_back([&stream, t] {
            for (int i = 0; i < kPerThread; ++i)
            {
                stream.AddMsgItem(msg(MT_Broadcast, std::to_string(t) + ":" + std::to_string(i)));
            }
        });
    }

    const auto items = drain(stream, kThreads * kPerThread);
    for (auto &t : producers)
    {
        t.join();
    }

    ASSERT_EQ(size_t(kThreads * kPerThread), items.size());
    std::set<string> unique;
    for (const auto &item : items)
    {
        unique.insert(item->content);
    }
    EXPECT_EQ(size_t(kThreads * kPerThread), unique.size());
}

TEST(HubTest, QueueIsBoundedAndControlMessagesBypassTheCap)
{
    // docs/issues.md (BlockingQueue todo): a client that stops reading must
    // not grow its queue forever. Data messages fill it to the cap and the
    // newest is discarded; a session-control message still lands when full,
    // because a lost MT_KickedOut is a session that never ends.
    Hub hub;
    auto stream = make_shared<StreamItem>("slowpoke", 1);
    hub.AddUser("slowpoke", stream);

    const size_t pushed = StreamItem::kMaxQueueSize + 500;
    for (size_t i = 0; i < pushed; ++i)
    {
        hub.AddMsg("slowpoke", msg(MT_Broadcast, "flood " + std::to_string(i)));
    }
    EXPECT_EQ(StreamItem::kMaxQueueSize, stream->Size()) << "the queue grew past its cap";
    EXPECT_EQ(500u, stream->Dropped());
    EXPECT_EQ(500u, hub.GetHubStats().droppedMsgs);

    // the queue is full, and yet...
    stream->AddControlMsgItem(msg(MT_KickedOut, "kicked through the cap"));

    // ...nothing was evicted to make room: the backlog drains oldest-first,
    // intact from the very first item, and the kick waits at the end of it
    const auto items = drain(*stream, StreamItem::kMaxQueueSize);
    ASSERT_EQ(StreamItem::kMaxQueueSize, items.size());
    EXPECT_EQ("flood 0", items.front()->content);
    EXPECT_EQ("flood " + std::to_string(StreamItem::kMaxQueueSize - 1), items.back()->content);

    shared_ptr<MsgItem> tail;
    ASSERT_TRUE(stream->GetMsgItem(tail, milliseconds(100)));
    EXPECT_EQ(MT_KickedOut, tail->type);
    EXPECT_EQ("kicked through the cap", tail->content);
}

TEST(HubTest, ShutdownReleasesBacklogAndRefusesLatePushes)
{
    // the handler's endSession closes its queue: the backlog it will never
    // read is freed, and pushes racing the session's death are dropped
    StreamItem stream("gone", 1);
    stream.AddMsgItem(msg(MT_Broadcast, "too late"));
    stream.AddMsgItem(msg(MT_Broadcast, "too late"));
    EXPECT_EQ(2u, stream.Size());

    stream.Shutdown();

    EXPECT_EQ(0u, stream.Size());
    EXPECT_FALSE(stream.AddMsgItem(msg(MT_Broadcast, "after")));
    EXPECT_EQ(0u, stream.Dropped()) << "closed is not full: refused-after-shutdown is not a drop";
    stream.AddControlMsgItem(msg(MT_KickedOut, "after")); // nowhere to go, no crash

    shared_ptr<MsgItem> got;
    EXPECT_FALSE(stream.GetMsgItem(got, milliseconds(20)));
}

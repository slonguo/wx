// Tests for apps/login/config.{hpp,cc}: parsing the server config, the
// kick-mode accessors that doLogin branches on, and the json serializers the
// admin `config show` output is built from. Replaces the old main() form,
// which needed a config file passed by hand and always exited 0.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "apps/3rd/json.hpp"
#include "apps/login/config.hpp"
#include "apps/utils/conn_options_jsonify.hpp"

using nlohmann::json;
using std::string;
using namespace login;

namespace
{

// a config file in the sandbox temp dir; TEST_TMPDIR is what bazel sets for
// the test's scratch space
class ScopedConfigFile
{
public:
    explicit ScopedConfigFile(const string &contents, const string &tag = "cfg")
    {
        path_ = std::filesystem::temp_directory_path() / ("wx_login_config_test_" + tag + ".json");
        std::ofstream out(path_);
        out << contents;
    }
    ~ScopedConfigFile() { std::filesystem::remove(path_); }

    string path() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

string validConfig(int kickMode = KM_KickOld)
{
    json j = {
        {"server", {{"endpoint", "127.0.0.1:12345"}}},
        {"admin", {{"kick_mode", kickMode}}},
        {"db", {{"conn", {{"server", "127.0.0.1"}, {"port", 3306}, {"username", "root"}, {"password", "passwd"}, {"dbname", "login_db"}}},
                {"pool_size", 10}}},
        {"log", {{"file_name", "login.log"}, {"file_mode", 0}, {"level", 0}, {"verbosity", 1}}},
    };
    return j.dump(4);
}

// the config singleton is shared by every test in this binary, so each one
// starts from a known file
class ConfigTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        file_ = std::make_unique<ScopedConfigFile>(validConfig(KM_KickOld), "base");
        ASSERT_TRUE(Config::Instance().Init(file_->path())) << file_->path();
    }

    std::unique_ptr<ScopedConfigFile> file_;
};

} // namespace

TEST(ConfigInitTest, RejectsEmptyPath)
{
    EXPECT_FALSE(Config::Instance().Init(""));
}

TEST(ConfigInitTest, RejectsMissingFile)
{
    EXPECT_FALSE(Config::Instance().Init("/nonexistent/path/definitely/not/here.json"));
}

TEST(ConfigInitTest, RejectsMalformedJson)
{
    ScopedConfigFile file("{ this is not json", "malformed");
    EXPECT_FALSE(Config::Instance().Init(file.path()));
}

TEST(ConfigInitTest, RejectsMissingSections)
{
    // from_json uses j.at() for the top-level sections, so a partial file is
    // reported as unparsable rather than half-loaded
    ScopedConfigFile noLog(R"({"server":{"endpoint":"x:1"},"admin":{"kick_mode":1},"db":{"conn":{},"pool_size":1}})", "nolog");
    EXPECT_FALSE(Config::Instance().Init(noLog.path()));

    ScopedConfigFile noServer(R"({"admin":{"kick_mode":1},"db":{"conn":{},"pool_size":1},"log":{"file_name":"l","file_mode":0,"level":0,"verbosity":1}})", "noserver");
    EXPECT_FALSE(Config::Instance().Init(noServer.path()));

    ScopedConfigFile noPool(R"({"server":{"endpoint":"x:1"},"admin":{"kick_mode":1},"db":{"conn":{}},"log":{"file_name":"l","file_mode":0,"level":0,"verbosity":1}})", "nopool");
    EXPECT_FALSE(Config::Instance().Init(noPool.path()));
}

TEST(ConfigInitTest, OptionalConnKeysMayBeAbsent)
{
    // connect_options catches missing keys (they have library defaults), so a
    // file with only the essentials must still load
    ScopedConfigFile file(R"({"server":{"endpoint":"127.0.0.1:5000"},"admin":{"kick_mode":2},"db":{"conn":{"server":"dbhost","username":"u","password":"p","dbname":"d"},"pool_size":3},"log":{"file_name":"l","file_mode":1,"level":-2,"verbosity":3}})", "minimal");
    ASSERT_TRUE(Config::Instance().Init(file.path()));

    EXPECT_EQ("127.0.0.1:5000", Config::Instance().GetSvrConfig().endpoint);
    EXPECT_EQ(3u, Config::Instance().GetDBConfig().pool_size);
    EXPECT_EQ("dbhost", Config::Instance().GetDBConfig().conn.server);
    EXPECT_EQ(KM_KickNew, Config::Instance().GetKickMode());
}

TEST_F(ConfigTest, ParsesEverySection)
{
    const auto svr = Config::Instance().GetSvrConfig();
    EXPECT_EQ("127.0.0.1:12345", svr.endpoint);

    const auto db = Config::Instance().GetDBConfig();
    EXPECT_EQ(10u, db.pool_size);
    EXPECT_EQ("127.0.0.1", db.conn.server);
    EXPECT_EQ(3306u, db.conn.port);
    EXPECT_EQ("root", db.conn.username);
    EXPECT_EQ("login_db", db.conn.dbname);

    const auto log = Config::Instance().GetLogConfig();
    EXPECT_EQ("login.log", log.file_name);
    EXPECT_EQ(0, log.file_mode);
    EXPECT_EQ(0, log.level);
    EXPECT_EQ(1, log.verbosity);

    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());
}

TEST_F(ConfigTest, SetKickModeAcceptsValidModesOnly)
{
    EXPECT_TRUE(Config::Instance().SetKickMode(KM_KickNew));
    EXPECT_EQ(KM_KickNew, Config::Instance().GetKickMode());

    EXPECT_TRUE(Config::Instance().SetKickMode(KM_KickOld));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());

    // KM_Init and KM_CNT are the exclusive bounds, and anything outside them
    // must leave the live value untouched (doLogin branches on this)
    EXPECT_FALSE(Config::Instance().SetKickMode(KM_Init));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());

    EXPECT_FALSE(Config::Instance().SetKickMode(KM_CNT));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());

    EXPECT_FALSE(Config::Instance().SetKickMode(4242));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());
    EXPECT_FALSE(Config::Instance().SetKickMode(-1));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());
}

TEST_F(ConfigTest, KickModeAccessorsReturnValuesNotReferences)
{
    // returning a reference out of the guarded object let callers read lc_
    // while SetKickMode was writing it; the API must hand out copies
    static_assert(std::is_same_v<decltype(Config::Instance().GetKickMode()), KickMode>,
                  "GetKickMode must return by value");
    KickMode snapshot = Config::Instance().GetKickMode();
    Config::Instance().SetKickMode(KM_KickNew);
    EXPECT_EQ(KM_KickOld, snapshot); // the snapshot is not an alias for lc_
}

TEST_F(ConfigTest, EveryAccessorReturnsValuesNotReferences)
{
    // The rest of the accessors handed out references into lc_ with no lock
    // at all, so `admin config show` could serialize the whole LoginConfig
    // while SetKickMode rewrote it (docs/issues.md issue 6). GetAdminConfig()
    // even took the shared lock and then returned a reference, releasing it
    // before the caller read anything.
    static_assert(std::is_same_v<decltype(Config::Instance().GetConfig()), LoginConfig>,
                  "GetConfig must return by value");
    static_assert(std::is_same_v<decltype(Config::Instance().GetLogConfig()), LogConfig>,
                  "GetLogConfig must return by value");
    static_assert(std::is_same_v<decltype(Config::Instance().GetDBConfig()), DBConfig>,
                  "GetDBConfig must return by value");
    static_assert(std::is_same_v<decltype(Config::Instance().GetSvrConfig()), SvrConfig>,
                  "GetSvrConfig must return by value");

    // and the copies really are copies
    LoginConfig copy = Config::Instance().GetConfig();
    copy.svr.endpoint = "0.0.0.0:1";
    copy.admin.kick_mode = KM_KickNew;
    copy.db.pool_size = 999;
    EXPECT_NE("0.0.0.0:1", Config::Instance().GetSvrConfig().endpoint);
    EXPECT_NE(999u, Config::Instance().GetDBConfig().pool_size);
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());
}

TEST_F(ConfigTest, ReadersAndTheKickModeWriterMayRunTogether)
{
    // The shape that used to race: the admin `config show` path copying the
    // whole LoginConfig while the login hot path reads kick_mode and an admin
    // command writes it. Run this under --config=tsan to have ThreadSanitizer
    // police the shared_mutex.
    std::atomic<bool> stop{false};
    std::atomic<long> reads{0};
    std::atomic<long> writes{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i)
    {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed))
            {
                const LoginConfig lc = Config::Instance().GetConfig();
                const KickMode km = Config::Instance().GetKickMode();
                EXPECT_TRUE(km == KM_KickOld || km == KM_KickNew);
                EXPECT_FALSE(lc.svr.endpoint.empty());
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    // Keep writing until the readers have demonstrably been through the lock.
    // A fixed iteration count could finish before a reader is ever scheduled,
    // which would leave this test asserting nothing (it did exactly that under
    // ASan the first time it was run).
    constexpr long kMinReads = 2000;
    constexpr long kMinWrites = 200;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (int i = 0;
         (reads.load() < kMinReads || writes.load() < kMinWrites) &&
         std::chrono::steady_clock::now() < deadline;
         ++i)
    {
        ASSERT_TRUE(Config::Instance().SetKickMode(i % 2 ? KM_KickNew : KM_KickOld));
        writes.fetch_add(1, std::memory_order_relaxed);
    }

    stop.store(true, std::memory_order_relaxed);
    for (auto &reader : readers)
    {
        reader.join();
    }

    EXPECT_GE(writes.load(), kMinWrites) << "the writer never got to contend";
    EXPECT_GE(reads.load(), kMinReads) << "the readers never got to contend";
    EXPECT_TRUE(Config::Instance().GetKickMode() == KM_KickNew ||
                Config::Instance().GetKickMode() == KM_KickOld);
}

TEST_F(ConfigTest, LoginConfigSerializesBackAndForth)
{
    LoginConfig lc = Config::Instance().GetConfig();
    const json j = lc;

    EXPECT_EQ("127.0.0.1:12345", j["server"]["endpoint"].get<string>());
    EXPECT_EQ(int(KM_KickOld), j["admin"]["kick_mode"].get<int>());
    EXPECT_EQ(10u, j["db"]["pool_size"].get<size_t>());
    EXPECT_EQ("login.log", j["log"]["file_name"].get<string>());

    const auto back = j.get<LoginConfig>();
    EXPECT_EQ(lc.svr.endpoint, back.svr.endpoint);
    EXPECT_EQ(lc.admin.kick_mode, back.admin.kick_mode);
    EXPECT_EQ(lc.db.pool_size, back.db.pool_size);
    EXPECT_EQ(lc.db.conn.server, back.db.conn.server);
    EXPECT_EQ(lc.log.file_name, back.log.file_name);
    EXPECT_EQ(lc.log.verbosity, back.log.verbosity);
}

TEST_F(ConfigTest, DatabaseCredentialsAreNeverSerialized)
{
    // main() logs the whole config at startup, so the serializers are the
    // only thing keeping the DB password out of the log and out of
    // `omarchy`-style admin output
    const json j = Config::Instance().GetDBConfig();
    EXPECT_EQ("***hidden***", j["conn"]["username"].get<string>());
    EXPECT_EQ("***hidden***", j["conn"]["password"].get<string>());
    EXPECT_EQ(string::npos, j.dump().find("passwd"));
}

TEST(ConfigShippedFileTest, ServerJsonFromConfsStillParses)
{
    // guards the file the server actually starts from against drift with the
    // parsers above
    const char *candidates[] = {
        "confs/server.json",
        nullptr,
    };
    string found;
    if (const char *srcdir = std::getenv("TEST_SRCDIR"))
    {
        const string p = string(srcdir) + "/wx_login/confs/server.json";
        if (std::filesystem::exists(p))
        {
            found = p;
        }
    }
    for (const char **c = candidates; *c != nullptr && found.empty(); ++c)
    {
        if (std::filesystem::exists(*c))
        {
            found = *c;
        }
    }
    if (found.empty())
    {
        GTEST_SKIP() << "confs/server.json not in runfiles";
    }

    ScopedConfigFile file([&found]
                          {
                              std::ifstream in(found);
                              std::stringstream ss;
                              ss << in.rdbuf();
                              return ss.str();
                          }(),
                          "shipped");
    ASSERT_TRUE(Config::Instance().Init(file.path())) << found;
    EXPECT_FALSE(Config::Instance().GetSvrConfig().endpoint.empty());
    EXPECT_GT(Config::Instance().GetDBConfig().pool_size, 0u);
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode()); // confs/server.json ships kick-old
}

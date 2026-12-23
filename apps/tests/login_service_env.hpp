#ifndef LOGIN_TESTS_SERVICE_ENV_HPP
#define LOGIN_TESTS_SERVICE_ENV_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include "apis/cpp/protocol/v1/login.grpc.pb.h"
#include "apps/3rd/md5.hpp"
#include "apps/login/config.hpp"
#include "apps/login/defs.hpp"
#include "apps/login/proto_helper.hpp"
#include "apps/login/service.hpp"
#include "apps/login/session.hpp"
#include "apps/utils/strings.hpp"
#include "apps/utils/time.hpp"
#include "apps/tests/fake_dao.hpp"

namespace login
{
namespace tests
{
using std::string;
using std::chrono::milliseconds;
using std::chrono::seconds;

using protocol::login::v1::AdminReq;
using protocol::login::v1::AdminResp;
using protocol::login::v1::BasicInfoItem;
using protocol::login::v1::LoginAPI;
using protocol::login::v1::LoginReq;
using protocol::login::v1::LoginResp;
using protocol::login::v1::LogoutReq;
using protocol::login::v1::LogoutResp;
using protocol::login::v1::RegisterReq;
using protocol::login::v1::RegisterResp;
using protocol::login::v1::UpdateBasicInfoReq;
using protocol::login::v1::UpdateBasicInfoResp;

// how long a single wait for a server message may take before the test gives
// up (kept well above the handler's 500 ms cancellation poll)
inline constexpr milliseconds kReadTimeout{3000};
// how long to wait for an asynchronous server-side cleanup to happen
inline constexpr milliseconds kSettleTimeout{5000};

// poll `pred` until it holds or `timeout` expires; the server-side handler
// thread does the cleanup these assertions watch for, so it is not
// synchronous with the client call that triggered it
inline bool waitUntil(const std::function<bool()> &pred, milliseconds timeout = kSettleTimeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (pred())
        {
            return true;
        }
        std::this_thread::sleep_for(milliseconds(20));
    }
    return pred();
}

// One client-side handle on a Login (server-streaming) RPC.
//
// Reads are wrapped in a thread with a timeout: a server that stops sending
// - the class of bug these tests cover - fails the test instead of hanging
// it until bazel's global timeout fires. The client context also carries a
// generous deadline as a second line of defence.
class LoginStream
{
public:
    LoginStream(LoginAPI::Stub &stub, const LoginReq &req)
        : ctx_(std::make_unique<grpc::ClientContext>())
    {
        ctx_->set_deadline(std::chrono::system_clock::now() + seconds(30));
        reader_ = stub.Login(ctx_.get(), req);
    }

    ~LoginStream()
    {
        Finish();
        reader_.reset();
    }

    LoginStream(const LoginStream &) = delete;
    LoginStream &operator=(const LoginStream &) = delete;

    // Read one message. Returns false when nothing arrived within `timeout`
    // (leaving the call cancelled) or when the stream ended; `ended`, when
    // given, distinguishes the two.
    //
    // Note the timeout is a hang guard, not an oracle: if it fires the call
    // is cancelled, so "assert that nothing arrives" has to be expressed
    // through server-side state instead (see the kick-new test).
    bool Read(LoginResp &out, milliseconds timeout = kReadTimeout, bool *ended = nullptr)
    {
        if (ended != nullptr)
        {
            *ended = false;
        }
        auto fut = std::async(std::launch::async, [this, &out] { return reader_->Read(&out); });
        if (fut.wait_for(timeout) == std::future_status::timeout)
        {
            // release the thread parked in Read before giving up on it
            ctx_->TryCancel();
            fut.wait();
            return false;
        }
        const bool ok = fut.get();
        if (!ok && ended != nullptr)
        {
            *ended = true;
        }
        return ok;
    }

    // the next message of type `want`; any message received before it is
    // reported through `skipped` so tests can assert on ordering explicitly
    bool ReadType(MsgType want, LoginResp &out, milliseconds timeout = kReadTimeout,
                  std::vector<MsgType> *skipped = nullptr)
    {
        const auto until = std::chrono::steady_clock::now() + timeout;
        while (true)
        {
            const auto left = std::max(milliseconds(1),
                                        std::chrono::duration_cast<milliseconds>(until - std::chrono::steady_clock::now()));
            LoginResp resp;
            bool ended = false;
            if (!Read(resp, left, &ended))
            {
                return false;
            }
            const uint32_t type = resp.messages_size() > 0 ? resp.messages(0).msg_type() : MT_Init;
            if (type == static_cast<uint32_t>(want))
            {
                out = resp;
                return true;
            }
            if (skipped != nullptr)
            {
                skipped->push_back(static_cast<MsgType>(type));
            }
            if (ended)
            {
                return false;
            }
        }
    }

    // simulate a client that disappears without logging out
    void Cancel() { ctx_->TryCancel(); }

    // collect the final status (idempotent; the destructor does it too)
    grpc::Status Finish()
    {
        if (!finished_ && reader_ != nullptr)
        {
            status_ = reader_->Finish();
            finished_ = true;
        }
        return status_;
    }

    const grpc::Status &status() const { return status_; }

private:
    std::unique_ptr<grpc::ClientContext> ctx_;
    std::unique_ptr<grpc::ClientReader<LoginResp>> reader_;
    grpc::Status status_;
    bool finished_ = false;
};

// Fixture: LoginServiceImpl wired to a FakeDao and a private Hub, serving on
// an ephemeral port over a real gRPC channel. No database involved.
class LoginServiceTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // the service reads kick_mode from the Config singleton; load a real
        // file so no test inherits indeterminate values (and so `config show`
        // has something to print)
        std::filesystem::path cfgPath =
            std::filesystem::temp_directory_path() / "wx_login_service_test_config.json";
        {
            std::ofstream out(cfgPath);
            out << R"({"server":{"endpoint":"127.0.0.1:0"},)"
                << R"("admin":{"kick_mode":)" << KM_KickNew << R"(},)"
                << R"("db":{"conn":{"server":"127.0.0.1","username":"u","password":"p","dbname":"d"},"pool_size":2},)"
                << R"("log":{"file_name":"login_test.log","file_mode":0,"level":-3,"verbosity":-3}})";
        }
        ASSERT_TRUE(Config::Instance().Init(cfgPath.string())) << cfgPath;
        std::filesystem::remove(cfgPath);

        dao_ = std::make_unique<FakeDao>();
        hub_ = std::make_unique<Hub>();
        service_ = std::make_unique<LoginServiceImpl>(*dao_, *hub_);

        int port = 0;
        grpc::ServerBuilder builder;
        // port 0: the server reports the port it got, so tests never collide
        // with a running login-server or with each other
        builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(), &port);
        // every connected client parks one sync handler thread while its
        // stream is open, so the pool needs room for the second login and the
        // unary RPCs that go alongside it
        builder.SetSyncServerOption(grpc::ServerBuilder::NUM_CQS, 4);
        builder.SetSyncServerOption(grpc::ServerBuilder::MAX_POLLERS, 16);
        builder.RegisterService(service_.get());
        server_ = builder.BuildAndStart();
        ASSERT_TRUE(server_ != nullptr);
        ASSERT_GT(port, 0);

        channel_ = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                       grpc::InsecureChannelCredentials());
        stub_ = LoginAPI::NewStub(channel_);
    }

    void TearDown() override
    {
        // cancel anything a test left open, otherwise Shutdown() waits for a
        // stream that will never end
        for (auto &stream : streams_)
        {
            stream->Cancel();
        }
        streams_.clear();
        if (server_ != nullptr)
        {
            server_->Shutdown();
            server_.reset();
        }
    }

    // ---- helpers ----------------------------------------------------------

    // A RegisterReq whose sign is computed the way a well-behaved client
    // does (HMAC with the server secret over header|phone|device - the
    // tests are the trusted side and hold the secret). `signOk = false`
    // corrupts the sign so the request must be rejected.
    static RegisterReq makeRegisterReq(const string &userName, const string &phoneNumber,
                                       uint32_t sysType = ST_Android, bool signOk = true)
    {
        RegisterReq req;
        req.mutable_header()->set_user_name(userName);
        req.mutable_header()->set_token(regToken(userName));
        req.mutable_header()->set_stamp(utils::NowSec());
        req.set_phone_number(phoneNumber);
        fillDevice(req.mutable_device_info(), sysType);

        const string sign = BasicSession::Instance().Sign(
            login::toString(req.header()) + req.phone_number() + login::toString(req.device_info()));
        req.set_sign(signOk ? sign : corrupt(sign));
        return req;
    }

    // LoginReq for an already-registered user. LT_Session by default, with
    // a server-style token; pass LT_Password plus the account's client-side
    // password hash (its register token, see regToken) in `token` to test
    // the credential branch (docs/issues.md issue 1).
    static LoginReq makeLoginReq(const string &userName, uint32_t sysType = ST_Android,
                                 bool signOk = true, string token = "", uint32_t loginType = LT_Session,
                                 uint64_t stampAgeSec = 0)
    {
        LoginReq req;
        req.mutable_header()->set_user_name(userName);
        req.mutable_header()->set_token(token.empty() ? BasicSession::Instance().genToken(userName, sysType) : token);
        req.mutable_header()->set_stamp(utils::NowSec() - stampAgeSec);
        req.set_login_type(loginType);
        fillDevice(req.mutable_device_info(), sysType);

        const string sign = BasicSession::Instance().Sign(
            login::toString(req.header()) + std::to_string(req.login_type()) +
            login::toString(req.device_info()));
        req.set_sign(signOk ? sign : corrupt(sign));
        return req;
    }

    static UpdateBasicInfoReq makeUpdateReq(const string &userName, const string &nick,
                                            const string &avatar, bool signOk = true)
    {
        UpdateBasicInfoReq req;
        req.mutable_header()->set_user_name(userName);
        req.mutable_header()->set_token(BasicSession::Instance().genToken(userName, ST_Android));
        req.mutable_header()->set_stamp(utils::NowSec());
        req.mutable_info()->set_user_name(userName);
        req.mutable_info()->set_user_nick(nick);
        req.mutable_info()->set_avatar(avatar);
        req.mutable_info()->set_gender(1);
        req.mutable_info()->set_signature("sig");
        if (!signOk)
        {
            // header-only request: any non-empty garbage makes the token check fail
            req.mutable_header()->set_token("deadbeef");
        }
        return req;
    }

    static LogoutReq makeLogoutReq(const string &userName, bool validToken = true)
    {
        LogoutReq req;
        req.mutable_header()->set_user_name(userName);
        req.mutable_header()->set_token(validToken ? BasicSession::Instance().genToken(userName, ST_Android)
                                                   : "not-a-token");
        req.mutable_header()->set_stamp(utils::NowSec());
        return req;
    }

    static AdminReq makeAdminReq(const string &cmd, const string &f1 = "", const string &f2 = "",
                                 bool signOk = true, bool withToken = true, uint64_t stampAgeSec = 0)
    {
        AdminReq req;
        req.set_cmd(cmd);
        req.set_f1(f1);
        req.set_f2(f2);
        // the tests are the trusted admin side: same HMAC the tool computes
        // (docs/issues.md issue 7). The knobs build the negative cases.
        const uint64_t stamp = utils::NowSec() - stampAgeSec;
        req.mutable_header()->set_user_name("admin");
        req.mutable_header()->set_stamp(stamp);
        if (withToken)
        {
            const string sign = login::adminSign(cmd, f1, f2, stamp);
            req.mutable_header()->set_token(signOk ? sign : corrupt(sign));
        }
        return req;
    }

    static void fillDevice(protocol::login::v1::DeviceInfo *device, uint32_t sysType)
    {
        device->set_system_type(sysType);
        device->set_device_type(DT_Apple_Init + 1);
        device->set_channel_type(CT_App_Store);
        device->set_device_name("test-device");
        device->set_device_id(utils::randGenAlphaNum(16));
    }

    static string regToken(const string &userName)
    {
        // register "borrows" the password from the first 32 chars of the
        // token (see Dao::AddRegisterInfo), so make it look like an md5
        return joyee::md5("passwd-" + userName) + joyee::md5("salt-" + userName);
    }

    static string corrupt(const string &s)
    {
        string bad = s;
        bad.back() = bad.back() == 'a' ? 'b' : 'a';
        return bad;
    }

    // register a user through the RPC (asserts success)
    void registerUser(const string &userName, const string &phoneNumber)
    {
        RegisterReq req = makeRegisterReq(userName, phoneNumber);
        RegisterResp resp;
        grpc::ClientContext ctx;
        ASSERT_TRUE(stub_->Register(&ctx, req, &resp).ok());
        ASSERT_EQ(RespCode::OK, resp.header().code()) << resp.header().message();
    }

    // open a login stream; the fixture owns it and cancels it at teardown
    LoginStream &login(const LoginReq &req)
    {
        streams_.push_back(std::make_unique<LoginStream>(*stub_, req));
        return *streams_.back();
    }

    RespCode codeOf(const LoginResp &resp) { return static_cast<RespCode>(resp.header().code()); }
    RespCode codeOf(const RegisterResp &resp) { return static_cast<RespCode>(resp.header().code()); }
    RespCode codeOf(const LogoutResp &resp) { return static_cast<RespCode>(resp.header().code()); }
    RespCode codeOf(const UpdateBasicInfoResp &resp) { return static_cast<RespCode>(resp.header().code()); }
    RespCode codeOf(const AdminResp &resp) { return static_cast<RespCode>(resp.header().code()); }

    size_t streamCount() { return hub_->GetHubStats().streamCount; }

    std::unique_ptr<FakeDao> dao_;
    std::unique_ptr<Hub> hub_;
    std::unique_ptr<LoginServiceImpl> service_;
    std::unique_ptr<grpc::Server> server_;
    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<LoginAPI::Stub> stub_;

private:
    std::vector<std::unique_ptr<LoginStream>> streams_;
};

} // namespace tests
} // namespace login

#endif

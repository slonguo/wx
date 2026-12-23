// End-to-end tests for the login flow: LoginServiceImpl driven over a real
// gRPC channel against a FakeDao and a private Hub, with no database.
//
// Before this file existed, hub / dao / proto_helper / the register-login-
// kick-logout flow had no coverage at all and `bazel test` had nothing to run
// (docs/issues.md issue 8). These tests also pin the behaviour the earlier
// fixes introduced: DB exceptions surfacing as INTERNAL instead of
// std::terminate (issue 2) and a vanished client being cleaned up (issue 3).

#include <barrier>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>
#include <grpcpp/grpcpp.h>

#include "apps/3rd/json.hpp"
#include "apps/login/defs.hpp"
#include "apps/tests/login_service_env.hpp"

using nlohmann::json;
using std::string;
using namespace login;
using login::tests::kReadTimeout;
using login::tests::kSettleTimeout;
using login::tests::LoginServiceTest;
using login::tests::LoginStream;
using login::tests::waitUntil;

namespace
{

// one unary RPC, with the client context the fixture's streams do not need
template <typename Req, typename Resp, typename Fn>
Resp call(Fn invoke, const Req &req)
{
    Resp resp;
    grpc::ClientContext ctx;
    const grpc::Status status = invoke(&ctx, req, &resp);
    EXPECT_TRUE(status.ok()) << status.error_code() << ": " << status.error_message();
    return resp;
}

} // namespace

TEST_F(LoginServiceTest, RegisterStoresTheUserAndHandsBackAUsableToken)
{
    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15512345678"));

    EXPECT_EQ(RespCode::OK, codeOf(resp));
    EXPECT_FALSE(resp.token().empty());
    EXPECT_TRUE(dao_->hasUser("alex"));

    const auto secure = dao_->secureOf("alex");
    ASSERT_TRUE(secure.has_value());
    EXPECT_EQ("15512345678", secure->phoneNumber);
    // the "password" is the first 32 chars of the register token, stored
    // salted: md5(salt + clientHash) - not the clientHash itself, not an
    // unsalted md5 of it (docs/issues.md issue 1)
    EXPECT_EQ(32u, secure->passwd.size());
    EXPECT_FALSE(secure->salt.empty());
    EXPECT_NE(secure->passwd, joyee::md5(regToken("alex").substr(0, 32)));
    EXPECT_EQ(secure->passwd, joyee::md5(secure->salt + regToken("alex").substr(0, 32)));

    // the returned token must validate against the user it was issued for,
    // under the server secret - and only for that user
    string dest;
    EXPECT_TRUE(BasicSession::Instance().decodeSession(
        resp.token(), BasicSession::Instance().Secret(), dest));
    EXPECT_TRUE(BasicSession::Instance().ValidToken(resp.token(), "alex", utils::NowSec()));
    EXPECT_FALSE(BasicSession::Instance().ValidToken(resp.token(), "bob", utils::NowSec()));
    EXPECT_TRUE(dest.rfind("alex", 0) == 0) << dest;
}

TEST_F(LoginServiceTest, RegisterRejectsATamperedSignature)
{
    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15512345678", ST_Android, /*signOk=*/false));

    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_FALSE(dao_->hasUser("alex"));
    EXPECT_EQ(0, dao_->callCount("AddRegisterInfo"));
}

TEST_F(LoginServiceTest, RegisterRejectsAUserNameAlreadyTaken)
{
    registerUser("alex", "15512345678");
    const int phoneChecks = dao_->callCount("GetUserSecureInfoByPhone");
    const int inserts = dao_->callCount("AddRegisterInfo");

    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15599999999"));

    EXPECT_EQ(RespCode::User_Already_Registered, codeOf(resp));
    // it stopped at the user-name check, so the phone was never looked up and
    // nothing was inserted a second time
    EXPECT_EQ(phoneChecks, dao_->callCount("GetUserSecureInfoByPhone"));
    EXPECT_EQ(inserts, dao_->callCount("AddRegisterInfo"));
}

TEST_F(LoginServiceTest, RegisterRejectsAPhoneNumberAlreadyTaken)
{
    registerUser("alex", "15512345678");

    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("bob", "15512345678"));

    EXPECT_EQ(RespCode::User_Already_Registered, codeOf(resp));
    EXPECT_GE(dao_->callCount("GetUserSecureInfoByPhone"), 1);
    EXPECT_FALSE(dao_->hasUser("bob"));
}

TEST_F(LoginServiceTest, RegisterReportsInternalDbErrorWhenTheInsertFails)
{
    // the branch that could never be reached while Dao::AddRegisterInfo
    // returned true unconditionally (issue 5) - reachable through the double
    EXPECT_FALSE(dao_->basicOf("alex").has_value());
    dao_->setFailAddRegisterInfo(true);

    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15512345678"));

    EXPECT_EQ(RespCode::Internal_DB_Error, codeOf(resp));
    EXPECT_EQ(1, dao_->callCount("AddRegisterInfo"));
}

TEST_F(LoginServiceTest, RegisterRejectsAnEmptyUserName)
{
    // isAlphaNum/isNum are built on all_of, which is vacuously true for "":
    // without an explicit non-empty check an empty user name sailed past the
    // Dao's guards ("where user_name = ") and got registered.
    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("", "15512345678"));

    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddRegisterInfo")) << "the empty name reached the database";
}

TEST_F(LoginServiceTest, RegisterRejectsAUserNameBeyondTheSchemaWidth)
{
    // user_name is varchar(16) in every table (confs/login_db.sql)
    const string tooLong = utils::randGenAlpha(17);
    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq(tooLong, "15512345678"));

    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddRegisterInfo"));

    // one character shorter is accepted, so this is a bound and not a typo
    auto ok = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq(tooLong.substr(0, 16), "15512345678"));
    EXPECT_EQ(RespCode::OK, codeOf(ok));
}

TEST_F(LoginServiceTest, RegisterRejectsAMalformedPhoneNumber)
{
    // phone_number is char(11), 86-country numbers only, and the Dao splices
    // it straight into SQL text after an isNum() check
    for (const string &bad : {string(""), string("1551234567"), string("155123456789"), string("1551234567a")})
    {
        auto resp = call<RegisterReq, RegisterResp>(
            [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
                return stub_->Register(ctx, req, out);
            },
            makeRegisterReq("alex", bad));

        EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp)) << "accepted phone: " << bad;
    }
    EXPECT_EQ(0, dao_->callCount("AddRegisterInfo"));
}

TEST_F(LoginServiceTest, LoginStreamStartsBasicInfoThenLogoutClosesTheRow)
{
    registerUser("alex", "15512345678");

    auto &stream = login(makeLoginReq("alex"));
    LoginResp first;
    ASSERT_TRUE(stream.Read(first)) << "no MT_LoginSucceed within the timeout";
    EXPECT_EQ(RespCode::OK, codeOf(first));
    ASSERT_EQ(1, first.messages_size());
    EXPECT_EQ(uint32_t(MT_LoginSucceed), first.messages(0).msg_type());

    const json info = json::parse(first.messages(0).content());
    EXPECT_EQ("alex", info["user_name"].get<string>());
    EXPECT_EQ("nick-alex", info["user_nick"].get<string>());

    EXPECT_EQ(1u, streamCount());
    const auto rows = dao_->loginRows("alex");
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ(1u, rows[0].id);
    EXPECT_EQ(0u, rows[0].logoutTime); // open while the stream lives
    EXPECT_EQ(uint32_t(ST_Android), rows[0].systemType);

    auto logout = call<LogoutReq, LogoutResp>(
        [this](grpc::ClientContext *ctx, const LogoutReq &req, LogoutResp *out) {
            return stub_->Logout(ctx, req, out);
        },
        makeLogoutReq("alex"));
    EXPECT_EQ(RespCode::OK, codeOf(logout));
    // docs/issues.md issue C: success used to leave the header unset, so the
    // client saw `{}` and had no message text to work with
    EXPECT_EQ("ok", logout.header().message());

    LoginResp last;
    ASSERT_TRUE(stream.Read(last));
    EXPECT_EQ(RespCode::User_Logout_Or_Kicked_Out, codeOf(last));
    ASSERT_EQ(1, last.messages_size());
    EXPECT_EQ(uint32_t(MT_Logout), last.messages(0).msg_type());

    EXPECT_TRUE(stream.Finish().ok()) << stream.status().error_message();
    EXPECT_TRUE(waitUntil([this] { return streamCount() == 0; })) << "handler left the hub entry behind";
    const auto after = dao_->loginRows("alex");
    ASSERT_EQ(1u, after.size());
    EXPECT_NE(0u, after[0].logoutTime) << "logout row was never stamped";
}

TEST_F(LoginServiceTest, LogoutWithAnInvalidTokenIsRejectedAndChangesNothing)
{
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp first;
    ASSERT_TRUE(stream.Read(first));

    auto logout = call<LogoutReq, LogoutResp>(
        [this](grpc::ClientContext *ctx, const LogoutReq &req, LogoutResp *out) {
            return stub_->Logout(ctx, req, out);
        },
        makeLogoutReq("alex", /*validToken=*/false));
    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(logout));

    // the session is untouched: still registered, still receiving
    EXPECT_EQ(1u, streamCount());
    EXPECT_EQ(1u, dao_->openLoginRows("alex").size());
    auto broadcast = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("broadcast", "still-alive"));
    EXPECT_EQ(RespCode::OK, codeOf(broadcast));

    LoginResp next;
    ASSERT_TRUE(stream.Read(next));
    EXPECT_EQ("still-alive", next.messages(0).content());
}

TEST_F(LoginServiceTest, LoginOfAnUnknownUserEndsTheStreamWithUserNotFound)
{
    auto &stream = login(makeLoginReq("ghost"));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::User_Not_Found, codeOf(resp));
    EXPECT_EQ(0, resp.messages_size());

    bool ended = false;
    LoginResp ignored;
    EXPECT_FALSE(stream.Read(ignored, kReadTimeout, &ended));
    EXPECT_TRUE(ended) << "the stream should be closed, not stalled";
    EXPECT_TRUE(stream.Finish().ok());
    EXPECT_EQ(0u, streamCount());
    EXPECT_EQ(0u, dao_->rowCount());
}

TEST_F(LoginServiceTest, LoginWithABadSignatureIsRejected)
{
    registerUser("alex", "15512345678");

    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/false));
    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_TRUE(stream.Finish().ok());
    EXPECT_EQ(0u, streamCount());
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));
}

TEST_F(LoginServiceTest, LoginWithAForeignTokenIsRejected)
{
    registerUser("alex", "15512345678");
    registerUser("bob", "15512340000");

    // a token minted for bob, presented as alex: the token is bound to the
    // user it was issued for; a *stolen* bob token still works for bob -
    // revocation is session shutdown, out of scope here
    const string bobsToken = BasicSession::Instance().genToken("bob", ST_Android);
    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/true, bobsToken));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));
}

TEST_F(LoginServiceTest, ATokenForgedWithTheOldUserNameKeyIsRejected)
{
    // The headline regression for docs/issues.md issue 1. The token used to
    // be md5(payload + user_name) with the payload in the clear, so knowing
    // a user name was knowing the key. Replay that exact forgery: it must
    // now come back Auth_Failed and never touch login_tab.
    registerUser("alex", "15512345678");

    const string oldSchemeToken =
        utils::encode("alex" + std::to_string(int(ST_Android)) + std::to_string(utils::NowMilliSec()),
                      "alex");
    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/true, oldSchemeToken));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));
    EXPECT_EQ(0u, streamCount());
}

TEST_F(LoginServiceTest, PasswordLoginAcceptsTheRegisteredPassword)
{
    registerUser("alex", "15512345678");

    // LT_Password carries md5(password) in the token field; the account's
    // value is what registerUser registered (regToken)
    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/true, regToken("alex"),
                                      LT_Password));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::OK, codeOf(resp));
    EXPECT_GE(dao_->callCount("AddLoginInfo"), 1);
}

TEST_F(LoginServiceTest, PasswordLoginRejectsTheWrongPassword)
{
    registerUser("alex", "15512345678");

    // honestly signed, wrong credential: Auth_Failed, no session, no row
    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/true,
                                      joyee::md5("not-the-password"), LT_Password));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));
    EXPECT_EQ(0u, streamCount());
}

TEST_F(LoginServiceTest, UnsupportedLoginTypeIsRefusedNotTreatedAsSession)
{
    registerUser("alex", "15512345678");

    // The old code authenticated *every* login_type through the token path;
    // LT_Phone (unimplemented) must be refused, not silently accepted
    auto &stream = login(makeLoginReq("alex", ST_Android, /*signOk=*/true, "", LT_Phone));

    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));
}

TEST_F(LoginServiceTest, ExpiredTokenIsRejected)
{
    registerUser("alex", "15512345678");

    // shrink the TTL for one request, then restore it (same singleton the
    // server checks against - in-process test)
    auto &session = BasicSession::Instance();
    const string secret = session.Secret();
    const uint64_t savedTtl = session.TtlSec();
    session.Init(secret, 3);
    struct Restore
    {
        BasicSession *s;
        string secret;
        uint64_t ttl;
        ~Restore() { s->Init(secret, ttl); }
    } restore{&session, secret, savedTtl};

    auto &stale = login(makeLoginReq("alex", ST_Android, true, "", LT_Session, /*stampAgeSec=*/10));
    LoginResp resp;
    ASSERT_TRUE(stale.Read(resp));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("AddLoginInfo"));

    // a fresh request still works under the same short TTL (the TTL, not
    // the setup, is what rejected the stale one)
    auto &fresh = login(makeLoginReq("alex"));
    LoginResp ok;
    ASSERT_TRUE(fresh.Read(ok));
    EXPECT_EQ(RespCode::OK, codeOf(ok));
}

TEST_F(LoginServiceTest, LoginReportsInternalDbErrorWhenTheRowInsertFails)
{
    registerUser("alex", "15512345678");
    dao_->setFailAddLoginInfo(true);

    auto &stream = login(makeLoginReq("alex"));
    LoginResp resp;
    ASSERT_TRUE(stream.Read(resp));
    EXPECT_EQ(RespCode::Internal_DB_Error, codeOf(resp));
    EXPECT_EQ(0u, streamCount());
}

TEST_F(LoginServiceTest, UpdateBasicInfoReachesTheOpenStream)
{
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp first;
    ASSERT_TRUE(stream.Read(first));

    auto resp = call<UpdateBasicInfoReq, UpdateBasicInfoResp>(
        [this](grpc::ClientContext *ctx, const UpdateBasicInfoReq &req, UpdateBasicInfoResp *out) {
            return stub_->UpdateBasicInfo(ctx, req, out);
        },
        makeUpdateReq("alex", "new-nick", "new-avatar"));
    EXPECT_EQ(RespCode::OK, codeOf(resp));

    const auto basic = dao_->basicOf("alex");
    ASSERT_TRUE(basic.has_value());
    EXPECT_EQ("new-nick", basic->userNick);
    EXPECT_EQ("new-avatar", basic->avatar);

    LoginResp pushed;
    ASSERT_TRUE(stream.Read(pushed));
    EXPECT_EQ(RespCode::OK, codeOf(pushed));
    ASSERT_EQ(1, pushed.messages_size());
    EXPECT_EQ(uint32_t(MT_UserInfo), pushed.messages(0).msg_type());
    EXPECT_EQ("new-avatar", json::parse(pushed.messages(0).content())["avatar"].get<string>());
}

TEST_F(LoginServiceTest, UpdateBasicInfoWithABadTokenChangesNothing)
{
    registerUser("alex", "15512345678");

    auto resp = call<UpdateBasicInfoReq, UpdateBasicInfoResp>(
        [this](grpc::ClientContext *ctx, const UpdateBasicInfoReq &req, UpdateBasicInfoResp *out) {
            return stub_->UpdateBasicInfo(ctx, req, out);
        },
        makeUpdateReq("alex", "hacked", "hacked-avatar", /*signOk=*/false));
    EXPECT_EQ(RespCode::Invalid_Header_Request, codeOf(resp));
    EXPECT_EQ(0, dao_->callCount("UpdateUserBasicInfo"));
    EXPECT_EQ("nick-alex", dao_->basicOf("alex")->userNick);
}

TEST_F(LoginServiceTest, UpdateBasicInfoForAnUnknownUserReportsUserNotFound)
{
    // The UPDATE itself cannot tell "changed" from "no such user" (matching
    // nothing is still a successful statement), so the service has to check
    // first - and must not broadcast a change that never landed.
    auto resp = call<UpdateBasicInfoReq, UpdateBasicInfoResp>(
        [this](grpc::ClientContext *ctx, const UpdateBasicInfoReq &req, UpdateBasicInfoResp *out) {
            return stub_->UpdateBasicInfo(ctx, req, out);
        },
        makeUpdateReq("nobody", "nick", "avatar"));
    EXPECT_EQ(RespCode::User_Not_Found, codeOf(resp));
    EXPECT_EQ("user not found", resp.header().message());
    EXPECT_EQ(0, dao_->callCount("UpdateUserBasicInfo"));
    EXPECT_FALSE(dao_->basicOf("nobody").has_value());
}

TEST_F(LoginServiceTest, FailedUpdateIsReportedInsteadOfBroadcastingIt)
{
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp first;
    ASSERT_TRUE(stream.Read(first));

    dao_->setFailUpdateUserBasicInfo(true);
    auto resp = call<UpdateBasicInfoReq, UpdateBasicInfoResp>(
        [this](grpc::ClientContext *ctx, const UpdateBasicInfoReq &req, UpdateBasicInfoResp *out) {
            return stub_->UpdateBasicInfo(ctx, req, out);
        },
        makeUpdateReq("alex", "new-nick", "new-avatar"));

    EXPECT_EQ(RespCode::Internal_DB_Error, codeOf(resp));
    EXPECT_EQ("internal db error", resp.header().message());
    EXPECT_EQ("nick-alex", dao_->basicOf("alex")->userNick) << "the row kept the new value the db rejected";

    // the peer must not be told about a profile change that did not happen
    LoginResp pushed;
    bool ended = false;
    EXPECT_FALSE(stream.Read(pushed, std::chrono::milliseconds(800), &ended))
        << "MT_UserInfo was broadcast even though the update failed";
}

TEST_F(LoginServiceTest, UpdateBasicInfoSuccessCarriesTheHeaderMessage)
{
    // docs/issues.md issue C
    registerUser("alex", "15512345678");

    auto resp = call<UpdateBasicInfoReq, UpdateBasicInfoResp>(
        [this](grpc::ClientContext *ctx, const UpdateBasicInfoReq &req, UpdateBasicInfoResp *out) {
            return stub_->UpdateBasicInfo(ctx, req, out);
        },
        makeUpdateReq("alex", "new-nick", "new-avatar"));
    EXPECT_EQ(RespCode::OK, codeOf(resp));
    EXPECT_EQ("ok", resp.header().message());
}

TEST_F(LoginServiceTest, BroadcastReachesEveryConnectedUser)
{
    registerUser("alex", "15512345678");
    registerUser("bob", "15512340000");
    auto &alex = login(makeLoginReq("alex"));
    auto &bob = login(makeLoginReq("bob", ST_iOS));
    LoginResp warmup;
    ASSERT_TRUE(alex.Read(warmup));
    ASSERT_TRUE(bob.Read(warmup));

    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("broadcast", "server restart at noon"));
    EXPECT_EQ(RespCode::OK, codeOf(resp));

    for (auto *stream : {&alex, &bob})
    {
        LoginResp pushed;
        ASSERT_TRUE(stream->Read(pushed));
        EXPECT_EQ(uint32_t(MT_Broadcast), pushed.messages(0).msg_type());
        EXPECT_EQ("server restart at noon", pushed.messages(0).content());
    }
}

TEST_F(LoginServiceTest, KickOldReplacesTheSessionAndStampsOnlyTheOldRow)
{
    Config::Instance().SetKickMode(KM_KickOld);
    registerUser("alex", "15512345678");

    auto &first = login(makeLoginReq("alex", ST_Android));
    LoginResp firstHello;
    ASSERT_TRUE(first.Read(firstHello));
    const uint64_t firstRowId = dao_->loginRows("alex").at(0).id;

    auto &second = login(makeLoginReq("alex", ST_PC));
    LoginResp kicked;
    ASSERT_TRUE(first.Read(kicked)) << "the old stream never got its kick";
    EXPECT_EQ(uint32_t(MT_KickedOut), kicked.messages(0).msg_type());
    EXPECT_EQ(RespCode::User_Logout_Or_Kicked_Out, codeOf(kicked));
    EXPECT_EQ("test-device", json::parse(kicked.messages(0).content())["device_name"].get<string>());
    EXPECT_TRUE(first.Finish().ok()) << first.status().error_message();

    LoginResp secondHello;
    ASSERT_TRUE(second.Read(secondHello));
    EXPECT_EQ(uint32_t(MT_LoginSucceed), secondHello.messages(0).msg_type());

    EXPECT_EQ(2, dao_->callCount("AddLoginInfo"));
    const auto rows = dao_->loginRows("alex");
    ASSERT_EQ(2u, rows.size());
    EXPECT_NE(0u, rows[0].logoutTime) << "the kicked session's own row must be closed";
    EXPECT_EQ(0u, rows[1].logoutTime) << "the new session's row must stay open";
    EXPECT_EQ(firstRowId, rows[0].id);

    // the kicked handler must not have evicted the new session on its way out
    EXPECT_TRUE(waitUntil([this] { return streamCount() == 1; }));
    EXPECT_EQ(2u, dao_->loginRows("alex").at(1).id);
}

TEST_F(LoginServiceTest, KickNewKeepsTheOldSessionAndRefusesTheNewOne)
{
    Config::Instance().SetKickMode(KM_KickNew);
    registerUser("alex", "15512345678");

    auto &first = login(makeLoginReq("alex"));
    LoginResp firstHello;
    ASSERT_TRUE(first.Read(firstHello));

    auto &second = login(makeLoginReq("alex", ST_PC));
    LoginResp rejected;
    ASSERT_TRUE(second.Read(rejected));
    EXPECT_EQ(RespCode::User_Already_Logged_In, codeOf(rejected));
    EXPECT_TRUE(second.Finish().ok());

    // the accepted session is untouched and still receiving messages
    EXPECT_EQ(1u, streamCount());
    const auto rows = dao_->loginRows("alex");
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ(0u, rows[0].logoutTime);
    EXPECT_EQ(1, dao_->callCount("AddLoginInfo"));

    auto broadcast = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("broadcast", "kick-new kept me alive"));
    EXPECT_EQ(RespCode::OK, codeOf(broadcast));

    LoginResp pushed;
    ASSERT_TRUE(first.Read(pushed));
    EXPECT_EQ("kick-new kept me alive", pushed.messages(0).content());
}

TEST_F(LoginServiceTest, KickOldWithoutALoginRowReportsInternalDbError)
{
    // GetUserLastLoginInfo failing is the Internal_DB_Error path of the kick
    Config::Instance().SetKickMode(KM_KickOld);
    registerUser("alex", "15512345678");
    auto &first = login(makeLoginReq("alex"));
    LoginResp firstHello;
    ASSERT_TRUE(first.Read(firstHello));
    dao_->setFailGetUserLastLoginInfo(true);

    auto &second = login(makeLoginReq("alex", ST_PC));
    LoginResp resp;
    ASSERT_TRUE(second.Read(resp));
    EXPECT_EQ(RespCode::Internal_DB_Error, codeOf(resp));
    EXPECT_EQ(0u, dao_->callCount("UpdateLogoutInfo")) << "nothing may be stamped when the kick aborts";
    EXPECT_EQ(1u, streamCount());
}

TEST_F(LoginServiceTest, ConcurrentLoginsOfOneUserInstallExactlyOneSession)
{
    // docs/issues.md issue 4: GetUser and AddUser were not atomic, so two
    // concurrent logins of one user could both pass the "not logged in"
    // check. The loser overwrote the hub entry and its session became a
    // zombie: no kick ever arrived, its login row stayed open as long as
    // the client held the stream, and its handler was never told. The
    // per-user-name stripe lock serialises the prologue.
    Config::Instance().SetKickMode(KM_KickOld);
    registerUser("alex", "15512345678");

    // widen the window the race used to slip through: every login dwells
    // inside AddLoginInfo, between the hub check and the hub install
    dao_->setAddLoginInfoDelay(std::chrono::milliseconds(100));

    constexpr int kRacers = 4;
    struct Outcome
    {
        bool hello = false;
        bool kicked = false;
    };
    std::vector<std::unique_ptr<LoginStream>> streams(kRacers);
    std::vector<Outcome> outcomes(kRacers);
    std::barrier fire(kRacers);

    std::vector<std::thread> racers;
    racers.reserve(kRacers);
    for (int i = 0; i < kRacers; ++i)
    {
        racers.emplace_back([&, i] {
            fire.arrive_and_wait();
            streams[i] = std::make_unique<LoginStream>(*stub_, makeLoginReq("alex", ST_Android));
            LoginResp hello;
            outcomes[i].hello = streams[i]->ReadType(MT_LoginSucceed, hello);
            LoginResp kick;
            // the last install is never kicked; its read runs out the clock
            outcomes[i].kicked = streams[i]->ReadType(MT_KickedOut, kick, std::chrono::milliseconds(4000));
            streams[i]->Finish();
        });
    }

    // while every client is still connected, exactly the logins that were
    // replaced have closed their rows. Before the fix nobody was kicked,
    // nobody's handler exited, and every row stayed open for the full
    // 4 s kick-read window below, so this poll fails instead of passing
    // accidentally. The result is only asserted after the joins: an ASSERT
    // here would unwind past joinable threads into ~std::thread.
    const bool rowsSettledInWindow =
        waitUntil([this] { return dao_->openLoginRows("alex").size() == 1; },
                  std::chrono::milliseconds(3000));
    const size_t hubDuringWindow = streamCount();

    for (auto &t : racers)
    {
        t.join();
    }

    ASSERT_TRUE(rowsSettledInWindow)
        << "every session but the last must close its own login row";
    EXPECT_EQ(1u, hubDuringWindow) << "the hub may hold exactly one session per user";

    for (int i = 0; i < kRacers; ++i)
    {
        EXPECT_TRUE(outcomes[i].hello) << "racer " << i << " never saw its LoginSucceed";
    }
    int survivors = 0;
    for (auto &o : outcomes)
    {
        survivors += o.kicked ? 0 : 1;
    }
    EXPECT_EQ(1, survivors) << "exactly the last install may stay connected";

    // and the survivor is reaped on disconnect like any other session
    for (auto &stream : streams)
    {
        stream->Cancel();
    }
    EXPECT_TRUE(waitUntil([this] { return streamCount() == 0; }));
    EXPECT_TRUE(waitUntil([this] { return dao_->openLoginRows("alex").empty(); }));
    EXPECT_EQ(kRacers, dao_->callCount("AddLoginInfo"));
}

TEST_F(LoginServiceTest, AFloodedStreamIsStillKickable)
{
    // docs/issues.md (BlockingQueue todo): a client that stops reading
    // used to grow its queue without limit - every broadcast since then
    // piled on. The queue is capped now (StreamItem::kMaxQueueSize) and
    // discards the newest data item; session-control messages bypass the
    // cap, because a swallowed MT_KickedOut is a session that never ends.
    Config::Instance().SetKickMode(KM_KickOld);
    registerUser("alex", "15512345678");
    auto &victim = login(makeLoginReq("alex"));
    LoginResp hello;
    ASSERT_TRUE(victim.Read(hello)); // drain the handshake

    // the client never reads again: the handler parks in Write once the
    // transport window closes, and the queue starts absorbing everything
    const int kFlood = 3000; // > cap; a live-but-unreading client's transport
                             // still absorbs these client-side, so the cap
                             // itself is pinned deterministically in hub_test
    for (int i = 0; i < kFlood; ++i)
    {
        auto broadcast = call<AdminReq, AdminResp>(
            [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
                return stub_->AdminOp(ctx, req, out);
            },
            makeAdminReq("broadcast", "flood " + std::to_string(i)));
        ASSERT_EQ(RespCode::OK, codeOf(broadcast)) << "at broadcast " << i;
    }

    // the kick still has to get through the backlog it queued behind
    auto &heir = login(makeLoginReq("alex", ST_PC));
    LoginResp heirHello;
    ASSERT_TRUE(heir.Read(heirHello));
    EXPECT_EQ(uint32_t(MT_LoginSucceed), heirHello.messages(0).msg_type());

    LoginResp kicked;
    ASSERT_TRUE(victim.ReadType(MT_KickedOut, kicked))
        << "a data flood ate the kick";
    EXPECT_TRUE(victim.Finish().ok());

    EXPECT_TRUE(waitUntil([this] { return streamCount() == 1; }));
    EXPECT_EQ(1u, dao_->openLoginRows("alex").size()) << "the heir's row must be the only open one";
}

TEST_F(LoginServiceTest, AVanishedClientIsReapedWithoutALogout)
{
    // docs/issues.md issue 3: a client that dies without calling Logout used
    // to leave its handler parked on the queue forever, leaking the thread
    // and the hub entry. The 500 ms pop timeout + IsCancelled poll reaps it.
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp hello;
    ASSERT_TRUE(stream.Read(hello));
    ASSERT_EQ(1u, streamCount());
    ASSERT_EQ(1u, dao_->openLoginRows("alex").size());

    stream.Cancel(); // the client disappears; no Logout ever arrives

    EXPECT_TRUE(waitUntil([this] { return streamCount() == 0; }))
        << "hub entry leaked after the client vanished";
    EXPECT_TRUE(waitUntil([this] { return dao_->openLoginRows("alex").empty(); }))
        << "login row left open after the client vanished";
    EXPECT_GE(dao_->callCount("UpdateLogoutInfo"), 1);
}

TEST_F(LoginServiceTest, ABusyStreamToAVanishedClientIsStillReaped)
{
    // The 500 ms cancellation poll only runs when the queue goes quiet. A hub
    // that keeps handing messages to a session whose client is already gone
    // therefore kept the handler writing into a dead stream forever: the
    // timeout branch, and with it IsCancelled/UpdateLogoutInfo/DelUserIf,
    // was never reached. writer->Write() reports the dead call, and the
    // cancellation is now polled every iteration.
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp hello;
    ASSERT_TRUE(stream.Read(hello));
    ASSERT_EQ(1u, streamCount());
    ASSERT_EQ(1u, dao_->openLoginRows("alex").size());

    stream.Cancel(); // the client disappears; no Logout ever arrives

    // ...and the hub keeps producing, so a handler that only looked for
    // cancellation on an empty queue would never get around to looking
    const auto floodUntil = std::chrono::steady_clock::now() + kSettleTimeout;
    while (std::chrono::steady_clock::now() < floodUntil && streamCount() != 0)
    {
        hub_->Broadcast(std::make_shared<MsgItem>(MsgType::MT_Broadcast, "flood"));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    EXPECT_TRUE(waitUntil([this] { return streamCount() == 0; }))
        << "hub entry leaked while the stream kept producing messages";
    EXPECT_TRUE(waitUntil([this] { return dao_->openLoginRows("alex").empty(); }))
        << "login row left open while the stream kept producing messages";
}

TEST_F(LoginServiceTest, DaoExceptionsBecomeInternalInsteadOfKillingTheServer)
{
    // docs/issues.md issue 2: a mysqlplus throw escaping a handler took the
    // whole process down. It must now surface as INTERNAL on that one RPC.
    registerUser("alex", "15512345678");
    dao_->setThrowOnCalls(true);

    grpc::ClientContext ctx;
    RegisterResp registerResp;
    const grpc::Status status = stub_->Register(&ctx, makeRegisterReq("bob", "15512340000"), &registerResp);
    EXPECT_EQ(grpc::StatusCode::INTERNAL, status.error_code());
    EXPECT_EQ("internal error during register", status.error_message());
    // the message must not leak anything about the failure
    EXPECT_EQ(string::npos, status.error_message().find("mysql"));
    EXPECT_EQ(string::npos, status.error_message().find("simulated"));

    // the streaming path is the one that used to abort the process
    auto &stream = login(makeLoginReq("alex"));
    LoginResp ignored;
    bool ended = false;
    EXPECT_FALSE(stream.Read(ignored, kReadTimeout, &ended));
    EXPECT_TRUE(ended);
    EXPECT_EQ(grpc::StatusCode::INTERNAL, stream.Finish().error_code());

    // ... and the server is still serving afterwards
    dao_->setThrowOnCalls(false);
    registerUser("carol", "15512341111");
    EXPECT_TRUE(dao_->hasUser("carol"));
}

TEST_F(LoginServiceTest, AdminOpWithoutASignatureIsRejected)
{
    // the whole admin surface - kick users, rewrite config, broadcast -
    // used to run on an unauthenticated call (docs/issues.md issue 7)
    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "show", "", /*signOk=*/true, /*withToken=*/false));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));
    EXPECT_TRUE(resp.result().empty()) << "the handler ran without a signature";
}

TEST_F(LoginServiceTest, AdminOpRejectsArgumentsSwappedAfterSigning)
{
    AdminReq req = makeAdminReq("config", "set", "{\"kick_mode\":2}");
    req.set_f2("{\"kick_mode\":1}"); // signed for kick_mode 2, sent as 1
    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req2, AdminResp *out) {
            return stub_->AdminOp(ctx, req2, out);
        },
        req);
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp));

    // the command itself is covered too
    AdminReq cmdSwap = makeAdminReq("broadcast", "hello");
    cmdSwap.set_cmd("config"); // signed as broadcast, sent as config
    auto resp2 = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req2, AdminResp *out) {
            return stub_->AdminOp(ctx, req2, out);
        },
        cmdSwap);
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(resp2));
}

TEST_F(LoginServiceTest, AdminOpRejectsAStaleStamp)
{
    auto &session = BasicSession::Instance();
    const string secret = session.Secret();
    const uint64_t savedTtl = session.TtlSec();
    session.Init(secret, 3);
    struct Restore
    {
        BasicSession *s;
        string secret;
        uint64_t ttl;
        ~Restore() { s->Init(secret, ttl); }
    } restore{&session, secret, savedTtl};

    auto stale = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "show", "", true, true, /*stampAgeSec=*/10));
    EXPECT_EQ(RespCode::Auth_Failed, codeOf(stale));

    auto fresh = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "show"));
    EXPECT_EQ(RespCode::OK, codeOf(fresh));
}

TEST_F(LoginServiceTest, RegisterFailureAtAnyTableLeavesNoHalfUser)
{
    // the real Dao commits the three register inserts in one transaction;
    // whichever stage fails, no half-registered user may survive to be
    // half-logged-in later (docs/issues.md leftover)
    for (int table = 1; table <= 3; ++table)
    {
        const string user = "halfuser" + std::to_string(table);
        dao_->failRegisterAt(table);
        auto resp = call<RegisterReq, RegisterResp>(
            [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
                return stub_->Register(ctx, req, out);
            },
            makeRegisterReq(user, "1551234567" + std::to_string(table)));
        dao_->failRegisterAt(0);

        EXPECT_EQ(RespCode::Internal_DB_Error, codeOf(resp)) << "failing table " << table;
        EXPECT_FALSE(dao_->secureOf(user).has_value()) << "secure row for table " << table;
        EXPECT_FALSE(dao_->basicOf(user).has_value()) << "basic row for table " << table;
        EXPECT_FALSE(dao_->registerInfoOf(user).has_value()) << "register row for table " << table;
    }
}

TEST_F(LoginServiceTest, LosingAConcurrentRegisterRaceIsNotBlamedOnTheDatabase)
{
    // two registrations of the same name race: both pass the existence
    // checks, the unique key lets one through and the loser's insert fails
    // with rows now standing - that is Already_Registered, not a database
    // failure (the fake replays the winner: rows written, our call reports
    // failure)
    dao_->setLostRegisterRaceOnce();
    auto resp = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15512345678"));

    EXPECT_EQ(RespCode::User_Already_Registered, codeOf(resp));
    ASSERT_TRUE(dao_->secureOf("alex").has_value());

    // and the next attempt sees it through the ordinary existence check
    auto again = call<RegisterReq, RegisterResp>(
        [this](grpc::ClientContext *ctx, const RegisterReq &req, RegisterResp *out) {
            return stub_->Register(ctx, req, out);
        },
        makeRegisterReq("alex", "15512345678"));
    EXPECT_EQ(RespCode::User_Already_Registered, codeOf(again));
}

TEST_F(LoginServiceTest, StartupReconcileClosesOrphanedLoginRows)
{
    // the crash shape: a session that opened its login row and died before
    // any logout - startup reconciliation must close what no session owns
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp first;
    ASSERT_TRUE(stream.Read(first));
    ASSERT_EQ(1u, dao_->openLoginRows("alex").size());

    uint64_t closed = 99;
    ASSERT_TRUE(dao_->ReconcileOrphanedLogins(closed));
    EXPECT_EQ(1u, closed);
    EXPECT_TRUE(dao_->openLoginRows("alex").empty());

    // idempotent: a second pass finds nothing and changes nothing
    uint64_t again = 99;
    ASSERT_TRUE(dao_->ReconcileOrphanedLogins(again));
    EXPECT_EQ(0u, again);
}

TEST_F(LoginServiceTest, AdminOpRejectsUnknownCommands)
{
    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("nonsense", "a", "b"));
    EXPECT_EQ(RespCode::Invalid_Admin_Command, codeOf(resp));
}

TEST_F(LoginServiceTest, AdminConfigShowHidesTheDatabaseCredentials)
{
    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "show"));

    EXPECT_EQ(RespCode::OK, codeOf(resp));
    const json j = json::parse(resp.result());
    EXPECT_TRUE(j.contains("server"));
    EXPECT_TRUE(j.contains("admin"));
    EXPECT_EQ(int(KM_KickNew), j["admin"]["kick_mode"].get<int>());
    EXPECT_EQ("***hidden***", j["db"]["conn"]["password"].get<string>());
    EXPECT_EQ(string::npos, resp.result().find("\"p\"")); // the configured password is not echoed
}

TEST_F(LoginServiceTest, AdminConfigSetChangesTheLiveKickMode)
{
    auto set = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "set", R"({"kick_mode":1})"));
    EXPECT_EQ(RespCode::OK, codeOf(set));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());

    // out-of-range values are refused and change nothing
    auto bad = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "set", R"({"kick_mode":0})"));
    EXPECT_EQ(RespCode::Invalid_Config, codeOf(bad));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());

    auto garbage = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("config", "set", "not json"));
    EXPECT_EQ(RespCode::Invalid_Config, codeOf(garbage));
    EXPECT_EQ(KM_KickOld, Config::Instance().GetKickMode());
}

TEST_F(LoginServiceTest, AdminInspectReportsHubAndPool)
{
    registerUser("alex", "15512345678");
    auto &stream = login(makeLoginReq("alex"));
    LoginResp hello;
    ASSERT_TRUE(stream.Read(hello));

    auto resp = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("inspect"));

    EXPECT_EQ(RespCode::OK, codeOf(resp));
    const json j = json::parse(resp.result());
    EXPECT_EQ(1, j["hub"]["stream_count"].get<int>());
    EXPECT_TRUE(j["db"]["pool"].contains("pool_size"));
    EXPECT_TRUE(j["db"]["pool"].contains("borrowed_size"));
}

TEST_F(LoginServiceTest, AdminGetUserReturnsTheRecordOrANote)
{
    registerUser("alex", "15512345678");

    auto found = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("getuser", "alex"));
    EXPECT_EQ(RespCode::OK, codeOf(found));
    EXPECT_EQ("alex", json::parse(found.result())["user_name"].get<string>());

    auto missing = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("getuser", "nobody"));
    EXPECT_EQ("no such user", missing.result());
}

TEST_F(LoginServiceTest, AdminMockProducesRequestsTheServerAccepts)
{
    // this is how the demo client and README walkthroughs build requests, so
    // the mocked payloads must survive validation
    auto reg = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("mock", "register", "alex"));
    EXPECT_EQ(RespCode::OK, codeOf(reg));
    const json registerData = json::parse(reg.result());
    EXPECT_TRUE(registerData.contains("sign"));
    EXPECT_TRUE(registerData.contains("phone_number"));

    auto loginData = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("mock", "login", "alex"));
    EXPECT_EQ(RespCode::OK, codeOf(loginData));
    EXPECT_TRUE(json::parse(loginData.result()).contains("login_type"));

    // user names are vetted before the generators run
    auto bad = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("mock", "login", "not a user name"));
    EXPECT_EQ(RespCode::Invalid_Subcommand_Or_Data, codeOf(bad));

    // an unknown mock subcommand must be reported, not silently accepted
    auto unknown = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("mock", "nope", "alex"));
    EXPECT_EQ(RespCode::Invalid_Subcommand_Or_Data, codeOf(unknown));
}

TEST_F(LoginServiceTest, TwoUsersMayBeConnectedAtTheSameTime)
{
    registerUser("alex", "15512345678");
    registerUser("bob", "15512340000");

    auto &alex = login(makeLoginReq("alex"));
    auto &bob = login(makeLoginReq("bob", ST_iOS));
    LoginResp a, b;
    ASSERT_TRUE(alex.Read(a));
    ASSERT_TRUE(bob.Read(b));
    EXPECT_EQ(2u, streamCount());

    // one user logging out must not disturb the other
    call<LogoutReq, LogoutResp>(
        [this](grpc::ClientContext *ctx, const LogoutReq &req, LogoutResp *out) {
            return stub_->Logout(ctx, req, out);
        },
        makeLogoutReq("alex"));
    LoginResp last;
    ASSERT_TRUE(alex.Read(last));
    EXPECT_EQ(uint32_t(MT_Logout), last.messages(0).msg_type());
    EXPECT_TRUE(waitUntil([this] { return streamCount() == 1; }));

    auto broadcast = call<AdminReq, AdminResp>(
        [this](grpc::ClientContext *ctx, const AdminReq &req, AdminResp *out) {
            return stub_->AdminOp(ctx, req, out);
        },
        makeAdminReq("broadcast", "only bob"));
    EXPECT_EQ(RespCode::OK, codeOf(broadcast));

    LoginResp forBob;
    ASSERT_TRUE(bob.Read(forBob));
    EXPECT_EQ("only bob", forBob.messages(0).content());
}

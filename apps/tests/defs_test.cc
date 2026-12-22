// Tests for apps/login/defs.hpp: the response-code helpers every RPC handler
// stamps into its header, the message-type predicates that decide whether a
// streamed message ends a session, and the json conversions used to hand
// user records to clients/admin.

#include <string>

#include <gtest/gtest.h>

#include "apps/3rd/json.hpp"
#include "apps/login/defs.hpp"

using nlohmann::json;
using std::string;
using namespace login;

TEST(DefsTest, Code2MsgHumanizesTheEnumName)
{
    EXPECT_EQ("ok", code2Msg(RespCode::OK));
    EXPECT_EQ("invalid header request", code2Msg(RespCode::Invalid_Header_Request));
    EXPECT_EQ("user already registered", code2Msg(RespCode::User_Already_Registered));
    EXPECT_EQ("user already logged in", code2Msg(RespCode::User_Already_Logged_In));
    EXPECT_EQ("user not found", code2Msg(RespCode::User_Not_Found));
    EXPECT_EQ("internal db error", code2Msg(RespCode::Internal_DB_Error));
    EXPECT_EQ("invalid admin command", code2Msg(RespCode::Invalid_Admin_Command));
}

TEST(DefsTest, SetCommonHeaderRespFillsCodeAndMessage)
{
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::User_Not_Found);
    EXPECT_EQ(uint32_t(RespCode::User_Not_Found), header.code());
    EXPECT_EQ("user not found", header.message());

    // a reused header must be fully overwritten, not merged into
    SetCommonHeaderResp(header, RespCode::OK);
    EXPECT_EQ(0u, header.code());
    EXPECT_EQ("ok", header.message());
}

TEST(DefsTest, SetAdminRespFillsTheNestedHeader)
{
    AdminResp resp;
    SetAdminResp(&resp, RespCode::Invalid_Admin_Command);
    EXPECT_EQ(uint32_t(RespCode::Invalid_Admin_Command), resp.header().code());
    EXPECT_EQ("invalid admin command", resp.header().message());

    SetAdminResp(&resp, RespCode::OK);
    EXPECT_EQ(0u, resp.header().code());
    EXPECT_EQ("ok", resp.header().message());
}

TEST(DefsTest, IsValidMsgTypeBounds)
{
    EXPECT_TRUE(IsValidMsgType(MT_Init));
    EXPECT_TRUE(IsValidMsgType(MT_LoginSucceed));
    EXPECT_TRUE(IsValidMsgType(MT_UserInfo));
    EXPECT_TRUE(IsValidMsgType(MT_Logout));
    EXPECT_TRUE(IsValidMsgType(MT_KickedOut));
    EXPECT_TRUE(IsValidMsgType(MT_Broadcast));
    EXPECT_EQ(MT_Count - 1, MT_Broadcast); // last valid value

    EXPECT_FALSE(IsValidMsgType(MT_Count));
    EXPECT_FALSE(IsValidMsgType(static_cast<MsgType>(-1)));
    EXPECT_FALSE(IsValidMsgType(static_cast<MsgType>(9999)));
}

TEST(DefsTest, IsValidLoginTypeEndsTheStreamOnLogoutAndKick)
{
    // these keep the stream open
    EXPECT_TRUE(IsValidLoginType(MT_LoginSucceed));
    EXPECT_TRUE(IsValidLoginType(MT_UserInfo));
    EXPECT_TRUE(IsValidLoginType(MT_Broadcast));

    // these are the two the handler treats as "session over": it writes the
    // logout row and drops the hub entry
    EXPECT_FALSE(IsValidLoginType(MT_Logout));
    EXPECT_FALSE(IsValidLoginType(MT_KickedOut));

    // and anything invalid is not a login either
    EXPECT_FALSE(IsValidLoginType(MT_Count));
}

TEST(DefsTest, UserBasicInfoJsonRoundTrip)
{
    UserBasicInfo in;
    in.userName = "alex";
    in.userNick = "Alex";
    in.gender = 2;
    in.avatar = "a.png";
    in.signature = "hi";

    const json j = in;
    EXPECT_EQ("alex", j["user_name"]);
    EXPECT_EQ("Alex", j["user_nick"]);
    EXPECT_EQ(2, j["gender"]);

    const auto out = j.get<UserBasicInfo>();
    EXPECT_EQ(in.userName, out.userName);
    EXPECT_EQ(in.userNick, out.userNick);
    EXPECT_EQ(in.gender, out.gender);
    EXPECT_EQ(in.avatar, out.avatar);
    EXPECT_EQ(in.signature, out.signature);
}

TEST(DefsTest, UserSecureInfoJsonObscuresSecrets)
{
    UserSecureInfo in;
    in.userName = "alex";
    in.phoneNumber = "15512345678";
    in.passwd = "e10adc3949ba59abbe56e057f20f883e";
    in.status = US_Init;

    const json j = in;
    EXPECT_EQ("xxxx", j["passwd"]);
    EXPECT_EQ("alex", j["user_name"]);
    EXPECT_EQ(0u, j["status"]);
    // the middle four digits are masked, and the real hash never leaks
    EXPECT_EQ(string::npos, j.dump().find("e10adc39"));
    EXPECT_EQ(string::npos, j["phone_number"].get<string>().find("1234"));
    EXPECT_EQ("155xxxx5678", j["phone_number"]);
}

TEST(DefsTest, UserLoginInfoJsonRoundTrip)
{
    UserLoginInfo in;
    in.userName = "alex";
    in.systemType = ST_Android;
    in.deviceType = DT_Apple_Init + 3;
    in.channelType = CT_App_Store;
    in.deviceName = "phone";
    in.deviceID = "abc123";
    in.IP = "127.0.0.1";
    in.loginTime = 1589932232;
    in.logoutTime = 1589932999;

    const json j = in;
    const auto out = j.get<UserLoginInfo>();
    EXPECT_EQ(in.userName, out.userName);
    EXPECT_EQ(in.systemType, out.systemType);
    EXPECT_EQ(in.deviceType, out.deviceType);
    EXPECT_EQ(in.channelType, out.channelType);
    EXPECT_EQ(in.deviceName, out.deviceName);
    EXPECT_EQ(in.deviceID, out.deviceID);
    EXPECT_EQ(in.IP, out.IP);
    // to_json does not carry login_time/logout_time; documented by omission
    EXPECT_FALSE(j.contains("login_time"));
    EXPECT_FALSE(j.contains("logout_time"));
}

TEST(DefsTest, JsonFromMissingKeyThrowsInsteadOfSilentlyDefaulting)
{
    // the conversions use j.at(), so a truncated payload is an exception the
    // RPC wrappers turn into INTERNAL rather than a half-filled record
    EXPECT_THROW(json::parse(R"({"user_name":"alex"})").get<UserBasicInfo>(), json::exception);
    EXPECT_THROW(json::parse(R"({"user_name":"alex"})").get<UserSecureInfo>(), json::exception);
    EXPECT_NO_THROW(json::parse(R"({"user_name":"alex","user_nick":"n","gender":1,"avatar":"a","signature":"s"})")
                            .get<UserBasicInfo>());
}

TEST(DefsTest, LoginSucceedRespJsonRoundTrip)
{
    LoginSucceedResp in{"some-token"};
    const json j = in;
    EXPECT_EQ("some-token", j["token"]);
    EXPECT_EQ("some-token", j.get<LoginSucceedResp>().token);
}

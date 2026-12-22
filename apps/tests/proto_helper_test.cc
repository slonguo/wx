// Tests for apps/login/proto_helper.cc and apps/login/session.hpp: the
// request signatures, the session token format, and the mock payload
// generators the admin `mock` command and login_client feed to the server.

#include <cstdint>
#include <string>

#include <gtest/gtest.h>
#include <google/protobuf/util/json_util.h>

#include "apps/3rd/json.hpp"
#include "apps/3rd/md5.hpp"
#include "apps/login/defs.hpp"
#include "apps/login/proto_helper.hpp"
#include "apps/login/session.hpp"
#include "apps/utils/strings.hpp"
#include "apps/utils/time.hpp"

using nlohmann::json;
using std::string;
using namespace login;

using google::protobuf::util::JsonStringToMessage;
using google::protobuf::util::JsonParseOptions;

namespace
{

// the client side of the signature: md5 over the concatenated public fields
string registerSign(const RegisterReq &req)
{
    return joyee::md5(toString(req.header()) + req.phone_number() + toString(req.device_info()));
}

string loginSign(const LoginReq &req)
{
    return joyee::md5(toString(req.header()) + std::to_string(req.login_type()) +
                      toString(req.device_info()));
}

void fillDevice(DeviceInfo *device, uint32_t sysType = ST_Android)
{
    device->set_system_type(sysType);
    device->set_device_type(DT_Apple_Init + 7);
    device->set_channel_type(CT_Google_Play);
    device->set_device_name("pixel");
    device->set_device_id("device-id-0123456789");
}

CommonHeaderReq makeHeader(const string &userName, const string &token)
{
    CommonHeaderReq header;
    header.set_user_name(userName);
    header.set_token(token);
    header.set_stamp(utils::NowSec());
    return header;
}

RegisterReq makeRegisterReq(const string &userName)
{
    RegisterReq req;
    *req.mutable_header() = makeHeader(userName, joyee::md5("tok-" + userName) + joyee::md5("salt"));
    req.set_phone_number("15512345678");
    fillDevice(req.mutable_device_info());
    req.set_sign(registerSign(req));
    return req;
}

LoginReq makeLoginReq(const string &userName, uint32_t sysType = ST_Android)
{
    LoginReq req;
    *req.mutable_header() = makeHeader(userName, BasicSession::Instance().genToken(userName, sysType));
    req.set_login_type(LT_Session);
    fillDevice(req.mutable_device_info(), sysType);
    req.set_sign(loginSign(req));
    return req;
}

template <typename Msg>
Msg fromJson(const string &text)
{
    Msg msg;
    JsonParseOptions options;
    options.ignore_unknown_fields = true;
    const auto status = JsonStringToMessage(text, &msg, options);
    EXPECT_TRUE(status.ok()) << status.ToString() << " for json: " << text;
    return msg;
}

} // namespace

TEST(ProtoHelperTest, ToStringMatchesTheSignedFieldLayout)
{
    DeviceInfo device;
    fillDevice(&device, ST_iOS);
    EXPECT_EQ(std::to_string(int(ST_iOS)) + std::to_string(int(DT_Apple_Init + 7)) +
                  std::to_string(int(CT_Google_Play)) + "pixel" + "device-id-0123456789",
              toString(device));

    const CommonHeaderReq header = makeHeader("alex", "abc123");
    EXPECT_EQ("alexabc123" + std::to_string(header.stamp()), toString(header));

    // the sign is over exactly these concatenations, so a field added to
    // toString without being reflected in the sign (or vice versa) silently
    // widens what an attacker may change - pin the layout with literals
    RegisterReq req;
    *req.mutable_header() = makeHeader("alex", "abc123");
    req.set_phone_number("15512345678");
    fillDevice(req.mutable_device_info(), ST_Android);
    req.set_sign(joyee::md5(req.header().user_name() + req.header().token() +
                             std::to_string(req.header().stamp()) + req.phone_number() +
                             std::to_string(int(ST_Android)) + std::to_string(int(DT_Apple_Init + 7)) +
                             std::to_string(int(CT_Google_Play)) + "pixel" + "device-id-0123456789"));
    EXPECT_TRUE(validRegisterReq(&req));
}

TEST(ProtoHelperTest, ValidRegisterReqAcceptsAGoodSignature)
{
    const RegisterReq req = makeRegisterReq("alex");
    EXPECT_TRUE(validRegisterReq(&req));
}

TEST(ProtoHelperTest, ValidRegisterReqRejectsATamperedSignature)
{
    RegisterReq req = makeRegisterReq("alex");
    string bad = req.sign();
    bad.back() = bad.back() == 'a' ? 'b' : 'a';
    req.set_sign(bad);
    EXPECT_FALSE(validRegisterReq(&req));
}

TEST(ProtoHelperTest, ValidRegisterReqDetectsWhichFieldsTheSignCovers)
{
    // phone number and device fields are inside the sign: changing one
    // without re-signing must be caught
    RegisterReq req = makeRegisterReq("alex");
    req.set_phone_number("15500000000");
    EXPECT_FALSE(validRegisterReq(&req));

    req = makeRegisterReq("alex");
    req.mutable_device_info()->set_device_id("someone-elses-device");
    EXPECT_FALSE(validRegisterReq(&req));

    // the user name is covered too (it is part of the header string)
    req = makeRegisterReq("alex");
    req.mutable_header()->set_user_name("bob");
    EXPECT_FALSE(validRegisterReq(&req));
}

TEST(SessionTest, TokenRoundTripsThroughDecodeSession)
{
    const uint64_t stamp = 1589932232432ULL;
    const string token = BasicSession::Instance().genToken("alex", ST_Android, stamp);

    string dest;
    ASSERT_TRUE(BasicSession::Instance().decodeSession(token, "alex", dest));
    EXPECT_EQ(std::to_string(int(ST_Android)) + std::to_string(stamp), dest);
}

TEST(SessionTest, DecodeSessionFailsForAnotherUser)
{
    const string token = BasicSession::Instance().genToken("alex", ST_Android, 1589932232432ULL);
    string dest;
    EXPECT_FALSE(BasicSession::Instance().decodeSession(token, "bob", dest));
}

TEST(SessionTest, DecodeSessionFailsForGarbageTokens)
{
    string dest;
    EXPECT_FALSE(BasicSession::Instance().decodeSession("", "alex", dest));
    EXPECT_FALSE(BasicSession::Instance().decodeSession("not-a-token", "alex", dest));
    EXPECT_FALSE(BasicSession::Instance().decodeSession(string(64, 'z'), "alex", dest));
}

TEST(SessionTest, TokensForTheSameUserAreDistinctPerTimestamp)
{
    const string a = BasicSession::Instance().genToken("alex", ST_Android, 1589932232432ULL);
    const string b = BasicSession::Instance().genToken("alex", ST_Android, 1589932232433ULL);
    EXPECT_NE(a, b);
}

TEST(ProtoHelperTest, ValidHeaderReqAcceptsAServerMintedToken)
{
    const string token = BasicSession::Instance().genToken("alex", ST_PC, 1589932232432ULL);
    const CommonHeaderReq header = makeHeader("alex", token);

    string dest;
    ASSERT_TRUE(validHeaderReq(header, dest));
    EXPECT_EQ(std::to_string(int(ST_PC)) + "1589932232432", dest);
}

TEST(ProtoHelperTest, ValidHeaderReqRejectsForeignAndForgedTokens)
{
    const string token = BasicSession::Instance().genToken("alex", ST_PC, 1589932232432ULL);

    string dest;
    EXPECT_FALSE(validHeaderReq(makeHeader("bob", token), dest));
    EXPECT_FALSE(validHeaderReq(makeHeader("alex", ""), dest));
    EXPECT_FALSE(validHeaderReq(makeHeader("alex", "0123456789abcdef"), dest));
}

TEST(ProtoHelperTest, ValidLoginReqAcceptsAGoodRequest)
{
    const LoginReq req = makeLoginReq("alex");
    EXPECT_TRUE(validLoginReq(&req));
}

TEST(ProtoHelperTest, ValidLoginReqRejectsTampering)
{
    LoginReq req = makeLoginReq("alex");
    string bad = req.sign();
    bad.back() = bad.back() == 'a' ? 'b' : 'a';
    req.set_sign(bad);
    EXPECT_FALSE(validLoginReq(&req));

    // sign valid, token not
    req = makeLoginReq("alex");
    *req.mutable_header() = makeHeader("alex", "garbage-token");
    req.set_sign(loginSign(req)); // re-signed, so only the token can fail it
    EXPECT_FALSE(validLoginReq(&req));

    // bob's token presented as alex: the token decodes under bob's key only
    req = makeLoginReq("alex");
    *req.mutable_header() = makeHeader("alex", BasicSession::Instance().genToken("bob", ST_Android));
    req.set_sign(loginSign(req));
    EXPECT_FALSE(validLoginReq(&req));

    // ... and bob really can use it (sanity check on the case above)
    req = makeLoginReq("bob");
    *req.mutable_header() = makeHeader("bob", BasicSession::Instance().genToken("bob", ST_Android));
    req.set_sign(loginSign(req));
    EXPECT_TRUE(validLoginReq(&req));
}

TEST(ProtoHelperTest, ISSUE1_ATokenCanBeForgedWithNothingButTheUserName)
{
    // Not an assertion we are proud of. No secret enters a token
    // (src = systemType + timestamp, key = the public user name), so anyone
    // who knows a user name can mint a token validLoginReq accepts for an
    // arbitrary timestamp - i.e. impersonate that user. The test pins today's
    // behaviour on purpose so that fixing docs/issues.md issue 1 shows up as
    // THIS test failing; invert it (EXPECT_FALSE) when real authentication
    // and a server-side secret land.
    const string victim = "victim";
    const string forged = BasicSession::Instance().genToken(victim, ST_iOS, 1589932232432ULL);

    LoginReq req;
    *req.mutable_header() = makeHeader(victim, forged);
    req.set_login_type(LT_Password);
    fillDevice(req.mutable_device_info(), ST_iOS);
    req.set_sign(loginSign(req));

    EXPECT_TRUE(validLoginReq(&req));
}

TEST(ProtoHelperTest, MockRegisterDataIsAcceptedByTheServerSideChecks)
{
    const string data = mockRegisterData("alex");
    const json j = json::parse(data);

    EXPECT_TRUE(j.contains("header"));
    EXPECT_TRUE(j.contains("phone_number"));
    EXPECT_TRUE(j.contains("device_info"));
    EXPECT_TRUE(j.contains("sign"));
    EXPECT_EQ("alex", j["header"]["user_name"]);
    const string phone = j["phone_number"].get<string>();
    EXPECT_EQ("155", phone.substr(0, 3));
    EXPECT_EQ(11u, phone.size());

    const RegisterReq req = fromJson<RegisterReq>(data);
    EXPECT_TRUE(validRegisterReq(&req));
}

TEST(ProtoHelperTest, MockLoginDataIsAcceptedByTheServerSideChecks)
{
    const string data = mockLoginData("alex");
    const json j = json::parse(data);
    EXPECT_EQ("alex", j["header"]["user_name"]);
    EXPECT_TRUE(j.contains("login_type"));
    EXPECT_TRUE(j.contains("device_info"));

    const LoginReq req = fromJson<LoginReq>(data);
    EXPECT_TRUE(validLoginReq(&req));
}

TEST(ProtoHelperTest, MockLogoutAndUpdateDataCarryUsableHeaders)
{
    const LogoutReq logout = fromJson<LogoutReq>(mockLogoutData("alex"));
    string dest;
    EXPECT_TRUE(validHeaderReq(logout.header(), dest));
    EXPECT_EQ("alex", logout.header().user_name());

    const UpdateBasicInfoReq update = fromJson<UpdateBasicInfoReq>(mockUpdateData("alex"));
    EXPECT_TRUE(validHeaderReq(update.header(), dest));
    EXPECT_EQ("alex", update.info().user_name());
    EXPECT_FALSE(update.info().avatar().empty());
    EXPECT_FALSE(update.info().user_nick().empty());
}

TEST(ProtoHelperTest, MockDataForDifferentUsersCarryTheirUserName)
{
    EXPECT_EQ("bob", json::parse(mockLoginData("bob"))["header"]["user_name"].get<string>());
    EXPECT_EQ("carol", json::parse(mockRegisterData("carol"))["header"]["user_name"].get<string>());
}

TEST(ProtoHelperTest, MockDataStaysWithinTheEnumsTheServerKnows)
{
    // utils::randInt is inclusive on *both* ends, so a generator that handed
    // it a *_Count sentinel as the upper bound produced system_type /
    // channel_type / login_type values with no enumerator behind them.
    for (int i = 0; i < 300; ++i)
    {
        const json login = json::parse(mockLoginData("alex"));
        const json &device = login["device_info"];
        EXPECT_GT(device["system_type"].get<int>(), ST_Unknown);
        EXPECT_LT(device["system_type"].get<int>(), ST_Count);
        EXPECT_GT(device["device_type"].get<int>(), DT_Unknown);
        EXPECT_LT(device["device_type"].get<int>(), DT_Count);
        EXPECT_GT(device["channel_type"].get<int>(), CT_Unknown);
        EXPECT_LT(device["channel_type"].get<int>(), CT_Count);
        EXPECT_GT(login["login_type"].get<int>(), LT_Unknown);
        EXPECT_LT(login["login_type"].get<int>(), LT_Count);

        const json regDevice = json::parse(mockRegisterData("alex"))["device_info"];
        EXPECT_GT(regDevice["system_type"].get<int>(), ST_Unknown);
        EXPECT_LT(regDevice["system_type"].get<int>(), ST_Count);
        EXPECT_GT(regDevice["channel_type"].get<int>(), CT_Unknown);
        EXPECT_LT(regDevice["channel_type"].get<int>(), CT_Count);
    }
}

TEST(ProtoHelperTest, ValidRegisterFieldsChecksNamesAndPhonesAgainstTheSchema)
{
    auto fieldsOk = [](const string &name, const string &phone) {
        RegisterReq req = makeRegisterReq("alex");
        req.mutable_header()->set_user_name(name);
        req.set_phone_number(phone);
        return validRegisterFields(&req);
    };

    EXPECT_TRUE(fieldsOk("alex", "15512345678"));
    EXPECT_TRUE(fieldsOk(utils::randGenAlpha(16), "15512345678")); // varchar(16) fits

    EXPECT_FALSE(fieldsOk("", "15512345678"));                       // not vacuously legal
    EXPECT_FALSE(fieldsOk(utils::randGenAlpha(17), "15512345678"));   // varchar(16)
    EXPECT_FALSE(fieldsOk("user-1", "15512345678"));                  // not alnum
    EXPECT_FALSE(fieldsOk(string("us\xC3\xA9r"), "15512345678"));     // high bytes
    EXPECT_FALSE(fieldsOk("alex", ""));
    EXPECT_FALSE(fieldsOk("alex", "1551234567"));                     // char(11)
    EXPECT_FALSE(fieldsOk("alex", "155123456789"));
    EXPECT_FALSE(fieldsOk("alex", "1551234567a"));
}

TEST(ProtoHelperTest, ValidRegisterReqRejectsMalformedFieldsEvenWithAGoodSign)
{
    // the signature only proves the fields were not tampered with; it says
    // nothing about them being well formed, so the two checks are separate
    RegisterReq req = makeRegisterReq("alex");
    ASSERT_TRUE(validRegisterReq(&req));

    req.set_phone_number("123");
    req.set_sign(registerSign(req)); // honestly signed nonsense
    EXPECT_FALSE(validRegisterReq(&req));

    RegisterReq blank = makeRegisterReq("alex");
    blank.mutable_header()->clear_user_name();
    blank.set_sign(registerSign(blank));
    EXPECT_FALSE(validRegisterReq(&blank));
}

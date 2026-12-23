// Tests for apps/login/proto_helper.cc and apps/login/session.hpp: the
// request signatures, the session token format, and the mock payload
// generators the admin `mock` command and login_client feed to the server.

#include <cstdint>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <google/protobuf/descriptor.h>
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

// the client side of the signature: HMAC over the concatenated public
// fields. The tests stand on the trusted side - they hold the auth secret,
// which is exactly what an attacker no longer has (docs/issues.md issue 1)
string registerSign(const RegisterReq &req)
{
    return BasicSession::Instance().Sign(
        toString(req.header()) + req.phone_number() + toString(req.device_info()));
}

string loginSign(const LoginReq &req)
{
    return BasicSession::Instance().Sign(toString(req.header()) + std::to_string(req.login_type()) +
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
    req.set_sign(BasicSession::Instance().Sign(
        req.header().user_name() + req.header().token() +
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

    // decoding needs the server secret - the user name used to be the key
    string dest;
    ASSERT_TRUE(BasicSession::Instance().decodeSession(
        token, BasicSession::Instance().Secret(), dest));
    EXPECT_EQ("alex|" + std::to_string(int(ST_Android)) + "|" + std::to_string(stamp), dest);
}

TEST(SessionTest, DecodeSessionFailsForAnotherUser)
{
    // the user name is no longer the key, so decoding under any user name
    // fails - here explicitly for the victim's own name, which used to work
    const string token = BasicSession::Instance().genToken("alex", ST_Android, 1589932232432ULL);
    string dest;
    EXPECT_FALSE(BasicSession::Instance().decodeSession(token, "alex", dest));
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
    // minted now: the header stamp is also now, and ValidToken checks both
    // the request's freshness **and** the token's own age
    const string token = BasicSession::Instance().genToken("alex", ST_PC);
    const CommonHeaderReq header = makeHeader("alex", token);

    string dest;
    ASSERT_TRUE(validHeaderReq(header, dest));
    // the payload carries the user name too - the token belongs to whom it
    // was issued to, it is not a bearer credential
    EXPECT_EQ("alex|" + std::to_string(int(ST_PC)) + "|", dest.substr(0, dest.rfind('|') + 1));
}

TEST(SessionTest, ATokenIssuedBeforeTheTTLIsRefusedEvenWithAFreshStamp)
{
    // the header stamp is caller-chosen and logout/update carry no request
    // sign - if the token's embedded issue time were not checked, a stolen
    // token replayed with stamp=now would never expire (issue 1 review)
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

    const uint64_t tenSecAgoMs = utils::NowMilliSec() - 10000;
    const string aged = session.genToken("alex", ST_Android, tenSecAgoMs);
    const uint64_t now = utils::NowSec();

    // the request looks young; the token is old
    EXPECT_FALSE(session.ValidToken(aged, "alex", now));

    // freshly minted passes under the very same stamp - it is the token's
    // age that was refused, not the stamp
    EXPECT_TRUE(session.ValidToken(session.genToken("alex", ST_Android), "alex", now));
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

TEST(ProtoHelperTest, RedactCredentialsForLogStripsTokensAtAnyDepth)
{
    // tokens are credentials since the HMAC work; what reaches the log may
    // not be replayable (docs/issues.md issue 1). The password-login branch
    // carries md5(password) in the same header.token field.
    LoginReq req = makeLoginReq("alex");
    ASSERT_FALSE(req.header().token().empty());

    redactCredentialsForLog(&req);

    EXPECT_TRUE(req.header().token().empty());
    // the shape of the request survives - only the keys are gone
    EXPECT_EQ("alex", req.header().user_name());
    EXPECT_FALSE(req.sign().empty());
    EXPECT_FALSE(req.device_info().device_name().empty());
}

TEST(ProtoHelperTest, CredentialNamedFieldsStayWithinTheRedactionScheme)
{
    // the redactor clears string fields named "token" (repeated included)
    // and recurses into singular messages. Any credential-shaped field a
    // future proto change puts **outside** that reach must fail here rather
    // than leak into the log quietly.
    // "sign" is deliberately not credentialish on its own: a stale sign
    // without its (cleared) token replays nothing.
    using google::protobuf::Descriptor;
    using google::protobuf::FieldDescriptor;

    std::vector<const Descriptor *> stack{
        RegisterReq::descriptor(),   RegisterResp::descriptor(),
        LoginReq::descriptor(),      LoginResp::descriptor(),
        LogoutReq::descriptor(),     LogoutResp::descriptor(),
        UpdateBasicInfoReq::descriptor(), UpdateBasicInfoResp::descriptor(),
        AdminReq::descriptor(),      AdminResp::descriptor(),
    };
    std::set<const Descriptor *> seen;
    std::vector<string> violations;
    while (!stack.empty())
    {
        const Descriptor *d = stack.back();
        stack.pop_back();
        if (!seen.insert(d).second)
        {
            continue;
        }
        for (int i = 0; i < d->field_count(); ++i)
        {
            const FieldDescriptor *f = d->field(i);
            const string n(f->name());
            const bool credentialish = n.find("token") != string::npos ||
                                       n.find("secret") != string::npos ||
                                       n.find("password") != string::npos ||
                                       n.find("passwd") != string::npos ||
                                       n.find("credential") != string::npos;
            if (!credentialish)
            {
                if (f->cpp_type() == FieldDescriptor::CPPTYPE_MESSAGE)
                {
                    stack.push_back(f->message_type());
                }
                continue;
            }
            const string path = string(d->full_name()) + "." + n;
            if (f->cpp_type() == FieldDescriptor::CPPTYPE_MESSAGE)
            {
                violations.push_back(path + ": credential-named MESSAGE field - the "
                                       "redactor cannot recurse into repeated messages; "
                                       "extend it and this test together");
            }
            else if (n != "token")
            {
                violations.push_back(path + ": credential-named string the redactor "
                                       "does not clear by name");
            }
        }
    }
    std::ostringstream joined;
    for (const auto &v : violations)
    {
        joined << "\n  " << v;
    }
    EXPECT_TRUE(violations.empty()) << "credential-named fields outside the redaction scheme:"
                                    << joined.str();
}

TEST(ProtoHelperTest, ValidAdminReqRoundTripsAndRejectsTampering)
{
    const uint64_t stamp = utils::NowSec();
    AdminReq req;
    req.set_cmd("config");
    req.set_f1("show");
    req.mutable_header()->set_stamp(stamp);
    req.mutable_header()->set_token(adminSign(req.cmd(), req.f1(), req.f2(), stamp));
    EXPECT_TRUE(validAdminReq(&req));

    // no signature at all
    AdminReq bare = req;
    bare.mutable_header()->clear_token();
    EXPECT_FALSE(validAdminReq(&bare));

    // signed, then the command swapped
    AdminReq swapped = req;
    swapped.set_cmd("broadcast");
    EXPECT_FALSE(validAdminReq(&swapped));

    // signed under a stale stamp (the singleton TTL is 24h - go out of range)
    AdminReq stale = req;
    stale.mutable_header()->set_stamp(stamp - 25 * 3600);
    EXPECT_FALSE(validAdminReq(&stale));
}

TEST(ProtoHelperTest, ValidLoginReqRejectsTampering)
{
    LoginReq req = makeLoginReq("alex");
    string bad = req.sign();
    bad.back() = bad.back() == 'a' ? 'b' : 'a';
    req.set_sign(bad);
    EXPECT_FALSE(validLoginReq(&req));

    // sign valid, token not: token verification no longer lives in
    // validLoginReq (doLogin branches it per login_type), so the honestly
    // signed request passes here and the token fails on its own gate
    req = makeLoginReq("alex");
    *req.mutable_header() = makeHeader("alex", "garbage-token");
    req.set_sign(loginSign(req)); // re-signed, so only the token can fail it
    EXPECT_TRUE(validLoginReq(&req));
    string dest;
    EXPECT_FALSE(validHeaderReq(req.header(), dest));

    // bob's token presented under alex: sign covers these exact bytes (the
    // attacker with the secret can sign anything), but the token payload is
    // bound to bob
    req = makeLoginReq("alex");
    *req.mutable_header() = makeHeader("alex", BasicSession::Instance().genToken("bob", ST_Android));
    req.set_sign(loginSign(req));
    EXPECT_TRUE(validLoginReq(&req));
    EXPECT_FALSE(validHeaderReq(req.header(), dest));

    // ... and bob really can use it (sanity check on the case above)
    req = makeLoginReq("bob");
    *req.mutable_header() = makeHeader("bob", BasicSession::Instance().genToken("bob", ST_Android));
    req.set_sign(loginSign(req));
    EXPECT_TRUE(validHeaderReq(req.header(), dest));
}

TEST(ProtoHelperTest, ATokenCannotBeForgedWithNothingButTheUserName)
{
    // The inverted pin of docs/issues.md issue 1. The token used to be
    // md5(payload + user_name) - public information on both sides - and
    // this test deliberately asserted the forgery was ACCEPTED, so that
    // fixing issue 1 would show up here. Fixed 2026-12-22: tokens are keyed
    // with the server secret, so the best an attacker holding nothing but
    // the user name can do is reproduce the old scheme - and that token is
    // now refused.
    const string victim = "victim";
    const string attackerToken =
        utils::encode(victim + std::to_string(int(ST_iOS)) + "1589932232432", victim);

    CommonHeaderReq header = makeHeader(victim, attackerToken);
    string dest;
    EXPECT_FALSE(validHeaderReq(header, dest));

    LoginReq req;
    *req.mutable_header() = header;
    req.set_login_type(LT_Session);
    fillDevice(req.mutable_device_info(), ST_iOS);
    req.set_sign(loginSign(req));
    EXPECT_TRUE(validLoginReq(&req)); // the sign is honest - the token is the forgery
    // (the service refuses it with Auth_Failed; see login_service_test)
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

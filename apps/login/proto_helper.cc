#include "proto_helper.hpp"
#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include "apps/utils/time.hpp"
#include "apps/utils/strings.hpp"
#include "apps/3rd/md5.hpp"
#include "defs.hpp"
#include "session.hpp"

namespace login
{

using login::BasicSession;

auto ts = [](uint64_t v) -> string { return std::to_string(v); };

namespace
{
// Bounds taken from confs/login_db.sql: user_name is varchar(16) in every
// table and phone_number is char(11) (86-country numbers only, per the
// column comment). The Dao splices both straight into SQL text, so they are
// checked here instead of being trusted downstream.
constexpr size_t kMaxUserNameLen = 16;
constexpr size_t kPhoneLen = 11;
} // namespace

json mockHeader(string userName, string &src)
{
    uint64_t stamp = utils::NowSec();
    // randInt is inclusive on both ends: the upper bound must be the last
    // real enumerator, never the *_Count sentinel, or the mock request
    // carries a system_type the server has no name for
    int sysType = utils::randInt(login::ST_Unknown + 1, login::ST_Count - 1);
    // the token's issue time is **milliseconds** (ValidToken reads it back
    // out for the age check); the header stamp is seconds. Passing the
    // seconds stamp here - which the unparsed payload used to hide - would
    // mint a token that reads as issued in 1970
    string token = BasicSession::Instance().genToken(userName, sysType, utils::NowMilliSec());

    json j = {
        {"user_name", userName},
        {"token", token},
        {"stamp", stamp},
    };

    src = userName + token + ts(stamp);
    return j;
}

json mockRegisterHeader(string userName, string &phone, string &headerS)
{
    uint64_t stamp = utils::NowSec();
    string s1 = utils::randGenNumStr(4);
    string s2 = utils::randGenNumStr(4);
    phone = "155" + s1 + s2;
    string token = joyee::md5(s1) + joyee::md5(s2);
    headerS = userName + token + ts(stamp);

    json j = {
        {"user_name", userName},
        {"token", token},
        {"stamp", stamp},
    };
    return j;
}

json mockDevice(string &src)
{
    int sysType = utils::randInt(login::ST_Unknown + 1, login::ST_Count - 1);
    int devType = utils::randInt(login::DT_Unknown + 1000, login::DT_Count - 1);
    int chanType = utils::randInt(login::CT_Unknown + 1, login::CT_Count - 1);
    string devName = utils::randGenAlphaLowerCase(6);
    string devID = utils::randGenAlphaLowerCase(64);
    json j = {
        {"system_type", sysType},
        {"device_type", devType},
        {"channel_type", chanType},
        {"device_name", devName},
        {"device_id", devID},
    };
    src = ts(sysType) + ts(devType) + ts(chanType) + devName + devID;
    return j;
}

string mockRegisterData(string userName)
{

    string headerS, deviceS, phoneNumber;
    json headerJ = mockRegisterHeader(userName, phoneNumber, headerS);
    json deviceJ = mockDevice(deviceS);

    string sign = BasicSession::Instance().Sign(headerS + phoneNumber + deviceS);
    json j = {
        {"header", headerJ},
        {"phone_number", phoneNumber},
        {"device_info", deviceJ},
        {"sign", sign},
    };

    return j.dump();
}

string mockLoginData(string userName)
{
    // deliberately LT_Session: the mock logs in with a real session token,
    // which only the server (RegisterResp.token) or a holder of the auth
    // secret can mint. The old random login_type made the mock's meaning
    // drift with the enum.
    string headerS, deviceS;
    json headerJ = mockHeader(userName, headerS);
    json deviceJ = mockDevice(deviceS);
    int loginType = login::LT_Session;
    string sign = BasicSession::Instance().Sign(headerS + ts(loginType) + deviceS);
    json j = {
        {"header", headerJ},
        {"login_type", loginType},
        {"device_info", deviceJ},
        {"sign", sign},
    };
    return j.dump();
}

string mockLogoutData(string userName)
{
    string headerS;
    json headerJ = mockHeader(userName, headerS);
    json j = {
        {"header", headerJ},
    };
    return j.dump();
}

string mockUpdateData(string userName)
{
    string headerS;
    json headerJ = mockHeader(userName, headerS);
    json basicJ = {
        {"user_name", userName},
        {"avatar", utils::randGenAlphaNum(20)},
        {"user_nick", utils::randGenAlphaLowerCase(10)},
        {"gender", utils::randInt(1, 2)},
        {"signature", utils::randGenAlphaNum(30)},
    };
    json j = {
        {"header", headerJ},
        {"info", basicJ},
    };
    return j.dump();
}

string toString(const DeviceInfo &di)
{
    return ts(di.system_type()) + ts(di.device_type()) + ts(di.channel_type()) + di.device_name() + di.device_id();
}

string toString(const CommonHeaderReq &header)
{
    return header.user_name() + header.token() + ts(header.stamp());
}

bool validHeaderReq(const CommonHeaderReq &req, string &result)
{
    // token mac under the server secret + payload ownership + stamp inside
    // the TTL; result gets the verified payload (sysType+timestamp after
    // the user name) for callers that want to inspect it
    return BasicSession::Instance().ValidToken(req.token(), req.user_name(), req.stamp(), &result);
}

bool validRegisterFields(const RegisterReq *req)
{
    // isAlphaNum/isNum reject the empty string, which all_of alone would
    // have waved through as a legal (and registrable) user name
    const string &userName = req->header().user_name();
    const string &phone = req->phone_number();
    return utils::isAlphaNum(userName) && userName.size() <= kMaxUserNameLen &&
           utils::isNum(phone) && phone.size() == kPhoneLen;
}

bool validRegisterReq(const RegisterReq *req)
{
    if (!validRegisterFields(req))
    {
        return false;
    }
    return BasicSession::Instance().ValidSign(
        toString(req->header()) + req->phone_number() + toString(req->device_info()), req->sign());
}

bool validLoginReq(const LoginReq *req)
{
    // shape + signature only. The credential itself is verified in
    // LoginServiceImpl::doLogin, which owns the login_type branch
    // (LT_Session: token mac + TTL via validHeaderReq; LT_Password: dao
    // comparison; anything else: rejected) - it needs the dao, and this
    // file stays database-free (docs/issues.md issue 1).
    return BasicSession::Instance().ValidSign(
        toString(req->header()) + ts(req->login_type()) + toString(req->device_info()), req->sign());
}

string adminSign(const string &cmd, const string &f1, const string &f2, uint64_t stamp)
{
    return BasicSession::Instance().Sign(cmd + f1 + f2 + ts(stamp));
}

bool validAdminReq(const AdminReq *req)
{
    // the admin surface can kick users, rewrite config and broadcast - it
    // now requires the same server secret as everything else; an
    // unauthenticated stranger can no longer even flip kick_mode
    const uint64_t stamp = req->header().stamp();
    return BasicSession::Instance().ValidSign(
               req->cmd() + req->f1() + req->f2() + ts(stamp), req->header().token()) &&
           BasicSession::Instance().ValidStamp(stamp);
}

void redactCredentialsForLog(google::protobuf::Message *msg)
{
    // since the HMAC work (docs/issues.md issue 1) the token fields of these
    // requests are credentials: a login token in the log is replayable until
    // it expires, the register and password-login token carries
    // md5(password), the admin token signs every admin command. Logs keep
    // the shape of a request, never the keys - every string field named
    // "token", at any depth, repeated or not (ClearField empties a
    // repeated field too), is cleared before anything is serialized.
    // Repeated message fields are skipped - they are asserted credential-
    // free by ProtoHelperTest.CredentialNamedFieldsStayWithinTheRedaction
    // Scheme; a proto change that puts a credential-ish name anywhere that
    // loop cannot reach fails that test rather than leaking quietly. A
    // deliberate choice: phone_number stays in the log - identifying the
    // user is what request logs are for; revisit if PII policy tightens.
    const google::protobuf::Descriptor *d = msg->GetDescriptor();
    const google::protobuf::Reflection *r = msg->GetReflection();
    for (int i = 0; i < d->field_count(); ++i)
    {
        const google::protobuf::FieldDescriptor *f = d->field(i);
        if (f->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_STRING && f->name() == "token")
        {
            r->ClearField(msg, f);
        }
        else if (f->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE && !f->is_repeated() &&
                 r->HasField(*msg, f))
        {
            redactCredentialsForLog(r->MutableMessage(msg, f));
        }
    }
}

} // namespace login
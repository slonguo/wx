#ifndef LOGIN_PROTO_HELPER_HPP
#define LOGIN_PROTO_HELPER_HPP

#include <string>
#include "apps/3rd/json.hpp"

#include "apis/cpp/protocol/v1/login.pb.h"

namespace login
{
using std::string;

using nlohmann::json;
using protocol::login::v1::AdminReq;
using protocol::login::v1::BasicInfoItem;
using protocol::login::v1::CommonHeaderReq;
using protocol::login::v1::CommonHeaderResp;
using protocol::login::v1::DeviceInfo;
using protocol::login::v1::LoginReq;
using protocol::login::v1::LoginResp;
using protocol::login::v1::LogoutReq;
using protocol::login::v1::LogoutResp;
using protocol::login::v1::RegisterReq;
using protocol::login::v1::RegisterResp;
using protocol::login::v1::UpdateBasicInfoReq;
using protocol::login::v1::UpdateBasicInfoResp;

using mockFunc = string (*)(string);

json mockHeader(string userName, string &headerS);
json mockRegisterHeader(string userName, string &phone, string &headerS);
json mockDevice(string &);
string mockLoginData(string userName);
string mockRegisterData(string userName);
string mockLogoutData(string userName);
string mockUpdateData(string userName);

string toString(const DeviceInfo &di);
string toString(const CommonHeaderReq &header);
bool validHeaderReq(const CommonHeaderReq &req, string &);
// Field-level checks for a register request (user name / phone number shape
// and schema bounds), separate from the signature so they can be tested and
// reused on their own
bool validRegisterFields(const RegisterReq *req);
bool validRegisterReq(const RegisterReq *req);
bool validLoginReq(const LoginReq *req);

// AdminOp authentication (docs/issues.md issue 7): AdminReq has no sign
// field and no session semantics, so the HMAC rides in header.token over
// cmd|f1|f2|stamp, and header.stamp must be inside the token TTL. The
// layout lives in one function pair so the admin tool (the trusted side)
// and the server cannot drift apart.
string adminSign(const string &cmd, const string &f1, const string &f2, uint64_t stamp);
bool validAdminReq(const AdminReq *req);

// clear every string field named "token" at any depth, in place, for the
// **copy** that goes to the log - tokens are credentials since the HMAC
// work and must not reach the log file replayable (docs/issues.md issue 1)
void redactCredentialsForLog(google::protobuf::Message *msg);

} // namespace login

#endif
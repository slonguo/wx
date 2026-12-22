#include "service.hpp"

#include <chrono>
#include <memory>

#include "apps/3rd/json.hpp"
#include "apps/3rd/loguru.hpp"
#include "apps/login/config.hpp"
#include "apps/login/dao.hpp"
#include "apps/login/defs.hpp"
#include "apps/login/proto_helper.hpp"
#include "apps/login/session.hpp"
#include "apps/login/stream.hpp"

namespace login
{
using std::make_shared;
using std::shared_ptr;

using nlohmann::json;

using google::protobuf::util::MessageToJsonString;

using login::BasicSession;
using login::MsgItem;
using login::MsgType;
using login::RespCode;
using login::StreamItem;
using login::UserBasicInfo;
using login::UserLoginInfo;
using login::UserSecureInfo;

LoginServiceImpl::LoginServiceImpl()
    : LoginServiceImpl(Dao::Instance(), Hub::Instance())
{
}

LoginServiceImpl::LoginServiceImpl(IDao &dao, Hub &hub)
    : dao_(dao), hub_(hub), adminHandlers_(dao, hub)
{
    options.add_whitespace = true;
    // protobuf >= 26 renamed always_print_primitive_fields
    options.always_print_fields_with_no_presence = true;
    options.preserve_proto_field_names = true;
}

Status LoginServiceImpl::Register(ServerContext *ctx, const RegisterReq *req, RegisterResp *resp)
{
    return rpcGuard("register", [&] { return doRegister(ctx, req, resp); });
}

Status LoginServiceImpl::Login(ServerContext *ctx, const LoginReq *req, ServerWriter<LoginResp> *writer)
{
    return rpcGuard("login", [&] { return doLogin(ctx, req, writer); });
}

Status LoginServiceImpl::UpdateBasicInfo(ServerContext *ctx, const UpdateBasicInfoReq *req, UpdateBasicInfoResp *resp)
{
    return rpcGuard("updateBasicInfo", [&] { return doUpdateBasicInfo(ctx, req, resp); });
}

Status LoginServiceImpl::Logout(ServerContext *ctx, const LogoutReq *req, LogoutResp *resp)
{
    return rpcGuard("logout", [&] { return doLogout(ctx, req, resp); });
}

Status LoginServiceImpl::AdminOp(ServerContext *ctx, const AdminReq *req, AdminResp *resp)
{
    return rpcGuard("adminOp", [&] { return doAdminOp(ctx, req, resp); });
}

Status LoginServiceImpl::doRegister(ServerContext *ctx, const RegisterReq *req, RegisterResp *resp)
{
    string jsonP;
    MessageToJsonString(*req, &jsonP, options);
    LOG_F(INFO, "register request:\n%s", jsonP.c_str());

    CommonHeaderResp header;

    if (!login::validRegisterReq(req))
    {
        LOG_F(INFO, "request invalid");
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }
    LOG_F(INFO, "req fields check ok");

    string userName(req->header().user_name());
    string phoneNumber(req->phone_number());
    UserSecureInfo usi;

    if (dao_.GetUserSecureInfo(userName, usi))
    {
        SetCommonHeaderResp(header, RespCode::User_Already_Registered);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    LOG_F(INFO, "user name %s not registered, check phone %s", userName.c_str(), phoneNumber.c_str());
    if (dao_.GetUserSecureInfoByPhone(phoneNumber, usi))
    {
        SetCommonHeaderResp(header, RespCode::User_Already_Registered);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    LOG_F(INFO, "phone number %s and user name %s not registered, start registering...", userName.c_str(), phoneNumber.c_str());
    if (!dao_.AddRegisterInfo(req))
    {
        LOG_F(INFO, "internal db op failed.request:\n%s", jsonP.c_str());
        SetCommonHeaderResp(header, RespCode::Internal_DB_Error);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    LOG_F(INFO, "register ok for:%s", req->phone_number().c_str());

    SetCommonHeaderResp(header, RespCode::OK);
    resp->mutable_header()->CopyFrom(header);
    string token = BasicSession::Instance().genToken(userName, req->device_info().system_type());
    resp->set_token(token);

    return Status::OK;
}

Status LoginServiceImpl::doLogin(ServerContext *ctx, const LoginReq *req, ServerWriter<LoginResp> *writer)
{
    string jsonP;
    MessageToJsonString(*req, &jsonP, options);
    LOG_F(INFO, "login request:%s\n", jsonP.c_str());

    auto deviceInfo = req->device_info();

    UserBasicInfo ubi;
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    // validLoginReq currently only does token/session check here to facilitate data mocking
    // skipped (username/phone,passwd) login
    // this function can be easily extended with the login_type differentiator in request
    LoginResp resp;
    if (!login::validLoginReq(req))
    {
        LOG_F(INFO, "request invalid");
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp.mutable_header()->CopyFrom(header);

        writer->Write(resp);
        return Status::OK;
    }

    string userName = req->header().user_name();
    if (!dao_.GetUserBasicInfo(userName, ubi))
    {
        SetCommonHeaderResp(header, RespCode::User_Not_Found);
        resp.mutable_header()->CopyFrom(header);
        writer->Write(resp);
        return Status::OK;
    }

    // if user is already logged in
    // 1. check kick mode, if it's kick old then
    //      1. get his last login info
    //      2. update last logout time
    //      3. send a kickout message to previous stream
    //      4. drain old stream
    // 2. else return already logged in
    if (auto oldStream = hub_.GetUser(userName))
    {

        auto kickMode = Config::Instance().GetKickMode();
        LOG_F(ERROR, "user %s already connected, try kick mode:%d", userName.c_str(), int(kickMode));
        if (kickMode == KickMode::KM_KickOld)
        {
            LOG_F(INFO, "kick-old mode: user %s already logged in, now do the kickout operation", userName.c_str());
            UserLoginInfo uli;
            // in normal cases this shouldn't happen
            if (!dao_.GetUserLastLoginInfo(userName, uli))
            {
                LOG_F(INFO, "oops, get user last login info failed:%s", userName.c_str());
                SetCommonHeaderResp(header, RespCode::Internal_DB_Error);
                resp.mutable_header()->CopyFrom(header);
                writer->Write(resp);
                return Status::OK;
            }

            // close the kicked session's own row, not whatever row happens
            // to be open for this user name
            dao_.UpdateLogoutInfo(userName, oldStream->SessionId());

            string deviceS;
            MessageToJsonString(deviceInfo, &deviceS, options);

            LOG_F(INFO, "kickout resp msg for %s:\n%s", userName.c_str(), deviceS.c_str());
            shared_ptr<MsgItem> pMsg = make_shared<MsgItem>(MsgType::MT_KickedOut, deviceS);

            hub_.AddMsg(userName, pMsg);
        }
        else
        {
            LOG_F(INFO, "kick-new mode. under this mode old user persists. new login won't succeed for %s", userName.c_str());
            SetCommonHeaderResp(header, RespCode::User_Already_Logged_In);
            resp.mutable_header()->CopyFrom(header);
            writer->Write(resp);
            return Status::OK;
        }
    }

    // insert the login row first: the stream carries the row id so all
    // its logout stamps (logout/kick/disconnect) hit its own session row
    uint64_t loginRowId = 0;
    if (!dao_.AddLoginInfo(req, loginRowId))
    {
        LOG_F(INFO, "add login info failed for %s", userName.c_str());
        SetCommonHeaderResp(header, RespCode::Internal_DB_Error);
        resp.mutable_header()->CopyFrom(header);
        writer->Write(resp);
        return Status::OK;
    }

    // make a new stream
    shared_ptr<StreamItem> userStream = make_shared<StreamItem>(userName, loginRowId);

    hub_.AddUser(userName, userStream);

    // for new stream, send user basic info
    shared_ptr<MsgItem> pBasic = make_shared<MsgItem>(MsgType::MT_LoginSucceed, json(ubi).dump(4));
    hub_.AddMsg(userName, pBasic);

    // wake up at least this often to notice a client that died without
    // going through logout (blocking pop() would strand this handler,
    // and the hub entry, forever)
    constexpr auto kPopTimeout = std::chrono::milliseconds(500);

    while (1)
    {
        // optimize: batch send
        shared_ptr<MsgItem> pItem;
        if (!userStream->GetMsgItem(pItem, kPopTimeout))
        {
            if (ctx->IsCancelled())
            {
                LOG_F(INFO, "client for %s vanished without logout, cleaning up stream", userName.c_str());
                dao_.UpdateLogoutInfo(userName, userStream->SessionId());
                hub_.DelUserIf(userName, userStream);
                return Status::OK;
            }
            continue;
        }
        if (!login::IsValidMsgType(pItem->type))
        {
            LOG_F(INFO, "invalid msg type:%d, msg:%s", pItem->type, pItem->content.c_str());
            continue;
        }

        LoginResp resp;
        LoginResp::MessageItem mi;
        mi.set_msg_type(pItem->type);
        mi.set_content(pItem->content);

        // build the resp header from scratch per message instead of
        // reusing/mutating a shared one across loop iterations
        bool isValidLogin = login::IsValidLoginType(pItem->type);
        SetCommonHeaderResp(*resp.mutable_header(),
                            isValidLogin ? RespCode::OK : RespCode::User_Logout_Or_Kicked_Out);
        resp.mutable_messages()->Add(std::move(mi));
        writer->Write(resp);

        // user logout/kicked ...
        if (!isValidLogin)
        {
            LOG_F(INFO, "user %s logged/kicked out. type:%d, msg:%s", userName.c_str(), pItem->type, pItem->content.c_str());
            LOG_F(INFO, "draining stream for %s", userName.c_str());

            // update logout info to db, scoped to this session's row
            dao_.UpdateLogoutInfo(userName, userStream->SessionId());
            hub_.DelUserIf(userName, userStream);

            return Status::OK;
        }

        // seems redundant
        // in normal cases this won't be executed
        if (userStream.use_count() == 1)
        {
            // something abnormal
            LOG_F(ERROR, "oops!! anomaly captured, user:%s stream use_count == 1", userName.c_str());
            return Status(grpc::StatusCode::INTERNAL, std::string("old user[" + userName + "] stream not destructed"));
        }
    }

    return Status::OK;
}

Status LoginServiceImpl::doUpdateBasicInfo(ServerContext *ctx, const UpdateBasicInfoReq *req, UpdateBasicInfoResp *resp)
{
    string jsonP;
    MessageToJsonString(*req, &jsonP, options);
    LOG_F(INFO, "update request:%s\n", jsonP.c_str());

    string dest;
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    if (!login::validHeaderReq(req->header(), dest))
    {
        LOG_F(INFO, "request invalid");
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    string userName(req->header().user_name());
    dao_.UpdateUserBasicInfo(userName, req->info());
    string infoS;
    MessageToJsonString(req->info(), &infoS, options);
    shared_ptr<MsgItem> pItem = make_shared<MsgItem>(MsgType::MT_UserInfo, infoS);
    hub_.AddMsg(userName, pItem);

    return Status::OK;
}

Status LoginServiceImpl::doLogout(ServerContext *ctx, const LogoutReq *req, LogoutResp *resp)
{
    string jsonP;
    MessageToJsonString(*req, &jsonP, options);
    LOG_F(INFO, "logout request:\n%s", jsonP.c_str());

    string dest;
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    if (!login::validHeaderReq(req->header(), dest))
    {
        LOG_F(INFO, "request invalid");
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    string userName = req->header().user_name();
    shared_ptr<MsgItem> pItem = make_shared<MsgItem>(MsgType::MT_Logout, "user logout request");
    hub_.AddMsg(userName, pItem);
    hub_.DelUser(userName);

    return Status::OK;
}

Status LoginServiceImpl::doAdminOp(ServerContext *ctx, const AdminReq *req, AdminResp *resp)
{
    string jsonP;
    MessageToJsonString(*req, &jsonP, options);
    LOG_F(INFO, "admin request:\n%s", jsonP.c_str());
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    string msg = req->cmd();
    string f1 = req->f1();
    string f2 = req->f2();
    adminHandlers_.HandleAdminReq(msg, f1, f2, resp);
    return Status::OK;
}

} // namespace login

#include "service.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>
#include <google/protobuf/util/json_util.h>

#include "apps/3rd/json.hpp"
#include "apps/3rd/loguru.hpp"
#include "apps/3rd/md5.hpp"
#include "apps/login/config.hpp"
#include "apps/login/dao.hpp"
#include "apps/login/defs.hpp"
#include "apps/login/proto_helper.hpp"
#include "apps/login/session.hpp"
#include "apps/login/stream.hpp"
#include "apps/utils/strings.hpp"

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

namespace
{
// docs/issues.md issue 4: doLogin's GetUser -> kick -> AddLoginInfo ->
// AddUser prologue is a check-then-act on the hub entry, and doLogout's
// resolve -> notify -> remove is the same. Two concurrent logins of one
// user used to be able to both pass the "not logged in" check; the loser
// overwrote the hub entry and its session became a zombie - login row
// never closed, handler never told. One mutex per user name serialises
// the whole sequence; a fixed stripe table keeps that lock itself
// lock-free and spares us per-entry lifetime bookkeeping.
constexpr size_t kLoginStripeCount = 256;
std::array<std::mutex, kLoginStripeCount> gLoginStripes;

std::mutex &sessionStripeFor(const string &userName)
{
    return gLoginStripes[std::hash<string>{}(userName) % kLoginStripeCount];
}
} // namespace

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

string LoginServiceImpl::jsonForLog(const google::protobuf::Message &msg) const
{
    // redact on a copy: the handler still holds the real request, only what
    // reaches the log is stripped of token fields (see proto_helper)
    std::unique_ptr<google::protobuf::Message> copy(msg.New());
    copy->CopyFrom(msg);
    redactCredentialsForLog(copy.get());
    string out;
    if (!MessageToJsonString(*copy, &out, options).ok())
    {
        out = copy->DebugString();
    }
    return out;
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

Status LoginServiceImpl::doRegister([[maybe_unused]] ServerContext *ctx, const RegisterReq *req, RegisterResp *resp)
{
    const string jsonP = jsonForLog(*req);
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

    // the two arguments used to be swapped, so the log read "phone number
    // <name> and user name <phone>"
    LOG_F(INFO, "phone number %s and user name %s not registered, start registering...", phoneNumber.c_str(), userName.c_str());
    if (!dao_.AddRegisterInfo(req))
    {
        // two different meanings land here and they deserve different
        // answers: the database failed (nothing was written), or a
        // concurrent registration of the same user/phone won - the unique
        // keys rejected this insert and the TransactionGuard rolled it
        // back while the winner's rows stand. Ask which one it was instead
        // of blaming the database for the race.
        UserSecureInfo raced;
        if (dao_.GetUserSecureInfo(userName, raced) || dao_.GetUserSecureInfoByPhone(phoneNumber, raced))
        {
            LOG_F(INFO, "register race lost: %s was registered concurrently", userName.c_str());
            SetCommonHeaderResp(header, RespCode::User_Already_Registered);
        }
        else
        {
            LOG_F(INFO, "internal db op failed.request:\n%s", jsonP.c_str());
            SetCommonHeaderResp(header, RespCode::Internal_DB_Error);
        }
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
    LOG_F(INFO, "login request:%s\n", jsonForLog(*req).c_str());

    // End the call after a single reply. Nothing is registered in the hub
    // yet at the points below, so a failed write (client already gone) needs
    // no session cleanup; the push loop further down is the one that does.
    auto replyAndEnd = [writer](const LoginResp &r) {
        static_cast<void>(writer->Write(r));
        return Status::OK;
    };

    auto deviceInfo = req->device_info();

    UserBasicInfo ubi;
    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    // The request shape and the (HMAC) signature were checked above; the
    // credential itself is verified here, per login_type - the branch the
    // old comment promised (docs/issues.md issue 1). Credentials before
    // state: nothing about kick/kick-new happens until this passes.
    LoginResp resp;
    if (!login::validLoginReq(req))
    {
        LOG_F(INFO, "request invalid");
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp.mutable_header()->CopyFrom(header);

        return replyAndEnd(resp);
    }

    string userName = req->header().user_name();
    if (req->login_type() == LT_Password)
    {
        // the token field carries md5(password) for this login type; the
        // stored form is md5(salt + clientHash), compared without leaking
        // where the first differing byte is
        UserSecureInfo usi;
        if (!dao_.GetUserSecureInfo(userName, usi))
        {
            SetCommonHeaderResp(header, RespCode::User_Not_Found);
            resp.mutable_header()->CopyFrom(header);
            return replyAndEnd(resp);
        }
        const string clientHash = req->header().token().substr(0, 32);
        if (!utils::constantTimeEquals(joyee::md5(usi.salt + clientHash), usi.passwd))
        {
            LOG_F(INFO, "password check failed for %s", userName.c_str());
            SetCommonHeaderResp(header, RespCode::Auth_Failed);
            resp.mutable_header()->CopyFrom(header);
            return replyAndEnd(resp);
        }
    }
    else if (req->login_type() == LT_Session)
    {
        string dest;
        if (!login::validHeaderReq(req->header(), dest))
        {
            LOG_F(INFO, "token check failed for %s", userName.c_str());
            SetCommonHeaderResp(header, RespCode::Auth_Failed);
            resp.mutable_header()->CopyFrom(header);
            return replyAndEnd(resp);
        }
    }
    else
    {
        // LT_Phone and friends are refused outright. The old code treated
        // *every* login_type as LT_Session - a request could smuggle any
        // enum value through and be authenticated by the token path.
        LOG_F(INFO, "unsupported login_type %u for %s", req->login_type(), userName.c_str());
        SetCommonHeaderResp(header, RespCode::Invalid_Header_Request);
        resp.mutable_header()->CopyFrom(header);
        return replyAndEnd(resp);
    }

    if (!dao_.GetUserBasicInfo(userName, ubi))
    {
        SetCommonHeaderResp(header, RespCode::User_Not_Found);
        resp.mutable_header()->CopyFrom(header);
        return replyAndEnd(resp);
    }

    // Serialise this user's check -> kick -> register sequence against any
    // concurrent login or logout of the same user (both take this stripe).
    // Deliberately held across the prologue's DB calls; released below,
    // before the push loop, which lives for the whole session.
    std::unique_lock<std::mutex> userLock(sessionStripeFor(userName));

    // if user is already logged in
    // 1. check kick mode, if it's kick old then
    //      1. get his last login info (abort before touching anything if
    //         that fails - old session and DB stay untouched)
    //      2. after the new session is installed, close the old row and
    //         send the kickout message to the previous stream
    // 2. else return already logged in
    shared_ptr<StreamItem> oldStream = hub_.GetUser(userName);
    if (oldStream != nullptr)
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
                return replyAndEnd(resp);
            }
            // the stamp and the kick message are deferred until the new
            // stream is installed, below. Posted any earlier, the victim
            // drains its queue and endSession's DelUserIf erases the hub
            // entry it still legitimately holds - leaving the hub empty
            // for the whole of AddLoginInfo's duration, until AddUser
            // repopulates it. That window also made the identity check in
            // DelUserIf ("an old handler must not evict the newer
            // session's entry") unachievable: replacement has to precede
            // the drain for it to mean anything.
        }
        else
        {
            LOG_F(INFO, "kick-new mode. under this mode old user persists. new login won't succeed for %s", userName.c_str());
            SetCommonHeaderResp(header, RespCode::User_Already_Logged_In);
            resp.mutable_header()->CopyFrom(header);
            return replyAndEnd(resp);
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
        return replyAndEnd(resp);
    }

    // make a new stream
    shared_ptr<StreamItem> userStream = make_shared<StreamItem>(userName, loginRowId);

    hub_.AddUser(userName, userStream);

    // now that the mapper points at the new session, retire the old one:
    // close the kicked session's own row, not whatever row happens to be
    // open for this user name, and tell its stream it is out. Address the
    // session we checked, never the hub's name mapping - that points at
    // the new session by now. The old handler drains the kick and leaves through
    // endSession, where DelUserIf sees the replaced entry and no-ops.
    if (oldStream != nullptr)
    {
        if (!dao_.UpdateLogoutInfo(userName, oldStream->SessionId()))
        {
            LOG_F(ERROR, "could not stamp logout_time for the kicked session of %s (row %llu)",
                  userName.c_str(), static_cast<unsigned long long>(oldStream->SessionId()));
        }

        string deviceS = jsonForLog(deviceInfo);
        LOG_F(INFO, "kickout resp msg for %s:\n%s", userName.c_str(), deviceS.c_str());
        oldStream->AddControlMsgItem(make_shared<MsgItem>(MsgType::MT_KickedOut, deviceS));
    }

    // for new stream, send user basic info. Posted directly to our own
    // stream (which we hold), not by name through the hub. A control
    // message: it must survive even a queue that filled before this login.
    shared_ptr<MsgItem> pBasic = make_shared<MsgItem>(MsgType::MT_LoginSucceed, json(ubi).dump(4));
    userStream->AddControlMsgItem(pBasic);

    // End of the critical section: the session is published and greeted.
    // The push loop below runs for the session's whole lifetime and must
    // not hold the stripe - it would block every later login of this user.
    userLock.unlock();

    // wake up at least this often to notice a client that died without
    // going through logout (blocking pop() would strand this handler,
    // and the hub entry, forever)
    constexpr auto kPopTimeout = std::chrono::milliseconds(500);

    // Every exit from the push loop ends this session: close its own login
    // row and drop the hub entry. DelUserIf compares stream identity, so an
    // old handler can never evict a newer session's entry.
    auto endSession = [&](const char *why)
    {
        LOG_F(INFO, "ending session for %s: %s", userName.c_str(), why);
        if (!dao_.UpdateLogoutInfo(userName, userStream->SessionId()))
        {
            // nothing else will ever close this row, so make noise about it
            LOG_F(ERROR, "could not stamp logout_time for %s (row %llu)",
                  userName.c_str(), static_cast<unsigned long long>(userStream->SessionId()));
        }
        hub_.DelUserIf(userName, userStream);
        // this handler is never coming back to the queue: release the
        // backlog nobody will read and refuse late AddMsg/Broadcast pushes
        userStream->Shutdown();
    };

    while (1)
    {
        // Poll cancellation on every iteration, not only when the queue
        // happens to go quiet. A hub that keeps delivering to a client that
        // is already gone used to keep this loop past the timeout branch
        // forever, so the cleanup below never ran (docs/issues.md issue 3
        // via a busy stream).
        if (ctx->IsCancelled())
        {
            endSession("client vanished without logout");
            return Status::OK;
        }

        // optimize: batch send
        shared_ptr<MsgItem> pItem;
        if (!userStream->GetMsgItem(pItem, kPopTimeout))
        {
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

        if (!writer->Write(resp))
        {
            // gRPC reports a dead or cancelled call here. Checking it is what
            // makes the leak above unreachable: without it a stream that
            // keeps producing messages never observes the client's death.
            endSession("write failed, client gone");
            return Status::OK;
        }

        // user logout/kicked ...
        if (!isValidLogin)
        {
            LOG_F(INFO, "user %s logged/kicked out. type:%d, msg:%s", userName.c_str(), pItem->type, pItem->content.c_str());
            LOG_F(INFO, "draining stream for %s", userName.c_str());

            // update logout info to db, scoped to this session's row
            endSession(pItem->type == MsgType::MT_KickedOut ? "kicked out" : "logged out");

            return Status::OK;
        }

        // seems redundant
        // in normal cases this won't be executed
        if (userStream.use_count() == 1)
        {
            // something abnormal. The session must still be closed on the way
            // out: this used to return straight past the cleanup, leaving the
            // login row open and the hub entry behind.
            LOG_F(ERROR, "oops!! anomaly captured, user:%s stream use_count == 1", userName.c_str());
            endSession("stream use_count == 1");
            return Status(grpc::StatusCode::INTERNAL, std::string("old user[" + userName + "] stream not destructed"));
        }
    }

    return Status::OK;
}

Status LoginServiceImpl::doUpdateBasicInfo([[maybe_unused]] ServerContext *ctx, const UpdateBasicInfoReq *req, UpdateBasicInfoResp *resp)
{
    const string jsonP = jsonForLog(*req);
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

    // The update cannot tell "changed" from "no such user": an UPDATE that
    // matches nothing is still a successful statement (and mysql_affected_rows
    // counts *changed* rows, so rewriting identical values would read as a
    // miss). Check existence first, then update, then tell the stream.
    UserBasicInfo existing;
    if (!dao_.GetUserBasicInfo(userName, existing))
    {
        LOG_F(INFO, "update basic info for unknown user %s", userName.c_str());
        SetCommonHeaderResp(header, RespCode::User_Not_Found);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    if (!dao_.UpdateUserBasicInfo(userName, req->info()))
    {
        LOG_F(ERROR, "update basic info failed in the db for %s", userName.c_str());
        SetCommonHeaderResp(header, RespCode::Internal_DB_Error);
        resp->mutable_header()->CopyFrom(header);
        return Status::OK;
    }

    const string infoS = jsonForLog(req->info());
    shared_ptr<MsgItem> pItem = make_shared<MsgItem>(MsgType::MT_UserInfo, infoS);
    hub_.AddMsg(userName, pItem);

    // docs/issues.md issue C: the success path used to leave the response
    // header unset, so the client saw `{}` with no message text
    resp->mutable_header()->CopyFrom(header);
    return Status::OK;
}

Status LoginServiceImpl::doLogout([[maybe_unused]] ServerContext *ctx, const LogoutReq *req, LogoutResp *resp)
{
    const string jsonP = jsonForLog(*req);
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

    // Resolve the stream first, so the message and the removal address the
    // same session: the unconditional DelUser could evict a *newer* login's
    // entry while its own handler was still running - the identity check
    // DelUserIf exists for. The notify-and-remove below runs under the same
    // per-user stripe as the login prologue, so it is atomic against a
    // concurrent login (docs/issues.md issue 4): a logout can no longer
    // deliver its message into a session that logged in a moment later.
    std::unique_lock<std::mutex> userLock(sessionStripeFor(userName));
    shared_ptr<StreamItem> stream = hub_.GetUser(userName);
    if (stream != nullptr)
    {
        // post to the resolved stream itself, not by name through the hub;
        // control message: a data flood must not be able to eat the logout
        stream->AddControlMsgItem(make_shared<MsgItem>(MsgType::MT_Logout, "user logout request"));
        hub_.DelUserIf(userName, stream);
    }

    // docs/issues.md issue C: the success path left the header unset
    resp->mutable_header()->CopyFrom(header);
    return Status::OK;
}

Status LoginServiceImpl::doAdminOp([[maybe_unused]] ServerContext *ctx, const AdminReq *req, AdminResp *resp)
{
    const string jsonP = jsonForLog(*req);
    LOG_F(INFO, "admin request:\n%s", jsonP.c_str());

    // the admin surface was reachable without any credential (docs/issues.md
    // issue 7); the HMAC over cmd|f1|f2|stamp in header.token gates it with
    // the same secret as everything else
    if (!login::validAdminReq(req))
    {
        LOG_F(INFO, "admin request refused: bad signature or stale stamp");
        SetAdminResp(resp, RespCode::Auth_Failed);
        return Status::OK;
    }

    CommonHeaderResp header;
    SetCommonHeaderResp(header, RespCode::OK);

    string msg = req->cmd();
    string f1 = req->f1();
    string f2 = req->f2();
    adminHandlers_.HandleAdminReq(msg, f1, f2, resp);
    return Status::OK;
}

} // namespace login

#ifndef LOGIN_SERVICE_HPP
#define LOGIN_SERVICE_HPP

#include <string>

#include <grpcpp/grpcpp.h>
#include <google/protobuf/util/json_util.h>

#include "apis/cpp/protocol/v1/login.grpc.pb.h"
#include "apps/3rd/loguru.hpp"
#include "apps/login/admin_handlers.hpp"
#include "apps/login/dao_iface.hpp"
#include "apps/login/hub.hpp"

namespace login
{
using std::string;

using grpc::ServerContext;
using grpc::ServerWriter;
using grpc::Status;

using protocol::login::v1::AdminReq;
using protocol::login::v1::AdminResp;
using protocol::login::v1::LoginReq;
using protocol::login::v1::LoginResp;
using protocol::login::v1::LogoutReq;
using protocol::login::v1::LogoutResp;
using protocol::login::v1::RegisterReq;
using protocol::login::v1::RegisterResp;
using protocol::login::v1::UpdateBasicInfoReq;
using protocol::login::v1::UpdateBasicInfoResp;

// The gRPC service. Kept out of login_server.cc so it can be linked into
// tests: the default constructor wires up the MySQL Dao and the process-wide
// Hub, while the two-argument one takes doubles (apps/tests/fake_dao.hpp and
// a private Hub instance) for database-free end-to-end tests.
class LoginServiceImpl final : public protocol::login::v1::LoginAPI::Service
{
public:
    LoginServiceImpl();
    explicit LoginServiceImpl(IDao &dao, Hub &hub = Hub::Instance());

    Status Register(ServerContext *ctx, const RegisterReq *req, RegisterResp *resp) override;
    Status Login(ServerContext *ctx, const LoginReq *req, ServerWriter<LoginResp> *writer) override;
    Status UpdateBasicInfo(ServerContext *ctx, const UpdateBasicInfoReq *req, UpdateBasicInfoResp *resp) override;
    Status Logout(ServerContext *ctx, const LogoutReq *req, LogoutResp *resp) override;
    Status AdminOp(ServerContext *ctx, const AdminReq *req, AdminResp *resp) override;

private:
    Status doRegister(ServerContext *ctx, const RegisterReq *req, RegisterResp *resp);
    Status doLogin(ServerContext *ctx, const LoginReq *req, ServerWriter<LoginResp> *writer);

    // Best-effort JSON rendering of a message for a log line.
    // MessageToJsonString is [[nodiscard]] and may fail; a message that will
    // not serialize must not fail the RPC, and must not silently disappear
    // from the log either, so fall back to the protobuf debug string.
    string jsonForLog(const google::protobuf::Message &msg) const;
    Status doUpdateBasicInfo(ServerContext *ctx, const UpdateBasicInfoReq *req, UpdateBasicInfoResp *resp);
    Status doLogout(ServerContext *ctx, const LogoutReq *req, LogoutResp *resp);
    Status doAdminOp(ServerContext *ctx, const AdminReq *req, AdminResp *resp);

    // The gRPC C++ sync service does not catch exceptions escaping a
    // handler: a mysqlplus throw or a ConnectionPoolFull propagating out
    // of the Dao meant std::terminate for the whole process. Each RPC body
    // lives in the matching do* method; these wrappers convert any escape
    // into Status::INTERNAL so one bad request fails itself, not the server.
    template <typename Fn>
    static Status rpcGuard(const char *op, Fn body)
    {
        try
        {
            return body();
        }
        catch (const std::exception &e)
        {
            // the detail stays in the log; DB internals are not echoed to
            // the caller
            LOG_F(ERROR, "%s rpc threw, converted to INTERNAL: %s", op, e.what());
            return Status(grpc::StatusCode::INTERNAL, std::string("internal error during ") + op);
        }
        catch (...)
        {
            LOG_F(ERROR, "%s rpc threw an unknown exception, converted to INTERNAL", op);
            return Status(grpc::StatusCode::INTERNAL, std::string("internal error during ") + op);
        }
    }

    google::protobuf::util::JsonPrintOptions options;
    IDao &dao_;
    Hub &hub_;
    AdminHandlers adminHandlers_;
};

} // namespace login

#endif


#ifndef LOGIN_DAO_HPP
#define LOGIN_DAO_HPP

#include <mutex>
#include <deque>
#include <set>

#include "defs.hpp"
#include "config.hpp"
#include "apps/login/dao_iface.hpp"
#include "apps/utils/conn_pool.hpp"

#include "apis/cpp/protocol/v1/login.pb.h"

namespace login
{

using std::deque;
using std::mutex;
using std::set;
using std::shared_ptr;

using daotk::mysql::connect_options;
using daotk::mysql::connection;
using daotk::mysql::prepared_stmt;
using login::UserBasicInfo;
using login::UserLoginInfo;
using login::UserSecureInfo;
using protocol::login::v1::BasicInfoItem;
using protocol::login::v1::LoginReq;
using protocol::login::v1::RegisterReq;

using utils::ConnPool;
using utils::DBConfig;
using utils::PoolStats;

// MySQL-backed IDao. `virtual`/`override` on the data methods lets the RPC
// service be tested against apps/tests/fake_dao.hpp instead (see IDao).
class Dao : public IDao
{
public:
    static Dao &Instance()
    {
        static Dao d;
        return d;
    }

    Dao(const Dao &) = delete;
    Dao &operator=(Dao &) = delete;

    bool Init(DBConfig);

    PoolStats GetDaoStats() override { return cp_.getStats(); }

    bool AddRegisterInfo(const RegisterReq *req) override;
    bool GetUserBasicInfo(string userName, UserBasicInfo &ubi) override;
    bool GetUserSecureInfo(string userName, UserSecureInfo &usi) override;
    bool GetUserSecureInfoByPhone(string phoneNumber, UserSecureInfo &usi) override;
    bool GetUserLastLoginInfo(string userName, UserLoginInfo &uli) override;
    bool UpdateUserBasicInfo(string userName, const BasicInfoItem &ubi) override;
    // AddLoginInfo inserts the login row and reports its primary key in
    // loginRowId; UpdateLogoutInfo closes that exact row so a stale session
    // can never stamp a later session's row.
    bool AddLoginInfo(const LoginReq *req, uint64_t &loginRowId) override;
    bool UpdateLogoutInfo(string userName, uint64_t loginRowId) override;
    // close login rows an earlier crash left open; see IDao for contract
    bool ReconcileOrphanedLogins(uint64_t &closedRows) override;

private:
    Dao() {}

private:
    ConnPool cp_;
};
} // namespace login

#endif
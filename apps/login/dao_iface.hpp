#ifndef LOGIN_DAO_IFACE_HPP
#define LOGIN_DAO_IFACE_HPP

#include <cstdint>
#include <string>

#include "apps/login/defs.hpp"
#include "apps/utils/pool_stats.hpp"
#include "apis/cpp/protocol/v1/login.pb.h"

namespace login
{
using std::string;

using login::UserBasicInfo;
using login::UserLoginInfo;
using login::UserSecureInfo;
using protocol::login::v1::BasicInfoItem;
using protocol::login::v1::LoginReq;
using protocol::login::v1::RegisterReq;

// The data-access seam the RPC service is written against.
//
// Dao (the MySQL implementation) is a concrete singleton holding a
// connection pool, which makes it impossible to drive LoginServiceImpl
// without a database. LoginServiceImpl therefore depends on this interface
// only; apps/tests/fake_dao.hpp supplies an in-memory implementation so the
// whole login/register/kick/logout flow can be exercised by `bazel test`.
//
// The signatures deliberately mirror Dao's: implementations must keep the
// same semantics, including the input validation the MySQL Dao performs
// (user names must be alphanumeric, phone numbers numeric, because the
// queries are built by formatting those values into a SQL string).
class IDao
{
public:
    virtual ~IDao() = default;

    // Register the user across user_secure_tab / user_basic_tab /
    // user_register_tab. The MySQL implementation does it in one transaction
    // and reports false when any insert (or the commit) failed, leaving no
    // rows behind; returning true means the user is fully registered.
    virtual bool AddRegisterInfo(const RegisterReq *req) = 0;
    virtual bool GetUserBasicInfo(string userName, UserBasicInfo &ubi) = 0;
    virtual bool GetUserSecureInfo(string userName, UserSecureInfo &usi) = 0;
    virtual bool GetUserSecureInfoByPhone(string phoneNumber, UserSecureInfo &usi) = 0;
    virtual bool GetUserLastLoginInfo(string userName, UserLoginInfo &uli) = 0;
    // false means the statement itself failed. An update matching no row
    // (unknown user) is not distinguishable from a successful no-op, which is
    // why the service checks existence with GetUserBasicInfo first.
    virtual bool UpdateUserBasicInfo(string userName, const BasicInfoItem &ubi) = 0;
    // AddLoginInfo inserts the login row and reports its primary key in
    // loginRowId; UpdateLogoutInfo closes that exact row so a stale session
    // can never stamp a later session's row. Closing an already-closed row is
    // not an error (idempotent), so false means the statement did not run.
    virtual bool AddLoginInfo(const LoginReq *req, uint64_t &loginRowId) = 0;
    virtual bool UpdateLogoutInfo(string userName, uint64_t loginRowId) = 0;

    // Startup reconciliation (the crash-consistency leftover noted under
    // docs/issues.md issue 4): a process that died between AddLoginInfo and
    // the session's end leaves logout_time = 0 rows behind forever. At
    // startup no session is alive yet, so every open row is by definition
    // orphaned and gets closed with "now". Reports false when the update
    // did not run; closedRows counts what it changed. Best effort - the
    // server starts regardless. **Assumes a single server instance on this
    // database** (see README extensibility): a second instance starting
    // would close the first one's live session rows.
    virtual bool ReconcileOrphanedLogins(uint64_t &closedRows) = 0;

    // Connection pool picture for the `inspect` admin command. Doubles have
    // no pool, so the default is an empty one rather than pure virtual.
    virtual utils::PoolStats GetDaoStats()
    {
        return utils::PoolStats{0, 0};
    }
};

} // namespace login

#endif

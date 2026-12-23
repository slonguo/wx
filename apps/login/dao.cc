#include <string>

#include "dao.hpp"
#include "apps/3rd/sql/mysqlplus.h"
#include "apps/utils/time.hpp"
#include "apps/3rd/loguru.hpp"
#include "apps/3rd/json.hpp"
#include "apps/login/defs.hpp"
#include "apps/utils/strings.hpp"
#include "apps/3rd/md5.hpp"

namespace login
{
using login::UserStatus;
using utils::ConnGuard;
using utils::TransactionGuard;

bool Dao::Init(DBConfig dc)
{
    return cp_.Init(dc);
}

bool Dao::AddRegisterInfo(const RegisterReq *req)
{
    LOG_F(INFO, "start add register info");
    // the register request carries md5(password) in its token field (the
    // wire never sees the plaintext); it is stored salted so identical
    // passwords no longer share a hash and offline cracking starts per-user
    const string clientHash = req->header().token().substr(0, 32);
    const string salt = utils::randGenAlphaNum(32);
    const string storedPasswd = joyee::md5(salt + clientHash);
    ConnGuard conn(cp_);
    // The three inserts below are one unit of work (docs/issues.md issue 5):
    // user_secure_tab, user_basic_tab and user_register_tab either all
    // appear or none do. A half-registered user is unrecoverable, because
    // the unique keys on user_name/phone_number make every retry fail too.
    TransactionGuard txn(*conn);
    uint64_t nowT = utils::NowSec();

    auto header = req->header();
    auto deviceInfo = req->device_info();
    string userName = header.user_name();
    string phoneNumber = req->phone_number();

    prepared_stmt s1(
        *conn,
        "insert into user_secure_tab set user_name = ?, phone_number = ?, passwd = ?, salt = ?, status = ?, ctime = ?, mtime = ?");

    s1.bind_param(userName, phoneNumber, storedPasswd, salt, int(US_Init), nowT, nowT);
    if (!s1.execute())
    {
        // txn rolls back on the way out; nothing is left half-written
        LOG_F(ERROR, "insert into user_secure_tab failed for %s", userName.c_str());
        return false;
    }
    LOG_F(INFO, "secure info added");

    prepared_stmt s2(
        *conn,
        "insert into user_basic_tab set user_name = ?, ctime=?, mtime=?");
    s2.bind_param(userName, nowT, nowT);
    if (!s2.execute())
    {
        LOG_F(ERROR, "insert into user_basic_tab failed for %s", userName.c_str());
        return false;
    }
    LOG_F(INFO, "basic info added");

    prepared_stmt s3(
        *conn,
        "insert into user_register_tab set user_name = ?, system_type = ?, device_type = ?, channel_type = ?, device_name = ?, device_id = ?, ctime = ?");
    s3.bind_param(
        userName,
        deviceInfo.system_type(),
        deviceInfo.device_type(),
        deviceInfo.channel_type(),
        deviceInfo.device_name(),
        deviceInfo.device_id(),
        nowT);
    if (!s3.execute())
    {
        LOG_F(ERROR, "insert into user_register_tab failed for %s", userName.c_str());
        return false;
    }

    LOG_F(INFO, "register info added");

    // all three rows are durable now, or the caller gets false and the
    // rollback above has removed them
    txn.commit();
    return true;
}

bool Dao::GetUserBasicInfo(string userName, UserBasicInfo &ubi)
{
    // for security's sake a **prepared statement** should be used with params bound.
    // but when doing queries with prepared statement here, 
    // something seemed wrong with the result fetch()
    // so direct `query` is used here. 
    // ** sophisticated ORM framework is needed when in production **
    // anyhow and fortunately, we only have a `userName` input and the pattern can be easily identified.

    if (!utils::isAlphaNum(userName))
    {
        return false;
    }
    ConnGuard conn(cp_);
    auto res = conn->query("select user_name, user_nick, gender, avatar, signature from user_basic_tab where user_name = \"%s\" limit 1", userName.c_str());
    if (!res.is_empty())
    {
        res.fetch(ubi.userName, ubi.userNick, ubi.gender, ubi.avatar, ubi.signature);
    }
    return !res.is_empty();
}

bool Dao::GetUserSecureInfo(string userName, UserSecureInfo &usi)
{
    // for security's sake a **prepared statement** should be used with params bound.
    // but when doing queries with prepared statement here, 
    // something seemed wrong with the result fetch()
    // so direct `query` is used here. 
    // ** sophisticated ORM framework is needed when in production **
    // anyhow and fortunately, we only have a `userName` input and the pattern can be easily identified.

    if (!utils::isAlphaNum(userName))
    {
        return false;
    }

    ConnGuard conn(cp_);
    auto res = conn->query("select user_name, phone_number, passwd, salt, status from user_secure_tab where user_name = \"%s\" limit 1", userName.c_str());
    if (!res.is_empty())
    {
        res.fetch(usi.userName, usi.phoneNumber, usi.passwd, usi.salt, usi.status);
    }
    return !res.is_empty();
}

bool Dao::GetUserSecureInfoByPhone(string phoneNumber, UserSecureInfo &usi)
{
    // for security's sake a **prepared statement** should be used with params bound.
    // but when doing queries with prepared statement here, 
    // something seemed wrong with the result fetch()
    // so direct `query` is used here. 
    // ** sophisticated ORM framework is needed when in production **
    // anyhow and fortunately, we only have a `phoneNumber` input and the pattern can be easily identified.

    if (!utils::isNum(phoneNumber))
    {
        return false;
    }

    LOG_F(INFO, "begin GetUserSecureInfoByPhone. phone:%s", phoneNumber.c_str());
    ConnGuard conn(cp_);
    auto res = conn->query("select user_name, phone_number, passwd, status from user_secure_tab where phone_number = \"%s\" limit 1", phoneNumber.c_str());
    if (!res.is_empty())
    {
        res.fetch(usi.userName, usi.phoneNumber, usi.passwd, usi.status);
    }
    return !res.is_empty();
}

bool Dao::GetUserLastLoginInfo(string userName, UserLoginInfo &uli)
{
    // for security's sake a **prepared statement** should be used with params bound.
    // but when doing queries with prepared statement here, 
    // something seemed wrong with the result fetch()
    // so direct `query` is used here. 
    // ** sophisticated ORM framework is needed when in production **
    // anyhow and fortunately, we only have a `userName` input and the pattern can be easily identified.

    if (!utils::isAlphaNum(userName))
    {
        return false;
    }

    ConnGuard conn(cp_);
    auto res = conn->query(
        "select system_type, device_type, channel_type, device_name, device_id, ip, login_time, logout_time from user_login_tab where user_name = \"%s\" order by login_time desc, id desc limit 1",
        userName.c_str());
    if (!res.is_empty())
    {
        res.fetch(uli.systemType, uli.deviceType, uli.channelType, uli.deviceName, uli.deviceID, uli.IP, uli.loginTime, uli.logoutTime);
    }
    return !res.is_empty();
}

bool Dao::UpdateUserBasicInfo(string userName, const BasicInfoItem &ubi)
{
    ConnGuard conn(cp_);
    uint64_t nowT = utils::NowSec();

    prepared_stmt s1(
        *conn,
        "update user_basic_tab set user_nick = ?, gender = ?, avatar = ?, signature = ?, mtime = ? where user_name = ? limit 1");

    s1.bind_param(ubi.user_nick(), ubi.gender(), ubi.avatar(), ubi.signature(), nowT, userName);
    // false means the statement itself failed. An update that matches no row
    // (unknown user) is still a successful statement, so callers that need to
    // tell the two apart check existence first - mysql_affected_rows() counts
    // *changed* rows and would report 0 for a no-op rewrite of the same data.
    return s1.execute();
}

bool Dao::AddLoginInfo(const LoginReq *req, uint64_t &loginRowId)
{
    ConnGuard conn(cp_);
    uint64_t nowT = utils::NowSec();

    auto header = req->header();
    auto deviceInfo = req->device_info();
    string userName = header.user_name();

    prepared_stmt stmt(
        *conn,
        "insert into user_login_tab set user_name = ?, system_type = ?, device_type = ?, channel_type = ?, device_name = ?, device_id = ?, login_time = ?");

    stmt.bind_param(
        userName,
        deviceInfo.system_type(),
        deviceInfo.device_type(),
        deviceInfo.channel_type(),
        deviceInfo.device_name(),
        deviceInfo.device_id(),
        nowT);
    if (!stmt.execute())
    {
        // e.g. duplicate (user_name, login_time) when two logins land in the
        // same second — must not fall through with a stale last_insert_id()
        // from whatever the pooled connection inserted last
        return false;
    }

    // the row's AUTO_INCREMENT id identifies this session; read it on the
    // same connection the insert ran on, before releasing it to the pool
    loginRowId = conn->last_insert_id();
    return true;
}

bool Dao::UpdateLogoutInfo(string userName, uint64_t loginRowId)
{
    ConnGuard conn(cp_);
    uint64_t nowT = utils::NowSec();
    // scope the update to the exact row opened by AddLoginInfo: a
    // name-only update (even with the logout_time = 0 guard) would also
    // close the row of a *newer* session belonging to the same user when
    // an old, already-kicked stream drains and stamps its "logout"
    prepared_stmt stmt(
        *conn,
        "update user_login_tab set logout_time = ? where id = ? and user_name = ? and logout_time = 0");
    stmt.bind_param(nowT, loginRowId, userName);
    // 0 rows affected is normal here (the row was already closed), but a
    // statement that did not run at all must not be reported as success
    return stmt.execute();
}

bool Dao::ReconcileOrphanedLogins(uint64_t &closedRows)
{
    ConnGuard conn(cp_);
    uint64_t nowT = utils::NowSec();
    // runs once at startup, before the server accepts a single RPC: with no
    // session alive, any logout_time = 0 row was left by an earlier process
    // (crash between AddLoginInfo and the session's end - docs/issues.md
    // issue 4). Close them with "now" rather than leaving rows forever open
    prepared_stmt stmt(
        *conn,
        "update user_login_tab set logout_time = ? where logout_time = 0");
    stmt.bind_param(nowT);
    if (!stmt.execute())
    {
        return false;
    }
    closedRows = conn->affected_rows();
    return true;
}
} // namespace login
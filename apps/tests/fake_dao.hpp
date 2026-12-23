#ifndef LOGIN_TESTS_FAKE_DAO_HPP
#define LOGIN_TESTS_FAKE_DAO_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "apps/3rd/md5.hpp"

#include "apps/login/dao_iface.hpp"
#include "apps/utils/strings.hpp"

namespace login
{
namespace tests
{
using std::string;
using std::uint64_t;
using std::vector;
using std::chrono::milliseconds;

// In-memory IDao used by the service tests: no database, no connection pool.
//
// It mirrors what the MySQL Dao does for the statements the service issues:
//   * login row ids come from an AUTO_INCREMENT-like counter and are reported
//     by AddLoginInfo (so a stream can stamp its own row);
//   * UpdateLogoutInfo only closes a row that is still open and belongs to
//     that user (mirrors `where id = ? and user_name = ? and logout_time = 0`);
//   * the same input validation runs before a "query" (user names must be
//     alphanumeric, phone numbers digits), because that is what keeps the
//     real Dao's formatted SQL safe;
//   * the password is still lifted out of the first 32 chars of the register
//     token, which is what Dao::AddRegisterInfo does today.
//
// The `fail*` / `throwOnCalls` knobs make the failure paths reachable without
// killing a real database. All state is mutex-guarded: service handler
// threads and the test thread touch it concurrently.
class FakeDao final : public IDao
{
public:
    struct LoginRow
    {
        uint64_t id = 0;
        string userName;
        uint32_t systemType = 0;
        uint32_t deviceType = 0;
        uint32_t channelType = 0;
        string deviceName;
        string deviceId;
        string IP;
        uint64_t loginTime = 0;
        uint64_t logoutTime = 0;
    };

    // ---- IDao -------------------------------------------------------------
    bool AddRegisterInfo(const RegisterReq *req) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("AddRegisterInfo");
        ++calls_["AddRegisterInfo"];
        if (failAddRegisterInfo_)
        {
            return false;
        }

        const string userName = req->header().user_name();
        // same source as the MySQL Dao: the register token field carries
        // md5(password); stored salted the same way. The salt is derived
        // from the user name so assertions stay deterministic.
        const string clientHash = req->header().token().substr(0, 32);

        UserSecureInfo usi;
        usi.userName = userName;
        usi.phoneNumber = req->phone_number();
        usi.salt = joyee::md5("salt-" + userName);
        usi.passwd = joyee::md5(usi.salt + clientHash);
        usi.status = US_Init;
        secure_[userName] = usi;

        UserBasicInfo ubi;
        ubi.userName = userName;
        ubi.userNick = "nick-" + userName;
        ubi.gender = 0;
        ubi.avatar = "avatar-" + userName;
        ubi.signature = "";
        basic_[userName] = ubi;
        return true;
    }

    bool GetUserBasicInfo(string userName, UserBasicInfo &ubi) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("GetUserBasicInfo");
        ++calls_["GetUserBasicInfo"];
        if (!utils::isAlphaNum(userName))
        {
            return false;
        }
        auto it = basic_.find(userName);
        if (it == basic_.end())
        {
            return false;
        }
        ubi = it->second;
        return true;
    }

    bool GetUserSecureInfo(string userName, UserSecureInfo &usi) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("GetUserSecureInfo");
        ++calls_["GetUserSecureInfo"];
        if (!utils::isAlphaNum(userName))
        {
            return false;
        }
        auto it = secure_.find(userName);
        if (it == secure_.end())
        {
            return false;
        }
        usi = it->second;
        return true;
    }

    bool GetUserSecureInfoByPhone(string phoneNumber, UserSecureInfo &usi) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("GetUserSecureInfoByPhone");
        ++calls_["GetUserSecureInfoByPhone"];
        if (!utils::isNum(phoneNumber))
        {
            return false;
        }
        for (auto &e : secure_)
        {
            if (e.second.phoneNumber == phoneNumber)
            {
                usi = e.second;
                return true;
            }
        }
        return false;
    }

    bool GetUserLastLoginInfo(string userName, UserLoginInfo &uli) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("GetUserLastLoginInfo");
        ++calls_["GetUserLastLoginInfo"];
        if (!utils::isAlphaNum(userName) || failGetUserLastLoginInfo_)
        {
            return false;
        }
        const LoginRow *last = nullptr;
        for (auto &row : rows_)
        {
            if (row.userName == userName)
            {
                last = &row; // rows_ is append-only, so the last hit is the newest
            }
        }
        if (last == nullptr)
        {
            return false;
        }
        // the real query does not select user_name, so uli.userName stays empty
        uli.systemType = last->systemType;
        uli.deviceType = last->deviceType;
        uli.channelType = last->channelType;
        uli.deviceName = last->deviceName;
        uli.deviceID = last->deviceId;
        uli.IP = last->IP;
        uli.loginTime = last->loginTime;
        uli.logoutTime = last->logoutTime;
        return true;
    }

    bool UpdateUserBasicInfo(string userName, const BasicInfoItem &info) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("UpdateUserBasicInfo");
        ++calls_["UpdateUserBasicInfo"];
        if (failUpdateUserBasicInfo_)
        {
            return false; // the statement itself failed -> Internal_DB_Error
        }
        if (!utils::isAlphaNum(userName))
        {
            return false;
        }
        auto it = basic_.find(userName);
        if (it == basic_.end() || hideUserFromUpdate_)
        {
            // the UPDATE ran fine but matched no row; the real Dao cannot
            // report that (an UPDATE hitting nothing is still a successful
            // statement), so the service is expected to check existence first
            return false;
        }
        it->second.userNick = info.user_nick();
        it->second.gender = info.gender();
        it->second.avatar = info.avatar();
        it->second.signature = info.signature();
        return true;
    }

    bool AddLoginInfo(const LoginReq *req, uint64_t &loginRowId) override
    {
        // test hook: stall inside the insert, which the service calls
        // between the hub check and the hub install. Outside the fake's own
        // lock, so only the doLogin prologue is widened, not every call.
        milliseconds delay;
        {
            std::lock_guard<std::mutex> g(mutex_);
            delay = addLoginInfoDelay_;
        }
        if (delay.count() > 0)
        {
            std::this_thread::sleep_for(delay);
        }

        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("AddLoginInfo");
        ++calls_["AddLoginInfo"];
        if (failAddLoginInfo_)
        {
            return false;
        }
        LoginRow row;
        row.id = nextRowId_++;
        row.userName = req->header().user_name();
        row.systemType = req->device_info().system_type();
        row.deviceType = req->device_info().device_type();
        row.channelType = req->device_info().channel_type();
        row.deviceName = req->device_info().device_name();
        row.deviceId = req->device_info().device_id();
        row.loginTime = req->header().stamp();
        rows_.push_back(row);
        loginRowId = row.id; // like last_insert_id(), the row just created
        return true;
    }

    bool UpdateLogoutInfo(string userName, uint64_t loginRowId) override
    {
        std::lock_guard<std::mutex> g(mutex_);
        maybeThrow("UpdateLogoutInfo");
        ++calls_["UpdateLogoutInfo"];
        for (auto &row : rows_)
        {
            if (row.id == loginRowId && row.userName == userName && row.logoutTime == 0)
            {
                row.logoutTime = 1; // "now"; only its own row, only once
                return true;
            }
        }
        // no matching open row: the real statement affects 0 rows and the
        // Dao still reports success
        return true;
    }

    utils::PoolStats GetDaoStats() override
    {
        // there is no real pool behind the fake: report one always-available
        // connection so `inspect` still has something sane to show
        return utils::PoolStats{1, 0};
    }

    // ---- test knobs -------------------------------------------------------
    void setFailAddRegisterInfo(bool v)
    {
        std::lock_guard<std::mutex> g(mutex_);
        failAddRegisterInfo_ = v;
    }
    void setFailAddLoginInfo(bool v)
    {
        std::lock_guard<std::mutex> g(mutex_);
        failAddLoginInfo_ = v;
    }
    void setFailGetUserLastLoginInfo(bool v)
    {
        std::lock_guard<std::mutex> g(mutex_);
        failGetUserLastLoginInfo_ = v;
    }
    void setFailUpdateUserBasicInfo(bool v)
    {
        std::lock_guard<std::mutex> g(mutex_);
        failUpdateUserBasicInfo_ = v;
    }
    // every Dao entry point throws, the way mysqlplus does when the server
    // goes away mid-query (used to prove handlers turn that into INTERNAL)
    void setThrowOnCalls(bool v)
    {
        std::lock_guard<std::mutex> g(mutex_);
        throwOnCalls_ = v;
    }

    // widen the login prologue's window between hub check and hub install
    // (the concurrent-login regression test for docs/issues.md issue 4)
    void setAddLoginInfoDelay(milliseconds d)
    {
        std::lock_guard<std::mutex> g(mutex_);
        addLoginInfoDelay_ = d;
    }

    // ---- observation ------------------------------------------------------
    bool hasUser(const string &userName)
    {
        std::lock_guard<std::mutex> g(mutex_);
        return secure_.count(userName) > 0;
    }

    std::optional<UserSecureInfo> secureOf(const string &userName)
    {
        std::lock_guard<std::mutex> g(mutex_);
        auto it = secure_.find(userName);
        if (it == secure_.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    std::optional<UserBasicInfo> basicOf(const string &userName)
    {
        std::lock_guard<std::mutex> g(mutex_);
        auto it = basic_.find(userName);
        if (it == basic_.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    vector<LoginRow> loginRows(const string &userName)
    {
        std::lock_guard<std::mutex> g(mutex_);
        vector<LoginRow> out;
        for (auto &row : rows_)
        {
            if (row.userName == userName)
            {
                out.push_back(row);
            }
        }
        return out;
    }

    // rows for `userName` that were never closed (leaked login rows)
    vector<LoginRow> openLoginRows(const string &userName)
    {
        auto all = loginRows(userName);
        vector<LoginRow> out;
        for (auto &row : all)
        {
            if (row.logoutTime == 0)
            {
                out.push_back(row);
            }
        }
        return out;
    }

    int callCount(const string &op)
    {
        std::lock_guard<std::mutex> g(mutex_);
        auto it = calls_.find(op);
        return it == calls_.end() ? 0 : it->second;
    }

    size_t rowCount()
    {
        std::lock_guard<std::mutex> g(mutex_);
        return rows_.size();
    }

private:
    // caller holds mutex_
    void maybeThrow(const char *op)
    {
        if (throwOnCalls_)
        {
            throw std::runtime_error(string("simulated mysql_exception in ") + op);
        }
    }

    mutable std::mutex mutex_;
    std::unordered_map<string, UserSecureInfo> secure_;
    std::unordered_map<string, UserBasicInfo> basic_;
    vector<LoginRow> rows_;
    std::unordered_map<string, int> calls_;
    uint64_t nextRowId_ = 1;
    bool failAddRegisterInfo_ = false;
    bool failAddLoginInfo_ = false;
    bool failGetUserLastLoginInfo_ = false;
    bool failUpdateUserBasicInfo_ = false;
    bool hideUserFromUpdate_ = false;
    bool throwOnCalls_ = false;
    milliseconds addLoginInfoDelay_{0};
};

} // namespace tests
} // namespace login

#endif

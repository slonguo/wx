#ifndef LOGIN_CONFIG_HPP
#define LOGIN_CONFIG_HPP

#include <mutex>
#include <shared_mutex>
#include <string>
#include <iostream>
#include <fstream>
#include <sstream>
#include <memory>

#include "apps/3rd/loguru.hpp"
#include "apps/3rd/json.hpp"
#include "apps/3rd/sql/mysqlplus.h"
#include "apps/utils/conn_options_jsonify.hpp"

namespace login
{

using std::ifstream;
using std::shared_lock;
using std::shared_mutex;
using std::string;
using std::unique_lock;
using std::string;

using daotk::mysql::connect_options;
using nlohmann::json;

using utils::DBConfig;

struct SvrConfig
{
    string endpoint;
    // string healthKey;
};

void to_json(json &j, const SvrConfig &sc);
void from_json(const json &j, SvrConfig &sc);

enum KickMode
{
    KM_Init = 0,
    KM_KickOld,
    KM_KickNew,
    KM_CNT,
};

struct AdminConfig
{
    // default-initialized: Config::Instance() is usable before Init() (the
    // RPC service only needs kick_mode), and an indeterminate value here
    // made the kick-old/kick-new branch non-deterministic
    KickMode kick_mode = KM_Init;
};

void to_json(json &j, const AdminConfig &ac);
void from_json(const json &j, AdminConfig &ac);

// token/sign secret and token lifetime (docs/issues.md issue 1). Both
// optional in server.json: the defaults are the loud placeholder and a
// day-long TTL, and the server WARNs at startup while the placeholder is
// in use.
struct AuthConfig
{
    // empty means "not configured": BasicSession falls back to its loud
    // placeholder and the server WARNs at startup
    string token_secret;
    uint64_t token_ttl_sec = 86400;
};

void to_json(json &j, const AuthConfig &ac);
void from_json(const json &j, AuthConfig &ac);

// see loguru.hpp for enumeration definitions
struct LogConfig
{
    string file_name;
    int file_mode; // enum FileMode { Truncate, Append };
    int level;     // Info(0) Warn(-1) Error(-2) Fatal(-3)
    int verbosity; // verbosity level: 1 -> 9
};

void to_json(json &j, const LogConfig &lc);
void from_json(const json &j, LogConfig &lc);

struct LoginConfig
{
    SvrConfig svr;
    AdminConfig admin;
    AuthConfig auth;
    DBConfig db;
    LogConfig log;
};

void to_json(json &j, const LoginConfig &lc);
void from_json(const json &j, LoginConfig &lc);



class Config
{
public:
    static Config &Instance()
    {
        static Config c;
        return c;
    }

    Config(const Config &) = delete;
    Config &operator=(Config &) = delete;

    bool Init(string configFile)
    {
        if (configFile.empty())
            return false;
        ifstream s(configFile);
        if (!s.good())
            return false;

        LoginConfig parsed;
        try
        {
            json j;
            s >> j;
            parsed = j.get<LoginConfig>();
        }
        catch (...)
        {
            LOG_F(ERROR, "JSON deserialization error for file:%s", configFile.c_str());
            return false;
        }

        // publish under the write lock, so a concurrent reader never sees a
        // half-swapped LoginConfig
        unique_lock<shared_mutex> lock(mutex_);
        lc_ = parsed;
        return true;
    }

    // Every accessor copies out under the lock rather than returning a
    // reference into lc_. A reference outlives the lock that produced it:
    // `config show` used to serialize the whole LoginConfig while SetKickMode
    // was rewriting it (docs/issues.md issue 6), and GetAdminConfig() looked
    // synchronized while handing back exactly such a dangling-by-safety
    // reference. GetKickMode below is the accessor for the only mutable field.

    LoginConfig GetConfig()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_;
    }

    LogConfig GetLogConfig()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_.log;
    }

    DBConfig GetDBConfig()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_.db;
    }

    SvrConfig GetSvrConfig()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_.svr;
    }

    KickMode GetKickMode()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_.admin.kick_mode;
    }

    AuthConfig GetAuth()
    {
        shared_lock<shared_mutex> lock(mutex_);
        return lc_.auth;
    }

    // Takes the raw int, not a KickMode: the value arrives as an int from
    // admin JSON (and from tests probing the bounds), and forming an out of
    // range enum value before validating it is itself undefined - UBSan
    // flagged exactly that: "load of value 4242, which is not a valid value
    // for type 'KickMode'". Checking as an int and casting only once it is
    // known good keeps the stored value a real enumerator, which is what
    // GetKickMode hands back and doLogin branches on.
    bool SetKickMode(int km)
    {
        if (km > KM_Init && km < KM_CNT)
        {
            unique_lock<shared_mutex> lock(mutex_);
            lc_.admin.kick_mode = static_cast<KickMode>(km);
            return true;
        }
        return false;
    }

private:
    Config() {}

private:
    // value-initialized: Config::Instance() is reachable before Init() (the
    // RPC service only needs kick_mode), and {} leaves nothing indeterminate
    // for a reader to trip over if that happens
    login::LoginConfig lc_{};
    mutable shared_mutex mutex_;
};


}


#endif
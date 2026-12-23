#include <string>
#include <memory>
#include <cstdlib>

#include <grpcpp/grpcpp.h>

#include "apps/3rd/json.hpp"
#include "apps/3rd/loguru.hpp"
#include "apps/login/config.hpp"
#include "apps/login/dao.hpp"
#include "apps/login/defs.hpp"
#include "apps/login/service.hpp"
#include "apps/login/session.hpp"

using std::string;
using std::unique_ptr;

using nlohmann::json;

using grpc::Server;
using grpc::ServerBuilder;

using login::Config;
using login::Dao;
using login::LoginServiceImpl;
using login::SvrConfig;

using loguru::FileMode;
using loguru::Verbosity;

void RunServer(SvrConfig sc)
{
    string serverAddr(sc.endpoint);
    LoginServiceImpl loginService;

    ServerBuilder builder;

    // TODO(slonguo): use secure credentials
    builder.AddListeningPort(serverAddr, grpc::InsecureServerCredentials());
    builder.RegisterService(&loginService);

    unique_ptr<Server> server(builder.BuildAndStart());
    LOG_F(INFO, "server starts at:%s", sc.endpoint.c_str());
    server->Wait();
}

string getBinName(string str, char c = '/')
{
    size_t pos = str.rfind(c);
    if (pos == string::npos)
        return str;
    return str.substr(pos + 1, str.size() - pos);
}

int main(int argc, char **argv)
{

    loguru::init(argc, argv);

    // get and parse config file.
    // use ${bin}.json as the default config if no input is specified.
    string defaultConfigFile = getBinName(argv[0]) + ".json";
    LOG_IF_F(INFO, argc == 1, "no input config, using %s as default", defaultConfigFile.c_str());
    string configFile = (argc > 1) ? argv[1] : defaultConfigFile;
    if (!Config::Instance().Init(configFile))
    {
        // ERROR, not FATAL: loguru's FATAL calls abort(), so a typo in the
        // config file ended in a core dump instead of the exit code below -
        // which was unreachable
        LOG_F(ERROR, "error in parsing config file:%s", configFile.c_str());
        return -1;
    }

    // log settings
    auto logConf = Config::Instance().GetLogConfig();
    loguru::add_file(logConf.file_name.c_str(), FileMode(logConf.file_mode), Verbosity(logConf.level));
    loguru::g_stderr_verbosity = logConf.verbosity;

    json j = Config::Instance().GetConfig();
    LOG_F(INFO, "server config info(user/password obscured):\n\n%s\n", j.dump(4).c_str());

    // init db
    auto dbConf = Config::Instance().GetDBConfig();
    if (!Dao::Instance().Init(dbConf))
    {
        // same reason as above: an unreachable database is a clean startup
        // failure, not a crash to be triaged
        LOG_F(ERROR, "db init failed");
        return -1;
    }

    // close login rows an earlier crash left open (docs/issues.md issue 4);
    // best effort - a failed reconcile must not keep the server down
    uint64_t closedRows = 0;
    if (!Dao::Instance().ReconcileOrphanedLogins(closedRows))
    {
        LOG_F(WARNING, "startup reconcile failed; orphaned login rows stay open");
    }
    else if (closedRows > 0)
    {
        LOG_F(INFO, "startup reconcile closed %llu orphaned login row(s)",
              static_cast<unsigned long long>(closedRows));
    }

    // auth: tokens and request signatures are HMACed with this secret
    // (docs/issues.md issue 1). **Fail closed**: a server running on the
    // source-shipped placeholder is a signing oracle for anyone who read
    // the repo - every token, request signature and admin command could be
    // forged. Refuse to start rather than serve under a public secret.
    // WX_AUTH_SECRET overrides the config file, the orthodox way to keep
    // the secret out of the repo entirely.
    auto authConf = Config::Instance().GetAuth();
    if (const char *envSecret = ::getenv("WX_AUTH_SECRET"))
    {
        if (*envSecret != '\0')
        {
            authConf.token_secret = envSecret;
        }
    }
    login::BasicSession::Instance().Init(authConf.token_secret, authConf.token_ttl_sec);
    if (login::BasicSession::Instance().IsPublicSecret(login::BasicSession::Instance().Secret()))
    {
        LOG_F(ERROR, "auth.token_secret is unset, the built-in placeholder, or the "
                     "demo value that shipped in the repo - all public. Set a private "
                     "auth.token_secret (config file outside the repo) or the "
                     "WX_AUTH_SECRET environment variable. Refusing to start: with a "
                     "public secret anyone could mint tokens and sign admin commands.");
        return -1;
    }

    // start server
    auto svrConf = Config::Instance().GetSvrConfig();
    RunServer(svrConf);

    return 0;
}

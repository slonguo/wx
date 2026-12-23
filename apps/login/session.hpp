#ifndef LOGIN_SESSION_HPP
#define LOGIN_SESSION_HPP

#include <iostream>
#include <string>
#include <cstdint>

#include "apps/utils/strings.hpp"
#include "apps/utils/time.hpp"

namespace login
{
using std::string;
using std::to_string;

// Placeholder for an unconfigured auth.token_secret (docs/issues.md issue
// 1). Running with it is a config bug worth a startup warning, not a
// startup failure - this is a POC whose default must stay runnable.
constexpr const char *kDefaultAuthSecret = "poc-insecure-change-me";
// the demo secret that used to ship in confs/server.json: committed to the
// repo, therefore just as public as the placeholder - denylisted too
constexpr const char *kDemoAuthSecret = "wx-v2-poc-shared-secret";

class ISession
{
public:
    ISession(){};
    virtual ~ISession(){};

    virtual string genSession(string str, string key) = 0;
    virtual bool decodeSession(const string &str, string key, string &result) = 0;
};

class BasicSession : public ISession
{
public:
    static BasicSession &Instance()
    {
        static BasicSession bs;
        return bs;
    }
    BasicSession(const BasicSession &) = delete;
    BasicSession &operator=(BasicSession &) = delete;

private:
    BasicSession() {}

public:
    // Injected once at startup by whoever holds the server config: the
    // server from its Config, and the dev/mock tools (login-admin) from the
    // same server.json - the tools are the trusted side, that is the POC's
    // deployment story (docs/issues.md issue 1). Until Init runs the
    // singleton carries the loud placeholder below.
    void Init(const string &secret, uint64_t ttlSec)
    {
        secret_ = secret.empty() ? string(kDefaultAuthSecret) : secret;
        ttlSec_ = ttlSec;
    }
    const string &Secret() const { return secret_; }
    uint64_t TtlSec() const { return ttlSec_; }
    bool UsingDefaultSecret() const { return secret_ == kDefaultAuthSecret; }

    // Secrets that are public because they are written in this repository:
    // the unset/placeholder default and the demo value that used to ship in
    // confs/server.json. A server running on either is a signing oracle for
    // anyone who cloned the repo - refuse to start (docs/issues.md issue 1).
    static bool IsPublicSecret(const string &secret)
    {
        return secret.empty() || secret == kDefaultAuthSecret || secret == kDemoAuthSecret;
    }

    // tokens are keyed with the server secret, not with the user name: the
    // old key (public information) made "forge a token for any user" a
    // one-liner (docs/issues.md issue 1). A token is therefore only
    // producible by the server (RegisterResp.token) or by a holder of the
    // secret (the mock tooling). The user name stays *inside the payload*
    // too: without it the token would be a bearer credential - a stolen
    // token for bob would validate under alex's header just as well.
    // The payload is "name|sysType|issuedAtMs": delimited so ValidToken can
    // read the issue time back out - a token whose age nobody computes is
    // a permanent credential, no matter what the TTL says.
    string genToken(string name, int sysType, uint64_t stampMillisec = 0)
    {
        if (stampMillisec == 0)
        {
            stampMillisec = utils::NowMilliSec();
        }
        string src = name + "|" + to_string(sysType) + "|" + to_string(stampMillisec);
        return genSession(src, secret_);
    }

    string genSession(string str, string key)
    {
        return utils::encode(str, key);
    }

    bool decodeSession(const string &str, string key, string &result)
    {
        return utils::decode(str, key, result);
    }

    // request signature: HMAC with the server secret over the public field
    // material. The old md5(fields) verified nothing - anyone could re-mac
    // it (smoke's resign_register demo used to be free); now re-signing
    // requires the secret.
    string Sign(const string &fields) const
    {
        return utils::hmacMd5(secret_, fields);
    }

    bool ValidSign(const string &fields, const string &sign) const
    {
        return utils::constantTimeEquals(Sign(fields), sign);
    }

    // token + ownership + expiry + freshness for a request header. Four
    // checks, and the last two are **different** clocks:
    //   - the mac must verify against the server secret;
    //   - the payload must be "<userName>|..." (the token belongs to whom it
    //     was issued to; the separator stops "alex" from riding a token
    //     issued for "alex2");
    //   - **the token's own age**: the issue time embedded in the payload at
    //     mint time must be inside the TTL. Without this the token never
    //     expires - the header stamp is caller-chosen, and logout/update
    //     carry no request sign, so a stolen token replayed with
    //     stamp=now would be valid forever (docs/issues.md issue 1 review);
    //   - the request stamp inside the TTL (replay of stale requests; the
    //     login path also binds it to the sign).
    // |diff| on both tolerates modest clock skew between same-host
    // processes, which is this POC's deployment.
    bool ValidToken(const string &token, const string &userName, uint64_t stampSec,
                    string *payload = nullptr) const
    {
        string dest;
        if (!utils::decode(token, secret_, dest))
        {
            return false;
        }
        if (dest.rfind(userName + "|", 0) != 0)
        {
            return false;
        }
        const uint64_t now = utils::NowSec();
        const uint64_t diff = now > stampSec ? now - stampSec : stampSec - now;
        if (diff > ttlSec_)
        {
            return false;
        }
        const size_t sep = dest.rfind('|');
        if (sep == string::npos)
        {
            return false; // not a payload this server minted
        }
        uint64_t issuedMs = 0;
        try
        {
            issuedMs = std::stoull(dest.substr(sep + 1));
        }
        catch (const std::exception &)
        {
            return false;
        }
        const uint64_t issuedSec = issuedMs / 1000;
        const uint64_t age = now > issuedSec ? now - issuedSec : issuedSec - now;
        if (age > ttlSec_)
        {
            return false; // the token itself has outlived its TTL
        }
        if (payload != nullptr)
        {
            *payload = dest;
        }
        return true;
    }

    // freshness alone: a request stamp inside the TTL (|diff| tolerates
    // modest clock skew). The admin path signs its own fields rather than
    // carrying a session token, but the replay window is the same knob.
    bool ValidStamp(uint64_t stampSec) const
    {
        const uint64_t now = utils::NowSec();
        const uint64_t diff = now > stampSec ? now - stampSec : stampSec - now;
        return diff <= ttlSec_;
    }

private:
    string secret_{kDefaultAuthSecret};
    uint64_t ttlSec_ = 86400; // 24h, overridable via auth.token_ttl_sec
};
} // namespace login

#endif
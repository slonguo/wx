#include <iostream>
#include <algorithm>
#include <sstream>
#include <iterator>
#include <random>

#include "strings.hpp"
#include "apps/3rd/bin2ascii.hpp"
#include "apps/3rd/md5.hpp"

namespace utils
{

using std::back_inserter;
using std::copy;
using std::cout;
using std::endl;
using std::istream_iterator;
using std::istringstream;

using joyee::md5;

static const size_t kMd5Size = 32;

// rfc2104: the MD5 block size is 64 bytes; longer keys are hashed first,
// shorter ones zero-padded. The inner digest is the *raw* 16 bytes (joyee's
// md5 returns hex, so hex2bin converts it back) - making the construction
// byte-for-byte standard HMAC-MD5, testable against the rfc2104 vectors.
string hmacMd5(const string &key, const string &msg)
{
    string k = key.size() > 64 ? hex2bin(md5(key)) : key;
    k.resize(64, '\0');

    string ipad(64, '\0'), opad(64, '\0');
    for (size_t i = 0; i < 64; ++i)
    {
        ipad[i] = static_cast<char>(static_cast<unsigned char>(k[i]) ^ 0x36);
        opad[i] = static_cast<char>(static_cast<unsigned char>(k[i]) ^ 0x5c);
    }
    return md5(opad + hex2bin(md5(ipad + msg)));
}

bool constantTimeEquals(const string &a, const string &b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    }
    return diff == 0;
}

// token wire format: mac(32 hex) + bin2hex(reverse(payload)), where mac is
// HMAC-MD5 over the payload. decode splits it back and re-macs. (The old
// form was md5(payload + key) - a keyed hash, not a MAC - plus 16-char
// space padding that only existed to even out lengths for that construction;
// both are gone, the payload format itself is unchanged.)
string encode(const string &str, const string &key)
{
    return hmacMd5(key, str) + bin2hex(string(str.rbegin(), str.rend()));
}

bool decode(const string &str, const string &key, string &dest)
{
    if (str.size() < kMd5Size || str.size() % 2)
    {
        return false;
    }
    try
    {
        string macStr = str.substr(0, kMd5Size);
        dest = hex2bin(str.substr(kMd5Size, str.size() - kMd5Size));
        std::reverse(dest.begin(), dest.end());
        // constant-time: the mac is the secret here, its comparison must
        // not be a prefix oracle
        return constantTimeEquals(hmacMd5(key, dest), macStr);
    }
    catch (...)
    {
        return false;
    }
}

// pad on the left: padding chars are inserted at the front
void pad2left(string &str, const size_t num, const char paddingChar)
{
    if (num <= str.size())
        return;
    str.insert(str.begin(), num - str.size(), paddingChar);
}

// pad on the right: padding chars are appended at the back
void pad2right(string &str, const size_t num, const char paddingChar)
{
    if (num <= str.size())
        return;
    str.insert(str.end(), num - str.size(), paddingChar);
}

void rtrim(string &str, const char c)
{
    str.erase(str.find_last_not_of(c) + 1);
}

void ltrim(string &str, const char c)
{
    str.erase(0, str.find_first_not_of(c));
}

void trim(string &str, const char c)
{
    ltrim(str, c);
    rtrim(str, c);
}

vector<string> splitByWhitespace(const string &input)
{
    istringstream buffer(input);
    vector<string> ret;

    copy(istream_iterator<string>(buffer), istream_iterator<string>(), back_inserter(ret));
    return ret;
}

void help(map<string, set<SubCmdItem>> &cmds, string command)
{
    // width:80
    // add `_` to `caption` to force alignment with splitter.(talking about paranoid)
    string splitter = "--------------------------------------------------------------------------------\n";
    string caption_ = "| command |   sub command/data  |                   descriptions               |\n";

    cout << splitter << caption_ << splitter;

    auto outputCmd = [](string cmd, set<SubCmdItem> &v) {
        // string cmd(k);

        if (v.size() > 1)
        {
            pad2right(cmd, 78);
            cout << "|" << cmd << "|" << endl;
            for (auto &e : v)
            {
                auto subCmd = e.subCmd, desc = e.desc;
                pad2right(subCmd, 20);
                pad2right(desc, 46);
                cout << "|          " << subCmd << "  " << desc << "|" << endl;
            }
        }
        else
        {
            for (auto &e : v)
            {
                pad2right(cmd, 10);
                auto subCmd = e.subCmd, desc = e.desc;
                pad2right(subCmd, 20);
                pad2right(desc, 46);
                cout << "|" << cmd << subCmd << "  " << desc << "|" << endl;
            }
        }
    };

    if (cmds.find(command) == cmds.end())
    {
        for (auto &[k, v] : cmds)
        {
            outputCmd(k, v);
            cout << splitter;
        }
    }
    else
    {
        outputCmd(command, cmds[command]);
        cout << splitter;
    }
}

static const string kAlphaNums = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
static const string kAlphas = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
static const string kAlphaUppers = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
static const string kAlphaLowers = "abcdefghijklmnopqrstuvwxyz";
static const string kNums = "0123456789";

// https://stackoverflow.com/questions/47977829/generate-a-random-string-in-c11
string randGen(const string &src, size_t len)
{
    if (src.empty())
        return "";
    std::random_device rd;
    std::mt19937 engine(rd());
    std::uniform_int_distribution<> dist(0, src.size() - 1);
    string ret = "";
    for (size_t i = 0; i < len; i++)
    {
        int random_index = dist(engine);
        ret += src[random_index];
    }
    return ret;
}

int randInt(int start, int stop)
{
    if (start >= stop)
        return 0;
    std::random_device rd;                              // obtain a random number from hardware
    std::mt19937 engine(rd());                          // seed the generator
    std::uniform_int_distribution<> distr(start, stop); // define the range
    return distr(engine);
}

string randGenAlpha(size_t len) { return randGen(kAlphas, len); }
string randGenAlphaNum(size_t len) { return randGen(kAlphaNums, len); }
string randGenNumStr(size_t len) { return randGen(kNums, len); }
string randGenAlphaLowerCase(size_t len) { return randGen(kAlphaLowers, len); }
string randGenAlphaUpperCase(size_t len) { return randGen(kAlphaUppers, len); }

} // namespace utils
#ifndef UTILS_STRINGS_HPP
#define UTILS_STRINGS_HPP

#include <string>
#include <stdexcept>
#include <vector>
#include <set>
#include <map>
#include <algorithm>
#include <cctype>



namespace utils
{

using std::map;
using std::set;
using std::string;
using std::vector;

string encode(const string &str, const string &key);
bool decode(const string &str, const string &key, string &dest);

// rfc2104 HMAC with MD5 as the inner hash. The repo has no crypto library
// to link (and the POC rule is no new dependencies), but joyee's md5 is a
// plain H(key) one-liner: md5(payload + key) is not a MAC a reviewer should
// sign off on, so tokens and request signatures use the proper
// H(opad || H(ipad || msg)) construction on top of it instead. (MD5 itself
// stays - swapping the primitive is the dependency-level decision this
// round deliberately does not make; docs/issues.md issue 1 keeps the
// remaining caveat honest.)
string hmacMd5(const string &key, const string &msg);

// Compare two digests without the comparison time leaking where the first
// differing byte is. Fixed-width hex digests only (length is not secret).
bool constantTimeEquals(const string &a, const string &b);
void pad2right(string &str, const size_t num, const char c = ' ');
void pad2left(string &str, const size_t num, const char c = ' ');
void rtrim(string &str, const char c = ' ');
void ltrim(string &str, const char c = ' ');
void trim(string &str, const char c = ' ');

vector<string> splitByWhitespace(const string &input);

struct SubCmdItem
{
    string subCmd;
    string desc;

    SubCmdItem(string sub = "", string desc = "") : subCmd(sub), desc(desc) {}
    bool operator<(const SubCmdItem &rhs) const
    {
        return subCmd < rhs.subCmd || (subCmd == rhs.subCmd && desc < rhs.desc);
    }
};

using CmdMap = map<string, set<SubCmdItem>>;

void help(map<string, set<SubCmdItem>> &cmds, string command = "");
// inline variables (C++17): one shared definition across TUs instead of a
// duplicate namespace-scope definition per including translation unit
// Input predicates. These double as the guard in front of the Dao's
// formatted SQL (apps/login/dao.cc builds queries by splicing user_name and
// phone_number into the statement text), so an empty value must be rejected:
// all_of/any_of are vacuously true, which would let "" through as a legal
// user name. The character functions are handed unsigned char because
// isalnum/isdigit/tolower are undefined for negative char values (any byte
// >= 0x80 in a client-supplied name), the same trap bin2ascii used to walk
// into with its lookup table.
inline auto isWord = [](const string &cmd) {
    return !cmd.empty() &&
           all_of(cmd.begin(), cmd.end(), [](char c) { return isalpha(static_cast<unsigned char>(c)) != 0; });
};
inline auto isAlphaNum = [](const string &str) {
    return !str.empty() &&
           all_of(str.begin(), str.end(), [](char c) { return isalnum(static_cast<unsigned char>(c)) != 0; });
};
inline auto isNum = [](const string &str) {
    return !str.empty() &&
           all_of(str.begin(), str.end(), [](char c) { return isdigit(static_cast<unsigned char>(c)) != 0; });
};
inline auto toLower = [](string &cmd) {for_each(cmd.begin(), cmd.end(), [](char &c) { c = tolower(static_cast<unsigned char>(c)); });return cmd; };
inline auto toUpper = [](string &cmd) {for_each(cmd.begin(), cmd.end(), [](char &c) { c = toupper(static_cast<unsigned char>(c)); });return cmd; };
inline auto in = [](const string &s, vector<string> &vec) -> bool { return std::any_of(vec.begin(), vec.end(), [&s](string &e) { return s == e; }); };

string randGenAlpha(size_t len);
string randGenAlphaNum(size_t len);
string randGenNumStr(size_t len);
string randGenAlphaLowerCase(size_t len);
string randGenAlphaUpperCase(size_t len);

string randGen(const string &src, size_t len);
// Uniform over [start, stop] *inclusive* on both ends. Callers wanting one
// of the values an enum actually defines must pass the last real enumerator,
// not its *_Count sentinel.
int randInt(int start, int stop);

} // namespace utils

#endif

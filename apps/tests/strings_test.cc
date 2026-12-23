// Unit tests for apps/utils/strings.{hpp,cc}: the token encode/decode used
// by sessions, the padding/trimming helpers it relies on, the predicates the
// DAO uses to vet SQL inputs, and the random generators the mock data rests
// on. Replaces the old print-only main() form of this test.

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apps/3rd/bin2ascii.hpp"
#include "apps/3rd/md5.hpp"
#include "apps/utils/strings.hpp"

using std::string;
using std::vector;

namespace
{

// encode()/decode() take their string arguments by (non-const) reference and
// pad them in place, so every call below works on a copy
string makeToken(const string &srcIn, const string &keyIn)
{
    string src = srcIn;
    string key = keyIn;
    return utils::encode(src, key);
}

string decodeOk(const string &srcIn, const string &keyIn)
{
    const string token = makeToken(srcIn, keyIn);
    string key = keyIn;
    string dest;
    EXPECT_TRUE(utils::decode(token, key, dest)) << "decode failed for src=" << srcIn;
    return dest;
}

} // namespace

TEST(StringsTest, EncodeDecodeRoundTrip)
{
    struct Case
    {
        string src;
        string key;
    };
    const vector<Case> cases = {
        {"14//1589932232432", "alex"},
        {"43+1589932232323", "felix"},
        {"121589932232121", "bob"},
        {"721589932232129", "minkov"},
        // longer than the 16-char pad width
        {"21589932232129000000000000", "liapunov"},
        // exactly the pad width
        {"0123456789abcdef", "user"},
    };

    for (const auto &c : cases)
    {
        EXPECT_EQ(c.src, decodeOk(c.src, c.key)) << "src=" << c.src << " key=" << c.key;
    }
}

TEST(StringsTest, TokenLayoutIsHmacThenReversedHex)
{
    const string src = "141589932232432";
    const string key = "alex";
    const string token = makeToken(src, key);

    // HMAC-MD5(payload, key), followed by bin2hex of the payload reversed.
    // (The layout used to open with md5(payload + key) over 16-char padded
    // halves - a keyed hash, not a MAC; docs/issues.md issue 1 replaced it
    // with the rfc2104 construction and dropped the padding hack.)
    EXPECT_EQ(utils::hmacMd5(key, src) + bin2hex(string(src.rbegin(), src.rend())), token);
    EXPECT_EQ(32u + 2 * src.size(), token.size());

    // any payload length is carried verbatim - there is no pad width anymore
    const string longSrc = "21589932232129000000000000";
    EXPECT_EQ(32u + 2 * longSrc.size(), makeToken(longSrc, key).size());
}

TEST(StringsTest, PayloadIsCarriedVerbatim)
{
    // The old encode() padded payloads to 16 chars and decode() rtrims them,
    // collapsing payloads that differ only in trailing spaces. With the HMAC
    // layout the payload round-trips byte for byte - including spaces.
    const string token = makeToken("ab  ", "alex");
    EXPECT_EQ("ab  ", decodeOk("ab  ", "alex"));
    EXPECT_EQ("", decodeOk("", "alex"));
    EXPECT_NE(makeToken("ab", "alex"), makeToken("ab  ", "alex"));
}

TEST(StringsTest, EncodeLeavesItsArgumentsAlone)
{
    // the old signature took both arguments by non-const reference and
    // *padded them in place*; a caller reusing them saw the padding. The
    // HMAC layout needs no padding, and the signature is const& now.
    const string src = "ab";
    const string key = "cd";
    utils::encode(src, key);
    EXPECT_EQ("ab", src);
    EXPECT_EQ("cd", key);
}

TEST(StringsTest, HmacMd5KnownAnswerVectors)
{
    // rfc2104 appendix A.1 vectors (cross-checked with
    // `openssl dgst -md5 -hmac`), proving the construction is *standard*
    // HMAC-MD5 - inner digest raw, not hex-nested
    EXPECT_EQ("9294727a3638bb1c13f48ef8158bfc9d",
              utils::hmacMd5(string(16, '\x0b'), "Hi There"));
    EXPECT_EQ("750c783e6ab0b503eaa86e310a5db738",
              utils::hmacMd5("Jefe", "what do ya want for nothing?"));
    EXPECT_EQ("2ab8b9a9f7d3894d15ad8383b97044b2",
              utils::hmacMd5(string(20, '\xaa'), string(50, '\xdd')));
    // key longer than the 64-byte block gets hashed first
    EXPECT_EQ("6b1ab7fe4bd7bf8f0b62e6ce61b9d0cd",
              utils::hmacMd5(string(80, '\xaa'),
                             "Test Using Larger Than Block-Size Key - Hash Key First"));
    EXPECT_EQ(32u, utils::hmacMd5("", "").size());
}

TEST(StringsTest, ConstantTimeEqualsBasics)
{
    EXPECT_TRUE(utils::constantTimeEquals("abc", "abc"));
    EXPECT_FALSE(utils::constantTimeEquals("abc", "abd"));
    // embedded NUL needs an explicit size - string("abc\0e") from a const
    // char* would stop at the NUL and silently compare "abc" to "abc"
    EXPECT_FALSE(utils::constantTimeEquals("abc", string("abc\0e", 5)));
    EXPECT_TRUE(utils::constantTimeEquals("", ""));
    EXPECT_FALSE(utils::constantTimeEquals("", "a"));
}

TEST(StringsTest, DecodeRejectsWrongKey)
{
    const string token = makeToken("141589932232432", "alex");
    string key = "bob";
    string dest;
    EXPECT_FALSE(utils::decode(token, key, dest));
}

TEST(StringsTest, DecodeRejectsTamperedPayload)
{
    string token = makeToken("141589932232432", "alex");
    // flip one character of the hex payload half (after the 32-char md5)
    token[40] = token[40] == '0' ? '1' : '0';
    string key = "alex";
    string dest;
    EXPECT_FALSE(utils::decode(token, key, dest));
}

TEST(StringsTest, DecodeRejectsMalformedTokens)
{
    string key = "alex";
    string dest;
    EXPECT_FALSE(utils::decode("", key, dest));
    EXPECT_FALSE(utils::decode("tooshort", key, dest));         // < 32 chars
    EXPECT_FALSE(utils::decode(string(33, 'a'), key, dest));    // odd length
    EXPECT_FALSE(utils::decode(string(32, 'a') + "zz", key, dest)); // invalid hex
}

TEST(StringsTest, Pad2leftInsertsAtFront)
{
    string s = "abc";
    utils::pad2left(s, 6, '-');
    EXPECT_EQ("---abc", s);
}

TEST(StringsTest, Pad2rightInsertsAtBack)
{
    string s = "abc";
    utils::pad2right(s, 6, '-');
    EXPECT_EQ("abc---", s);
}

TEST(StringsTest, PaddingIsANoopWhenAlreadyLongEnough)
{
    string left = "abcdef";
    string right = "abcdef";
    utils::pad2left(left, 6, '-');
    utils::pad2right(right, 6, '-');
    EXPECT_EQ("abcdef", left);
    EXPECT_EQ("abcdef", right);

    utils::pad2left(left, 3, '-');
    utils::pad2right(right, 3, '-');
    EXPECT_EQ("abcdef", left);
    EXPECT_EQ("abcdef", right);
}

TEST(StringsTest, Trimming)
{
    string s = "   hi   ";
    utils::ltrim(s);
    EXPECT_EQ("hi   ", s);
    utils::rtrim(s);
    EXPECT_EQ("hi", s);

    string t = "xxhixx";
    utils::trim(t, 'x');
    EXPECT_EQ("hi", t);

    string all = "    ";
    utils::trim(all);
    EXPECT_EQ("", all);

    string none = "abc";
    utils::trim(none);
    EXPECT_EQ("abc", none);
}

TEST(StringsTest, SplitByWhitespace)
{
    EXPECT_EQ(vector<string>({}), utils::splitByWhitespace(""));
    EXPECT_EQ(vector<string>({}), utils::splitByWhitespace("   \t  "));
    EXPECT_EQ((vector<string>{"register", "alex"}), utils::splitByWhitespace("register  alex"));
    EXPECT_EQ((vector<string>{"a", "b", "c"}), utils::splitByWhitespace(" a \tb\n c "));
}

TEST(StringsTest, Predicates)
{
    string word = "hello", notWord = "hell0", alphaNum = "user123", digits = "15512345678";
    string mixed = "user-123";
    string empty;

    EXPECT_TRUE(utils::isWord(word));
    EXPECT_FALSE(utils::isWord(notWord));
    EXPECT_FALSE(utils::isWord(alphaNum));
    EXPECT_FALSE(utils::isWord(empty));

    EXPECT_TRUE(utils::isAlphaNum(alphaNum));
    EXPECT_TRUE(utils::isAlphaNum(word));
    EXPECT_FALSE(utils::isAlphaNum(mixed));
    // These predicates are the guard in front of the Dao's formatted SQL, so
    // "" must not pass even though all_of is vacuously true: an empty user
    // name would otherwise be registrable and lookupable.
    EXPECT_FALSE(utils::isAlphaNum(empty));
    EXPECT_FALSE(utils::isNum(empty));

    // A byte >= 0x80 in a client-supplied name must not reach isalnum/isdigit
    // as a negative char (undefined behaviour; the same trap bin2ascii used
    // to walk into with its lookup table).
    const string highByte = string("user") + static_cast<char>(0xC3);
    EXPECT_FALSE(utils::isAlphaNum(highByte));
    EXPECT_FALSE(utils::isNum(highByte));

    EXPECT_TRUE(utils::isNum(digits));
    EXPECT_FALSE(utils::isNum(alphaNum));
    string digitsWithLetter = "1551234567a";
    EXPECT_FALSE(utils::isNum(digitsWithLetter));

    vector<string> haystack{"register", "login"};
    EXPECT_TRUE(utils::in("login", haystack));
    EXPECT_FALSE(utils::in("logout", haystack));
}

TEST(StringsTest, CaseConverters)
{
    string lower = "AbC", upper = "AbC";
    EXPECT_EQ("abc", utils::toLower(lower));
    EXPECT_EQ("ABC", utils::toUpper(upper));
}

TEST(StringsTest, RandomGeneratorsRespectLengthAndCharset)
{
    struct Case
    {
        const char *name;
        string (*gen)(size_t);
        bool (*allowed)(char);
    };
    const vector<Case> cases = {
        {"randGenAlpha", &utils::randGenAlpha, [](char c) { return std::isalpha(c) != 0; }},
        {"randGenAlphaNum", &utils::randGenAlphaNum, [](char c) { return std::isalnum(c) != 0; }},
        {"randGenNumStr", &utils::randGenNumStr, [](char c) { return std::isdigit(c) != 0; }},
        {"randGenAlphaLowerCase", &utils::randGenAlphaLowerCase, [](char c) { return std::islower(c) != 0; }},
        {"randGenAlphaUpperCase", &utils::randGenAlphaUpperCase, [](char c) { return std::isupper(c) != 0; }},
    };

    for (const auto &c : cases)
    {
        for (size_t len : {size_t(0), size_t(1), size_t(4), size_t(64)})
        {
            const string s = c.gen(len);
            EXPECT_EQ(len, s.size()) << c.name;
            for (char ch : s)
            {
                EXPECT_TRUE(c.allowed(ch)) << c.name << " produced '" << ch << "'";
            }
        }
    }
}

TEST(StringsTest, RandomGeneratorsAreNotConstant)
{
    // a generator stuck on one value would silently make every mock token the
    // same; with 64 alnum chars the chance of a coincidence is negligible
    const string a = utils::randGenAlphaNum(64);
    const string b = utils::randGenAlphaNum(64);
    EXPECT_NE(a, b);
}

TEST(StringsTest, RandGenWithEmptySource)
{
    EXPECT_EQ("", utils::randGen("", 10));
}

TEST(StringsTest, RandIntStaysInRange)
{
    for (int i = 0; i < 200; ++i)
    {
        const int v = utils::randInt(1, 6);
        EXPECT_GE(v, 1);
        EXPECT_LE(v, 6);
    }
    // degenerate ranges return 0 rather than throwing
    EXPECT_EQ(0, utils::randInt(5, 5));
    EXPECT_EQ(0, utils::randInt(6, 5));
}

TEST(StringsTest, HelpPrintsATable)
{
    utils::CmdMap cmds = {
        {"register", {{"", "register a new user"}}},
        {"mock", {{"register", "mock register data"}, {"login", "mock login data"}}},
    };

    ::testing::internal::CaptureStdout();
    utils::help(cmds);           // all commands
    utils::help(cmds, "mock");   // single command
    utils::help(cmds, "unknown");// falls back to the full listing
    const string out = ::testing::internal::GetCapturedStdout();

    EXPECT_NE(string::npos, out.find("register"));
    EXPECT_NE(string::npos, out.find("mock login data"));
    EXPECT_NE(string::npos, out.find("-----"));
}

// Tests for the vendored single-header md5 (apps/3rd/md5.{hpp,cc}), the
// primitive every sign and session token is built from. Replaces the old
// print-only main() form of this test.

#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "apps/3rd/md5.hpp"

using std::string;
using std::vector;

TEST(Md5Test, KnownVectors)
{
    const vector<std::pair<string, string>> cases = {
        {"", "d41d8cd98f00b204e9800998ecf8427e"},
        {"1", "c4ca4238a0b923820dcc509a6f75849b"},
        {"123456", "e10adc3949ba59abbe56e057f20f883e"},
        {"abc", "900150983cd24fb0d6963f7d28e17f72"},
        {"message digest", "f96b697d7cb7938d525a2f31aaf161d0"},
        {"abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b"},
        {"The quick brown fox jumps over the lazy dog", "9e107d9d372bb6826bd81d3542a419d6"},
        {"ffffffff", "3028879ab8d5c87dc023049fa5bb5c1a"},
        {"qwertyuiop", "6eea9b7ef19179a06954edd0f6c05ceb"},
    };

    for (const auto &c : cases)
    {
        EXPECT_EQ(c.second, joyee::md5(c.first)) << "input: " << c.first;
    }
}

TEST(Md5Test, OutputIsAlways32LowercaseHexChars)
{
    const vector<string> inputs = {"", "x", string(1000, 'a'), string(65, 'b'), "hello world"};
    for (const auto &in : inputs)
    {
        const string digest = joyee::md5(in);
        ASSERT_EQ(32u, digest.size());
        for (char c : digest)
        {
            EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << "got " << c;
        }
    }
}

TEST(Md5Test, IsDeterministic)
{
    EXPECT_EQ(joyee::md5("same input"), joyee::md5("same input"));
}

TEST(Md5Test, DifferentInputsDifferentDigests)
{
    EXPECT_NE(joyee::md5("alex"), joyee::md5("bob"));
    // the 56/64-byte boundaries are where md5's padding changes shape
    EXPECT_NE(joyee::md5(string(55, 'a')), joyee::md5(string(56, 'a')));
    EXPECT_NE(joyee::md5(string(63, 'a')), joyee::md5(string(64, 'a')));
}

TEST(Md5Test, HandlesHighBitBytes)
{
    // 0x80 is the padding byte md5 itself uses; a naive implementation
    // confuses it with a terminator
    const string digest = joyee::md5(string("\x80", 1));
    EXPECT_EQ(32u, digest.size());
    EXPECT_NE(joyee::md5(""), digest);
}

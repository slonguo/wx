// Tests for the vendored bin2ascii helpers (apps/3rd/bin2ascii.hpp):
// bin2hex/hex2bin are used by utils::encode/decode to carry the session
// token's payload, b64_* by the admin client. Includes the high-bit byte
// cases that used to index the lookup tables out of bounds (see the comments
// in the header).

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apps/3rd/bin2ascii.hpp"

using std::string;
using std::vector;

TEST(Bin2AsciiTest, HexRoundTrip)
{
    const vector<string> cases = {"", "hello", "world", "111", "15723456734", string(64, 'x')};
    for (const auto &s : cases)
    {
        const string hex = bin2hex(s);
        EXPECT_EQ(2u * s.size(), hex.size());
        EXPECT_EQ(s, hex2bin(hex)) << "input: " << s;
    }
}

TEST(Bin2AsciiTest, HexEncodingIsLowercase)
{
    EXPECT_EQ("616263", bin2hex("abc"));
    EXPECT_EQ("00", bin2hex(string("\0", 1)));
}

TEST(Bin2AsciiTest, HexRoundTripWithHighBitBytes)
{
    // regression: the lookup tables were indexed with a signed char, so any
    // byte >= 0x80 read before the beginning of the table (caught by ASan)
    string bytes;
    for (int i = 0; i < 256; ++i)
    {
        bytes.push_back(static_cast<char>(i));
    }
    const string hex = bin2hex(bytes);
    ASSERT_EQ(512u, hex.size());
    EXPECT_EQ(bytes, hex2bin(hex));
    EXPECT_EQ("ff807f00", bin2hex(string("\xff\x80\x7f\x00", 4)));
}

TEST(Bin2AsciiTest, Hex2binRejectsMalformedInput)
{
    EXPECT_THROW(hex2bin("abc"), std::runtime_error);       // odd length
    EXPECT_THROW(hex2bin("zz"), std::runtime_error);        // not hex digits
    EXPECT_THROW(hex2bin(string("\xb0\xc1", 2)), std::runtime_error); // high-bit, non-hex chars
    EXPECT_THROW(hex2bin("a"), std::runtime_error);
    EXPECT_NO_THROW(hex2bin(""));
}

TEST(Bin2AsciiTest, Base64RoundTrip)
{
    const vector<string> cases = {"", "h", "he", "hel", "hello", "Man", "15723456734",
                                  string(300, 'q')};
    for (const auto &s : cases)
    {
        const string enc = b64_encode(s);
        EXPECT_EQ(0u, enc.size() % 4) << "input: " << s;
        EXPECT_EQ(s, b64_decode(enc)) << "input: " << s;
    }
}

TEST(Bin2AsciiTest, Base64KnownVectorsAndPadding)
{
    EXPECT_EQ("TWFu", b64_encode("Man"));
    EXPECT_EQ("TWE=", b64_encode("Ma"));
    EXPECT_EQ("TWFu", b64_encode("Man"));
    EXPECT_EQ("", b64_encode(""));
    EXPECT_EQ("Ma", b64_decode("TWE="));
}

TEST(Bin2AsciiTest, Base64RejectsMalformedInput)
{
    EXPECT_THROW(b64_decode("YW"), std::runtime_error);   // not a multiple of 4
    EXPECT_THROW(b64_decode("YW!="), std::runtime_error); // invalid symbol
    EXPECT_NO_THROW(b64_decode(""));
}

/// @file        hex_test.cpp
/// @brief       字节序列与十六进制文本互转的测试。
#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "mjbase/util/hex.hpp"

using mjbase::util::hexDigitValue;
using mjbase::util::hexText;
using mjbase::util::parseHexText;
using mjbase::util::putHexByte;

TEST(MjUtilHexTest, HexTextIsLowercaseTwoDigitsPerByte)
{
    const ca::u8 bytes[] = {0x00, 0x0f, 0x10, 0xa5, 0xff};
    EXPECT_EQ(hexText(bytes, 5), "000f10a5ff");
    EXPECT_EQ(hexText(bytes, 0), "");
    EXPECT_EQ(hexText(std::string_view{"\x00\xff\x7f", 3}), "00ff7f");
}

TEST(MjUtilHexTest, PutHexByteWritesTwoDigits)
{
    char out[2] = {};
    putHexByte(out, 0xca);
    EXPECT_EQ(out[0], 'c');
    EXPECT_EQ(out[1], 'a');
}

TEST(MjUtilHexTest, ParseAcceptsBothCases)
{
    EXPECT_EQ(parseHexText("00ff10A5"), std::string("\x00\xff\x10\xa5", 4));
    EXPECT_EQ(parseHexText(""), "");
}

TEST(MjUtilHexTest, ParseRejectsOddLengthAndNonHex)
{
    EXPECT_EQ(parseHexText("0"), "");
    EXPECT_EQ(parseHexText("0g"), "");
    EXPECT_EQ(parseHexText(" 1"), "");
    EXPECT_EQ(parseHexText("1 "), "");
}

TEST(MjUtilHexTest, HexDigitValueCoversBothCases)
{
    EXPECT_EQ(hexDigitValue('0'), 0);
    EXPECT_EQ(hexDigitValue('9'), 9);
    EXPECT_EQ(hexDigitValue('a'), 10);
    EXPECT_EQ(hexDigitValue('F'), 15);
    EXPECT_EQ(hexDigitValue('g'), -1);
    EXPECT_EQ(hexDigitValue(' '), -1);
}

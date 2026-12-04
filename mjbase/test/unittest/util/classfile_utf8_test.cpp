/// @file        classfile_utf8_test.cpp
/// @brief       常量池 modified UTF-8 边界转换的测试。
#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "mjbase/util/classfile_utf8.hpp"

using mjbase::util::classFileUtf8ToString;
using mjbase::util::utf16ToMutf8;
using mjbase::util::utf8StringToClassFile;

namespace {

/// "a" + NUL + U+1F600 + "b" 的标准 UTF-8。
std::string plainSample()
{
    return std::string("a\0\xF0\x9F\x98\x80", 6) + "b";
}

/// 同一串的 modified UTF-8：NUL → C0 80，增补平面 → 代理对各 3 字节。
std::string modifiedSample()
{
    return std::string("a\xC0\x80") + "\xED\xA0\xBD\xED\xB8\x80" + "b";
}

}   // namespace

TEST(MjUtilClassfileUtf8Test, EncodeRewritesNulAndSupplementaryOnly)
{
    const std::string once = utf8StringToClassFile(plainSample());
    EXPECT_EQ(once, modifiedSample());
    EXPECT_EQ(classFileUtf8ToString(once), plainSample());
}

TEST(MjUtilClassfileUtf8Test, EncodeIsIdempotentOnModifiedForm)
{
    const std::string once = utf8StringToClassFile(plainSample());
    EXPECT_EQ(utf8StringToClassFile(once), once);
}

TEST(MjUtilClassfileUtf8Test, MalformedBytesPassThroughUnchanged)
{
    const std::string_view truncated{"\xF0\x9F", 2};
    EXPECT_EQ(utf8StringToClassFile(truncated), truncated);
    const std::string loneHigh{"\xED\xA0\xBD", 3};
    EXPECT_EQ(classFileUtf8ToString(loneHigh), loneHigh);
}

TEST(MjUtilClassfileUtf8Test, Utf16ToMutf8EncodesNulAndSurrogatePair)
{
    const ca::u16 units[] = {0x0041, 0x0000, 0xD83D, 0xDE00};
    std::string    out;
    EXPECT_TRUE(utf16ToMutf8(units, 4, out));
    EXPECT_EQ(out, std::string("A\xC0\x80") + "\xED\xA0\xBD\xED\xB8\x80");
    EXPECT_TRUE(utf16ToMutf8(units, 0, out));
    EXPECT_TRUE(out.empty());
}

TEST(MjUtilClassfileUtf8Test, Utf16ToMutf8RejectsUnpairedSurrogate)
{
    const ca::u16 units[] = {0xD83D, 0x0041};
    std::string    out = "keep";
    EXPECT_FALSE(utf16ToMutf8(units, 2, out));
    EXPECT_EQ(out, "keep");
}

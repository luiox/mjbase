// Java 标准库数字解析的接收面：符号、边界值、溢出、尾随杂质与无符号 radix。
#include <gtest/gtest.h>

#include <limits>
#include <string_view>

#include "mjbase/pass/java_number_parse.hpp"

namespace {

using mjbase::pass::java_number_parse::parseJavaInt;
using mjbase::pass::java_number_parse::parseJavaLong;
using mjbase::pass::java_number_parse::parseJavaUnsignedLong;

}   // namespace

TEST(MjPassJavaNumberParseTest, parseIntAcceptsSignAndRange)
{
    ca::i32 value = 0;
    ASSERT_TRUE(parseJavaInt("42", value));
    EXPECT_EQ(value, 42);
    ASSERT_TRUE(parseJavaInt("+42", value));
    EXPECT_EQ(value, 42);
    ASSERT_TRUE(parseJavaInt("-42", value));
    EXPECT_EQ(value, -42);
    ASSERT_TRUE(parseJavaInt("2147483647", value));
    EXPECT_EQ(value, std::numeric_limits<ca::i32>::max());
    ASSERT_TRUE(parseJavaInt("-2147483648", value));
    EXPECT_EQ(value, std::numeric_limits<ca::i32>::min());
}

TEST(MjPassJavaNumberParseTest, parseIntRejectsWhatJavaRejects)
{
    ca::i32 value = 7;
    for (const std::string_view text : {"", "+", "-", "+-1", "-+1", "++1", "--1", " 1", "1 ",
                                        "1x", "0x10", "2147483648", "-2147483649", "9999999999"}) {
        EXPECT_FALSE(parseJavaInt(text, value)) << text;
        EXPECT_EQ(value, 7) << text;   // 拒收不改写出参
    }
}

TEST(MjPassJavaNumberParseTest, parseLongMatchesIntRulesOnWiderRange)
{
    ca::i64 value = 0;
    ASSERT_TRUE(parseJavaLong("2147483648", value));
    EXPECT_EQ(value, 2147483648LL);
    ASSERT_TRUE(parseJavaLong("-9223372036854775808", value));
    EXPECT_EQ(value, std::numeric_limits<ca::i64>::min());
    ca::i64 kept = 5;
    EXPECT_FALSE(parseJavaLong("+-1", kept));
    EXPECT_EQ(kept, 5);
    EXPECT_FALSE(parseJavaLong("9223372036854775808", kept));
}

TEST(MjPassJavaNumberParseTest, parseUnsignedLongTakesRadixAndNoMinus)
{
    ca::i64 value = 0;
    ASSERT_TRUE(parseJavaUnsignedLong("ff", 16, value));
    EXPECT_EQ(value, 255);
    ASSERT_TRUE(parseJavaUnsignedLong("18446744073709551615", 10, value));
    EXPECT_EQ(value, -1);   // 2^64 - 1 按位落 i64
    ASSERT_TRUE(parseJavaUnsignedLong("+777", 8, value));
    EXPECT_EQ(value, 511);
    EXPECT_FALSE(parseJavaUnsignedLong("-1", 10, value));
    EXPECT_FALSE(parseJavaUnsignedLong("8", 8, value));
    EXPECT_FALSE(parseJavaUnsignedLong("1", 1, value));
    EXPECT_FALSE(parseJavaUnsignedLong("1", 37, value));
    EXPECT_FALSE(parseJavaUnsignedLong("", 10, value));
}

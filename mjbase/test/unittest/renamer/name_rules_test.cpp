/// @file        name_rules_test.cpp
/// @brief       成员名合法性规则单测：保留名/字面量判定、可直书判定、
///              非法名兜底净化（关键字尾 _、数字起始前 _、非法字符映 _）。
#include <gtest/gtest.h>

#include "mjbase/renamer/name_rules.hpp"

namespace mjbase::renamer {

namespace {

TEST(MjRenamerNameRulesTest, reservedAndLiteralNamesAreRecognized)
{
    EXPECT_TRUE(isReservedMethodName("<init>"));
    EXPECT_TRUE(isReservedMethodName("<clinit>"));
    EXPECT_FALSE(isReservedMethodName("init"));

    EXPECT_TRUE(isJavaLiteralName("true"));
    EXPECT_TRUE(isJavaLiteralName("false"));
    EXPECT_TRUE(isJavaLiteralName("null"));
    EXPECT_FALSE(isJavaLiteralName("do"));
    EXPECT_FALSE(isJavaLiteralName("True"));
}

TEST(MjRenamerNameRulesTest, legalMemberNameChecksIdentifierAndKeywords)
{
    EXPECT_TRUE(isLegalMemberName("abc"));
    EXPECT_TRUE(isLegalMemberName("a_2$b"));
    EXPECT_FALSE(isLegalMemberName("2abc"));       // 数字起始
    EXPECT_FALSE(isLegalMemberName("a-b"));        // 非法字符
    EXPECT_FALSE(isLegalMemberName("do"));         // 关键字
    EXPECT_FALSE(isLegalMemberName("if"));
    // 字面量不在关键字表内，本谓词不判字面量（字面量由 isJavaLiteralName 补位）。
    EXPECT_TRUE(isLegalMemberName("true"));
}

TEST(MjRenamerNameRulesTest, sanitizeAppendsUnderscoreToKeywordsAndLiterals)
{
    EXPECT_EQ(sanitizeMemberName("do"), "do_");
    EXPECT_EQ(sanitizeMemberName("if"), "if_");
    EXPECT_EQ(sanitizeMemberName("new"), "new_");
    EXPECT_EQ(sanitizeMemberName("true"), "true_");
    EXPECT_EQ(sanitizeMemberName("null"), "null_");
}

TEST(MjRenamerNameRulesTest, sanitizePrefixesDigitStartAndMapsIllegalChars)
{
    EXPECT_EQ(sanitizeMemberName("2"), "_2");
    EXPECT_EQ(sanitizeMemberName("9l"), "_9l");
    EXPECT_EQ(sanitizeMemberName("a;b"), "a_b");
    EXPECT_EQ(sanitizeMemberName("x.y"), "x_y");
    EXPECT_EQ(sanitizeMemberName(""), "_");        // 防御占位
}

TEST(MjRenamerNameRulesTest, sanitizeKeepsLegalNamesUntouched)
{
    EXPECT_EQ(sanitizeMemberName("abc"), "abc");
    EXPECT_EQ(sanitizeMemberName("a_2$b"), "a_2$b");
    // 净化结果恒为可直书名（非关键字/字面量）。
    ASSERT_FALSE(isJavaLiteralName(sanitizeMemberName("2")));
    ASSERT_TRUE(isLegalMemberName(sanitizeMemberName("2")));
    ASSERT_TRUE(isLegalMemberName(sanitizeMemberName("a;b")));
}

}   // namespace

}   // namespace mjbase::renamer

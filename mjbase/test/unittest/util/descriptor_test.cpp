/// @file        descriptor_test.cpp
/// @brief       描述符只读拆解的测试。
#include <gtest/gtest.h>

#include <string_view>
#include <vector>

#include "mjbase/util/descriptor.hpp"

using mjbase::util::parseMethodDesc;
using mjbase::util::paramTypes;
using mjbase::util::skipFieldType;

namespace {

constexpr std::string_view::size_type npos = std::string_view::npos;

}   // namespace

TEST(MjUtilDescriptorTest, SkipFieldTypeCoversBaseClassAndArray)
{
    EXPECT_EQ(skipFieldType("IJ", 0), 1u);
    EXPECT_EQ(skipFieldType("Ljava/lang/String;X", 0), 18u);
    EXPECT_EQ(skipFieldType("[[Ljava/lang/String;V", 0), 20u);
    EXPECT_EQ(skipFieldType("[IX", 0), 2u);
}

TEST(MjUtilDescriptorTest, SkipFieldTypeRejectsMalformedAndVoid)
{
    EXPECT_EQ(skipFieldType("V", 0), npos);
    EXPECT_EQ(skipFieldType("Lno-semi", 0), npos);
    EXPECT_EQ(skipFieldType("[", 0), npos);
    EXPECT_EQ(skipFieldType("[Q", 0), npos);
    EXPECT_EQ(skipFieldType("I", 5), npos);
}

TEST(MjUtilDescriptorTest, ParseMethodDescGivesSlotsAndReturnChar)
{
    std::vector<mjbase::util::ParamType> params;
    char                                 ret = 'V';
    EXPECT_TRUE(parseMethodDesc("(IJ[Ljava/lang/String;D)Z", params, ret));
    ASSERT_EQ(params.size(), 4u);
    EXPECT_EQ(params[0].typeChar, 'I');
    EXPECT_EQ(params[0].slots, 1u);
    EXPECT_EQ(params[1].typeChar, 'J');
    EXPECT_EQ(params[1].slots, 2u);
    EXPECT_EQ(params[2].typeChar, '[');
    EXPECT_EQ(params[2].slots, 1u);
    EXPECT_EQ(params[3].typeChar, 'D');
    EXPECT_EQ(params[3].slots, 2u);
    EXPECT_EQ(ret, 'Z');

    EXPECT_TRUE(parseMethodDesc("()Ljava/lang/Object;", params, ret));
    EXPECT_EQ(ret, 'L');
    EXPECT_TRUE(params.empty());
}

TEST(MjUtilDescriptorTest, ParseMethodDescRejectsMalformedAndVoidReturn)
{
    std::vector<mjbase::util::ParamType> params;
    char                                 ret = 'V';
    // 失败时 params 保留已解析的部分，调用方按返回值判断，不读 params。
    EXPECT_FALSE(parseMethodDesc("(I)V", params, ret));
    ASSERT_EQ(params.size(), 1u);
    EXPECT_EQ(params[0].typeChar, 'I');
    EXPECT_FALSE(parseMethodDesc("(I", params, ret));
    EXPECT_FALSE(parseMethodDesc("I)V", params, ret));
    EXPECT_FALSE(parseMethodDesc("(I)X", params, ret));
    EXPECT_FALSE(parseMethodDesc("(I)IZ", params, ret));
}

TEST(MjUtilDescriptorTest, ParamTypesSplitsAndStopsAtFirstBadType)
{
    const auto types = paramTypes("(IJ[Ljava/lang/String;)V");
    ASSERT_EQ(types.size(), 3u);
    EXPECT_EQ(types[0], "I");
    EXPECT_EQ(types[1], "J");
    EXPECT_EQ(types[2], "[Ljava/lang/String;");
    EXPECT_TRUE(paramTypes("()V").empty());
    EXPECT_TRUE(paramTypes("Ljava/lang/String;").empty());
    const auto partial = paramTypes("(ILno-semi)V");
    ASSERT_EQ(partial.size(), 1u);
    EXPECT_EQ(partial[0], "I");
}

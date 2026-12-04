/// @file        local_variable_util_test.cpp
/// @brief       局部变量表共用槽位助手的测试。
#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "mjbase/pass/local_variable_util.hpp"

using jbc::analysis::VKind;
using jbc::analysis::VType;
using mjbase::pass::local_variable_util::kindDesc;
using mjbase::pass::local_variable_util::seedArgSlots;
using mjbase::pass::local_variable_util::vtypeDesc;

TEST(MjPassLocalVariableUtilTest, SeedArgSlotsLaysOutLongAndDoubleAsTwoSlots)
{
    std::vector<std::pair<ca::u32, std::string>> out;
    const ca::u32 used = seedArgSlots("(IJ[Ljava/lang/String;D)V", 1, out);
    EXPECT_EQ(used, 6u);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[0].first, 1u);
    EXPECT_EQ(out[0].second, "I");
    EXPECT_EQ(out[1].first, 2u);
    EXPECT_EQ(out[1].second, "J");
    EXPECT_EQ(out[2].first, 4u);
    EXPECT_EQ(out[2].second, "[Ljava/lang/String;");
    EXPECT_EQ(out[3].first, 5u);
    EXPECT_EQ(out[3].second, "D");

    out.clear();
    EXPECT_EQ(seedArgSlots("()V", 0, out), 0u);
    EXPECT_TRUE(out.empty());
}

TEST(MjPassLocalVariableUtilTest, SeedArgSlotsStopsAtFirstBadType)
{
    std::vector<std::pair<ca::u32, std::string>> out;
    EXPECT_EQ(seedArgSlots("(ILno-semi)V", 0, out), 1u);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].second, "I");
}

TEST(MjPassLocalVariableUtilTest, KindDescMapsOpcodeFamilies)
{
    EXPECT_EQ(kindDesc('I'), "I");
    EXPECT_EQ(kindDesc('L'), "J");
    EXPECT_EQ(kindDesc('F'), "F");
    EXPECT_EQ(kindDesc('D'), "D");
    EXPECT_TRUE(kindDesc('A').empty());
}

TEST(MjPassLocalVariableUtilTest, VtypeDescMapsValueKinds)
{
    EXPECT_EQ(vtypeDesc(VType{VKind::Int}), "I");
    EXPECT_EQ(vtypeDesc(VType{VKind::Float}), "F");
    EXPECT_EQ(vtypeDesc(VType{VKind::Long}), "J");
    EXPECT_EQ(vtypeDesc(VType{VKind::Double}), "D");
    EXPECT_EQ(vtypeDesc(VType::ref("java/lang/String")), "Ljava/lang/String;");
    EXPECT_EQ(vtypeDesc(VType::ref("[I")), "[I");
    EXPECT_TRUE(vtypeDesc(VType{VKind::Ref}).empty());
    EXPECT_TRUE(vtypeDesc(VType{VKind::Top}).empty());
}

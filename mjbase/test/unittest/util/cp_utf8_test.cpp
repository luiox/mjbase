/// @file        cp_utf8_test.cpp
/// @brief       常量池 Utf8 条目查重追加的测试。
#include <gtest/gtest.h>

#include "jbc/jbc.hpp"

#include "mjbase/util/cp_utf8.hpp"

using jbc::core::ClassFile;
using mjbase::util::findOrAddUtf8;

TEST(MjUtilCpUtf8Test, MissAppendsAndHitReturnsExisting)
{
    ClassFile     cf;
    const ca::u32 first  = findOrAddUtf8(cf, "LineNumberTable");
    const ca::u32 second = findOrAddUtf8(cf, "LineNumberTable");
    EXPECT_EQ(first, second);
    EXPECT_EQ(cf.cp.size(), 2u);
    EXPECT_EQ(cf.cp.findUtf8("LineNumberTable"), first);
}

TEST(MjUtilCpUtf8Test, DifferentTextsGetDifferentEntries)
{
    ClassFile     cf;
    const ca::u32 first  = findOrAddUtf8(cf, "a");
    const ca::u32 second = findOrAddUtf8(cf, "b");
    EXPECT_NE(first, second);
    EXPECT_EQ(cf.cp.findUtf8("b"), second);
    EXPECT_EQ(cf.cp.findUtf8("a"), first);
}

TEST(MjUtilCpUtf8Test, HitsEntryAddedByAddUtf8)
{
    ClassFile     cf;
    const ca::u32 added = cf.cp.addUtf8("StackMapTable");
    EXPECT_EQ(findOrAddUtf8(cf, "StackMapTable"), added);
    EXPECT_EQ(cf.cp.size(), 2u);
}

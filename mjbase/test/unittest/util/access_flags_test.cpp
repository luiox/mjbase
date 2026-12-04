/// @file        access_flags_test.cpp
/// @brief       JVM 访问标志位取值的测试。
#include <gtest/gtest.h>

#include "mjbase/util/access_flags.hpp"

using namespace mjbase::util;

TEST(MjUtilAccessFlagsTest, PositionsMatchJvmSpec)
{
    EXPECT_EQ(kAccPublic, 0x0001);
    EXPECT_EQ(kAccPrivate, 0x0002);
    EXPECT_EQ(kAccProtected, 0x0004);
    EXPECT_EQ(kAccStatic, 0x0008);
    EXPECT_EQ(kAccFinal, 0x0010);
    EXPECT_EQ(kAccSuper, 0x0020);
    EXPECT_EQ(kAccSynchronized, kAccSuper);
    EXPECT_EQ(kAccVolatile, 0x0040);
    EXPECT_EQ(kAccBridge, kAccVolatile);
    EXPECT_EQ(kAccTransient, 0x0080);
    EXPECT_EQ(kAccVarargs, kAccTransient);
    EXPECT_EQ(kAccNative, 0x0100);
    EXPECT_EQ(kAccInterface, 0x0200);
    EXPECT_EQ(kAccAbstract, 0x0400);
    EXPECT_EQ(kAccStrict, 0x0800);
    EXPECT_EQ(kAccSynthetic, 0x1000);
    EXPECT_EQ(kAccAnnotation, 0x2000);
    EXPECT_EQ(kAccEnum, 0x4000);
    EXPECT_EQ(kAccModule, 0x8000);
}

TEST(MjUtilAccessFlagsTest, FlagsAreSixteenBit)
{
    const ca::u16 everything = static_cast<ca::u16>(kAccModule | kAccEnum | kAccAnnotation);
    EXPECT_EQ(everything, 0xE000u);
    static_assert(sizeof(kAccPublic) == sizeof(ca::u16), "access flags are u16");
}

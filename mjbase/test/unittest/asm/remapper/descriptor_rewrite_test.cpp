/// @file        descriptor_rewrite_test.cpp
/// @brief       描述符文本按类映射改写的测试。
#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "mjbase/asm/remapper/descriptor_rewrite.hpp"

using mjbase::asm_remapper::rewriteFieldDescriptorText;
using mjbase::asm_remapper::rewriteMethodDescriptorText;

namespace {

/// a/B → x/Y，其余内部名原样。
std::string_view mapAB(std::string_view name)
{
    return name == "a/B" ? std::string_view("x/Y") : name;
}

}   // namespace

TEST(MjAsmRemapperDescriptorRewriteTest, FieldKeepsDimsAndBaseTypes)
{
    EXPECT_EQ(rewriteFieldDescriptorText("[[La/B;", mapAB), "[[Lx/Y;");
    EXPECT_EQ(rewriteFieldDescriptorText("I", mapAB), "I");
    EXPECT_EQ(rewriteFieldDescriptorText("[I", mapAB), "[I");
    EXPECT_EQ(rewriteFieldDescriptorText("La/C;", mapAB), "La/C;");
}

TEST(MjAsmRemapperDescriptorRewriteTest, MethodRewritesParamsAndReturn)
{
    EXPECT_EQ(rewriteMethodDescriptorText("([La/B;ILa/C;)La/B;", mapAB), "([Lx/Y;ILa/C;)Lx/Y;");
    EXPECT_EQ(rewriteMethodDescriptorText("()V", mapAB), "()V");
    EXPECT_EQ(rewriteMethodDescriptorText("(JD)La/B;", mapAB), "(JD)Lx/Y;");
}

TEST(MjAsmRemapperDescriptorRewriteTest, MalformedInputIsReturnedUnchanged)
{
    EXPECT_EQ(rewriteFieldDescriptorText("La/B", mapAB), "La/B");
    EXPECT_EQ(rewriteFieldDescriptorText("[", mapAB), "[");
    EXPECT_EQ(rewriteMethodDescriptorText("(I", mapAB), "(I");
    EXPECT_EQ(rewriteMethodDescriptorText("(Lx)V", mapAB), "(Lx)V");
    EXPECT_EQ(rewriteMethodDescriptorText("La/B;", mapAB), "La/B;");
}

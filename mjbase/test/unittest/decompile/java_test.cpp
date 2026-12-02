#include "mjbase/decompile/java.hpp"

#include "shared/jasm_fixture.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace mjbase::decompile {

TEST(MjJavaDecompileTest, RetainsBothPathsOfAConditionalMethod)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Branch {
    .method public static choose (I)I {
        parameters: { value },
        code: {
            iload value
            ifeq zero
            bipush 17
            ireturn
        zero:
            bipush 23
            ireturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());

    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 0u);
    EXPECT_NE(source.find("package demo;"), std::string::npos);
    EXPECT_NE(source.find("class Branch"), std::string::npos);
    EXPECT_NE(source.find("choose("), std::string::npos);
    EXPECT_NE(source.find("if ("), std::string::npos);
    EXPECT_EQ(source.find("$dispatch"), std::string::npos);
    EXPECT_EQ(source.find("$stack"), std::string::npos);
    EXPECT_NE(source.find("17"), std::string::npos);
    EXPECT_NE(source.find("23"), std::string::npos);
    EXPECT_EQ(source.find("FAILED:"), std::string::npos);
}

TEST(MjJavaDecompileTest, PreservesJasmForFailedBlockAndContinuesTranslating)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Partial {
    .method public static choose (ILjava/lang/Object;)I {
        parameters: { value, lock },
        code: {
            iload value
            ifeq supported
            aload lock
            monitorenter
            aload lock
            monitorexit
            iconst_1
            ireturn
        supported:
            bipush 73
            ireturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());

    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 1u);
    const auto start = source.find("/* FAILED:");
    ASSERT_NE(start, std::string::npos);
    const auto end = source.find("*/", start);
    ASSERT_NE(end, std::string::npos);
    const auto fallback = source.substr(start, end - start);
    EXPECT_NE(fallback.find("monitorenter"), std::string::npos);
    EXPECT_NE(fallback.find("monitorexit"), std::string::npos);
    EXPECT_EQ(fallback.find("73"), std::string::npos);
    EXPECT_NE(source.find("return 73;"), std::string::npos) << source;
    EXPECT_EQ(source.find("$stack"), std::string::npos) << source;
}

TEST(MjJavaDecompileTest, PreservesLookupSwitchKeysAndTargets)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Cases {
    .method public static select (I)I {
        parameters: { value },
        code: {
            iload value
            lookupswitch { -17: first, 809: second, default: other }
        first:
            bipush 62
            ireturn
        second:
            bipush 63
            ireturn
        other:
            bipush 64
            ireturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());

    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 0u);
    EXPECT_NE(source.find("case -17:"), std::string::npos);
    EXPECT_NE(source.find("case 809:"), std::string::npos);
    EXPECT_NE(source.find("62"), std::string::npos);
    EXPECT_NE(source.find("63"), std::string::npos);
    EXPECT_NE(source.find("64"), std::string::npos);
}

TEST(MjJavaDecompileTest, RecoversProtectedRangeAndHandler)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/SafeMath {
    .method public static divide (II)I {
        parameters: { left, right },
        exceptions: {
            { body, end, handler, Ljava/lang/ArithmeticException; }
        },
        code: {
            iconst_0
            pop
        body:
            iload left
            iload right
            idiv
        end:
            ireturn
        handler:
            pop
            bipush 91
            ireturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());

    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 0u);
    EXPECT_NE(source.find("try {"), std::string::npos);
    EXPECT_NE(source.find("catch ("), std::string::npos);
    EXPECT_NE(source.find("java.lang.ArithmeticException"), std::string::npos);
    EXPECT_EQ(source.find("$pc"), std::string::npos) << source;
    EXPECT_EQ(source.find("$stack"), std::string::npos) << source;
    EXPECT_NE(source.find("91"), std::string::npos);
}

TEST(MjJavaDecompileTest, RetainsTwoEntriesIntoOneLoop)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/MultiEntry {
    .method public static count (II)I {
        parameters: { value, mode },
        code: {
            iload mode
            ifeq left
            goto right
        left:
            iinc value -1
            iload value
            ifle done
        right:
            iinc value -2
            iload value
            ifgt left
        done:
            iload value
            ireturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());
    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 0u);
    EXPECT_NE(source.find("case 7:"), std::string::npos);
    EXPECT_NE(source.find("case 14:"), std::string::npos);
    EXPECT_NE(source.find("continue $dispatch;"), std::string::npos);
    EXPECT_EQ(source.find("$stack"), std::string::npos) << source;
}

TEST(MjJavaDecompileTest, TranslatesStringConcatRecipeInOrder)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Concat {
    .method public static join (Ljava/lang/Object;I)Ljava/lang/String; {
        code: {
            aload 0
            iload 1
            invokedynamic concat (Ljava/lang/Object;I)Ljava/lang/String; { invokestatic, java/lang/invoke/StringConcatFactory.makeConcatWithConstants, (Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/invoke/CallSite; } { "[\u0001]\u0002\u0001", ":" }
            areturn
        }
    }
}
)JASM", 61);
    ASSERT_FALSE(bytes.empty());
    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap();
    const auto source = java.source.to_std_string();
    EXPECT_EQ(java.failedBlocks, 0u);
    EXPECT_NE(source.find("StringBuilder().append(\"[\")"), std::string::npos);
    EXPECT_NE(source.find(".append(\"]\").append(\":\")"), std::string::npos);
}

TEST(MjJavaDecompileTest, KeepsUnsupportedBootstrapLocalToItsProtectedBlock)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Bootstrap {
    .method public static select (I)I {
        exceptions: { { start, done, handler, Ljava/lang/Throwable; } },
        code: {
            iload 0
            ifeq done
        start:
            invokedynamic selected ()I { invokestatic, demo/Bootstrap.unknown, (Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite; } {}
            ireturn
        done:
            bipush 71
            ireturn
        handler:
            pop
            bipush 19
            ireturn
        }
    }
}
)JASM", 52);
    ASSERT_FALSE(bytes.empty());
    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto output = std::move(result).unwrap();
    EXPECT_EQ(output.failedBlocks, 1u);
    const auto source = output.source.to_std_string();
    const auto start = source.find("/* FAILED:");
    const auto end = source.find("*/", start);
    ASSERT_NE(end, std::string::npos) << source;
    EXPECT_NE(source.substr(start, end - start).find("demo/Bootstrap.unknown"), std::string::npos);
    EXPECT_NE(source.find("return 71;"), std::string::npos);
    EXPECT_NE(source.find("return 19;"), std::string::npos);
    EXPECT_EQ(source.find("$stack"), std::string::npos);
    // A synthetic recovery exception must never enter the classfile's catch-all.
    EXPECT_NE(source.find("break $dispatch;", end), std::string::npos);
    const auto failure = source.find("throw new java.lang.UnsupportedOperationException");
    ASSERT_NE(failure, std::string::npos);
    EXPECT_LT(source.find("catch (java.lang.Throwable"), failure);
}

TEST(MjJavaDecompileTest, RejectsEmptyClassInput)
{
    const auto result = decompile({});
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err(), DecompileError::InvalidClass);
}

TEST(MjJavaDecompileTest, ADiscardedCheckcastStillChecksTheDuplicatedReference)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.class public super demo/Cast {
    .method public static check (Ljava/lang/Object;)Ljava/lang/Object; {
        parameters: { input },
        code: {
            aload input
            dup
            checkcast java/lang/String
            pop
            areturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());
    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto recovered = std::move(result).unwrap();
    EXPECT_EQ(recovered.failedBlocks, 0u);
    const auto source = recovered.source.to_std_string();
    EXPECT_NE(source.find("(java.lang.String)"), std::string::npos) << source;
    EXPECT_EQ(source.find("$stack"), std::string::npos) << source;
}

}  // namespace mjbase::decompile

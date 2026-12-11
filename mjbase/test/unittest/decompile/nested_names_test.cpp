#include "mjbase/decompile/java.hpp"
#include "mjbase/decompile/jvm_nested_names.hpp"
#include "shared/jasm_fixture.hpp"

#include <gtest/gtest.h>

namespace mjbase::decompile {

TEST(MjJavaNestedNamesTest, RecoversRecordedExternalMembersAndPreservesLiteralAndTopLevelDollars)
{
    const auto bytes = test::assembleJasm(R"JASM(
.super java/lang/Object
.inner { name: Deep, inner: t/Top$Nested$Deep, outer: t/Top$Nested }
.inner { name: Nested, inner: t/Top$Nested, outer: t/Top }
.inner { name: Self, inner: t/Own$Self, outer: t/Own }
.class public super t/Own$Self {
    .field public deep Lt/Top$Nested$Deep;
    .field public separate Lt/Price$USD;
    .field public self Lt/Own$Self;
    .method public static spelling ()Ljava/lang/String; {
        code: {
            ldc "t.Top$Nested$Deep"
            areturn
        }
    }
}
)JASM");
    ASSERT_FALSE(bytes.empty());
    auto result = decompile(bytes);
    ASSERT_TRUE(result.is_ok());
    const auto java = std::move(result).unwrap().source.to_std_string();
    EXPECT_NE(java.find("class Own$Self"), std::string::npos);
    EXPECT_NE(java.find("t.Own$Self self;"), std::string::npos);
    EXPECT_NE(java.find("t.Top.Nested.Deep deep;"), std::string::npos);
    EXPECT_NE(java.find("t.Price$USD separate;"), std::string::npos);
    EXPECT_NE(java.find("\"t.Top$Nested$Deep\""), std::string::npos);

    auto read = jbc::core::readClass(jbc::core::ByteView(bytes));
    ASSERT_TRUE(read.is_ok());
    auto parsed = std::move(read).unwrap();
    std::string text = R"JAVA(t.Top$Nested$Deep.foo(); obj().t.Top$Nested; a.t.Top$Nested;
        "escaped \" t.Top$Nested" /* t.Top$Nested */ // t.Top$Nested
        t.Top$NestedLong value;)JAVA";
    detail::qualifyMemberClasses(text, *parsed.file);
    EXPECT_EQ(text, R"JAVA(t.Top.Nested.Deep.foo(); obj().t.Top$Nested; a.t.Top$Nested;
        "escaped \" t.Top$Nested" /* t.Top$Nested */ // t.Top$Nested
        t.Top$NestedLong value;)JAVA");
}

}   // namespace mjbase::decompile

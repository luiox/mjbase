#include "mjbase/decompile/jvm_jasm.hpp"
#include "shared/jasm_fixture.hpp"

#include "jhasm/printer/jvm_printer.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace mjbase::decompile {

TEST(MjJavaJasmFallbackTest, SlicesLibjhasmOutputWithLiteralsDebugLinesAndSwitchTargets)
{
    const auto bytes = test::assembleMethodClass("choose", "(I)I", R"JASM(
        iload 0
        ifeq other
        line 431
        ldc "literal } code: { /* */"
        invokevirtual java/lang/String.length ()I
        lookupswitch { -17: first, 42: second, default: other }
    first:
        bipush 71
        ireturn
    second:
        bipush 72
        ireturn
    other:
        bipush 73
        ireturn
    )JASM");
    ASSERT_FALSE(bytes.empty());
    auto opened = jbc::ir::makeSessionFromBytes(jbc::core::ByteView(bytes));
    ASSERT_TRUE(opened.is_ok());
    auto session = std::move(opened).unwrap();
    auto promoted = jbc::ir::promoteMethod(*session, 0);
    ASSERT_TRUE(promoted.is_ok());
    const auto& dom = promoted.unwrap()->dom;
    const auto& order = dom.order();
    ASSERT_EQ(order.size(), 11u);

    detail::JasmFallback fallback(bytes, *session, 0);
    const std::vector<jbc::ir::InsnId> middle(order.begin() + 2, order.begin() + 5);
    const auto block = fallback.block(dom, middle, 2);
    using ca::str::Utf8StringRef;
    const auto printed = jhasm::printer::JvmPrinter{}.printMethod(
        bytes, Utf8StringRef::from_cstr("choose"), Utf8StringRef::from_cstr("(I)I"));
    ASSERT_TRUE(printed.is_ok());
    const auto canonical = printed.get()->to_utf8_string().to_std_string();
    const auto line = canonical.find("line 431");
    ASSERT_NE(line, std::string::npos);
    const auto start = canonical.rfind('\n', line);
    const auto lookup = canonical.find("lookupswitch", line);
    ASSERT_NE(lookup, std::string::npos);
    const auto end = canonical.find('\n', lookup);
    ASSERT_NE(start, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    EXPECT_EQ(block, canonical.substr(start + 1, end - start));
    EXPECT_NE(block.find("java/lang/String.length ()I"), std::string::npos);
    EXPECT_NE(block.find("-17:"), std::string::npos);

    std::string comment;
    detail::appendFailedBlock(comment, "", block);
    EXPECT_EQ(comment.find("*/"), comment.rfind("*/"));
}

TEST(MjJavaJasmFallbackTest, RetainsOriginalCodeWhenLibjhasmRejectsAnOpcode)
{
    auto bytes = test::assembleMethodClass("broken", "()I", "iconst_1\nireturn");
    ASSERT_FALSE(bytes.empty());
    test::expectValidateOk(bytes);
    auto read = jbc::core::readClass(jbc::core::ByteView(bytes));
    ASSERT_TRUE(read.is_ok());
    auto file = std::move(read).unwrap().file;
    auto& attrs = file->methods.front().attrs;
    const auto code = std::find_if(attrs.begin(), attrs.end(), [&](const auto& attr) {
        return file->cp.utf8Equals(attr.nameCp, "Code");
    });
    ASSERT_NE(code, attrs.end());
    const auto start = static_cast<ca::usize>(code->data.offset) + 8;
    ASSERT_LT(start, bytes.size());
    bytes[start] = 0xff;  // Reserved impdep2 in an otherwise valid method.
    test::expectValidateFail(bytes);

    auto opened = jbc::ir::makeSessionFromBytes(jbc::core::ByteView(bytes));
    ASSERT_TRUE(opened.is_ok());
    auto session = std::move(opened).unwrap();
    detail::JasmFallback fallback(bytes, *session, 0);
    const auto source = fallback.wholeMethod();
    EXPECT_NE(source.find("libjhasm:"), std::string::npos);
    EXPECT_NE(source.find("[0, 2):\nff ac"), std::string::npos);
}

}   // namespace mjbase::decompile

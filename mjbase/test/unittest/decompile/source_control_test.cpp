#include <gtest/gtest.h>

#include "mjbase/decompile/source_control.hpp"

namespace {

using mjbase::decompile::detail::SourceBlock;
using mjbase::decompile::detail::renderDispatched;
using mjbase::decompile::detail::renderStructured;
using Exit = SourceBlock::Exit;

TEST(MjSourceControlTest, SwitchSharesCaseBodyAndEmitsCommonContinuationOnce)
{
    std::vector<SourceBlock> blocks(3);
    auto& select = blocks[0];
    select.exit = Exit::Switch;
    select.condition = "nextKey()";
    select.cases = {{2, 10}, {4, 10}};
    select.target = 20;

    blocks[1].pc = 10;
    blocks[1].exit = Exit::Jump;
    blocks[1].statements = {"value++;"};
    blocks[1].target = 20;
    blocks[2].pc = 20;
    blocks[2].statements = {"return value;"};

    std::string out;
    ASSERT_TRUE(renderStructured(blocks, out, ""));
    const auto once = [&](std::string_view text) {
        const auto offset = out.find(text);
        EXPECT_NE(offset, std::string::npos) << text;
        if (offset != std::string::npos)
            EXPECT_EQ(out.find(text, offset + text.size()), std::string::npos) << text;
    };
    once("nextKey()");
    once("value++;");
    once("return value;");
    EXPECT_LT(out.find("case 2:"), out.find("case 4:"));
    EXPECT_LT(out.find("case 4:"), out.find("value++;"));
    ASSERT_GE(out.size(), 16u);
    EXPECT_EQ(out.substr(out.size() - 16), "}\nreturn value;\n");
}

TEST(MjSourceControlTest, RejectsExceptionRangeEndingInsideABlockBeforeWriting)
{
    std::vector<SourceBlock> blocks(2);
    blocks[0].statements = {"call();", "return;"};
    blocks[1].pc = 10;
    blocks[1].statements = {"return;"};
    std::string out = "previous method\n";
    EXPECT_FALSE(renderDispatched(blocks, out, "", {{0, 5, 10, {}}}));
    EXPECT_EQ(out, "previous method\n");
    EXPECT_TRUE(renderDispatched(blocks, out, "", {{0, 10, 10, {}}}));
}

}   // namespace

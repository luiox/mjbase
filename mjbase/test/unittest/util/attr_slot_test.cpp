/// @file        attr_slot_test.cpp
/// @brief       属性槽表按名查找的测试。
#include <gtest/gtest.h>

#include <string_view>
#include <vector>

#include "jbc/core/class_file.hpp"
#include "libca/core/datatype.hpp"
#include "mjbase/util/attr_slot.hpp"

using jbc::core::AttrSlot;
using jbc::core::ClassFile;
using mjbase::util::findAttrByName;

namespace {

/// 往表尾追加一个名为 name 的槽。
AttrSlot& appendSlot(ClassFile& cf, std::vector<AttrSlot>& attrs, std::string_view name)
{
    attrs.emplace_back();
    attrs.back().nameCp = cf.cp.addUtf8(name);
    return attrs.back();
}

}   // namespace

TEST(MjUtilAttrSlotTest, FindsFirstSlotWithThatName)
{
    ClassFile               cf;
    std::vector<AttrSlot>   attrs;
    attrs.reserve(4);   // 下方持有元素引用，追加不得重分配
    const AttrSlot& signature = appendSlot(cf, attrs, "Signature");
    const AttrSlot& first    = appendSlot(cf, attrs, "Code");
    appendSlot(cf, attrs, "Code");

    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Signature"), &signature);
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Code"), &first);
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Missing"), nullptr);
    EXPECT_EQ(findAttrByName(cf.cp, attrs, ""), nullptr);
}

TEST(MjUtilAttrSlotTest, ComparesNameTextNotCpIndex)
{
    ClassFile cf;
    // addUtf8 只追加不去重：同名条目拿到两个不同的下标。
    const ca::u32 first = cf.cp.addUtf8("Code");
    const ca::u32 second = cf.cp.addUtf8("Code");
    ASSERT_NE(first, second);

    std::vector<AttrSlot> attrs;
    attrs.emplace_back();
    attrs.back().nameCp = second;
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Code"), &attrs[0]);
}

TEST(MjUtilAttrSlotTest, MutableOverloadReturnsWritableSlot)
{
    ClassFile               cf;
    std::vector<AttrSlot>   attrs;
    const ca::u32           other = cf.cp.addUtf8("Other");
    appendSlot(cf, attrs, "Code");

    const std::vector<AttrSlot>& readOnly = attrs;
    ASSERT_NE(findAttrByName(cf.cp, readOnly, "Code"), nullptr);
    AttrSlot* slot = findAttrByName(cf.cp, attrs, "Code");
    ASSERT_NE(slot, nullptr);
    slot->nameCp = other;
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Code"), nullptr);
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Other"), slot);
}

TEST(MjUtilAttrSlotTest, EmptyTableReturnsNull)
{
    ClassFile               cf;
    std::vector<AttrSlot>   attrs;
    EXPECT_EQ(findAttrByName(cf.cp, attrs, "Code"), nullptr);
}

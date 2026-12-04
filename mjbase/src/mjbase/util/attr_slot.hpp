/// @file
/// @brief 属性槽表按名查找：名字按池内文本逐字节比较。
#pragma once
#include <string_view>
#include <vector>
#include "jbc/core/attribute.hpp"
#include "jbc/core/constant_pool.hpp"
namespace mjbase::util {
/// @brief 属性表里首个名为 name 的槽；没有返回 nullptr。
///
/// 按名字字节比较而不是按 Utf8 下标：常量池 addUtf8 只追加不去重，属性名的
/// 下标与解析期的同名条目可能不同，下标等值不可靠。
inline const jbc::core::AttrSlot* findAttrByName(const jbc::core::ConstantPool& cp,
                                                 const std::vector<jbc::core::AttrSlot>& attrs,
                                                 std::string_view name) noexcept
{
    for (const jbc::core::AttrSlot& slot : attrs) {
        if (cp.utf8Equals(slot.nameCp, name)) return &slot;
    }
    return nullptr;
}

/// @brief findAttrByName 的可写版本：命中的槽可原位改写。
inline jbc::core::AttrSlot* findAttrByName(const jbc::core::ConstantPool& cp,
                                           std::vector<jbc::core::AttrSlot>& attrs,
                                           std::string_view name) noexcept
{
    for (jbc::core::AttrSlot& slot : attrs) {
        if (cp.utf8Equals(slot.nameCp, name)) return &slot;
    }
    return nullptr;
}
}   // namespace mjbase::util

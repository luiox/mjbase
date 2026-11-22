/// @file        reflection_surface.hpp
/// @brief       反射触碰面（fail-closed 安全区）：被反射事实命中的类/方法/
///              字段槽位集合，改名 provider 共用的不提议判据。
///
/// 内部实现头（renamer 模块内共用，非产品边界 API）：事实收集自
/// RenameContext::references() 的反射面（方法 Reflection/
/// ReflectionExecution、字段 Reflection/ReflectionAccess、类型
/// ReflectionString）。provider 对命中目标一律不产出改名建议——
/// 反射按名字寻址，改名即行为回归；宁可漏提议，不冒反射改写风险。
#pragma once

#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "mjbase/reference/reference_index.hpp"

namespace mjbase::renamer {

/// 类型引用目标的内部名归一：剥数组维与 L...; 描述符形（multianewarray
/// 原样数组描述符、部分元数据形态的容错归一）。
std::string normalizeTypeTarget(std::string_view target);

/// @brief 反射触碰面查询视图（collect 一次，逐建议 O(log n) 查询）。
class ReflectionSurface
{
public:
    /// 从引用索引收集全部反射事实（方法/字段槽位与通配、类反射字符串）。
    static ReflectionSurface collect(const mjbase::reference::ReferenceIndex& index);

    /// 类是否被反射字符串触碰（TypeReferenceKind::ReflectionString）。
    bool classBlocked(std::string_view internalName) const;

    /// 方法槽位是否被反射触碰（精确 (owner, name, desc) 或 (owner, name) 通配）。
    bool methodBlocked(std::string_view owner, std::string_view name,
                       std::string_view desc) const;

    /// 字段槽位是否被反射触碰（精确 (owner, name, desc) 或 (owner, name) 通配）。
    bool fieldBlocked(std::string_view owner, std::string_view name,
                      std::string_view desc) const;

    /// 某成员名下的阻断事实坐标（owner + desc；desc 空 = 通配）。
    const std::set<std::tuple<std::string, std::string, std::string>>& methodSlots() const;
    const std::set<std::pair<std::string, std::string>>& methodWildcards() const;
    const std::set<std::tuple<std::string, std::string, std::string>>& fieldSlots() const;
    const std::set<std::pair<std::string, std::string>>& fieldWildcards() const;

private:
    ReflectionSurface() = default;

    std::set<std::string>                                            classes_;
    std::set<std::tuple<std::string, std::string, std::string>>      methodSlots_;
    std::set<std::pair<std::string, std::string>>                    methodWildcards_;
    std::set<std::tuple<std::string, std::string, std::string>>      fieldSlots_;
    std::set<std::pair<std::string, std::string>>                    fieldWildcards_;
};

}   // namespace mjbase::renamer

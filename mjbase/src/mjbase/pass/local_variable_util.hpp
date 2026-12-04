/// @file
/// @brief 局部变量表（LVT）两个 pass 共用的槽位助手：方法参数播种、类型到描述符
///        的映射、原表行快照。
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "jbc/analysis/frame.hpp"
#include "libca/core/datatype.hpp"
namespace mjbase::pass::local_variable_util {
/// 属性名。
inline constexpr std::string_view kCode                   = "Code";
inline constexpr std::string_view kLocalVariableTable     = "LocalVariableTable";
inline constexpr std::string_view kLocalVariableTypeTable = "LocalVariableTypeTable";

/// 段哨兵：尚未定位到段。
inline constexpr ca::usize kNoSegment = static_cast<ca::usize>(-1);

/// 原 LVT 行快照：名字与声明描述符的沿用源，也是幂等比对源。
struct DeclaredRow
{
    ca::u32     slot = 0;
    ca::u32     startPc = 0;
    ca::u32     length = 0;
    std::string name;
    std::string desc;
};

/// 方法描述符参数表 → (起始槽, 描述符)；返回参数占用的槽数。
ca::u32 seedArgSlots(std::string_view desc, ca::u32 startSlot,
                     std::vector<std::pair<ca::u32, std::string>>& out);

/// 基本类型族 → 字段描述符；'A' 无法从操作码判定，返回空。
std::string kindDesc(char kind);

/// 帧值 → 字段描述符；无精确信息返回空。
std::string vtypeDesc(const jbc::analysis::VType& type);
}   // namespace mjbase::pass::local_variable_util

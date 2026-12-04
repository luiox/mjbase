/// @file
/// @brief 常量池 Utf8 条目的查重追加：libjbc findUtf8 与 addUtf8 的配对。

#pragma once

#include <string_view>

#include "libca/core/datatype.hpp"

#include "jbc/core/class_file.hpp"

namespace mjbase::util {

/// @brief 命中既有 Utf8 条目返回其索引，否则追加。入参按池内编码（modified
///        UTF-8）逐字节比对；非 ASCII 文本先编码再传入。
inline ca::u32 findOrAddUtf8(jbc::core::ClassFile& cf, std::string_view text)
{
    if (const ca::u32 found = cf.cp.findUtf8(text); found != 0) return found;
    return cf.cp.addUtf8(text);
}

}   // namespace mjbase::util

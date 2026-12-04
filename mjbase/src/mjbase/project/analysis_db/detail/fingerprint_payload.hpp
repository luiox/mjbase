/// @file
/// @brief 闭包指纹载荷的定宽编码：计算面与存储面共用，保证同一份数据编码一致。

#pragma once

#include <vector>

#include "libca/core/datatype.hpp"

namespace mjbase::project::db_detail {

/// @brief 载荷定宽编码：u32 小端逐字节追加。
///
/// 载荷只做进程内 canonical 序列化后取哈希，库里只存哈希、不存载荷，所以
/// 编码只需在本进程内确定。
inline void appendU32Le(std::vector<ca::u8>& out, ca::u32 value)
{
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<ca::u8>((value >> (8 * i)) & 0xFFu));
    }
}

/// @brief 载荷定宽编码：i64 小端逐字节追加。
inline void appendI64Le(std::vector<ca::u8>& out, ca::i64 value)
{
    const auto bits = static_cast<ca::u64>(value);
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<ca::u8>((bits >> (8 * i)) & 0xFFu));
    }
}

}   // namespace mjbase::project::db_detail

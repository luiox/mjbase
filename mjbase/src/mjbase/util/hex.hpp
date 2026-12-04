/// @file
/// @brief 字节序列与十六进制文本的互转：小写、每字节两个字符。

#pragma once

#include <string>
#include <string_view>

#include "libca/core/datatype.hpp"

namespace mjbase::util {

/// @brief 一个字节写成两位小写十六进制，放进 out[0] 与 out[1]。
inline void putHexByte(char* out, ca::u8 byte)
{
    static constexpr char kDigits[] = "0123456789abcdef";
    out[0] = kDigits[byte >> 4];
    out[1] = kDigits[byte & 0x0F];
}

/// @brief 字节序列的小写十六进制文本。
inline std::string hexText(const ca::u8* data, ca::usize size)
{
    std::string out;
    out.resize(static_cast<std::size_t>(size) * 2);
    for (ca::usize i = 0; i < size; ++i) {
        putHexByte(&out[static_cast<std::size_t>(i) * 2], data[i]);
    }
    return out;
}

/// @brief 字节串（取其字节）的小写十六进制文本。
inline std::string hexText(std::string_view bytes)
{
    return hexText(reinterpret_cast<const ca::u8*>(bytes.data()), bytes.size());
}

/// @brief 十六进制字符的数值；不是十六进制字符返回 -1。
inline int hexDigitValue(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/// @brief 十六进制文本还原成字节；长度为奇数或含非十六进制字符时返回空串。
inline std::string parseHexText(std::string_view text)
{
    if ((text.size() & 1u) != 0) return {};
    std::string out;
    out.resize(text.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int high = hexDigitValue(text[i * 2]);
        const int low  = hexDigitValue(text[i * 2 + 1]);
        if (high < 0 || low < 0) return {};
        out[i] = static_cast<char>((high << 4) | low);
    }
    return out;
}

}   // namespace mjbase::util

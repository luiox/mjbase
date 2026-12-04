/// @file
/// @brief Java 标准库数字解析的折叠用实现：Integer.parseInt、Long.parseLong、
///        Long.parseUnsignedLong 的接收面。

#pragma once

#include <charconv>
#include <cstring>
#include <string_view>

#include "libca/core/datatype.hpp"

namespace mjbase::pass::java_number_parse {

namespace detail {

/// @brief 十进制严格形：可选 '+'，其后不许再有符号；'-' 交给 from_chars，
///        这样 INT_MIN / LONG_MIN 按位成立。溢出与尾随杂质拒收。
template <class T>
bool parseDecimal(std::string_view text, T& out)
{
    if (text.empty()) return false;
    const char* first = text.data();
    const char* last  = first + text.size();
    if (*first == '+') {
        ++first;
        if (first == last || *first == '+' || *first == '-') return false;
    }
    T                           value = 0;
    const std::from_chars_result r    = std::from_chars(first, last, value, 10);
    if (r.ec != std::errc{} || r.ptr != last) return false;
    out = value;
    return true;
}

}   // namespace detail

/// @brief Integer.parseInt(String) 的接收面（十进制）。
inline bool parseJavaInt(std::string_view text, ca::i32& out)
{
    return detail::parseDecimal(text, out);
}

/// @brief Long.parseLong(String) 的接收面（十进制），口径同 parseJavaInt。
inline bool parseJavaLong(std::string_view text, ca::i64& out)
{
    return detail::parseDecimal(text, out);
}

/// @brief Long.parseUnsignedLong(String, int) 的接收面：不接受负号，radix 取
///        2..36，结果按位落 i64。
inline bool parseJavaUnsignedLong(std::string_view text, ca::i32 radix, ca::i64& out)
{
    if (text.empty() || radix < 2 || radix > 36) return false;
    const char* first = text.data();
    const char* last  = first + text.size();
    if (*first == '-') return false;
    if (*first == '+') {
        ++first;
        if (first == last || *first == '+' || *first == '-') return false;
    }
    ca::u64                      parsed = 0;
    const std::from_chars_result r      = std::from_chars(first, last, parsed, radix);
    if (r.ec != std::errc{} || r.ptr != last) return false;
    std::memcpy(&out, &parsed, sizeof(out));
    return true;
}

}   // namespace mjbase::pass::java_number_parse

/// @file
/// @brief Utf8String 家族与 std::string 之间的桥接助手：全仓同名、只有这一份定义。

#pragma once

#include <string>
#include <string_view>

#include "libca/core/datatype.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase {

/// @brief C 字面量 → Utf8StringRef 视图。
inline ca::str::Utf8StringRef refOf(const char* text)
{
    return ca::str::Utf8StringRef::from_cstr(text);
}

/// @brief UTF-8 字节串视图 → Utf8StringRef 视图，不拷贝；内容须为合法 UTF-8，
///        生命周期由调用方保证。
inline ca::str::Utf8StringRef utf8Ref(std::string_view value)
{
    return ca::str::Utf8StringRef::from_data(reinterpret_cast<const ca::u8*>(value.data()),
                                             value.size());
}

/// @brief Utf8StringRef → std::string（路径拼接与错误文案用）。
inline std::string toStd(const ca::str::Utf8StringRef& value)
{
    return value.to_std_string();
}

/// @brief Utf8String → std::string。
inline std::string toStd(const ca::str::Utf8String& value)
{
    return value.to_std_string();
}

/// @brief UTF-8 字节串视图 → std::string。
inline std::string toStd(std::string_view value)
{
    return std::string(value);
}

/// @brief Utf8StringRef 深拷成独立持有的 Utf8String（内容须为合法 UTF-8）。
inline ca::str::Utf8String copyOf(const ca::str::Utf8StringRef& value)
{
    return ca::str::Utf8String::from_data(value.data(), value.byte_length());
}

/// @brief Utf8String 深拷成独立持有的 Utf8String。
inline ca::str::Utf8String copyOf(const ca::str::Utf8String& value)
{
    return value.clone();
}

/// @brief UTF-8 字节串深拷成独立持有的 Utf8String（内容须为合法 UTF-8）。
inline ca::str::Utf8String copyOf(std::string_view value)
{
    return ca::str::Utf8String::from_data(reinterpret_cast<const ca::u8*>(value.data()),
                                          value.size());
}

}   // namespace mjbase

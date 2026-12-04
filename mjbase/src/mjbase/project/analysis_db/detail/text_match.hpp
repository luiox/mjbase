#pragma once

#include <string>

#include "libca/core/datatype.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase::project::db_detail {

/// @brief 搜索面共用的文本匹配助手：ASCII 折叠与 LIKE/GLOB 元字符转义。

/// @brief ASCII 小写折叠（只折 A-Z；与 SQLite `LOWER` 同口径）。
std::string asciiLower(const std::string& text);

/// @brief LIKE 通配符转义（`%` `_` 与转义符本身），配 `ESCAPE '\'` 使用。
std::string likeEscape(const std::string& text);

/// @brief GLOB 通配符转义：`*` `?` `[` 括号字面化。GLOB 字节敏感恰是
///        caseSensitive 档所需；`%` 与 `_` 在 GLOB 里不是元字符，无需转义。
std::string globEscape(const std::string& text);

/// @brief `std::string` → `Utf8StringRef`（绑定参数用；串生命周期归调用方容器）。
ca::str::Utf8StringRef refOfText(const std::string& text);

}   // namespace mjbase::project::db_detail

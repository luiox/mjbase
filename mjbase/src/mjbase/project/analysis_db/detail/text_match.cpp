#include "mjbase/project/analysis_db/detail/text_match.hpp"

#include <string>
#include <sqlite3.h>

namespace mjbase::project::db_detail {

///ASCII 小写折叠（只折 A-Z；与 SQLite LOWER 同口径，消费方扫描面同语义）。
std::string asciiLower(const std::string& text)
{
    std::string folded = text;
    for (char& c : folded) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return folded;
}

///LIKE 通配符转义（% _ 与转义符本身），配 ESCAPE '\' 使用。
std::string likeEscape(const std::string& text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (const char c : text) {
        if (c == '%' || c == '_' || c == '\\') escaped.push_back('\\');
        escaped.push_back(c);
    }
    return escaped;
}

///GLOB 通配符转义：* ? [ 括号字面化（[*]/[?]/[[]；GLOB 字节敏感恰是
///caseSensitive 档所需，'%' 与 '_' 在 GLOB 非元字符无需转义）。
std::string globEscape(const std::string& text)
{
    std::string escaped;
    escaped.reserve(text.size());
    for (const char c : text) {
        if (c == '*') escaped.append("[*]");
        else if (c == '?') escaped.append("[?]");
        else if (c == '[') escaped.append("[[]");
        else escaped.push_back(c);
    }
    return escaped;
}

///std::string → Utf8StringRef（绑定参数用；串生命周期归调用方容器）。
ca::str::Utf8StringRef refOfText(const std::string& text)
{
    return ca::str::Utf8StringRef::from_data(
        reinterpret_cast<const ca::u8*>(text.data()), text.size());
}

}   // namespace mjbase::project::db_detail

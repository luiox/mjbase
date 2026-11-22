/// @file        name_rules.cpp
/// @brief       成员名合法性规则实现。
#include "mjbase/renamer/name_rules.hpp"

#include "mjbase/mapping/identifier_util.hpp"

namespace mjbase::renamer {

namespace {

std::string_view viewOf(const ca::str::Utf8StringRef& value)
{
    return std::string_view(reinterpret_cast<const char*>(value.data()), value.byte_length());
}

}   // namespace

bool isReservedMethodName(std::string_view name) noexcept
{
    return name == "<init>" || name == "<clinit>";
}

bool isJavaLiteralName(std::string_view name) noexcept
{
    return name == "true" || name == "false" || name == "null";
}

bool isLegalMemberName(std::string_view name)
{
    if (!mjbase::mapping::IdentifierUtil::isValidJavaIdentifier(
            ca::str::Utf8StringRef::from_data(reinterpret_cast<const ca::u8*>(name.data()),
                                              name.size()))) {
        return false;
    }
    for (const auto& keyword : mjbase::mapping::IdentifierUtil::javaKeyWords()) {
        if (viewOf(keyword) == name) return false;
    }
    return true;
}

std::string sanitizeMemberName(std::string_view name)
{
    if (name.empty()) return "_";   // 防御：空名给可编译占位
    if (isJavaLiteralName(name)) return std::string(name) + "_";
    for (const auto& keyword : mjbase::mapping::IdentifierUtil::javaKeyWords()) {
        if (viewOf(keyword) == name) return std::string(name) + "_";
    }
    const auto isAlpha = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    const auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    std::string out;
    out.reserve(name.size() + 1);
    const char head = name.front();
    if (isDigit(head)) {
        out.push_back('_');   // 数字起始：前缀 '_'，数字保留（2 → _2）
        out.push_back(head);
    }
    else if (!isAlpha(head) && head != '_' && head != '$') {
        out.push_back('_');   // 起始非法：映 '_'
    }
    else {
        out.push_back(head);
    }
    for (const char c : name.substr(1)) {
        out.push_back((isAlpha(c) || isDigit(c) || c == '_' || c == '$') ? c : '_');
    }
    return out;
}

}   // namespace mjbase::renamer

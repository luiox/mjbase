/// @file
/// @brief 描述符的只读拆解：跳过一个字段类型、参数条目的类别与槽宽、参数类型序列。
#pragma once
#include <string_view>
#include <vector>
#include "jbc/analysis/domain.hpp"
#include "libca/core/datatype.hpp"
namespace mjbase::util {
/// JVMS 基本类型字符，不含 V。
inline bool isBaseTypeChar(char c) noexcept
{
    switch (c) {
    case 'B':
    case 'C':
    case 'D':
    case 'F':
    case 'I':
    case 'J':
    case 'S':
    case 'Z': return true;
    default: return false;
    }
}

/// @brief 跳过 desc[i] 起的一个字段类型，返回其后位置；越界或畸形返回 npos。
///
/// 基本类型按 JVMS 白名单校验，'(' 内与返回位皆适用；'V' 不在白名单内，
/// void 返回位按不可解析处理。
inline ca::usize skipFieldType(std::string_view desc, ca::usize i)
{
    if (i >= desc.size()) return std::string_view::npos;
    const char t = desc[i];
    if (t == 'L') {
        const ca::usize semi = desc.find(';', i);
        return semi == std::string_view::npos ? std::string_view::npos : semi + 1;
    }
    if (t == '[') {
        ca::usize j = i;
        while (j < desc.size() && desc[j] == '[') ++j;
        if (j >= desc.size()) return std::string_view::npos;
        if (desc[j] == 'L') {
            const ca::usize semi = desc.find(';', j);
            return semi == std::string_view::npos ? std::string_view::npos : semi + 1;
        }
        return isBaseTypeChar(desc[j]) ? j + 1 : std::string_view::npos;
    }
    return isBaseTypeChar(t) ? i + 1 : std::string_view::npos;
}

/// 方法描述符的参数条目：类别字符（L/[ 记引用）+ 槽宽（J/D 双槽）。
struct ParamType
{
    char   typeChar = 'V';
    ca::u8 slots    = 1;
};

/// @brief 解析方法描述符的参数条目，并经 retChar 带出返回类型的类别字符。
///
/// 畸形返回 false：缺括号、参数扫不出、返回类型之后还有字符；void 返回位
/// 按不可解析处理。失败时 params 保留已解析的部分，调用方按返回值判断。
inline bool parseMethodDesc(std::string_view desc, std::vector<ParamType>& params, char& retChar)
{
    params.clear();
    ca::usize i = 0;
    if (i >= desc.size() || desc[i] != '(') return false;
    ++i;
    while (i < desc.size() && desc[i] != ')') {
        const char       t    = desc[i];
        const ca::usize next = skipFieldType(desc, i);
        if (next == std::string_view::npos) return false;
        params.push_back({t, static_cast<ca::u8>(t == 'J' || t == 'D' ? 2 : 1)});
        i = next;
    }
    if (i >= desc.size() || desc[i] != ')') return false;
    ++i;
    if (skipFieldType(desc, i) != desc.size()) return false;
    retChar = desc[i];
    return true;
}

/// @brief parseMethodDesc 的两参版本，不取返回类型。
inline bool parseMethodDesc(std::string_view desc, std::vector<ParamType>& params)
{
    char retChar = 'V';
    return parseMethodDesc(desc, params, retChar);
}

/// @brief 方法描述符的参数类型序列；不是以 "(" 开头返回空。
///
/// 逐类型按 libjbc 帧播种同口径扫描，遇到扫不出的类型即停，返回已收到的部分。
inline std::vector<std::string_view> paramTypes(std::string_view desc)
{
    std::vector<std::string_view> types;
    if (desc.empty() || desc.front() != '(') return types;
    ca::usize pos = 1;
    while (pos < desc.size() && desc[pos] != ')') {
        const std::string_view t = jbc::analysis::detail::oneType(desc, pos);
        if (t.empty()) break;
        types.push_back(t);
        pos += t.size();
    }
    return types;
}
}   // namespace mjbase::util

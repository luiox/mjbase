/// @file
/// @brief 描述符文本的类名重写：字段描述符与方法描述符按类映射逐类型改写。
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include "libca/core/datatype.hpp"
namespace mjbase::asm_remapper {
/// @brief 字段描述符单类型重写：'['* 前缀保留，对象类型 `Lname;` 内部名重映射。
///
/// 数组维度原样保留、元素类名随类映射同步改写、基本类型原样。mapName 的
/// 返回值原样写入，未命中时回填旧名还是别的由调用方决定。畸形输入（未闭合/
/// 越界）原样返回，不抛错。
template <typename MapName>
std::string rewriteFieldDescriptorText(std::string_view desc, MapName&& mapName)
{
    std::string out;
    out.reserve(desc.size());
    ca::usize i = 0;
    while (i < desc.size() && desc[i] == '[') {
        out.push_back('[');
        i++;
    }
    if (i >= desc.size()) return std::string(desc);
    if (desc[i] != 'L') {
        // 基本类型单字符（或畸形字符）原样。
        out.push_back(desc[i]);
        return out;
    }
    const ca::usize start = ++i;
    while (i < desc.size() && desc[i] != ';') i++;
    if (i >= desc.size()) return std::string(desc);   // 未闭合：原样保留
    const std::string_view oldName = desc.substr(start, i - start);
    const std::string_view newName = mapName(oldName);
    out.push_back('L');
    out.append(newName);
    out.push_back(';');
    return out;
}

/// @brief 方法描述符重写：逐参数类型 + 返回类型按字段描述符口径重拼。
///
/// 括号结构与参数次序保持；畸形返回原样，不抛错。
template <typename MapName>
std::string rewriteMethodDescriptorText(std::string_view desc, MapName&& mapName)
{
    if (desc.empty() || desc.front() != '(') return std::string(desc);
    const ca::usize close = desc.find(')');
    if (close == std::string_view::npos) return std::string(desc);

    std::string out;
    out.reserve(desc.size());
    out.push_back('(');
    ca::usize i = 1;
    while (i < close) {
        const ca::usize paramStart = i;
        ca::usize       j          = i;
        while (j < close && desc[j] == '[') j++;
        if (j >= close) return std::string(desc);
        if (desc[j] == 'L') {
            while (j < close && desc[j] != ';') j++;
            if (j >= close) return std::string(desc);
            j++;
        }
        else {
            j++;
        }
        out.append(rewriteFieldDescriptorText(desc.substr(paramStart, j - paramStart), mapName));
        i = j;
    }
    out.push_back(')');
    out.append(rewriteFieldDescriptorText(desc.substr(close + 1), mapName));
    return out;
}
}   // namespace mjbase::asm_remapper

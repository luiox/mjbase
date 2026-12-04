/// @file
/// @brief 局部变量表共用槽位助手的实现。
#include "local_variable_util.hpp"

namespace mjbase::pass::local_variable_util {
namespace {

/// 解析一个字段类型；pos 推进到其后，out 收类型文本，width 给出槽数（J/D 双槽）。
bool nextFieldType(std::string_view desc, ca::usize& pos, std::string& out, ca::u32& width)
{
    if (pos >= desc.size()) return false;
    const ca::usize start = pos;
    switch (desc[pos]) {
    case '[': {
        ca::usize i = pos;
        while (i < desc.size() && desc[i] == '[') ++i;
        if (i >= desc.size()) return false;
        if (desc[i] == 'L') {
            const ca::usize semi = desc.find(';', i);
            if (semi == std::string_view::npos) return false;
            i = semi + 1;
        } else {
            ++i;
        }
        out   = std::string(desc.substr(start, i - start));
        width = 1;
        pos   = i;
        return true;
    }
    case 'L': {
        const ca::usize semi = desc.find(';', start);
        if (semi == std::string_view::npos) return false;
        out   = std::string(desc.substr(start, semi + 1 - start));
        width = 1;
        pos   = semi + 1;
        return true;
    }
    case 'J':
    case 'D':
        out   = std::string(1, desc[pos]);
        width = 2;
        ++pos;
        return true;
    case 'I':
    case 'F':
    case 'B':
    case 'C':
    case 'S':
    case 'Z':
        out   = std::string(1, desc[pos]);
        width = 1;
        ++pos;
        return true;
    default: return false;
    }
}

}   // namespace

ca::u32 seedArgSlots(std::string_view desc, ca::u32 startSlot,
                     std::vector<std::pair<ca::u32, std::string>>& out)
{
    ca::usize pos  = 1;   // '('
    ca::u32   slot = startSlot;
    while (pos < desc.size() && desc[pos] != ')') {
        std::string type;
        ca::u32     width = 0;
        if (!nextFieldType(desc, pos, type, width)) break;
        out.emplace_back(slot, std::move(type));
        slot += width;
    }
    return slot - startSlot;
}

std::string kindDesc(char kind)
{
    switch (kind) {
    case 'I': return "I";
    case 'L': return "J";
    case 'F': return "F";
    case 'D': return "D";
    default: return {};
    }
}

std::string vtypeDesc(const jbc::analysis::VType& type)
{
    using jbc::analysis::VKind;
    switch (type.k) {
    case VKind::Int: return "I";
    case VKind::Float: return "F";
    case VKind::Long: return "J";
    case VKind::Double: return "D";
    case VKind::Ref: {
        if (type.name.empty()) return {};
        if (type.name.front() == '[') return std::string(type.name);
        return "L" + std::string(type.name) + ";";
    }
    default: return {};
    }
}

}   // namespace mjbase::pass::local_variable_util

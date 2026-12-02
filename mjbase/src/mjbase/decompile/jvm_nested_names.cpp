#include "jvm_nested_names.hpp"

#include <algorithm>
#include <map>
#include <string_view>
#include <unordered_map>

#include "jvm_internal.hpp"
#include "libca/core/tag_cast.hpp"

namespace mjbase::decompile::detail {
namespace {

using Parents = std::unordered_map<std::string_view, std::string_view>;
using Names = std::map<std::string, std::string, std::less<>>;

Names memberNames(jbc::core::ClassFile& file)
{
    Parents parents;
    for (auto& attr : file.attrs) {
        if (!file.cp.utf8Equals(attr.nameCp, "InnerClasses")) continue;
        const auto decoded = file.decodeAttr(attr);
        if (decoded.is_err()) continue;
        const auto* table = ca::core::tag_cast::dyn_cast<jbc::core::InnerClassesAttr>(decoded.unwrap());
        if (!table) continue;
        for (const auto& row : table->rows) {
            if (!row.innerClassInfoCp || !row.outerClassInfoCp || !row.innerNameCp) continue;
            const auto inner = file.className(row.innerClassInfoCp);
            const auto outer = file.className(row.outerClassInfoCp);
            const auto simple = file.utf8(row.innerNameCp);
            // Recover source-addressable, javac-shaped member names. A dollar in a
            // top-level class or in the member's own simple name remains significant.
            if (inner == file.thisName() || outer.find('/') == std::string_view::npos ||
                simple.empty() || inner.size() != outer.size() + 1 + simple.size() ||
                inner.substr(0, outer.size()) != outer || inner[outer.size()] != '$' ||
                inner.substr(outer.size() + 1) != simple || javaIdentifier(simple) != simple) continue;
            auto [it, inserted] = parents.emplace(inner, outer);
            if (!inserted && it->second != outer) it->second = {};
        }
    }

    Names names;
    for (const auto& [inner, parent] : parents) {
        if (parent.empty()) continue;
        // The generated binary spelling and the member spelling have equal length
        // for these Java identifiers, so offsets from the right survive package escaping.
        auto binary = javaClass(inner);
        const auto simple = inner.substr(inner.rfind('/') + 1);
        if (binary.size() < simple.size() || std::string_view(binary).substr(binary.size() - simple.size()) != simple)
            continue;
        auto source = binary;
        auto current = parents.find(inner);
        while (current != parents.end() && !current->second.empty()) {
            source[source.size() - (inner.size() - current->second.size())] = '.';
            current = parents.find(current->second);
        }
        names.emplace(std::move(binary), std::move(source));
    }
    return names;
}

bool word(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '$';
}

ca::usize quotedEnd(std::string_view java, ca::usize i)
{
    const auto quote = java[i++];
    while (i < java.size()) {
        const auto c = java[i++];
        if (c == quote) break;
        if (c == '\\' && i < java.size()) ++i;
    }
    return i;
}

}   // namespace

void qualifyMemberClasses(std::string& java, jbc::core::ClassFile& file)
{
    const auto names = memberNames(file);
    if (names.empty()) return;
    const std::string_view text(java);
    // The emitter writes contiguous qualified paths. Start only at the root of
    // such a path so a field accessed as receiver.pkg.Outer$Inner is left alone.
    ca::usize i = text.substr(0, 8) == "package " ? text.find(';') + 1 : 0;
    while (i < text.size()) {
        if (text[i] == '"' || text[i] == '\'') {
            i = quotedEnd(text, i);
        } else if (text.substr(i, 2) == "/*" || text.substr(i, 2) == "//") {
            const bool block = text[i + 1] == '*';
            const auto end = block ? text.find("*/", i + 2) : text.find('\n', i + 2);
            i = end == text.npos ? text.size() : end + (block ? 2 : 1);
        } else if (word(text[i])) {
            const auto begin = i;
            while (i < text.size() && word(text[i])) ++i;
            auto match = names.end();
            while (i + 1 < text.size() && text[i] == '.' && word(text[i + 1])) {
                const auto part = ++i;
                while (i < text.size() && word(text[i])) ++i;
                if ((begin == 0 || text[begin - 1] != '.') &&
                    text.substr(part, i - part).find('$') != text.npos) {
                    const auto candidate = names.find(text.substr(begin, i - begin));
                    if (candidate != names.end()) match = candidate;
                }
            }
            if (match != names.end())
                std::copy(match->second.begin(), match->second.end(), java.begin() + begin);
        } else {
            ++i;
        }
    }
}

}   // namespace mjbase::decompile::detail

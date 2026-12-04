#include "mjbase/asm/remapper/mapping_remapper.hpp"

#include "descriptor_rewrite.hpp"

namespace mjbase::asm_remapper {
namespace {

/// @brief 「命中才改写」判定：映射查询空视图 = 未命中（Utf8Remapper 口径）。
inline bool mappedNonEmpty(std::string_view mapped) noexcept { return !mapped.empty(); }

}   // namespace

std::string_view MappingRemapper::remapTextCached(std::string_view input, bool method,
                                                  bool signature) const
{
    if (input.empty() || !hasMappings()) return input;
    const ca::u32 key = pool_.intern(input);
    const auto    hit = cache_.find(key);
    if (hit != cache_.end()) return pool_.str(hit->second);

    // 未命中回填旧名：共享改写模板原样写入 mapName 的返回值。
    const auto mapper = [this](std::string_view name) {
        const std::string_view mapped = map(name);
        return mappedNonEmpty(mapped) ? mapped : name;
    };
    std::string rewritten;
    bool changed = false;
    if (signature) {
        rewritten.reserve(input.size());
        for (ca::usize i = 0; i < input.size(); ++i) {
            const char c = input[i];
            rewritten.push_back(c);
            if (c != 'L') continue;
            const ca::usize start = i + 1;
            ca::usize       end   = start;
            while (end < input.size() && input[end] != ';' && input[end] != '<') end++;
            if (end <= start) continue;
            const std::string_view mapped = map(input.substr(start, end - start));
            if (mappedNonEmpty(mapped)) {
                rewritten.append(mapped);
                changed = true;
            }
            else {
                rewritten.append(input.substr(start, end - start));
            }
            i = end - 1;
        }
    }
    else if (method) {
        rewritten = rewriteMethodDescriptorText(input, mapper);
        changed   = rewritten != input;
    }
    else {
        rewritten = rewriteFieldDescriptorText(input, mapper);
        changed   = rewritten != input;
    }
    const ca::u32 result = changed ? pool_.intern(rewritten) : key;
    cache_.emplace(key, result);
    return pool_.str(result);
}

std::string_view MappingRemapper::mapFieldDescriptor(std::string_view desc) const
{
    return remapTextCached(desc, false, false);
}

std::string_view MappingRemapper::mapMethodDescriptor(std::string_view desc) const
{
    return remapTextCached(desc, true, false);
}

std::string_view MappingRemapper::mapSignature(std::string_view signature) const
{
    return remapTextCached(signature, false, true);
}

}   // namespace mjbase::asm_remapper

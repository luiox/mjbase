#include "mjbase/renamer/evidence_name_provider.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mjbase/asm/analyzer/alias_analysis.hpp"
#include "mjbase/mapping/identifier_util.hpp"
#include "mjbase/reference/reference_index.hpp"
#include "mjbase/util.hpp"

namespace mjbase::renamer {

using mjbase::reference::FieldReference;
using mjbase::reference::FieldReferenceKind;
using mjbase::reference::ReferenceIndex;
using mjbase::reference::TypeReferenceKind;

namespace {

// ── ASCII 码点助手（无 locale 依赖；标识符域按字节判） ──

bool isAsciiUpper(char c) noexcept { return c >= 'A' && c <= 'Z'; }
bool isAsciiLower(char c) noexcept { return c >= 'a' && c <= 'z'; }
bool isAsciiAlpha(char c) noexcept { return isAsciiUpper(c) || isAsciiLower(c); }
bool isAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

std::string asciiLower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (isAsciiUpper(c)) c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string_view viewOf(const ca::str::Utf8StringRef& value)
{
    return std::string_view(reinterpret_cast<const char*>(value.data()), value.byte_length());
}

bool isReservedMethodName(std::string_view name) noexcept
{
    return name == "<init>" || name == "<clinit>";
}

/// 类型引用目标的内部名归一：剥数组维与 L...; 描述符形（multianewarray 原样
/// 数组描述符、部分元数据形态的容错归一）。
std::string normalizeTypeTarget(std::string_view target)
{
    while (!target.empty() && target.front() == '[') target.remove_prefix(1);
    if (target.size() >= 2 && target.front() == 'L' && target.back() == ';') {
        target = target.substr(1, target.size() - 2);
    }
    return std::string(target);
}

/// 描述符中全部对象类型内部名（参数/返回/字段声明面共用）。
void collectDescObjectTypes(std::string_view desc, std::set<std::string>& out)
{
    for (ca::usize i = 0; i < desc.size(); ++i) {
        if (desc[i] != 'L') continue;
        const ca::usize start = i + 1;
        ca::usize       end   = start;
        while (end < desc.size() && desc[end] != ';') {
            ++end;
        }
        if (end >= desc.size()) break;
        out.emplace(desc.substr(start, end - start));
        i = end;
    }
}

// ── 内建默认表（配置给非空向量时整表覆写） ──

const std::vector<std::string>& defaultLibraryPrefixes()
{
    static const std::vector<std::string> table = {
        "java/",  "javax/",      "jakarta/",   "kotlin/",     "kotlin/jvm/",
        "kotlinx/", "sun/",      "com/sun/",   "jdk/",        "org/",
        "com/google/", "androidx/", "android/", "com/android/", "net/",
    };
    return table;
}

const std::vector<std::string>& defaultClassStopwords()
{
    static const std::vector<std::string> table = {
        "get",     "set",    "add",  "put", "instance", "of",   "value", "new",
        "create",  "use",    "run",  "apply", "call", "main", "init",  "make",
        "with",    "is",     "has",  "check", "do",  "to",   "by",    "for",
        "and",     "the",
    };
    return table;
}

const std::vector<std::string>& defaultMethodNoiseWords()
{
    static const std::vector<std::string> table = {
        "equals",   "hashcode", "tostring", "getclass", "wait",
        "notify",   "notifyall", "clone",   "finalize", "iterator",
        "hasnext",  "next",
    };
    return table;
}

/// 词表匹配器：ASCII 大小写不敏感整词比对（token 级）。
class WordTable
{
public:
    WordTable(const std::vector<std::string>& configured, const std::vector<std::string>& fallback)
    {
        const auto& source = configured.empty() ? fallback : configured;
        for (const auto& word : source) words_.insert(asciiLower(word));
    }

    bool contains(std::string_view token) const { return words_.count(asciiLower(token)) != 0; }

private:
    std::set<std::string> words_;
};

class PrefixTable
{
public:
    PrefixTable(const std::vector<std::string>& configured, const std::vector<std::string>& fallback)
        : table_(configured.empty() ? fallback : configured)
    {}

    bool matches(std::string_view internalName) const
    {
        for (const auto& prefix : table_) {
            if (internalName.size() >= prefix.size() &&
                internalName.substr(0, prefix.size()) == prefix) {
                return true;
            }
        }
        return false;
    }

private:
    const std::vector<std::string>& table_;
};

// ── token 化与组合 ──

/// 驼峰切分：小写→大写边界、缩略语尾切分（IOException → IO + Exception）、
/// 字母→数字与数字→字母边界。输入视为单段简单名（'/'/'$' 不在本层出现）。
std::vector<std::string> splitCamel(std::string_view text)
{
    std::vector<std::string> parts;
    std::string              current;
    for (ca::usize i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (i > 0) {
            const char  prev      = text[i - 1];
            bool        boundary  = false;
            if (isAsciiUpper(c)) {
                if (!isAsciiUpper(prev)) {
                    boundary = true;
                }
                else if (i + 1 < text.size() && isAsciiLower(text[i + 1])) {
                    boundary = true;   // 缩略语尾：...ABc → ...A + Bc
                }
            }
            else if (isAsciiDigit(c)) {
                boundary = !isAsciiDigit(prev);
            }
            else if (isAsciiLower(c) && isAsciiDigit(prev)) {
                boundary = true;
            }
            if (boundary && !current.empty()) {
                parts.push_back(current);
                current.clear();
            }
        }
        current.push_back(c);
    }
    if (!current.empty()) parts.push_back(current);
    return parts;
}

/// token 可用性：长度 >= 2（单字母无语义区分度）且以 ASCII 字母起头
/// （Pascal/camel 组合后仍为合法标识符起段）。
bool tokenUsable(std::string_view token) noexcept
{
    return token.size() >= 2 && isAsciiAlpha(token.front());
}

/// JavaBeans decapitalize：前两个码点均大写保持原样（IO → IO），否则首字母
/// 小写（Reader → reader）。
std::string decapitalize(std::string_view token)
{
    std::string out(token);
    if (out.size() >= 2 && isAsciiUpper(out[0]) && isAsciiUpper(out[1])) return out;
    if (!out.empty() && isAsciiUpper(out[0])) out[0] = static_cast<char>(out[0] - 'A' + 'a');
    return out;
}

std::string pascalCase(std::string_view token)
{
    std::string out(token);
    if (!out.empty() && isAsciiLower(out[0])) out[0] = static_cast<char>(out[0] - 'a' + 'A');
    return out;
}

/// 成员新名合法性预检（与引擎同口径：IdentifierUtil 谓词 + Java 关键字表）；
/// 命中即不产出（拒绝面全在引擎，本检只为不让明显非法的候选进流水）。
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

// ── token 统计 ──

struct TokenStat
{
    ca::usize freq = 0;   ///< 含该 token 的 distinct 证据串个数
    ca::usize df   = 0;   ///< 含该 token 的已处理类个数（语料独特性）
};

using TokenMap = std::map<std::string, TokenStat>;   // map：迭代序即字典序

/// 一个证据串的 token 计入（串内去重：同串同 token 只计一次频次）。
void addEvidenceString(const std::string& text, const WordTable& filtered, TokenMap& tokens)
{
    std::set<std::string> parts;
    for (const auto& part : splitCamel(text)) {
        if (!tokenUsable(part)) continue;
        if (filtered.contains(part)) continue;
        parts.insert(part);
    }
    for (const auto& part : parts) tokens[part].freq += 1;
}

/// 组合名头串审计文本（top token 的 "token:freq" 列表）。
std::string evidenceDigest(const std::vector<std::pair<std::string, TokenStat>>& ranked,
                           ca::usize count)
{
    std::string digest;
    const ca::usize shown = std::min(count, ranked.size());
    for (ca::usize i = 0; i < shown; ++i) {
        if (!digest.empty()) digest += ",";
        digest += ranked[i].first;
        digest += ":";
        digest += std::to_string(ranked[i].second.freq);
    }
    return digest;
}

// ── 反射触碰面（fail-closed 安全区） ──

class ReflectionSurface
{
public:
    static ReflectionSurface collect(const ReferenceIndex& index)
    {
        ReflectionSurface surface;
        for (const auto& ref : index.methodReferences()) {
            if (ref.kind != mjbase::reference::MethodReferenceKind::Reflection &&
                ref.kind != mjbase::reference::MethodReferenceKind::ReflectionExecution) {
                continue;
            }
            if (ref.target.desc.empty()) {
                surface.methodWildcards_.emplace(std::string(ref.target.owner),
                                                 std::string(ref.target.name));
            }
            else {
                surface.methodSlots_.emplace(std::string(ref.target.owner),
                                             std::string(ref.target.name),
                                             std::string(ref.target.desc));
            }
        }
        for (const auto& ref : index.fieldReferences()) {
            if (ref.kind != FieldReferenceKind::Reflection &&
                ref.kind != FieldReferenceKind::ReflectionAccess) {
                continue;
            }
            if (ref.target.desc.empty()) {
                surface.fieldWildcards_.emplace(std::string(ref.target.owner),
                                                std::string(ref.target.name));
            }
            else {
                surface.fieldSlots_.emplace(std::string(ref.target.owner),
                                            std::string(ref.target.name),
                                            std::string(ref.target.desc));
            }
        }
        for (const auto& ref : index.typeReferences()) {
            if (ref.kind != TypeReferenceKind::ReflectionString) continue;
            surface.classes_.insert(normalizeTypeTarget(ref.targetType));
        }
        return surface;
    }

    bool classBlocked(std::string_view internalName) const
    {
        return classes_.count(std::string(internalName)) != 0;
    }

    bool methodBlocked(std::string_view owner, std::string_view name,
                       std::string_view desc) const
    {
        if (methodWildcards_.count({std::string(owner), std::string(name)}) != 0) return true;
        return methodSlots_.count({std::string(owner), std::string(name),
                                   std::string(desc)}) != 0;
    }

    bool fieldBlocked(std::string_view owner, std::string_view name,
                      std::string_view desc) const
    {
        if (fieldWildcards_.count({std::string(owner), std::string(name)}) != 0) return true;
        return fieldSlots_.count({std::string(owner), std::string(name),
                                  std::string(desc)}) != 0;
    }

    /// 某成员名下的阻断事实坐标（owner + desc；desc 空 = 通配）。
    const std::set<std::tuple<std::string, std::string, std::string>>& methodSlots() const
    {
        return methodSlots_;
    }
    const std::set<std::pair<std::string, std::string>>& methodWildcards() const
    {
        return methodWildcards_;
    }
    const std::set<std::tuple<std::string, std::string, std::string>>& fieldSlots() const
    {
        return fieldSlots_;
    }
    const std::set<std::pair<std::string, std::string>>& fieldWildcards() const
    {
        return fieldWildcards_;
    }

private:
    std::set<std::string>                                            classes_;
    std::set<std::tuple<std::string, std::string, std::string>>      methodSlots_;
    std::set<std::pair<std::string, std::string>>                    methodWildcards_;
    std::set<std::tuple<std::string, std::string, std::string>>      fieldSlots_;
    std::set<std::pair<std::string, std::string>>                    fieldWildcards_;
};

// ── 类级证据 ──

struct ClassEvidence
{
    TokenMap              tokens;
    std::set<std::string> evidenceStrings;   ///< distinct 简单名（字段证据复用）
};

ClassEvidence collectClassEvidence(const ReferenceIndex& index, const PrefixTable& libraries,
                                   const WordTable& stopwords, std::string_view className)
{
    ClassEvidence evidence;

    const auto addTypeInternal = [&](std::string_view internal) {
        const auto normalized = normalizeTypeTarget(internal);
        if (normalized == className) return;
        if (normalized.empty()) return;
        if (libraries.matches(normalized)) return;
        evidence.evidenceStrings.insert(std::string(mjbase::util::simpleNameOf(normalized)));
    };

    // 类型引用（类级面：super/接口/描述符/指令/LDC 类常量/元数据）。
    for (const auto& ref : index.typeReferencesFromClass(className)) {
        addTypeInternal(ref.targetType);
    }
    // 方法调用：被调 owner 简单名 + 被调方法名（反射事实不贡献证据）。
    for (const auto& ref : index.methodReferencesFromClass(className)) {
        if (ref.kind == mjbase::reference::MethodReferenceKind::Reflection ||
            ref.kind == mjbase::reference::MethodReferenceKind::ReflectionExecution) {
            continue;
        }
        addTypeInternal(ref.target.owner);
        if (!isReservedMethodName(ref.target.name)) {
            evidence.evidenceStrings.insert(std::string(ref.target.name));
        }
    }
    // 声明字段描述符对象类型。
    for (const auto& decl : index.declaredFieldsIn(className)) {
        std::set<std::string> types;
        collectDescObjectTypes(decl.field.desc, types);
        for (const auto& type : types) addTypeInternal(type);
    }
    // 直接父类与接口。
    if (const auto* declared = index.declaredClass(className)) {
        addTypeInternal(declared->superName);
        for (const auto& iface : declared->interfaces) addTypeInternal(iface);
    }

    for (const auto& text : evidence.evidenceStrings) {
        addEvidenceString(text, stopwords, evidence.tokens);
    }
    return evidence;
}

/// 证据不足/组合失败的类候选淘汰闸：返回 true = 有可组合 token 且权重达标。
bool classEvidenceSufficient(const TokenMap& tokens, ca::usize maxTokens, ca::usize minEvidence,
                             std::vector<std::pair<std::string, TokenStat>>& ranked,
                             ca::usize& weight)
{
    ranked.assign(tokens.begin(), tokens.end());
    std::sort(ranked.begin(), ranked.end(), [](const auto& lhs, const auto& rhs) {
        if (lhs.second.freq != rhs.second.freq) return lhs.second.freq > rhs.second.freq;
        if (lhs.second.df != rhs.second.df) return lhs.second.df < rhs.second.df;
        return lhs.first < rhs.first;
    });
    if (ranked.empty()) return false;
    const ca::usize selected = std::min(maxTokens, ranked.size());
    if (selected == 0) return false;
    weight = 0;
    for (ca::usize i = 0; i < selected; ++i) weight += ranked[i].second.freq;
    return weight >= minEvidence;
}

}   // namespace

// ─────────────────────────── EvidenceNameProvider ───────────────────────────

EvidenceNameProvider::EvidenceNameProvider(EvidenceNameProviderConfig config)
    : config_(std::move(config))
{}

std::string_view EvidenceNameProvider::name() const
{
    return "evidence";
}

ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String> EvidenceNameProvider::propose(
    const RenameContext& context)
{
    const ReferenceIndex&  index     = context.references();
    const ReflectionSurface surface  = ReflectionSurface::collect(index);
    const PrefixTable      libraries(config_.libraryPrefixes, defaultLibraryPrefixes());
    const WordTable        stopwords(config_.classStopwords, defaultClassStopwords());
    const WordTable        noise(config_.methodNoiseWords, defaultMethodNoiseWords());

    std::vector<NameProposal> proposals;

    // ── 1. 类候选筛选（确定性：内部名字典序） ──
    std::vector<std::string> candidates;
    for (const auto& declared : index.classDeclarations()) {
        const std::string name(declared.name);
        if (surface.classBlocked(name)) continue;                 // 反射字符串触碰类
        if ((declared.access & 0x8000) != 0) continue;            // ACC_MODULE
        const std::string simple(mjbase::util::simpleNameOf(name));
        if (simple.empty() || simple.size() > config_.maxSegmentLength) continue;
        if (libraries.matches(name)) continue;                    // 真实库前缀
        candidates.push_back(name);
    }
    std::sort(candidates.begin(), candidates.end());

    // ── 2. 类证据与 df 语料（全部容器类，df 以此为分母） ──
    std::map<std::string, ClassEvidence> evidenceByClass;
    std::map<std::string, ca::usize>     dfByToken;
    std::vector<std::string>             processedClasses;
    for (const auto& declared : index.classDeclarations()) {
        const std::string name(declared.name);
        if (libraries.matches(name)) continue;
        processedClasses.push_back(name);
    }
    std::sort(processedClasses.begin(), processedClasses.end());
    for (const auto& name : processedClasses) {
        ClassEvidence evidence = collectClassEvidence(index, libraries, stopwords, name);
        for (const auto& [token, stat] : evidence.tokens) {
            (void)stat;
            dfByToken[token] += 1;
        }
        evidenceByClass.emplace(name, std::move(evidence));
    }
    for (auto& [name, evidence] : evidenceByClass) {
        for (auto& [token, stat] : evidence.tokens) {
            stat.df = dfByToken[token];
        }
    }

    // ── 3. 类建议 ──
    for (const auto& name : candidates) {
        const auto found = evidenceByClass.find(name);
        if (found == evidenceByClass.end()) continue;
        const ClassEvidence& evidence = found->second;

        std::vector<std::pair<std::string, TokenStat>> ranked;
        ca::usize                                      weight = 0;
        if (!classEvidenceSufficient(evidence.tokens, config_.maxClassTokens,
                                     config_.minClassEvidence, ranked, weight)) {
            continue;   // 证据不足不提议
        }
        const ca::usize selected = std::min(config_.maxClassTokens, ranked.size());
        std::string     pascal;
        for (ca::usize i = 0; i < selected; ++i) pascal += pascalCase(ranked[i].first);
        if (pascal.empty() || !isLegalMemberName(pascal)) continue;
        if (pascal == std::string(mjbase::util::simpleNameOf(name))) continue;   // no-op

        std::string package(config_.outputPackage.empty()
                                ? mjbase::util::packageNameOf(name)
                                : std::string_view(config_.outputPackage));
        while (!package.empty() && package.back() == '/') package.pop_back();
        std::string newName = package.empty() ? pascal : package + "/" + pascal;
        if (newName == name) continue;

        const double confidence =
            std::min(0.95, 0.5 + 0.05 * static_cast<double>(std::min<ca::usize>(weight, 9)));
        if (confidence < config_.minConfidence) continue;

        NameProposal proposal(ProposalKind::Class,
                              std::string_view{},
                              name,
                              std::string_view{},
                              newName,
                              confidence,
                              std::string_view{});   // source 由引擎回填 provider 名
        proposal.rationale = asm_analyzer::aliasInterned(
            "evidence tokens ranked by frequency, corpus uniqueness, lexicographic");
        proposal.evidence = asm_analyzer::aliasInterned(evidenceDigest(ranked, selected) +
                                                        " (weight=" + std::to_string(weight) +
                                                        ")");
        proposals.push_back(std::move(proposal));
    }

    // ── 4. 方法建议（短名成员，owner 为任意非库容器类；确定性序） ──
    for (const auto& owner : processedClasses) {
        std::vector<std::pair<std::string_view, std::string_view>> members;
        for (const auto& decl : index.declaredMethodsIn(owner)) {
            members.emplace_back(decl.method.name, decl.method.desc);
        }
        std::sort(members.begin(), members.end());
        for (const auto& [methodName, methodDesc] : members) {
            if (isReservedMethodName(methodName)) continue;
            if (methodName.size() > config_.maxSegmentLength) continue;
            if (surface.methodBlocked(owner, methodName, methodDesc)) continue;

            // override 闭包整组同改的反射安全：任一闭包成员被反射触碰则不提议。
            bool      closureBlocked = false;
            std::vector<std::string> closureOwners;
            if (auto component = context.overrideComponentOf(owner, methodName, methodDesc);
                component.is_ok()) {
                for (const auto& member : std::move(component).unwrap()) {
                    closureOwners.emplace_back(member.owner);
                    if (surface.methodBlocked(member.owner, member.name, member.desc)) {
                        closureBlocked = true;
                    }
                }
            }
            if (closureBlocked) continue;
            if (closureOwners.empty()) closureOwners.push_back(owner);

            // 闭世界继承别名槽的反射安全：容器类继承了该 override 组件（自身未
            // 声明）且其上存在同名反射事实时不提议。引擎侧别名规则只铺闭世界
            // 子类（hierarchyClosed 门），此处按保守超集执行——开世界继承者
            // 上的事实同样阻断（宁可漏提议，不冒反射改写风险）。
            bool aliasBlocked = false;
            for (const auto& declared : index.classDeclarations()) {
                const std::string_view heir = declared.name;
                if (heir == std::string_view(owner)) continue;
                if (context.methodExists(heir, methodName, methodDesc)) continue;
                bool inheritsClosure = false;
                for (const auto& closureOwner : closureOwners) {
                    if (context.isSubType(heir, closureOwner)) {
                        inheritsClosure = true;
                        break;
                    }
                }
                if (!inheritsClosure) continue;
                if (surface.methodBlocked(heir, methodName, methodDesc)) {
                    aliasBlocked = true;
                    break;
                }
            }
            if (aliasBlocked) continue;

            // 证据：被调 API 方法名 + 被调描述符参数/返回对象类型。
            std::set<std::string> strings;
            for (const auto& ref : index.methodReferencesFrom(owner, methodName, methodDesc)) {
                if (ref.kind == mjbase::reference::MethodReferenceKind::Reflection ||
                    ref.kind == mjbase::reference::MethodReferenceKind::ReflectionExecution) {
                    continue;
                }
                if (!isReservedMethodName(ref.target.name)) {
                    strings.insert(std::string(ref.target.name));
                }
                std::set<std::string> types;
                collectDescObjectTypes(ref.target.desc, types);
                for (const auto& type : types) {
                    if (libraries.matches(type)) continue;
                    strings.insert(std::string(mjbase::util::simpleNameOf(type)));
                }
            }
            TokenMap tokens;
            for (const auto& text : strings) addEvidenceString(text, noise, tokens);
            if (tokens.empty()) continue;   // 低置信不提议

            std::vector<std::pair<std::string, TokenStat>> ranked(tokens.begin(), tokens.end());
            std::sort(ranked.begin(), ranked.end(), [](const auto& lhs, const auto& rhs) {
                if (lhs.second.freq != rhs.second.freq) return lhs.second.freq > rhs.second.freq;
                return lhs.first < rhs.first;
            });
            const ca::usize selected = std::min(config_.maxMethodTokens, ranked.size());
            ca::usize       weight   = 0;
            std::string     composed = decapitalize(ranked[0].first);
            weight += ranked[0].second.freq;
            for (ca::usize i = 1; i < selected; ++i) {
                composed += pascalCase(ranked[i].first);
                weight += ranked[i].second.freq;
            }
            if (weight < config_.minMethodEvidence) continue;   // 低置信不提议
            if (!isLegalMemberName(composed)) continue;
            if (composed == std::string(methodName)) continue;   // no-op

            const double confidence =
                std::min(0.95, 0.4 + 0.05 * static_cast<double>(std::min<ca::usize>(weight, 9)));
            if (confidence < config_.minConfidence) continue;

            NameProposal proposal(ProposalKind::Method,
                                  owner,
                                  methodName,
                                  methodDesc,
                                  composed,
                                  confidence,
                                  std::string_view{});
            proposal.rationale =
                asm_analyzer::aliasInterned("called-API evidence tokens (rank: frequency, lexicographic)");
            proposal.evidence = asm_analyzer::aliasInterned(evidenceDigest(ranked, selected) +
                                                            " (weight=" + std::to_string(weight) +
                                                            ")");
            proposals.push_back(std::move(proposal));
        }
    }

    // ── 5. 字段建议（短名成员；确定性序） ──
    for (const auto& owner : processedClasses) {
        const auto ownerEvidence = evidenceByClass.find(owner);
        std::vector<std::pair<std::string_view, std::string_view>> members;
        for (const auto& decl : index.declaredFieldsIn(owner)) {
            members.emplace_back(decl.field.name, decl.field.desc);
        }
        std::sort(members.begin(), members.end());
        for (const auto& [fieldName, fieldDesc] : members) {
            if (fieldName.size() > config_.maxSegmentLength) continue;
            if (surface.fieldBlocked(owner, fieldName, fieldDesc)) continue;

            // 继承字段别名槽的反射安全（保守口径：命中反射事实的子类型一律
            // 视为别名槽风险，不区分遮蔽声明）。
            bool aliasBlocked = false;
            for (const auto& declared : index.classDeclarations()) {
                const std::string_view heir = declared.name;
                if (heir == std::string_view(owner)) continue;
                if (!context.isSubType(heir, owner)) continue;
                if (surface.fieldBlocked(heir, fieldName, fieldDesc)) {
                    aliasBlocked = true;
                    break;
                }
            }
            if (aliasBlocked) continue;

            // 证据：字段描述符对象类型简单名（优先）+ owner 类证据 token 兜底。
            // 有类型 token 时只在类型 token 内选取（字段名跟随字段类型）；
            // 无类型 token（primitive 描述符）时回落 owner 证据 token。
            TokenMap tokens;
            if (ownerEvidence != evidenceByClass.end()) tokens = ownerEvidence->second.tokens;
            std::set<std::string> types;
            collectDescObjectTypes(fieldDesc, types);
            std::set<std::string> preferred;
            for (const auto& type : types) {
                if (libraries.matches(type)) continue;
                for (const auto& part : splitCamel(mjbase::util::simpleNameOf(type))) {
                    if (!tokenUsable(part) || noise.contains(part)) continue;
                    if (tokens.count(part) == 0) tokens[part].freq = 1;
                    preferred.insert(part);
                }
            }
            if (tokens.empty()) continue;   // 证据不足不提议

            const TokenMap& selection = tokens;
            std::vector<std::pair<std::string, TokenStat>> ranked(selection.begin(),
                                                                  selection.end());
            ranked.erase(std::remove_if(ranked.begin(), ranked.end(),
                                        [&preferred](const auto& entry) {
                                            return !preferred.empty() &&
                                                   preferred.count(entry.first) == 0;
                                        }),
                         ranked.end());
            std::sort(ranked.begin(), ranked.end(), [](const auto& lhs, const auto& rhs) {
                if (lhs.second.freq != rhs.second.freq) return lhs.second.freq > rhs.second.freq;
                return lhs.first < rhs.first;
            });
            if (ranked.empty()) continue;   // 无可用 token
            const ca::usize selected = std::min(config_.maxFieldTokens, ranked.size());
            ca::usize       weight   = 0;
            std::string     composed;
            for (ca::usize i = 0; i < selected; ++i) {
                composed += (i == 0 ? decapitalize(ranked[i].first)
                                    : pascalCase(ranked[i].first));
                weight += ranked[i].second.freq;
            }
            if (weight < config_.minFieldEvidence) continue;
            if (!isLegalMemberName(composed)) continue;
            if (composed == std::string(fieldName)) continue;   // no-op

            const double confidence =
                std::min(0.95, 0.35 + 0.05 * static_cast<double>(std::min<ca::usize>(weight, 9)));
            if (confidence < config_.minConfidence) continue;

            NameProposal proposal(ProposalKind::Field,
                                  owner,
                                  fieldName,
                                  fieldDesc,
                                  composed,
                                  confidence,
                                  std::string_view{});
            proposal.rationale =
                asm_analyzer::aliasInterned("field type tokens + owner evidence tokens (type preferred)");
            proposal.evidence = asm_analyzer::aliasInterned(evidenceDigest(ranked, selected) +
                                                            " (weight=" + std::to_string(weight) +
                                                            ")");
            proposals.push_back(std::move(proposal));
        }
    }

    return ca::core::Ok(std::move(proposals));
}

}   // namespace mjbase::renamer

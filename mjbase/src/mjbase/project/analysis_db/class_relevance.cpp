#include "mjbase/project/analysis_db/class_relevance.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/identity.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {

constexpr ca::i64 kRefKindType  = static_cast<ca::i64>(DbReferenceKind::Type);
constexpr ca::i64 kRefKindField = static_cast<ca::i64>(DbReferenceKind::Field);
constexpr ca::i64 kRefKindMethod = static_cast<ca::i64>(DbReferenceKind::Method);

std::string_view bytes(const ca::str::Utf8String& text)
{
    return std::string_view(text.ref());
}

bool startsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(std::string_view text, std::string_view suffix)
{
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/// @brief 内部名里不该出现的三个字符：点分写法与描述符外壳的标志。
bool hasNonInternalChar(std::string_view text)
{
    return text.find_first_of(".;[") != std::string_view::npos;
}

ca::str::Utf8String owned(std::string_view text)
{
    if (text.empty()) return ca::str::Utf8String();
    return ca::str::Utf8String::from_data_unchecked(reinterpret_cast<const ca::u8*>(text.data()),
                                                    text.size());
}

// -- 内置主题 ----------------------------------------------------------------

constexpr const char* const kNetworkSeeds[] = {
    "java/net/",  "javax/net/",         "sun/net/",         "okhttp3/",
    "okio/",      "retrofit2/",         "org/apache/http/", "com/android/volley/",
    "io/socket/", "org/java_websocket/",
};
constexpr const char* const kReflectionSeeds[] = {
    "java/lang/reflect/", "java/lang/invoke/", "sun/reflect/", "jdk/internal/reflect/",
    "kotlin/reflect/",
    "java/lang/Class#forName",
    "java/lang/Class#newInstance",
    "java/lang/Class#getConstructor",
    "java/lang/Class#getConstructors",
    "java/lang/Class#getDeclaredConstructor",
    "java/lang/Class#getDeclaredConstructors",
    "java/lang/Class#getMethod",
    "java/lang/Class#getMethods",
    "java/lang/Class#getDeclaredMethod",
    "java/lang/Class#getDeclaredMethods",
    "java/lang/Class#getField",
    "java/lang/Class#getFields",
    "java/lang/Class#getDeclaredField",
    "java/lang/Class#getDeclaredFields",
    "java/lang/Class#getClassLoader",
    "java/lang/Class#getResource",
    "java/lang/Class#getResourceAsStream",
    "java/lang/ClassLoader#loadClass",
};
constexpr const char* const kClassLoadingSeeds[] = {
    "java/lang/ClassLoader#loadClass",
    "java/lang/ClassLoader#defineClass",
    "java/lang/ClassLoader#forName",
    "java/lang/Class#forName",
    "java/net/URLClassLoader",
    "dalvik/system/DexClassLoader",
    "dalvik/system/PathClassLoader",
    "dalvik/system/InMemoryDexClassLoader",
    "dalvik/system/BaseDexClassLoader",
    "dalvik/system/DexFile",
};
constexpr const char* const kSerializationSeeds[] = {
    "java/io/Serializable",
    "java/io/Externalizable",
    "java/io/ObjectInputStream",
    "java/io/ObjectOutputStream",
    "java/io/ObjectStreamClass",
    "android/os/Parcelable",
    "android/os/Parcel",
    "org/json/",
    "com/google/gson/",
    "com/fasterxml/jackson/",
    "com/alibaba/fastjson/",
    "kotlinx/serialization/",
};
constexpr const char* const kCryptoSeeds[] = {
    "javax/crypto/", "java/security/", "javax/security/",
    "sun/security/", "org/bouncycastle/", "android/security/",
};
constexpr const char* const kProcessExecSeeds[] = {
    "java/lang/Runtime#exec",
    "java/lang/ProcessBuilder",
    "java/lang/Process",
};
constexpr const char* const kJniSeeds[] = {
    "java/lang/System#load",
    "java/lang/System#loadLibrary",
    "java/lang/Runtime#load",
    "java/lang/Runtime#loadLibrary",
};
constexpr const char* const kWebViewSeeds[] = {
    "android/webkit/",
    "androidx/webkit/",
};

/// @brief 一个主题的种子表。
struct TopicSeeds
{
    const char* const* seeds = nullptr;
    ca::usize          count = 0;

    template <ca::usize N>
    constexpr TopicSeeds(const char* const (&list)[N]) : seeds(list), count(N)
    {
    }
    constexpr TopicSeeds() = default;
};

constexpr TopicSeeds topicSeedsOf(DbRelevanceTopic topic)
{
    switch (topic) {
    case DbRelevanceTopic::Network: return TopicSeeds(kNetworkSeeds);
    case DbRelevanceTopic::Reflection: return TopicSeeds(kReflectionSeeds);
    case DbRelevanceTopic::ClassLoading: return TopicSeeds(kClassLoadingSeeds);
    case DbRelevanceTopic::Serialization: return TopicSeeds(kSerializationSeeds);
    case DbRelevanceTopic::Crypto: return TopicSeeds(kCryptoSeeds);
    case DbRelevanceTopic::ProcessExec: return TopicSeeds(kProcessExecSeeds);
    case DbRelevanceTopic::Jni: return TopicSeeds(kJniSeeds);
    case DbRelevanceTopic::WebView: return TopicSeeds(kWebViewSeeds);
    }
    return TopicSeeds();
}

// -- 种子 --------------------------------------------------------------------

/// @brief 一条已解析的种子。
struct Seed
{
    enum class Kind
    {
        ExactClass,
        PackagePrefix,
        Member,
    };

    Kind        kind = Kind::ExactClass;
    std::string className;  ///< 精确类名 / 包前缀（含结尾 `/`）/ 成员所属类
    std::string upperBound; ///< 仅 PackagePrefix：包前缀的开区间上界
    std::string memberName; ///< 仅 Member
};

/// @brief 解析一条种子；写法非法 → `Invalid`。
ca::Result<Seed, AnalysisDbError> parseSeed(const ca::str::Utf8StringRef& seed)
{
    if (seed.is_empty()) {
        return ca::Err(
            makeError(AnalysisDbErrorKind::Invalid, "relevance seed must not be empty"));
    }
    const std::string_view text(seed);

    const auto hash = text.find('#');
    if (hash != std::string_view::npos) {
        const auto owner  = text.substr(0, hash);
        const auto member = text.substr(hash + 1);
        if (owner.empty() || endsWith(owner, "/") || member.empty() ||
            member.find('#') != std::string_view::npos ||
            member.find('\0') != std::string_view::npos) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "member seed must be written as 'Class#member': " +
                                         std::string(text)));
        }
        if (auto result = validateInternalName(ca::str::Utf8StringRef::from_string_view(owner),
                                               "seed owner");
            result.is_err()) {
            return errorOf(std::move(result));
        }
        Seed parsed;
        parsed.kind       = Seed::Kind::Member;
        parsed.className  = std::string(owner);
        parsed.memberName = std::string(member);
        return ca::Ok(std::move(parsed));
    }

    if (endsWith(text, "/")) {
        const auto prefix = text.substr(0, text.size() - 1);
        if (prefix.empty() || hasNonInternalChar(prefix)) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "package prefix seed must be a slash-separated package "
                                     "name: " +
                                         std::string(text)));
        }
        // 开区间上界 = 前缀去掉 `/` 后末字节加一：`/` 的下一个字节是 `0`，两者
        // 之间没有任何字符，`[prefix, upper)` 恰好是带该前缀的全体名字。
        std::string upper(prefix.substr(0, prefix.size() - 1));
        upper.push_back(static_cast<char>(static_cast<unsigned char>(prefix.back()) + 1));
        Seed parsed;
        parsed.kind       = Seed::Kind::PackagePrefix;
        parsed.className  = std::string(text);
        parsed.upperBound = std::move(upper);
        return ca::Ok(std::move(parsed));
    }

    if (auto result = validateInternalName(seed, "seed class name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    Seed parsed;
    parsed.kind      = Seed::Kind::ExactClass;
    parsed.className = std::string(text);
    return ca::Ok(std::move(parsed));
}

/// @brief 查询的已解析形态。
struct RelevancePlan
{
    std::vector<Seed>      seeds;
    std::set<std::string>  exactClasses; ///< 精确类种子
    std::vector<ca::usize> prefixSeeds;  ///< 包前缀种子在 `seeds` 里的下标
    std::vector<ca::i64>   refKinds;     ///< 关系开关折算成的 `refs.ref_kind`
    std::string            scope;        ///< 候选包前缀；空 = 全库

    bool hasClassSeeds() const
    {
        return !exactClasses.empty() || !prefixSeeds.empty();
    }

    /// @brief @p name 自身是否落在某个类种子的命中范围内。
    bool isSeedClass(std::string_view name) const
    {
        if (exactClasses.count(std::string(name)) != 0) return true;
        for (const ca::usize index : prefixSeeds) {
            const Seed& prefix = seeds[index];
            if (name >= std::string_view(prefix.className) &&
                name < std::string_view(prefix.upperBound)) {
                return true;
            }
        }
        return false;
    }

    bool inScope(std::string_view name) const
    {
        return scope.empty() || startsWith(name, scope);
    }
};

/// @brief 解析 + 校验查询；种子表空或四类关系全关也是 `Invalid`。
ca::Result<RelevancePlan, AnalysisDbError> makePlan(const DbRelevanceQuery& query)
{
    if (query.seeds.empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "relevance query needs at least one seed"));
    }
    if (!query.inherit && !query.call && !query.field && !query.type) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "relevance query needs at least one relation"));
    }

    RelevancePlan plan;
    if (query.type) plan.refKinds.push_back(kRefKindType);
    if (query.field) plan.refKinds.push_back(kRefKindField);
    if (query.call) plan.refKinds.push_back(kRefKindMethod);

    plan.seeds.reserve(query.seeds.size());
    for (const auto& seed : query.seeds) {
        auto parsed = parseSeed(seed.ref());
        if (parsed.is_err()) return errorOf(std::move(parsed));
        Seed resolved = std::move(parsed).unwrap();
        if (resolved.kind == Seed::Kind::ExactClass) {
            plan.exactClasses.insert(resolved.className);
        }
        else if (resolved.kind == Seed::Kind::PackagePrefix) {
            plan.prefixSeeds.push_back(plan.seeds.size());
        }
        plan.seeds.push_back(std::move(resolved));
    }

    if (!query.packagePrefix.is_empty()) {
        const std::string_view prefix = bytes(query.packagePrefix);
        if (prefix.size() < 2 || !endsWith(prefix, "/") ||
            hasNonInternalChar(prefix.substr(0, prefix.size() - 1))) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "package prefix must be a slash-separated package name "
                                     "ending with '/': " +
                                         std::string(prefix)));
        }
        plan.scope.assign(prefix);
    }
    return ca::Ok(std::move(plan));
}

// -- 类图（继承关系用）--------------------------------------------------------

/// @brief 已登记类的继承图；父类与接口按名字保存（可能未登记）。
struct ClassNode
{
    std::string              name;
    std::vector<std::string> parents; ///< super 在前，接口按声明顺序在后
};

struct ClassGraph
{
    std::vector<ClassNode>                   nodes;
    std::unordered_map<std::string, ca::u32> indexByName;
};

ca::Result<ClassGraph, AnalysisDbError> loadClassGraph(sqlite3* db)
{
    ClassGraph graph;
    std::unordered_map<ca::i64, ca::u32> indexById;
    {
        auto prepared = prepare(
            db, "SELECT class_id, internal_name, super_name FROM classes ORDER BY class_id");
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (;;) {
            auto hasRow = step(db, statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;

            ClassNode node;
            node.name = textColumn(statement.raw, 1);
            const auto super = textColumn(statement.raw, 2);
            if (!super.empty()) node.parents.push_back(super);
            const auto index = static_cast<ca::u32>(graph.nodes.size());
            indexById.emplace(sqlite3_column_int64(statement.raw, 0), index);
            graph.indexByName.emplace(node.name, index);
            graph.nodes.push_back(std::move(node));
        }
    }
    {
        auto prepared =
            prepare(db, "SELECT class_id, interface_name FROM interfaces i "
                        "ORDER BY class_id, position");
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (;;) {
            auto hasRow = step(db, statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;

            const auto found = indexById.find(sqlite3_column_int64(statement.raw, 0));
            if (found != indexById.end()) {
                graph.nodes[found->second].parents.push_back(textColumn(statement.raw, 1));
            }
        }
    }
    return ca::Ok(std::move(graph));
}

/// @brief @p start 的祖先里命中类种子的名字，广度优先（近 → 远）；成环时在
///        首次重复处截断。
std::vector<std::string> matchedAncestors(const ClassGraph& graph, ca::u32 start,
                                          const RelevancePlan& plan)
{
    std::vector<std::string>       matched;
    std::unordered_set<std::string> visited;
    std::vector<ca::u32>           queue{start};
    visited.insert(graph.nodes[start].name);
    for (ca::usize head = 0; head < queue.size(); ++head) {
        for (const std::string& parent : graph.nodes[queue[head]].parents) {
            if (!visited.insert(parent).second) continue;
            if (plan.isSeedClass(parent)) matched.push_back(parent);
            const auto found = graph.indexByName.find(parent);
            if (found != graph.indexByName.end()) queue.push_back(found->second);
        }
    }
    return matched;
}

// -- 引用探针 ----------------------------------------------------------------

/// @brief 探针投影：一条引用行 + 重建后的源与目标文本（字节透传）。
struct ProbeRow
{
    ca::i64             refId = 0;
    ca::str::Utf8String sourceClass;
    ca::str::Utf8String sourceMember; ///< 空 = 类头
    ca::str::Utf8String sourceDescriptor;
    ca::i64             insnIndex = -1;
    ca::str::Utf8String targetClass;
    ca::str::Utf8String targetName;
    ca::str::Utf8String targetDescriptor;
};

/// @brief 探针的 select/join 形状：?1 = `refs.ref_kind`，WHERE 片段接在其后。
///
/// 目标文本经 JOIN 从身份层重建，COALESCE 回退到 refs 内联文本列（id 行的
/// 文本列已清空）。
constexpr const char* kProbeSelectSql =
    "SELECT r.ref_id, sc.internal_name, COALESCE(sm.name, ''), COALESCE(sm.descriptor, ''), "
    "       r.insn_index, COALESCE(tc.internal_name, r.target_class), "
    "       COALESCE(tm.name, r.target_name), COALESCE(tm.descriptor, r.target_desc) "
    "FROM refs r "
    "JOIN classes sc ON sc.class_id=r.source_class_id "
    "LEFT JOIN members sm ON sm.member_id=r.source_member_id "
    "LEFT JOIN classes tc ON tc.class_id=r.target_class_id "
    "LEFT JOIN members tm ON tm.member_id=r.target_member_id "
    "WHERE r.ref_kind=?1 AND ";

// 六种探针的 WHERE 片段（?2 / ?3 是种子值）。文本分支（目标未登记）走
// refs_target_text 部分索引，id 分支（目标已登记）走 refs_target_id——两分支
// 按 target_class_id 是否 NULL 互斥，合起来不重不漏。
constexpr const char* kTextExactSql = "r.target_class_id IS NULL AND r.target_class=?2";
constexpr const char* kTextPrefixSql =
    "r.target_class_id IS NULL AND r.target_class>=?2 AND r.target_class<?3";
constexpr const char* kTextMemberSql =
    "r.target_class_id IS NULL AND r.target_class=?2 AND r.target_name=?3";
constexpr const char* kIdExactSql =
    "r.target_class_id IS NOT NULL AND r.target_class_id IN "
    "(SELECT class_id FROM classes WHERE internal_name=?2)";
constexpr const char* kIdPrefixSql =
    "r.target_class_id IS NOT NULL AND r.target_class_id IN "
    "(SELECT class_id FROM classes WHERE internal_name>=?2 AND internal_name<?3)";
constexpr const char* kIdMemberSql =
    "r.target_class_id IS NOT NULL AND "
    "r.target_class_id IN (SELECT class_id FROM classes WHERE internal_name=?2) AND "
    "r.target_member_id IN (SELECT m.member_id FROM members m JOIN classes c "
    "ON c.class_id=m.class_id WHERE c.internal_name=?2 AND m.name=?3)";
constexpr const char* kSourceFilterSql = " AND sc.internal_name=?4";

/// @brief 跑一个探针。@p text2 / @p sourceClass 为空指针表示该探针没有对应
///        占位；参数位只绑 SQL 里实际存在的号。
ca::Result<std::vector<ProbeRow>, AnalysisDbError> runProbe(sqlite3*          db,
                                                           const char*        where,
                                                           ca::i64            refKind,
                                                           const std::string& text1,
                                                           const std::string* text2,
                                                           const std::string* sourceClass)
{
    std::string sql = std::string(kProbeSelectSql) + where;
    if (sourceClass != nullptr) sql += kSourceFilterSql;

    auto prepared = prepare(db, sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    static const std::string kUnused;
    const int parameters = sqlite3_bind_parameter_count(statement.raw);
    if (auto result = bindInt(db, statement.raw, 1, refKind); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, statement.raw, 2,
                               ca::str::Utf8StringRef::from_string_view(text1));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (parameters >= 3) {
        if (auto result =
                bindText(db, statement.raw, 3,
                         ca::str::Utf8StringRef::from_string_view(text2 ? *text2 : kUnused));
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }
    if (parameters >= 4) {
        if (auto result =
                bindText(db, statement.raw, 4,
                         ca::str::Utf8StringRef::from_string_view(sourceClass ? *sourceClass
                                                                             : kUnused));
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    std::vector<ProbeRow> rows;
    for (;;) {
        auto hasRow = step(db, statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;

        ProbeRow row;
        row.refId            = sqlite3_column_int64(statement.raw, 0);
        row.sourceClass      = utf8Column(statement.raw, 1);
        row.sourceMember     = utf8Column(statement.raw, 2);
        row.sourceDescriptor = utf8Column(statement.raw, 3);
        row.insnIndex        = sqlite3_column_int64(statement.raw, 4);
        row.targetClass      = utf8Column(statement.raw, 5);
        row.targetName       = utf8Column(statement.raw, 6);
        row.targetDescriptor = utf8Column(statement.raw, 7);
        rows.push_back(std::move(row));
    }
    return ca::Ok(std::move(rows));
}

/// @brief 对全部种子 × 全部引用类别跑探针（文本分支 + id 分支），每命中一行
///        调一次 @p handle(refKind, row)。同一条引用可能被多个种子命中，
///        去重由调用方按 `refId` 处理。
template <typename Handle>
ca::Result<void, AnalysisDbError> runSeedProbes(sqlite3*          db,
                                                const RelevancePlan& plan,
                                                const std::string* sourceClass, Handle&& handle)
{
    for (const Seed& seed : plan.seeds) {
        const bool member = seed.kind == Seed::Kind::Member;
        const bool prefix = seed.kind == Seed::Kind::PackagePrefix;
        const std::string* text2 =
            member ? &seed.memberName : (prefix ? &seed.upperBound : nullptr);
        const char* textWhere =
            member ? kTextMemberSql : (prefix ? kTextPrefixSql : kTextExactSql);
        const char* idWhere = member ? kIdMemberSql : (prefix ? kIdPrefixSql : kIdExactSql);

        for (const ca::i64 kind : plan.refKinds) {
            // 成员种子没有「类型」关系。
            if (member && kind == kRefKindType) continue;
            for (const char* where : {textWhere, idWhere}) {
                auto rows = runProbe(db, where, kind, seed.className, text2, sourceClass);
                if (rows.is_err()) return errorOf(std::move(rows));
                for (auto& row : std::move(rows).unwrap()) handle(kind, std::move(row));
            }
        }
    }
    return ca::Ok();
}

DbReferenceRecord toRecord(ca::i64 kind, const ProbeRow& row)
{
    DbReferenceRecord record;
    record.kind             = static_cast<DbReferenceKind>(kind);
    record.sourceClass      = row.sourceClass.clone();
    record.sourceMethod     = row.sourceMember.clone();
    record.sourceDescriptor = row.sourceDescriptor.clone();
    record.insnIndex        = row.insnIndex;
    record.targetClass      = row.targetClass.clone();
    record.targetName       = row.targetName.clone();
    record.targetDescriptor = row.targetDescriptor.clone();
    return record;
}

// -- 聚合 --------------------------------------------------------------------

/// @brief 一个候选类的累计命中。
struct ClassAccum
{
    ca::str::Utf8String  internalName;
    std::set<std::string> targets; ///< `C:<类>` / `M:<类>.<名>.<描述符>`
    std::set<std::string> members; ///< 发出命中引用的成员（类头记 `<header>`）
    ca::u32 methodRefs = 0;
    ca::u32 fieldRefs  = 0;
    ca::u32 typeRefs   = 0;
    ca::u32 inherits   = 0;
};

}   // namespace

DbRelevanceQuery relevanceQueryForTopic(DbRelevanceTopic topic)
{
    DbRelevanceQuery query;
    const TopicSeeds seeds = topicSeedsOf(topic);
    query.seeds.reserve(seeds.count);
    for (ca::usize i = 0; i < seeds.count; ++i) {
        query.seeds.push_back(ca::str::Utf8String::from_cstr(seeds.seeds[i]));
    }
    return query;
}

ca::Result<std::vector<DbRelevanceRow>, AnalysisDbError> ClassRelevance::findRelatedClasses(
    const DbRelevanceQuery& query) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    auto planned = makePlan(query);
    if (planned.is_err()) return errorOf(std::move(planned));
    const RelevancePlan& plan = planned.unwrap();

    std::unordered_map<std::string, ClassAccum> bySource;
    if (!plan.refKinds.empty()) {
        std::unordered_set<ca::i64> seenRefs;
        auto probed = runSeedProbes(
            handle(), plan, nullptr, [&](ca::i64 kind, ProbeRow&& row) {
                // 一条引用被多个种子命中只计一次。
                if (!seenRefs.insert(row.refId).second) return;
                const std::string_view source = bytes(row.sourceClass);
                if (!plan.inScope(source) || plan.isSeedClass(source)) return;

                ClassAccum& acc = bySource[std::string(source)];
                if (acc.internalName.is_empty()) acc.internalName = row.sourceClass.clone();
                if (kind == kRefKindType) {
                    ++acc.typeRefs;
                    acc.targets.insert("C:" + std::string(bytes(row.targetClass)));
                }
                else {
                    if (kind == kRefKindMethod) {
                        ++acc.methodRefs;
                    }
                    else {
                        ++acc.fieldRefs;
                    }
                    acc.targets.insert("M:" + std::string(bytes(row.targetClass)) + "." +
                                       std::string(bytes(row.targetName)) + "." +
                                       std::string(bytes(row.targetDescriptor)));
                }
                if (row.sourceMember.is_empty()) {
                    acc.members.insert("<header>");
                }
                else {
                    acc.members.insert(std::string(bytes(row.sourceMember)) + "." +
                                       std::string(bytes(row.sourceDescriptor)));
                }
            });
        if (probed.is_err()) return errorOf(std::move(probed));
    }

    if (query.inherit && plan.hasClassSeeds()) {
        auto loaded = loadClassGraph(handle());
        if (loaded.is_err()) return errorOf(std::move(loaded));
        const ClassGraph& graph = loaded.unwrap();
        for (ca::u32 index = 0; index < graph.nodes.size(); ++index) {
            const std::string_view name = graph.nodes[index].name;
            if (!plan.inScope(name) || plan.isSeedClass(name)) continue;

            const auto matched = matchedAncestors(graph, index, plan);
            if (matched.empty()) continue;

            ClassAccum& acc = bySource[graph.nodes[index].name];
            if (acc.internalName.is_empty()) acc.internalName = owned(name);
            acc.inherits = static_cast<ca::u32>(matched.size());
            for (const std::string& ancestor : matched) {
                acc.targets.insert("C:" + ancestor);
            }
        }
    }

    std::vector<DbRelevanceRow> rows;
    rows.reserve(bySource.size());
    for (auto& entry : bySource) {
        const ClassAccum& acc = entry.second;
        DbRelevanceRow    row;
        row.internalName    = acc.internalName.clone();
        row.inherits        = acc.inherits;
        row.methodRefs      = acc.methodRefs;
        row.fieldRefs       = acc.fieldRefs;
        row.typeRefs        = acc.typeRefs;
        row.distinctTargets = static_cast<ca::u32>(acc.targets.size());
        row.memberCount     = static_cast<ca::u32>(acc.members.size());
        rows.push_back(std::move(row));
    }

    {
        auto prepared = prepare(
            handle(),
            "SELECT COALESCE(e.path, '') FROM classes c "
            "LEFT JOIN entries e ON e.entry_id=c.entry_id "
            "WHERE c.internal_name=?1");
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (auto& row : rows) {
            if (auto result = bindText(handle(), statement.raw, 1, row.internalName.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto hasRow = step(handle(), statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (hasRow.unwrap()) row.entryPath = utf8Column(statement.raw, 0);
            resetStatement(statement);
        }
    }

    std::sort(rows.begin(), rows.end(), [](const DbRelevanceRow& a, const DbRelevanceRow& b) {
        if (a.total() != b.total()) return a.total() > b.total();
        return bytes(a.internalName) < bytes(b.internalName);
    });
    return ca::Ok(std::move(rows));
}

ca::Result<std::vector<DbRelevanceRow>, AnalysisDbError> ClassRelevance::findTopicClasses(
    DbRelevanceTopic topic, const ca::str::Utf8StringRef& packagePrefix) const
{
    DbRelevanceQuery query = relevanceQueryForTopic(topic);
    if (query.seeds.empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "relevance topic is invalid"));
    }
    if (!packagePrefix.is_empty()) {
        query.packagePrefix =
            ca::str::Utf8String::from_data_unchecked(packagePrefix.data(), packagePrefix.byte_length());
    }
    return findRelatedClasses(query);
}

ca::Result<DbRelevanceEvidence, AnalysisDbError> ClassRelevance::relevanceEvidence(
    const DbRelevanceQuery& query, const ca::str::Utf8StringRef& className) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateInternalName(className, "class name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto planned = makePlan(query);
    if (planned.is_err()) return errorOf(std::move(planned));
    const RelevancePlan& plan = planned.unwrap();

    auto classId = classIdByName(handle(), className);
    if (classId.is_err()) return errorOf(std::move(classId));
    if (classId.unwrap() == 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "class is not registered: " + className.to_std_string()));
    }

    DbRelevanceEvidence evidence;
    if (query.inherit && plan.hasClassSeeds()) {
        auto loaded = loadClassGraph(handle());
        if (loaded.is_err()) return errorOf(std::move(loaded));
        const ClassGraph& graph = loaded.unwrap();
        const auto        found = graph.indexByName.find(std::string(className));
        if (found != graph.indexByName.end()) {
            for (const auto& ancestor : matchedAncestors(graph, found->second, plan)) {
                evidence.ancestors.push_back(owned(ancestor));
            }
        }
    }

    std::vector<std::pair<ca::i64, DbReferenceRecord>> hits;
    std::unordered_set<ca::i64>                         seenRefs;
    const std::string                                   source(className);
    if (!plan.refKinds.empty()) {
        auto probed = runSeedProbes(handle(), plan, &source, [&](ca::i64 kind, ProbeRow&& row) {
            if (!seenRefs.insert(row.refId).second) return;
            hits.emplace_back(row.refId, toRecord(kind, row));
        });
        if (probed.is_err()) return errorOf(std::move(probed));
    }
    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) {
        const auto& left  = a.second;
        const auto& right = b.second;
        if (bytes(left.sourceMethod) != bytes(right.sourceMethod)) {
            return bytes(left.sourceMethod) < bytes(right.sourceMethod);
        }
        if (bytes(left.sourceDescriptor) != bytes(right.sourceDescriptor)) {
            return bytes(left.sourceDescriptor) < bytes(right.sourceDescriptor);
        }
        if (left.insnIndex != right.insnIndex) return left.insnIndex < right.insnIndex;
        return a.first < b.first;
    });
    evidence.references.reserve(hits.size());
    for (auto& hit : hits) {
        evidence.references.push_back(std::move(hit.second));
    }
    return ca::Ok(std::move(evidence));
}

}   // namespace mjbase::project

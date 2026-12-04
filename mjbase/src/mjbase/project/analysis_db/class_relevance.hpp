#pragma once

#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"
#include "mjbase/project/analysis_db/references.hpp"

namespace mjbase::project {

/// @brief 内置相关性主题：一组现成种子，按用途快速定位一类代码。
enum class DbRelevanceTopic : ca::u8
{
    Network,       ///< 网络：JDK 网络包与常见网络库
    Reflection,    ///< 反射：reflect / invoke 家族与 Class、ClassLoader 的反射入口成员
    ClassLoading,  ///< 动态类加载：ClassLoader 的加载/定义、URLClassLoader、Dalvik Dex 加载器
    Serialization, ///< 序列化：Java / Android 序列化接口、Object 流与常见 JSON 库
    Crypto,        ///< 加密与安全：security / crypto 包与 BouncyCastle
    ProcessExec,   ///< 进程执行：Runtime.exec 与 ProcessBuilder
    Jni,           ///< JNI：System / Runtime 的本地库加载入口
    WebView,       ///< WebView 与 JS 桥
};

/// @brief 相关性查询：种子集合 × 关系种类 × 候选范围。
struct DbRelevanceQuery
{
    /// @brief 种子，三种写法（类名一律 `/` 内部名）：
    ///
    /// - `java/net/`：以 `/` 结尾 = 包前缀，命中该包及全部子包下的类；
    /// - `java/net/URL`：精确类；
    /// - `java/lang/Class#forName`：精确成员，命中该类全部同名重载。
    ///
    /// 类种子在「调用 / 字段」关系下含该类的全部成员；成员种子只参与
    /// 「调用 / 字段」关系。
    std::vector<ca::str::Utf8String> seeds;

    bool inherit = true; ///< 继承：祖先（extends / implements，传递）里有类种子
    bool call    = true; ///< 调用：方法体 invoke 了成员种子
    bool field   = true; ///< 字段：方法体读写了成员种子
    bool type    = true; ///< 类型：类头或方法体把类种子用作类型

    /// @brief 候选范围：非空 = 只看该包前缀下的类（以 `/` 结尾）；空 = 全库。
    ca::str::Utf8String packagePrefix;
};

/// @brief 一个相关类及其命中计数。
///
/// 自身就是类种子的类不出现在结果里（它们是相关性的另一端，不是被定位的
/// 对象）。结果按命中总数降序、同数按类名升序。
struct DbRelevanceRow
{
    ca::str::Utf8String internalName;
    ca::str::Utf8String entryPath; ///< 类字节所属条目；未关联为空
    ca::u32 inherits        = 0; ///< 命中类种子的祖先数
    ca::u32 methodRefs      = 0; ///< 调用种子方法的引用数
    ca::u32 fieldRefs       = 0; ///< 读写种子字段的引用数
    ca::u32 typeRefs        = 0; ///< 把种子类用作类型的引用数（含类头）
    ca::u32 distinctTargets = 0; ///< 命中的不同种子目标数
    ca::u32 memberCount     = 0; ///< 发出命中引用的成员数（类头计一个）

    /// @brief 命中总数（结果排序键）。
    ca::u32 total() const noexcept
    {
        return inherits + methodRefs + fieldRefs + typeRefs;
    }
};

/// @brief 一个类的相关性证据：回答「它为什么相关」。
struct DbRelevanceEvidence
{
    std::vector<ca::str::Utf8String> ancestors;  ///< 命中类种子的祖先，近 → 远
    std::vector<DbReferenceRecord>   references; ///< 命中种子的引用，按 (方法, 指令序号) 排序
};

/// @brief 内置主题对应的查询（四类关系全开，范围全库）；主题值非法返回空种子表。
DbRelevanceQuery relevanceQueryForTopic(DbRelevanceTopic topic);

/// @brief 类相关性分析：从一组种子出发，按继承 / 调用 / 字段 / 类型关系找出
///        与之相关的类，用于在一个大库里快速定位某一类代码。
///
/// 只读分面，复用类事实与引用事实的表和索引，不新增表。查询的候选类是
/// 已登记的类；目标是否登记不影响命中（引用目标的 id 分支与文本分支都探）。
class ClassRelevance : public virtual db_detail::Facet
{
public:
    /// @brief 找出与 @p query 的种子相关的类，按命中总数降序。
    ///
    /// 种子表为空、四类关系全关、种子写法或 `packagePrefix` 非法 → `Invalid`。
    ca::Result<std::vector<DbRelevanceRow>, AnalysisDbError> findRelatedClasses(
        const DbRelevanceQuery& query) const;

    /// @brief `findRelatedClasses` 的主题捷径：用内置主题的种子，候选限定在
    ///        @p packagePrefix 下（空 = 全库）。
    ca::Result<std::vector<DbRelevanceRow>, AnalysisDbError> findTopicClasses(
        DbRelevanceTopic topic, const ca::str::Utf8StringRef& packagePrefix = {}) const;

    /// @brief 取 @p className 对 @p query 的相关性证据。
    ///
    /// 类未登记 → `Invalid`；与种子无关的类返回两条空表（不是错误）。
    ca::Result<DbRelevanceEvidence, AnalysisDbError> relevanceEvidence(
        const DbRelevanceQuery& query, const ca::str::Utf8StringRef& className) const;

protected:
    ClassRelevance() = default;
};

}   // namespace mjbase::project

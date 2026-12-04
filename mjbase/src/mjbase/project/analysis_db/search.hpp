#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"

namespace mjbase::project {

/// @brief 类与成员的文本搜索（分页）：可见域 = 关联活跃条目的类。

/// @brief 类搜索查询（`searchClassesPaged` 入参）。
struct DbClassSearchQuery
{
    ca::str::Utf8String needle;    ///< 匹配串；空 = 不做文本过滤（全量）
    DbTextMatchKind     match = DbTextMatchKind::Contains;
    bool                caseSensitive = false; ///< true = 字节敏感（GLOB/= 路径）
    ca::str::Utf8String owner;    ///< 非空 = internal_name 字节精确等值作用域
    ca::str::Utf8String packagePrefix; ///< 非空 = internal_name 字节前缀作用域
};

/// @brief 类搜索行（查询输出）。
struct DbClassSearchRow
{
    ca::str::Utf8String internalName;
    ca::str::Utf8String entryPath; ///< 关联活跃条目 path（可见域保证有锚，恒非空）
};

/// @brief 类搜索页（查询输出）：窗口行 + 全量命中数。
struct DbClassSearchPage
{
    std::vector<DbClassSearchRow> rows;
    ca::u64                       total = 0; ///< 全量命中数（窗口外行不计入 rows）
};

/// @brief 成员搜索查询（`searchMembersPaged` 入参）。
///
/// 文本面与消费方工作副本扫描面逐字节对齐：owner（类内部名）、成员 name、
/// descriptor、signature 四面 + 空接复合串（四面按单空格拼接）各自独立
/// 参与匹配（同一匹配档下任一面命中即命中；复合串承接跨面 contains 查询）。
struct DbMemberSearchQuery
{
    ca::str::Utf8String needle;    ///< 匹配串；空 = 不做文本过滤（全量）
    DbTextMatchKind     match = DbTextMatchKind::Contains;
    bool                caseSensitive = false; ///< true = 字节敏感（GLOB/= 路径）
    ca::str::Utf8String owner;    ///< 非空 = 类 internal_name 字节精确等值作用域
    ca::str::Utf8String packagePrefix; ///< 非空 = 类 internal_name 字节前缀作用域
    std::optional<DbMemberKind> memberKind; ///< 非空 = 只取该成员种类
};

/// @brief 成员搜索行（查询输出）。
struct DbMemberSearchRow
{
    ca::str::Utf8String internalName;
    ca::str::Utf8String entryPath; ///< 关联活跃条目 path（可见域保证有锚，恒非空）
    DbMemberKind        kind = DbMemberKind::Method;
    ca::str::Utf8String name;
    ca::str::Utf8String descriptor;
    ca::str::Utf8String signature;
};

/// @brief 成员搜索页（查询输出）：窗口行 + 全量命中数。
struct DbMemberSearchPage
{
    std::vector<DbMemberSearchRow> rows;
    ca::u64                        total = 0; ///< 全量命中数（窗口外行不计入 rows）
};

class FactSearch : public virtual db_detail::Facet
{
public:
    /// @brief 类文本搜索（分页）：可见域 = 关联活跃条目的类（跨输入并集；
    ///        条目墓碑/无锚类不在面内），文本面 = internal_name 或条目 path
    ///        双面命中，作用域 `owner`（字节精确）/`packagePrefix`（字节
    ///        前缀）与文本面 AND。
    ///
    /// 行序 (entry path, internal_name) BINARY 升序（确定序）。窗口参数
    /// 约束与 `allSubclassesPaged` 分页契约相同（limit=0 空页、负值
    /// `Invalid`、窗口在全量匹配+排序后截取）；另附全量命中数 `total`
    /// （COUNT 与窗口 SELECT 两条语句，跨页一致以同一事实状态为前提）。
    ca::Result<DbClassSearchPage, AnalysisDbError> searchClassesPaged(
        const DbClassSearchQuery& query, ca::i64 limit, ca::i64 offset) const;

    /// @brief 成员文本搜索（分页）：可见域 = 关联活跃条目的类之成员（与
    ///        `searchClassesPaged` 同口径），文本面 = 类内部名 / 成员 name /
    ///        descriptor / signature 四面 + 空接复合串（见
    ///        `DbMemberSearchQuery`），作用域 `owner`（字节精确）/
    ///        `packagePrefix`（字节前缀）作用于类内部名、`memberKind` 过滤
    ///        成员种类，均与文本面 AND。
    ///
    /// 行序 (entry path, internal_name, name, descriptor, kind) BINARY 升序
    /// （确定序，与消费方命中行全序一致；同键成员行按 kind 收尾——field
    /// 字典序先于 method，即 kind 数值序）。窗口参数约束与
    /// `searchClassesPaged` 分页契约相同；另附全量命中数 `total`（COUNT 与
    /// 窗口 SELECT 两条语句）。
    ca::Result<DbMemberSearchPage, AnalysisDbError> searchMembersPaged(
        const DbMemberSearchQuery& query, ca::i64 limit, ca::i64 offset) const;

protected:
    FactSearch() = default;
};

}   // namespace mjbase::project

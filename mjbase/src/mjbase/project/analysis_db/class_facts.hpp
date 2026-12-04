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

/// @brief 类事实与层次：类/接口/成员登记、super 链与后代闭包、接口实现类。

/// @brief 入库的成员定义（`ingestClasses` 输入）。
struct DbMemberInput
{
    DbMemberKind        kind = DbMemberKind::Method;
    ca::str::Utf8String name;
    ca::str::Utf8String descriptor;
    ca::str::Utf8String signature; ///< 泛型签名原文（schema v11；无签名为空串）
    ca::i32             access = 0;
};

/// @brief 入库的类定义（`ingestClasses` 输入）。
///
/// 身份键是 `internalName`；`superName` 可为空（java/lang/Object 或缺失）。
/// `interfaces` 按 classfile 声明顺序保存；`members` 只做登记/更新，不删除
/// 库内已有成员（稳定身份只增不删）。`entryId` 指向条目身份层的
/// `entries.entry_id`（类字节所属 jar 条目）；0 表示未指定——已登记类保持
/// 既有链接不动，新登记类存 NULL。
struct DbClassInput
{
    ca::str::Utf8String              internalName;
    ca::str::Utf8String              superName;
    ca::i32                          access  = 0;
    ca::i32                          version = 0;
    ca::i64                          entryId = 0;
    std::vector<ca::str::Utf8String> interfaces;
    std::vector<DbMemberInput>       members;
};

/// @brief 类事实（查询输出）。
struct DbClassInfo
{
    ca::i64                          classId = 0;
    ca::str::Utf8String              internalName;
    ca::str::Utf8String              superName;
    ca::i32                          access  = 0;
    ca::i32                          version = 0;
    ca::i64                          entryId = 0; ///< 类字节所属条目；0 = 未关联
    std::vector<ca::str::Utf8String> interfaces;
};

/// @brief 成员事实（查询输出）。
struct DbMemberInfo
{
    ca::i64             memberId = 0;
    DbMemberKind        kind     = DbMemberKind::Method;
    ca::str::Utf8String name;
    ca::str::Utf8String descriptor;
    ca::i32             access = 0;
};

class ClassFacts : public virtual db_detail::Facet
{
public:
    /// @brief 批量登记或更新类、接口与成员（单事务，预编译语句复用）。
    ///
    /// - 身份键为 internal_name；已存在则更新 super/access/version，ID 不变。
    /// - interfaces 整表替换（删除该类的旧行后按声明顺序重插）。
    /// - 成员按 (kind, name, descriptor) upsert access；库内已有但本批未提及的
    ///   成员保留（身份只增不删）。
    /// - `batchId` 首参挂靠批次（#143 批 3）：0 = 无批写入（类事实归属悬空）；
    ///   非 0 必须是未收尾的已注册批次（否则 `Invalid`），命中后逐类落
    ///   (2, class_id) 作用域行——full_import 的逐类作用域行是 classOwnership
    ///   可答的必需项而非审计细节（PoC 263 行/次导入量级）。
    /// - 批内类名重复、接口重复、成员重复或字段非法 → `Invalid`，不写库。
    ///
    /// @return 处理的类数。
    ca::Result<ca::usize, AnalysisDbError> ingestClasses(
        ca::i64 batchId, std::vector<DbClassInput> classes);

    /// @brief 按内部名查类事实；未登记返回 `std::nullopt`。
    ca::Result<std::optional<DbClassInfo>, AnalysisDbError> findClass(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief 全部已登记类事实，按 internal_name 升序。
    ca::Result<std::vector<DbClassInfo>, AnalysisDbError> listClasses() const;

    /// @brief 类的全部成员，按 (kind, name, descriptor) 升序。
    ca::Result<std::vector<DbMemberInfo>, AnalysisDbError> listMembers(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief 精确成员查询；未登记返回 `std::nullopt`。
    ca::Result<std::optional<DbMemberInfo>, AnalysisDbError> findMember(
        DbMemberKind kind, const ca::str::Utf8StringRef& owner,
        const ca::str::Utf8StringRef& name, const ca::str::Utf8StringRef& desc) const;

    /// @brief super 链：含自身、最近在前，未登记的父类名计入链尾后停止。
    ///
    /// 未登记的起点返回空表；父类成环时在首次重复处截断。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> superChain(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief 直接子类（仅 extends 边），按 internal_name 升序。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> directSubclasses(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief 全部后代（不含自身），按 internal_name 升序。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> allSubclasses(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief `allSubclasses` 的分页变体：闭包按 internal_name 升序，只返回
    ///        第 @p offset 行起的 @p limit 行（SQLite OFFSET 行偏移分页）。
    ///
    /// 分页契约（层次闭包分页查询共用）：
    /// - 全量结果 = 各页按 offset 升序拼接，跨页不重不漏（闭包行键唯一、
    ///   排序确定）；
    /// - @p limit 为 0 返回空页，超出剩余行数只返回剩余行；负值 → `Invalid`；
    /// - @p offset 超过闭包大小返回空页；负值 → `Invalid`；
    /// - 窗口在递归 CTE 全量展开、排序之后截取：分页只省行对象构造与返回
    ///   内存，遍历与排序成本不随窗口缩小；游标分页不在本层预设。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> allSubclassesPaged(
        const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const;

    /// @brief 接口的实现类：接口自身闭包（含子接口）+ 实现者的全部后代。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> implementors(
        const ca::str::Utf8StringRef& interfaceName) const;

    /// @brief `implementors` 的分页变体：实现类按 internal_name 升序，分页
    ///        契约（窗口语义、参数约束、遍历成本不随窗口缩小）与
    ///        `allSubclassesPaged` 完全相同。
    ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> implementorsPaged(
        const ca::str::Utf8StringRef& interfaceName, ca::i64 limit, ca::i64 offset) const;

protected:
    ClassFacts() = default;
};

}   // namespace mjbase::project

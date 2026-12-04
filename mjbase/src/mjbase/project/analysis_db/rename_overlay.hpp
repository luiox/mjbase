#pragma once

#include <optional>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"

namespace mjbase::project {

/// @brief 一条重命名覆盖记录：把一个原始身份显示为另一个名字。
///
/// - class 记录：`target == Class`，`owner` = 类内部名，`name` / `desc` 为空，
///   `shadow` = 新类名。
/// - member 记录：`target == Member`，`owner` = 类内部名，`name` / `desc` 为
///   原始成员名与描述符，`memberKind` 区分字段与方法，`shadow` = 新成员名。
/// - `token` 为空表示未分配；非空时必须是 8 位小写 hex，且库内唯一。
/// - `updatedAt` 由数据库写入时生成（ISO-8601 UTC）；作为写入输入时忽略。
/// - `producerId` 是行级归属：查询输出为盖章结果（0 = 匿名写入或未归属）；
///   作为写入输入时忽略，归属由写入口的 `producerId` 参数统一盖章。
struct DbRenameRecord
{
    RenameTargetKind    target     = RenameTargetKind::Class;
    DbMemberKind        memberKind = DbMemberKind::Field; ///< 仅 target == Member 有效
    ca::str::Utf8String owner;
    ca::str::Utf8String name;
    ca::str::Utf8String desc;
    ca::str::Utf8String shadow;
    ca::str::Utf8String token;
    ca::str::Utf8String updatedAt;
    ca::i64             producerId = 0;
};

/// @brief 重命名覆盖层：给原始身份挂一个显示名。只写 `renames` 表，不改
///        身份、不触发分析。
///
/// 名字口径（本层入参与输出一致）：类名是 JVM 内部名，`/` 分段（如
/// `example/Main`），不带 `L...;` 外壳；类的新名同口径。点分写法是源码层的
/// 书写习惯，含 `.` `;` `[` 的类名一律 `Invalid` 拒绝——身份键就是内部名，
/// 别的写法登记不上任何真实身份。
///
/// 覆盖只回答「这个身份该显示成什么」。字节码层真改名落盘后的库同步走
/// `IdentityMigration::migrateIdentities`；覆盖行按稳定 id 键控，真改名后
/// 不需要跟着改。
///
/// 行级归属：`producerId` 给本批全部行盖章，0 = 匿名写入（`producer_id` 落
/// NULL），非 0 必须已注册，否则 `Invalid`。未提及的既有覆盖在 `renameClass`
/// / `renameMember` / `setRenames` 下保持不变，在 `replaceRenames` 下整表
/// 清空。类/成员身份未登记时先登记（先改名后导入是合法顺序）。
class RenameOverlay : public virtual db_detail::Facet
{
public:
    /// @brief 给类 @p className 挂显示名 @p newName（`setRenames` 的单条形式）。
    ///
    /// 已有覆盖则整体覆盖（last-write-wins）。@p token 为空或 8 位小写 hex；
    /// 与库内其它行的 token 相同 → `Invalid`，不写入。
    ca::Result<void, AnalysisDbError> renameClass(
        const ca::str::Utf8StringRef& className, const ca::str::Utf8StringRef& newName,
        const ca::str::Utf8StringRef& token = {}, ca::i64 producerId = 0);

    /// @brief 给成员（类 @p className 的 @p name / @p descriptor，种类 @p kind）
    ///        挂显示名 @p newName；口径同 `renameClass`。
    ca::Result<void, AnalysisDbError> renameMember(
        DbMemberKind kind, const ca::str::Utf8StringRef& className,
        const ca::str::Utf8StringRef& name, const ca::str::Utf8StringRef& descriptor,
        const ca::str::Utf8StringRef& newName, const ca::str::Utf8StringRef& token = {},
        ca::i64 producerId = 0);

    /// @brief 批量挂显示名：单事务、语句预编译复用，未提及的既有覆盖不变。
    ///
    /// 输入先整体校验（重复目标、重复非空 token、非法字段 → `Invalid`），
    /// 校验失败不写库；执行中任何一行失败（如 token 与库内既有行冲突）整批
    /// 回滚。批量重命名走这个入口，不要循环调单条接口。
    ca::Result<void, AnalysisDbError> setRenames(const std::vector<DbRenameRecord>& records,
                                                 ca::i64 producerId = 0);

    /// @brief 原子替换全部覆盖（单事务）：清空 `renames` 后写入 @p records。
    ///
    /// 校验口径同 `setRenames`，失败时既有数据不动。身份登记（classes /
    /// members）保留，id 不重排。
    ca::Result<void, AnalysisDbError> replaceRenames(const std::vector<DbRenameRecord>& records,
                                                     ca::i64 producerId = 0);

    /// @brief 撤销类 @p className 的显示名；返回是否确有该行。身份登记保留。
    ca::Result<bool, AnalysisDbError> clearClassRename(const ca::str::Utf8StringRef& className);

    /// @brief 撤销成员的显示名；返回是否确有该行。身份登记保留。
    ca::Result<bool, AnalysisDbError> clearMemberRename(
        DbMemberKind kind, const ca::str::Utf8StringRef& className,
        const ca::str::Utf8StringRef& name, const ca::str::Utf8StringRef& descriptor);

    /// @brief 查类 @p className 的覆盖；没有返回 `std::nullopt`。
    ca::Result<std::optional<DbRenameRecord>, AnalysisDbError> findClassRename(
        const ca::str::Utf8StringRef& className) const;

    /// @brief 查成员的覆盖；没有返回 `std::nullopt`。
    ca::Result<std::optional<DbRenameRecord>, AnalysisDbError> findMemberRename(
        DbMemberKind kind, const ca::str::Utf8StringRef& className,
        const ca::str::Utf8StringRef& name, const ca::str::Utf8StringRef& descriptor) const;

    /// @brief 全部覆盖，按 (target, owner, member kind, name, desc) 稳定排序。
    ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> listRenames() const;

    /// @brief 按显示名反查；class / member 都可能命中，同名可有多条（类显示名
    ///        不要求全局唯一，成员显示名只要求类内唯一）。排序同 `listRenames`。
    ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> findRenamesByShadow(
        const ca::str::Utf8StringRef& shadow) const;

    /// @brief 批量反查：按输入顺序逐项查询并拼接（同一显示名重复出现会重复
    ///        输出）。语句预编译复用，供一次性还原大量显示名。
    ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> findRenamesByShadows(
        const std::vector<ca::str::Utf8StringRef>& shadows) const;

protected:
    RenameOverlay() = default;
};

}   // namespace mjbase::project

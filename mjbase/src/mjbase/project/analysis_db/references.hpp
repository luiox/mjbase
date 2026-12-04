#pragma once

#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"

namespace mjbase::project {

/// @brief 一条直接引用事实（指令级或 class 头）。
///
/// 方法内引用：sourceMethod/sourceDescriptor 非空，insnIndex 为方法体内代码
/// 指令序号；class 级引用（super/interfaces）：sourceMethod 为空、insnIndex
/// 为 -1。Type 目标只填 targetClass；Field/Method 目标三个字段都填。
struct DbReferenceRecord
{
    ca::str::Utf8String sourceClass;
    ca::str::Utf8String sourceMethod;
    ca::str::Utf8String sourceDescriptor;
    ca::i64             insnIndex = -1;
    DbReferenceKind     kind      = DbReferenceKind::Type;
    ca::str::Utf8String targetClass;
    ca::str::Utf8String targetName;
    ca::str::Utf8String targetDescriptor;
};

/// @brief 直接引用事实：整库替换、按成员/按类头切片替换，以及按目标/按来源的
///        反查与分页。
///
/// 写入时目标整体二元化：owner 与成员都已登记则整目标落 id（文本列清空），
/// 任一未登记整体落文本；查询输出经 JOIN 重建文本，`DbReferenceRecord` 契约
/// 不变。`batchId` 挂靠纪律见 `db_detail` 的写入口说明：0 = 无批写入；非 0
/// 必须是未收尾的已注册批次（否则 `Invalid`），命中后落对应作用域行。
class ReferenceFacts : public virtual db_detail::Facet
{
public:
    /// @brief 原子替换全部直接引用事实（单事务：清空 refs 后批量插入）。
    ///
    /// 来源类/方法必须已在库中（先 `ingestClasses`），否则整批回滚并保留旧
    /// refs。适合整库重建；方法体局部变更后的增量替换由上层切片。挂靠后落
    /// (0, 0) refs_all 作用域行——该锚覆盖全部引用切片，此前一切成员级归属
    /// 被本批盖过。
    ///
    /// @return 写入的引用条数。
    ca::Result<ca::usize, AnalysisDbError> replaceReferences(
        ca::i64 batchId, std::vector<DbReferenceRecord> references);

    /// @brief 原子替换单个源成员的直接引用事实（单事务切片替换）。
    ///
    /// 删除 @p sourceMemberId 名下的全部引用行后按输入序插入 @p references；
    /// 其他成员与 class 头的引用逐行不动。成员身份由参数携带，行内 source
    /// 字段照常解析写入，且必须与 @p sourceMemberId 指向的成员一致（不一致
    /// → `Invalid`）。@p sourceMemberId 不存在或不是方法、记录形状非法 →
    /// `Invalid`，旧切片保持不动；空输入 = 清空该成员的引用切片。适合方法
    /// 体编辑后的增量替换；整库重建用 `replaceReferences`。挂靠后落
    /// (3, member_id) 作用域行（类事实未触碰，不落 class 作用域行）。
    ///
    /// @return 写入的引用条数。
    ca::Result<ca::usize, AnalysisDbError> replaceReferencesFromMember(
        ca::i64 batchId, ca::i64 sourceMemberId, std::vector<DbReferenceRecord> references);

    /// @brief 原子替换单个类的类头直接引用事实（单事务切片替换）。
    ///
    /// 删除 @p sourceClassId 名下全部类头引用行（source_member 为 NULL 的行，
    /// 即 super/interfaces 等 Type 引用）后按输入序插入 @p references；该类
    /// 各方法体的引用切片与其他类的行逐行不动。类身份由参数携带，行内
    /// source 字段照常解析写入，且必须与 @p sourceClassId 指向的类一致、
    /// source method 为空（带方法源的记录 → `Invalid`，方法体切片归
    /// `replaceReferencesFromMember` 管）。@p sourceClassId 不存在或记录
    /// 形状非法 → `Invalid`，旧切片保持不动；空输入 = 清空该类的类头切片。
    /// 适合类头编辑（改 super/接口表）后的增量替换；整库重建用
    /// `replaceReferences`。挂靠后落 (2, class_id) 作用域行——与
    /// `ingestClasses` 同锚，类事实归属解析两处合流。
    ///
    /// @return 写入的引用条数。
    ca::Result<ca::usize, AnalysisDbError> replaceReferencesFromClass(
        ca::i64 batchId, ca::i64 sourceClassId, std::vector<DbReferenceRecord> references);

    /// @brief 精确目标查询：编码目标为 owner/name/descriptor 的方法引用。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToMethod(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor) const;

    /// @brief 精确目标查询：编码目标为 owner/name/descriptor 的字段引用。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToField(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor) const;

    /// @brief 目标类查询：targetClass 为 owner 的全部引用（type/field/method）。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToClass(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief 来源成员查询：方法体发出的全部引用（owner+name+descriptor）。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesFromMember(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor) const;

    /// @brief 来源类查询：class 头与全部方法体发出的引用。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesFromClass(
        const ca::str::Utf8StringRef& owner) const;

    /// @brief `referencesToClass` 的分页变体：命中行按全量版同一行序，只返回
    ///        第 @p offset 行起的 @p limit 行（SQLite OFFSET 行偏移分页）。
    ///
    /// 引用分页契约（本组查询共用）：
    /// - 全量结果 = 各页按 offset 升序拼接，跨页不重不漏（行序键含 ref_id，
    ///   排序全量确定）；
    /// - @p limit 为 0 返回空页，超出剩余行数只返回剩余行；负值 → `Invalid`；
    /// - @p offset 超过命中行数返回空页；负值 → `Invalid`；
    /// - 窗口在排序后截取：匹配与排序每次查询仍全量执行，分页省的是行对象
    ///   构造与返回内存；游标分页不在本层预设；
    /// - 相邻两次分页查询之间 refs 被整体替换（如 `replaceReferences`）会使
    ///   行序重排，跨页窗口以「同一事实状态」为前提。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToClassPaged(
        const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const;

    /// @brief `referencesToMethod` 的分页变体：分页契约与
    ///        `referencesToClassPaged` 完全相同，命中目标为
    ///        owner/name/descriptor 的方法引用。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToMethodPaged(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const;

    /// @brief `referencesToField` 的分页变体：分页契约与
    ///        `referencesToClassPaged` 完全相同，命中目标为
    ///        owner/name/descriptor 的字段引用。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToFieldPaged(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const;

    /// @brief `referencesFromMember` 的分页变体：分页契约与
    ///        `referencesToClassPaged` 完全相同，命中来源为 owner/name/
    ///        descriptor 方法体的引用；成员未登记返回空页（非错误）。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesFromMemberPaged(
        const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
        const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const;

    /// @brief `referencesFromClass` 的分页变体：分页契约与
    ///        `referencesToClassPaged` 完全相同，命中来源为 owner 的
    ///        class 头与方法体引用；类未登记返回空页（非错误）。
    ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesFromClassPaged(
        const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const;

    /// @brief 库内直接引用总数。
    ca::Result<ca::usize, AnalysisDbError> referenceCount() const;

protected:
    ReferenceFacts() = default;
};

}   // namespace mjbase::project

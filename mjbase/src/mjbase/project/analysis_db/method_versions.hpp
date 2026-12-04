#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"
#include "mjbase/analysis/semantic_fp.hpp"

namespace mjbase::project {

/// @brief 方法版本指纹层：方法语义指纹的版本历史与当前指针。指纹引擎在 analysis 层。

/// @brief 待落库的方法版本指纹（`recordMethodVersions` 输入；schema v8，#132）。
struct DbMethodVersionInput
{
    ca::i64              classId = 0;  ///< 方法宿主类（须与成员登记归属一致）
    ca::i64              memberId = 0; ///< 已登记方法身份（字段无指纹）
    analysis::SemanticFp fingerprint;  ///< 方法语义指纹（semanticFp 引擎输出）
};

/// @brief 一条方法版本事实（`listMethodVersions` 输出，method_version_id
///        升序 = 记录序）。
///
/// fingerprint 的字节与 hex 都由库内 BLOB 重建（hex 是字节的小写文本派生
/// 形态，不单独存储）；`isCurrent` 为 true 的行是当前版本，退位行是审计面。
struct DbMethodVersionInfo
{
    ca::i64              methodVersionId = 0;
    ca::i64              classId         = 0;
    ca::i64              memberId        = 0;
    analysis::SemanticFp fingerprint;
    ca::u8               fpVersion = 0; ///< 记录时盖章的算法版本字节
                                        ///< （kSemanticFpVersion）
    bool                 isCurrent = false;
    ca::str::Utf8String  recordedAt;    ///< ISO-8601 UTC
};

/// @brief 一次方法版本批量落库（`recordMethodVersions`）的计数。
struct DbMethodVersionRecordStats
{
    ca::usize recorded  = 0; ///< 新落版本行数（语义有变化的成员）
    ca::usize unchanged = 0; ///< 指纹与当前行相同、幂等跳过的成员数
};

class MethodVersions : public virtual db_detail::Facet
{
public:

    /// @brief 记录方法版本指纹（单方法口；编辑流在每次方法体变更后调用）。
    ///
    /// 一个事务三件事（#132「怎么接进数据库」）：存新版本（异指纹落新行，
    /// method_version_id 单调分配）、更新当前指针（旧行 is_current 退位、
    /// 新行接棒，部分唯一索引锁死同成员至多一行当前版本）、可查询即标脏
    /// （旧指纹对不上当前行即脏，不另建脏表）。指纹与当前行相同则幂等跳过
    /// ——语义没变不是新版本，重复 record 不产生伪版本行。
    ///
    /// @p classId / @p memberId 必须为正，@p memberId 必须是已登记方法
    /// （字段无指纹）且归属 @p classId，指纹不得为全零字节（未初始化的
    /// SemanticFp）；违反 → `Invalid`。只读连接 → `ReadOnly`。
    ///
    /// @return 调用后的当前版本行 id（新落行 id，或幂等跳过时既有当前行 id）。
    ca::Result<ca::i64, AnalysisDbError> recordMethodVersion(
        ca::i64 classId, ca::i64 memberId, const analysis::SemanticFp& fingerprint);

    /// @brief 方法的当前指纹；从未落过版本返回 `std::nullopt`。
    ///
    /// @p memberId 必须是已登记方法（未登记成员或字段 → `Invalid`，与
    /// listEntries / listBatches 对未知 id 同口径，不静默返回空）。
    /// 只读连接可用。
    ca::Result<std::optional<analysis::SemanticFp>, AnalysisDbError>
    currentMethodFingerprint(ca::i64 memberId) const;

    /// @brief 方法的全部版本历史（method_version_id 升序 = 记录序；当前行
    ///        与退位行都出，审计面）。@p memberId 口径同
    ///        `currentMethodFingerprint`。只读连接可用。
    ca::Result<std::vector<DbMethodVersionInfo>, AnalysisDbError> listMethodVersions(
        ca::i64 memberId) const;

    /// @brief 批量记录方法版本指纹（整类重写场景）：单事务，批内任一行失败
    ///        整批回滚，不留半截版本。
    ///
    /// 输入先整体校验（id 为正、指纹非全零、批内成员不重复——一次编辑只落
    /// 一个终态版本），校验失败不写库；成员存在性与归属一致性在事务内逐行
    /// 校验。幂等语义与 `recordMethodVersion` 一致：与当前行同指纹的成员
    /// 跳过不计新版本，整类重写后语义未动的成员不产生伪版本行。
    ///
    /// @return 计数（recorded = 新落行数，unchanged = 幂等跳过数）。
    ca::Result<DbMethodVersionRecordStats, AnalysisDbError> recordMethodVersions(
        std::vector<DbMethodVersionInput> inputs);

protected:
    MethodVersions() = default;
};

}   // namespace mjbase::project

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

/// @brief producer 注册表：谁（生产者）在哪次运行（批次）写了哪些事实（作用域锚），
///        以及逐事实的归属解析。

/// @brief 事实来源可信级别（producers.trust_level，两档）。
///
/// 词表对齐既有 MaskTrustLevel（trusted/untrusted），但不复用同一 C++ 枚举：
/// 两者语义不同（项目出口默认动作 vs 事实来源可信级别），绑死一个类型会让
/// 两个轴被迫同步演化。
enum class DbProducerTrustLevel : ca::u8
{
    Untrusted = 0, ///< 脚本来源等自报身份（处置策略由消费方决定）
    Trusted   = 1, ///< 产品内置管线（如 workspace 整库导入桥）
};

/// @brief 批次种类（batches.kind；SQL CHECK 词表同源）。
enum class DbBatchKind : ca::u8
{
    FullImport       = 0, ///< full_import：整库导入（条目 + 类事实 + 全库引用）
    RefsReplace      = 1, ///< refs_replace：整库引用替换（只动 refs）
    RefsSliceReplace = 2, ///< refs_slice_replace：单成员引用切片替换
    RenamesWrite     = 3, ///< renames_write：覆盖层批量写入（预留）
    RulesWrite       = 4, ///< rules_write：遮蔽规则配置写入（预留）
    ClosureWrite     = 5, ///< closure_write：可达闭包派生事实写入（schema v9，#159）
};

/// @brief 待注册的生产者（`registerProducer` 输入）。
///
/// `key` 是稳定 id（点分 slug 是建议命名，注册后不可变）；`name` 为展示名；
/// `toolFingerprint` 由注册方自报（产品名 + 语义版本 + 构建标识的拼接是建议
/// 载荷），回答「哪个版本的工具写的」，与事实内容指纹正交。
struct DbProducerInput
{
    ca::str::Utf8String  key;
    ca::str::Utf8String  name;
    ca::str::Utf8String  toolFingerprint;
    DbProducerTrustLevel trustLevel = DbProducerTrustLevel::Trusted;
};

/// @brief 批次收尾（`closeBatch`）回填的写入计数。
///
/// 由批次发起方按各写入口的返回值累计；注册表不核对其与库内行数的一致性
/// （批次是逻辑运行记录，不是对账单）。
struct DbBatchCounts
{
    ca::i64 classCount  = 0;
    ca::i64 entryCount  = 0;
    ca::i64 memberCount = 0;
    ca::i64 refCount    = 0;
};

/// @brief 作用域种类（batch_scopes.scope_kind；CHECK IN (0,1,2,3) 同源）。
///
/// 0=refs_all（整库引用替换，scope_id 恒 0）、1=input（条目登记与重导入）、
/// 2=class（类事实 upsert 与 class 头引用切片）、3=member（成员引用切片）。
/// 成员登记的归属并入其所在类（ingestClasses 的 class 作用域行）。
enum class DbBatchScopeKind : ca::u8
{
    RefsAll = 0, ///< 整库引用替换锚；scope_id 恒 0，覆盖全部引用切片
    Input   = 1, ///< 条目登记与重导入锚；scope_id = input_id
    Class   = 2, ///< 类事实锚；scope_id = class_id
    Member  = 3, ///< 成员引用切片锚；scope_id = member_id
};

/// @brief 已登记的生产者（`listProducers` 输出，producer_id 升序）。
struct DbProducerInfo
{
    ca::i64              producerId = 0;
    ca::str::Utf8String  key;
    ca::str::Utf8String  name;
    ca::str::Utf8String  toolFingerprint;
    DbProducerTrustLevel trustLevel = DbProducerTrustLevel::Trusted;
    ca::str::Utf8String  createdAt;
    ca::str::Utf8String  updatedAt;
};

/// @brief 一次作用域锚登记（`batchScopes` 输出，(scope_kind, scope_id) 升序）。
struct DbBatchScope
{
    ca::i64          batchId = 0;
    DbBatchScopeKind kind    = DbBatchScopeKind::RefsAll;
    ca::i64          scopeId = 0; ///< refs_all 恒 0；input/class/member 对应 id
};

/// @brief 已登记的批次（`listBatches` 输出，batch_id 升序）。
///
/// `finishedAt` 为空串 = 未收尾的残批（失败/中断的写入运行，合法审计状态）。
/// `scopeCount` 是 batch_scopes 里本批的作用域行数。
struct DbBatchInfo
{
    ca::i64             batchId     = 0;
    ca::i64             producerId  = 0;
    ca::str::Utf8String producerKey;
    DbBatchKind         kind        = DbBatchKind::FullImport;
    ca::str::Utf8String startedAt;
    ca::str::Utf8String finishedAt;
    ca::i64             classCount  = 0;
    ca::i64             entryCount  = 0;
    ca::i64             memberCount = 0;
    ca::i64             refCount    = 0;
    ca::i64             scopeCount  = 0;
    ca::str::Utf8String note;
};

/// @brief 归属解析结果（`refSliceOwnership` / `classOwnership` 输出）。
///
/// 回答「这份事实是哪次运行写的」：批次 + 生产者身份。无归属（nullopt）
/// = 没有任何批次的作用域锚覆盖该事实。
struct DbOwnershipInfo
{
    ca::i64             batchId     = 0;
    ca::i64             producerId  = 0;
    ca::str::Utf8String producerKey;
    DbBatchKind         kind        = DbBatchKind::FullImport;
};

/// @brief 生产者聚合统计（`producerStats` 输出，producer_id 升序）。
///
/// 批次维度求和（含残批；从未收尾的批 finished_at 不计入 lastBatchAt）。
struct DbProducerStats
{
    ca::i64              producerId = 0;
    ca::str::Utf8String  key;
    ca::str::Utf8String  name;
    DbProducerTrustLevel trustLevel = DbProducerTrustLevel::Trusted;
    ca::i64              batchCount = 0;
    ca::i64              classCount  = 0; ///< 各批 class_count 求和
    ca::i64              entryCount  = 0;
    ca::i64              memberCount = 0;
    ca::i64              refCount    = 0;
    ca::str::Utf8String  firstBatchAt; ///< 各批 started_at 最小值；无批为空串
    ca::str::Utf8String  lastBatchAt;  ///< 各批 finished_at 最大值（残批不计）；无批为空串
};

class ProducerRegistry : public virtual db_detail::Facet
{
public:

    /// @brief 注册生产者（幂等）：稳定 key 命中即刷新元数据并复用 id。
    ///
    /// producer_id 单调分配，key 注册后不可变，无删除 API（与身份层只增不删
    /// 纪律同构）；改名或换工具指纹都是刷新元数据，历史批次仍指向登记行，
    /// 演化经 updated_at 可追溯。`key` / `name` 非空且不含 NUL，
    /// `toolFingerprint` 允许为空串但不含 NUL；违反 → `Invalid`。只读连接
    /// → `ReadOnly`。
    ///
    /// @return 生产者 id（既有 key 复用原 id）。
    ca::Result<ca::i64, AnalysisDbError> registerProducer(const DbProducerInput& input);

    /// @brief 开启一个写入批次：先落一行 started 批（finished_at 为空串），
    ///        随后各事实写入口以返回的 batchId 显式挂靠本批（写事实与作用域
    ///        行），最后 `closeBatch` 收尾。生产者未注册 → `Invalid`。
    ///
    /// 批次是逻辑写入运行，不是事务：openBatch 自带事务只落批次行，各写
    /// 入口在各自事务内写事实与作用域行，中途失败留下 finished_at 为空的
    /// 残批——合法审计状态（回答了「这次运行开始过、走到哪一段」），不算
    /// 脏数据。@p note 为人工备注（允许空）。
    ///
    /// @return 批次 id。
    ca::Result<ca::i64, AnalysisDbError> openBatch(ca::i64                       producerId,
                                                   DbBatchKind                   kind,
                                                   const ca::str::Utf8StringRef& note = {});

    /// @brief 收尾批次：写 finished_at 并回填计数（残批转终态的唯一出口）。
    ///
    /// 批次不存在或已收尾 → `Invalid`（重复收尾是调用方契约错误）；
    /// 计数为负 → `Invalid`。只读连接 → `ReadOnly`。
    ca::Result<void, AnalysisDbError> closeBatch(ca::i64 batchId, const DbBatchCounts& counts);

    /// @brief 全部已注册生产者，按 producer_id 升序。只读连接可用。
    ca::Result<std::vector<DbProducerInfo>, AnalysisDbError> listProducers() const;

    /// @brief 已登记批次，按 batch_id 升序（含计数、作用域数、生产者 key）。
    ///
    /// @p producerId 过滤单生产者；给出但未注册 → `Invalid`（与 listEntries
    /// 对未知输入同口径，不静默返回空表）。只读连接可用。
    ca::Result<std::vector<DbBatchInfo>, AnalysisDbError> listBatches(
        std::optional<ca::i64> producerId) const;

    /// @brief 批次的作用域锚行，按 (scope_kind, scope_id) 升序。
    ///        批次不存在 → `Invalid`；已登记但无作用域行返回空表。
    ca::Result<std::vector<DbBatchScope>, AnalysisDbError> batchScopes(ca::i64 batchId) const;

    /// @brief 成员引用切片的归属解析（#143 3.2）。
    ///
    /// 在 batch_scopes 探 (3, member_id) 与 (0, 0) 两个前缀、取 batch_id 较大
    /// 者（两次索引前缀探 + 取大，无全表扫；refs_all 锚覆盖全部引用切片，
    /// 整库替换之后此前成员级归属被更新的 refs_all 批盖过）。两个前缀都无行
    /// 返回 `std::nullopt`。@p memberId <= 0 → `Invalid`。只读连接可用。
    ca::Result<std::optional<DbOwnershipInfo>, AnalysisDbError> refSliceOwnership(
        DbMemberKind kind, ca::i64 memberId) const;

    /// @brief 类事实的归属解析（#143 3.2）：只探 (2, class_id)——整库引用
    ///        替换不触碰类行，refs_all 不回退参与类事实归属；full_import 缺
    ///        逐类作用域行时类归属为空（负例即契约）。无行返回 nullopt。
    ///        @p classId <= 0 → `Invalid`。只读连接可用。
    ca::Result<std::optional<DbOwnershipInfo>, AnalysisDbError> classOwnership(
        ca::i64 classId) const;

    /// @brief 生产者聚合统计（批次数、累计写入计数、首末批时间），按
    ///        producer_id 升序。只读连接可用。
    ca::Result<std::vector<DbProducerStats>, AnalysisDbError> producerStats() const;

protected:
    ProducerRegistry() = default;
};

}   // namespace mjbase::project

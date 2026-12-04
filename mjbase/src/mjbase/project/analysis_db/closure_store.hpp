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

/// @brief 全程序可达闭包的存储面：闭包批次元数据、可达成员集与闭包图边快照。
///        计算面在 `reachability_closure`。

/// @brief 待落库的可达闭包批次（`storeClosureBatch` 输入；schema v9，#159）。
///
/// 批次生命周期由本面托管：按 @p producerId 开 closure_write 批 → 单事务落
/// 元数据行 + 成员集 + 类域作用域行（作用域从成员集派生，不经输入携带）→
/// 收尾批。@p memberIds 契约为升序去重（闭包工作表的自然输出序），落库前
/// 校验；`fingerprint` 必须是 32 字节（闭包输入图指纹，设计稿 §5）。
struct DbClosureBatchRecord
{
    ca::i64             producerId    = 0;
    std::vector<ca::u8> fingerprint;      ///< 输入图指纹（32 字节 SHA-256）
    ca::u32             fpVersion     = 1; ///< 闭包算法版本字节（kReachabilityClosureFpVersion）
    ca::u32             seedMask      = 0; ///< 种子档位位词表（ClosureSeedMask）
    ca::i64             seedCount     = 0;
    ca::u32             coverageMask  = 0; ///< 覆盖度位词表（ClosureCoverageMask）
    ca::i64             indyEdgeCount = 0; ///< indy 补充边数（coverage bit1 置位时 > 0）
    /// 精度档（ClosurePrecisionTier 词表：0 = CHA，1 = RTA；schema v10）。
    ca::u32             precision     = 0;
    std::vector<ca::i64> memberIds;        ///< 可达成员集（升序去重）
};

/// @brief 一条闭包批次事实（`listClosureBatches` / `freshClosureBatch` /
///        `storeClosureBatch` 输出，batch_id 升序）。
struct DbClosureBatchInfo
{
    ca::i64             batchId       = 0;
    std::vector<ca::u8> fingerprint;      ///< 输入图指纹（32 字节）
    ca::u32             fpVersion     = 1;
    ca::u32             seedMask      = 0;
    ca::i64             seedCount     = 0;
    ca::u32             coverageMask  = 0;
    ca::i64             indyEdgeCount = 0;
    ca::u32             precision     = 0; ///< 精度档（ClosurePrecisionTier 词表）
    ca::i64             memberCount   = 0;
    ca::str::Utf8String computedAt;       ///< ISO-8601 UTC
};

/// @brief 闭包图边快照（`closureGraphEdges` 输出）：方法边（id 分支）与
///        clinit 触发行（id/文本两分支）+ Type 触发行（RTA 实例化证据）。
///
/// 方法边只来自 method 引用的 id 分支行（target_member_id 已登记）；触发行
/// 携带「源方法 → 目标类」（refs 无 opcode 位，Type/Field/Method 引用一律
/// 按「可能首触」保守处理，设计稿 §3）；class 级引用行（source_member_id
/// 为空）不入快照——类头声明不触发 JVM 初始化。文本分支行只保留已登记
/// owner 类的触发（未登记目标无类节点，不入闭包域）。typeClassTriggers 是
/// id 分支 Type 引用行的子集（new/checkcast/instanceof/ldc class 全族，
/// refs 无 opcode 位按可能实例化保守处理）——CHA 闭包不用它，RTA 档取为
/// 实例化集合证据。行序 = ref_id 升序（确定性），同名边可能重复，消费方
/// 去重（闭包面 sort+unique）。
struct DbClosureGraphEdges
{
    /// (源方法 member_id, 目标方法 member_id)：id 分支 method 引用。
    std::vector<std::pair<ca::i64, ca::i64>> methodEdges;
    /// (源方法 member_id, 目标类 class_id)：id 分支触发行（target_class_id 在册）。
    std::vector<std::pair<ca::i64, ca::i64>> classTriggers;
    /// (源方法 member_id, 已登记 owner 类 class_id)：文本分支触发行
    /// （target_class 文本命中 classes.internal_name）。
    std::vector<std::pair<ca::i64, ca::i64>> textBranchClassTriggers;
    /// (源方法 member_id, 目标类 class_id)：id 分支 Type 引用行（classTriggers
    /// 的 kind=Type 子集；RTA 档实例化集合证据，schema v10 起提供）。
    std::vector<std::pair<ca::i64, ca::i64>> typeClassTriggers;
};

class ClosureStore : public virtual db_detail::Facet
{
public:

    /// @brief 可达闭包批次落库：按 @p record.producerId 开 closure_write 批 →
    ///        单事务落元数据行 + 成员集 + 类域作用域行（作用域从成员集经
    ///        members.class_id 派生）→ 收尾批，返回批次事实。
    ///
    /// 三个事务段与既有写入面同纪律：批次是逻辑运行记录，事实段中途失败
    /// 留残批（合法审计状态）。输入校验：producer 未注册、fingerprint 非
    /// 32 字节、fp_version 为 0、seed_count/indy_edge_count 为负、precision
    /// 非 0/1、memberIds 非升序去重或含非正 id → `Invalid`（校验先于开批，
    /// 不产生残批垃圾）；成员 id 未登记 → FK 拒绝（事实段回滚留残批）。
    /// 只读连接 → `ReadOnly`。
    ca::Result<DbClosureBatchInfo, AnalysisDbError> storeClosureBatch(
        const DbClosureBatchRecord& record);

    /// @brief 全部闭包批次事实，按 batch_id 升序。只读连接可用。
    ca::Result<std::vector<DbClosureBatchInfo>, AnalysisDbError> listClosureBatches() const;

    /// @brief 复用判定：输入图指纹、种子档位与精度档都命中的「最新有效批」
    ///        （batch_id 最大且已收尾者；残批跳过——与注册表审计语义一致）。
    ///        指纹含 fp_version 载荷段（设计稿 §5），算法升级后旧指纹自然失配；
    ///        seed_mask 与 precision 同匹配——种子档位与精度档都是计算输入的
    ///        一部分，同图不同档位的闭包集不可互复用（schema v10 起三匹配）。
    ///        未命中返回 `std::nullopt`；fingerprint 非 32 字节 → `Invalid`。
    ///        只读连接可用。
    ca::Result<std::optional<DbClosureBatchInfo>, AnalysisDbError> freshClosureBatch(
        const std::vector<ca::u8>& fingerprint, ca::u32 seedMask, ca::u32 precision) const;

    /// @brief 闭包成员集分页：member_id 升序，只返回第 @p offset 行起的
    ///        @p limit 行。分页契约（窗口语义、参数约束、遍历成本不随窗口
    ///        缩小）与引用分页完全相同。批次不存在或不是闭包批 → `Invalid`
    ///        （与 listEntries / listBatches 对未知 id 同口径）。只读连接可用。
    ca::Result<std::vector<ca::i64>, AnalysisDbError> closureMembersPaged(
        ca::i64 batchId, ca::i64 limit, ca::i64 offset) const;

    /// @brief 成员可达判定（单批域）。批次不存在或不是闭包批 → `Invalid`；
    ///        @p memberId <= 0 → `Invalid`。只读连接可用。
    ca::Result<bool, AnalysisDbError> isClosureMember(ca::i64 batchId, ca::i64 memberId) const;

    /// @brief 闭包图边快照：refs 全量方法边与 clinit 触发行（形状见
    ///        `DbClosureGraphEdges`）。全量快照语义（PoC M2 裁决：批量装载
    ///        胜过 per-member 反查一个数量级），行序 ref_id 升序。只读连接可用。
    ca::Result<DbClosureGraphEdges, AnalysisDbError> closureGraphEdges() const;

    /// @brief 闭包输入图指纹载荷（canonical 序列化，设计稿 §5）：
    ///        fp_version 字节 + inputs 投影（input_id 升序：(input_id, size,
    ///        path 长度前缀, path, sha256)）+ classes/interfaces/members/refs
    ///        变更敏感聚合（COUNT/MAX/SUM；refs 聚合含 SUM(ref_id)——ref_id
    ///        单调不复用，任何整库/切片替换必改聚合）。聚合口径是变更敏感
    ///        而非内容寻址（假阳性失效 → 重算，fail-safe 方向）。@p fpVersion
    ///        由调用方盖章（kReachabilityClosureFpVersion）。只读连接可用。
    ca::Result<std::vector<ca::u8>, AnalysisDbError> closureFingerprintPayload(
        ca::u32 fpVersion) const;

protected:
    ClosureStore() = default;
};

}   // namespace mjbase::project

#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"
#include "mjbase/project/mask_types.hpp"

namespace mjbase::project {

/// @brief 出口遮蔽配置面：遮蔽规则的整体替换、项目信任级别与命中记账。
///        规则匹配与判定在 `mask_evaluator`（纯函数面），本面只做规则配置的数据面。

/// @brief 待写入的遮蔽规则（`replaceMaskRules` 输入；#121 §4.3）。
///
/// 规则是出口遮蔽的项目级配置：priority 数字越小越先匹配，先匹配先生效；
/// pattern 为正则字面量（引擎纪律见 mask_regex_engine.hpp，写入时校验
/// 编译性）；note 为人工备注，随行透传不参与匹配。
struct DbMaskRuleInput
{
    ca::i32             priority = 0;
    ca::str::Utf8String pattern;
    MaskAction          action = MaskAction::Mask;
    ca::str::Utf8String note;
};

/// @brief 已登记的遮蔽规则（`listMaskRules` 输出，(priority, rule_id) 升序）。
struct DbMaskRule
{
    ca::i64             ruleId     = 0;
    ca::i32             priority   = 0;
    ca::str::Utf8String pattern;
    MaskAction          action     = MaskAction::Mask;
    ca::str::Utf8String note;
    ca::i64             hitCount   = 0; ///< 命中计数（含被 suspect 压制的 allow 命中）
    ca::i64             producerId = 0; ///< 规则写入者（schema v7 行级归属）；
                                       ///< 0 = 匿名写入
};

/// @brief 一次遮蔽规则整体替换（`replaceMaskRules`）的计数。
struct DbMaskRuleReplaceStats
{
    ca::usize total   = 0; ///< 本批规则数（= 新分配 rule_id 数）
    ca::usize created = 0; ///< 新分配 rule_id 的规则数
    ca::usize retired = 0; ///< 被替换掉的既有规则行数（hit 计数随行清零）
};

class MaskConfig : public virtual db_detail::Facet
{
public:

    /// @brief 原子替换全部遮蔽规则（单事务；#121 §4.3）。
    ///
    /// 整体替换语义：既有行（连同 hit_count 计数）删除后按输入序插入，新
    /// rule_id 单调分配；空输入 = 清空规则面。规则匹配数据面的求值器
    /// （MaskEvaluator::build）同源校验：条数超 kMaximumMaskRules、pattern
    /// 空/含 NUL/超 kMaximumMaskPatternBytes/编译失败 → `Invalid`，整批不
    /// 写库——数据面不存编译不了的模式，求值器装载失败只剩实现缺陷一种
    /// 来源。
    ///
    /// `producerId` 行级盖章（schema v7，#143；口径同 `renameClass`）：
    /// 0 = 匿名写入，producer_id 落 NULL；非 0 必须已注册，否则 `Invalid`。
    /// 整体替换后新行统一盖 @p producerId，覆盖来源事后可查。
    ca::Result<DbMaskRuleReplaceStats, AnalysisDbError> replaceMaskRules(
        std::vector<DbMaskRuleInput> rules, ca::i64 producerId = 0);

    /// @brief 全部遮蔽规则，按 (priority, rule_id) 升序（求值器同序）。
    ca::Result<std::vector<DbMaskRule>, AnalysisDbError> listMaskRules() const;

    /// @brief 设置项目信任级别（meta 键 `mask_trust_level`；default_action
    ///        的翻转开关，见 MaskTrustLevel）。重复设置同值幂等。
    ///
    /// `producerId` 配置面归属盖章（schema v7，#143；口径同
    /// `setClassRename`）：0 = 匿名写入（伴随键清除），非 0 必须已注册，
    /// 否则 `Invalid`；归属落伴随 meta 键 `mask_trust_level_producer`
    /// （裸 SQL 可查），随每次设置整体刷新。
    ca::Result<void, AnalysisDbError> setMaskTrustLevel(MaskTrustLevel level,
                                                        ca::i64        producerId = 0);

    /// @brief 项目信任级别；未设置（键缺省）按 `Trusted`。
    ca::Result<MaskTrustLevel, AnalysisDbError> maskTrustLevel() const;

    /// @brief 批量累加规则命中计数（单事务；#121 §4.3 hit_count 复盘面）。
    ///
    /// 输入按出现次数逐 id `hit_count + 1`（出口按行记账：一次查询命中同
    /// 一规则的多条文本各计一次）；未知 rule_id 静默跳过（规则替换与出口
    /// 记账并发的正常窗口，命中记账是尽力而为的审计面，不因竞态失败）。
    /// 空输入为空操作。
    ca::Result<void, AnalysisDbError> recordMaskRuleHits(const std::vector<ca::i64>& ruleIds);

protected:
    MaskConfig() = default;
};

}   // namespace mjbase::project

/// @file        evidence_name_provider.hpp
/// @brief       证据驱动的语义改名 provider：引用事实 → 确定性新名建议流。
///
/// 目标筛选与证据算法（全部确定性、fail-closed）：
///
/// 1. 目标筛选：类/字段/方法名的末段长度 <= maxSegmentLength（混淆器短名
///    特征）；真实库前缀（java/ javax/ kotlin/ com/google/ org/ 等，内建
///    默认表可覆写）不参与改名也不贡献证据 token；`<init>`/`<clinit>` 豁免。
/// 2. 反射安全（fail-closed 核心）：从 RenameContext::references() 收集反射
///    触碰面——MethodReferenceKind::Reflection/ReflectionExecution 与
///    FieldReferenceKind::Reflection/ReflectionAccess 的 target 成员、
///    TypeReferenceKind::ReflectionString 的 targetType 类——这些目标一律
///    不产出建议；方法建议另查 override 闭包成员与闭世界继承别名槽的反射
///    阻断（引擎的应用面会把改名铺到闭包与别名规则，任何一处被反射触碰
///    则整条建议不产出）。默认应用面不改写反射字符串，阻断是行为安全的
///    前提而非多余保守。
/// 3. 类名证据：typeReferencesFromClass + methodReferencesFromClass（被调
///    owner 简单名 + 被调方法名）+ 声明字段描述符对象类型 + 直接父类/接口
///    简单名。证据串（distinct 简单名）经驼峰切分、停用词过滤成 token；
///    token 按（distinct 证据串频次降序、语料独特性升序、字典序升序）排名，
///    取前 maxClassTokens 个组合 PascalCase 类名；证据权重（入选 token 频次
///    之和）低于 minClassEvidence 不提议。
/// 4. 方法名证据：methodReferencesFrom(成员) 的被调 API 方法名 + 被调描述符
///    参数/返回对象类型，camelCase 组合（首 token 按JavaBeans decapitalize
///    规则小写化）；权重低于 minMethodEvidence 不提议（低置信不产出）。
/// 5. 字段名证据：字段描述符对象类型简单名优先（有类型 token 时只在类型
///    token 内选取），无类型 token（primitive 描述符）时回落 owner 类证据
///    token；camelCase；权重低于 minFieldEvidence 不提议。
///
/// 置信度模型：confidence = kindBase + 0.05 * min(证据权重, 9)，上限 0.95
/// （class 基线 0.5 / method 0.4 / field 0.35）；再过 minConfidence 全局下限
/// 闸。证据不足、组合名非法（关键字/非法标识符）、新名与旧名相同的候选
/// 一律不产出建议（本 provider 无 Err 出口：建议面干净，拒绝面全在引擎）。
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/renamer/name_provider.hpp"

namespace mjbase::renamer {

/// @brief EvidenceNameProvider 的配置面（外部边界 DTO；std::string 允许）。
///
/// 全字段默认值即推荐口径；表类字段给空向量 = 用内建默认表，给非空向量 =
/// 整表覆写（不做增量合并）。阈值字段取 0 仍按声明值生效（不回退默认）。
struct EvidenceNameProviderConfig
{
    /// 目标筛选阈值：类/字段/方法名末段长度 <= 该值才进入候选（混淆短名特征）。
    ca::usize maxSegmentLength = 2;
    /// 类名组合 token 上限（PascalCase 拼接段数）。
    ca::usize maxClassTokens = 2;
    /// 方法名组合 token 上限（camelCase 拼接段数）。
    ca::usize maxMethodTokens = 2;
    /// 字段名组合 token 上限；有字段类型 token 时只在类型 token 内选取
    /// （字段名跟随字段类型），无类型 token（primitive 描述符）时用 owner
    /// 证据 token 兜底。
    ca::usize maxFieldTokens = 2;
    /// 类建议的证据权重下限（入选 token 的 distinct 证据串频次之和）。
    ca::usize minClassEvidence = 3;
    /// 方法建议的证据权重下限（低置信不提议的主闸）。
    ca::usize minMethodEvidence = 2;
    /// 字段建议的证据权重下限。
    ca::usize minFieldEvidence = 1;
    /// 输出包前缀策略：空 = 保持原包不变只改末段（默认）；非空 = 改名类
    /// 全部迁入该包（内部名前缀，'/' 分段；尾 '/' 容错截断）。
    std::string outputPackage;
    /// 真实库前缀表（内部名前缀，'/' 结尾段边界）：命中者不改名也不贡献
    /// 证据。空 = 内建默认表（java/ javax/ jakarta/ kotlin/ kotlin/jvm/
    /// kotlinx/ sun/ com/sun/ jdk/ org/ com/google/ androidx/ android/
    /// com/android/ net/）。
    std::vector<std::string> libraryPrefixes;
    /// 类名停用词表（token 级，ASCII 大小写不敏感）。空 = 内建默认表
    /// （get/set/add/put/instance/of/value/new/create/use/run/apply/call/
    /// main/init 等）。
    std::vector<std::string> classStopwords;
    /// 方法证据噪音词表（token 级，ASCII 大小写不敏感；JVM 全域通用方法
    /// 不携带语义）。空 = 内建默认表（equals/hashCode/toString/getClass/
    /// wait/notify/notifyAll/clone/finalize/iterator/hasNext/next）。
    std::vector<std::string> methodNoiseWords;
    /// 建议置信度全局下限；低于该值的候选不产出（0 = 不再二次筛）。
    double minConfidence = 0.0;
};

/// @brief 证据驱动的语义改名 provider（NameProvider 实现）。
///
/// 确定性：目标类按内部名字典序、类成员按（名字, 描述符）字典序迭代，token
/// 排名键全序（同键决胜取字典序），同一容器同一配置恒产同一建议流。propose
/// 不缓存上下文视图（视图寿命 = run）。
class EvidenceNameProvider final : public NameProvider
{
public:
    /// @param config 配置面；默认构造即推荐口径。
    explicit EvidenceNameProvider(EvidenceNameProviderConfig config = {});

    /// @brief provider 标签（"evidence"；驻留视图）。
    std::string_view name() const override;

    /// @brief 产出一批改名建议（类 → 方法 → 字段三段交付；全确定性序）。
    ///
    /// 无 Err 出口：证据不足/非法/反射阻断的候选静默不产出，建议面只含
    /// 通过全部 fail-closed 门的候选；合法性/撞名消解仍在 RenamerEngine。
    ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String> propose(
        const RenameContext& context) override;

private:
    EvidenceNameProviderConfig config_;
};

}   // namespace mjbase::renamer

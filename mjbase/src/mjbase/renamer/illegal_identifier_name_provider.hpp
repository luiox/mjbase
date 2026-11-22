/// @file        illegal_identifier_name_provider.hpp
/// @brief       非法标识符强制改名 provider：旧名不可直书 Java 源码的成员
///              产确定性兜底名建议。
///
/// 证据改名的盲区面：证据门槛不覆盖无证据成员，混淆器可留下源码不可说
/// 的名字（数字名 "2"、关键字名 "do"/"if"），反编译源码在这些名字上
/// 无法编译。本 provider 对这类名字无条件（不设证据门槛）产确定性兜底
/// 名建议（净化规则见 sanitizeMemberName）。
///
/// 安全门与证据 provider 同口径（fail-closed）：
/// 1. 反射触碰面命中不提议：成员自身、override 闭包任一成员、继承别名
///    槽（容器类继承该组件且其上存在同名反射事实）三面任一命中即放弃。
/// 2. `<init>`/`<clinit>` 豁免。
/// 3. 只处理方法与字段：现实混淆器不产非法类名段（垃圾类名均为合法
///    标识符），本 provider 不碰类名。
///
/// 置信度固定低于证据类基线：同槽同组件与证据建议竞争时让位（语义名
/// 优先，引擎裁决面按 confidence 取高），无证据时兜底生效。
#pragma once

#include "mjbase/renamer/name_provider.hpp"

namespace mjbase::renamer {

/// @brief IllegalIdentifierNameProvider 的配置面。
struct IllegalIdentifierNameProviderConfig
{
    /// 建议置信度：低于证据类基线（class 0.5 / method 0.4 / field 0.35）。
    double confidence = 0.2;
};

/// @brief 非法标识符强制改名 provider（NameProvider 实现）。
///
/// 确定性：类按内部名字典序、类成员按（名字, 描述符）字典序迭代，同一
/// 容器同一配置恒产同一建议流。propose 不缓存上下文视图（视图寿命 = run）。
class IllegalIdentifierNameProvider final : public NameProvider
{
public:
    /// @param config 配置面；默认构造即推荐口径。
    explicit IllegalIdentifierNameProvider(IllegalIdentifierNameProviderConfig config = {});

    /// @brief provider 标签（"illegal-identifier"；驻留视图）。
    std::string_view name() const override;

    /// @brief 产出一批改名建议（方法 → 字段两段交付；全确定性序）。
    ///
    /// 无 Err 出口：反射阻断/保留名/合法名的目标静默不产出；合法性/撞名
    /// 消解仍在 RenamerEngine（残余撞名走引擎既有整组后缀口径）。
    ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String> propose(
        const RenameContext& context) override;

private:
    IllegalIdentifierNameProviderConfig config_;
};

}   // namespace mjbase::renamer

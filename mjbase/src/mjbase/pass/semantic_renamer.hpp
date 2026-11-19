#pragma once

#include <string>

#include "mjbase/renamer/evidence_name_provider.hpp"
#include "mjbase/renamer/rename_engine.hpp"

#include "mjbase/model/resource_container.hpp"
#include "mjbase/spi/pass_pipeline.hpp"

namespace mjbase::pass {

/// @brief SemanticRenamer 的配置面（构造注入；注册表工厂无参，默认构造配置
///        即默认行为）。
///
/// 配置通道说明：容器级 pass 目前没有运行期参数注入通道（PassNameRegistry
/// 工厂零参；pipeline-config 的 per-pass 参数表只做装载期校验，「参数 →
/// 工厂闭包注入」属 phase 2 未接线）。本 pass 采用 MethodCallRemover 同款的
/// 构造注入：宿主/CLI 显式构造 SemanticRenamer 时传配置，注册表默认工厂用
/// 默认配置；pack 级配置走 IPassPack::registerPasses 的 config 文本闭包注入。
/// @brief 引擎选项的 pass 默认面：planOnly=false（pass 的职责是把改名落到
///        容器）+ 默认 RemapPolicy（bytecode 面 + 类 URI 移动，反射字符串/
///        注解/签名/资源面不开——与 provider 的反射 fail-closed 阻断口径一致）。
inline mjbase::renamer::RenamerOptions defaultSemanticRenamerOptions()
{
    mjbase::renamer::RenamerOptions options;
    options.planOnly = false;
    return options;
}

struct SemanticRenamerConfig
{
    /// 证据 provider 配置（目标筛选阈值、词表、输出包策略、置信闸）。
    mjbase::renamer::EvidenceNameProviderConfig provider;
    /// 引擎选项；默认 = defaultSemanticRenamerOptions()（应用面开）。
    mjbase::renamer::RenamerOptions renamer = defaultSemanticRenamerOptions();
    /// 改名映射文本输出路径（NameChangeRecord::exportMapping 经注册格式导出
    /// 后整文写盘；空 = 不写映射文件）。
    std::string mappingOutputPath;
    /// 映射导出格式名（须在 MappingFormatRegistry 注册；默认 Tiny-V2）。
    std::string mappingFormat = "Tiny-V2";
};

/// @brief 证据驱动的语义改名 pass（容器级直写；去混淆 jar 的字节码层语义
///        重命名）。
///
/// run = RenamerEngine::run(container, {&EvidenceNameProvider}, options) +
/// 应用（planOnly=false）+ 映射文本导出（配置了输出路径时）。引擎与应用面
/// 的行为契约（override 闭包整组同改、撞名 _N 消解、继承别名、类 URI 随
/// 改名移动）见 mjbase::renamer::RenamerEngine；建议面的证据算法与反射
/// fail-closed 阻断见 mjbase::renamer::EvidenceNameProvider。
///
/// 映射导出：NameChangeRecord::exportMapping(mappingFormat, registry)（registry
/// = MappingFormatRegistry::withStandardFormats()），导出成功后整文写到
/// mappingOutputPath（std::ofstream 二进制；目录不存在/写失败即失败）。
/// plan 为空时同样按配置写盘（空映射的格式头文件，便于下游消费面统一处理）。
///
/// 失败语义：两段各自抛 std::runtime_error——引擎 run 失败（含应用面失败）
/// 时容器未被触碰（remapper 原子性）；映射导出/写盘失败发生在改名已应用
/// 之后（导出面不回滚改名，失败通道只向上报）。改名发生（计划非空且应用）
/// 返回 PreservedAnalyses::none()（引用索引/调用图类全局分析随成员与类名
/// 失效整体重建）；计划为空或 plan-only 返回 all()。
///
/// @par 标签
/// - `scope:global`
/// - `action:rewrite`
/// - `stability:opt-in`
class SemanticRenamer : public mjbase::spi::GlobalPass
{
public:
    /// @param config 配置面；默认构造 = 推荐 provider 口径 + 应用面开 +
    ///               不写映射文件。
    explicit SemanticRenamer(SemanticRenamerConfig config = {});

    mjbase::spi::PreservedAnalyses run(mjbase::model::ResourceContainer&     container,
                                       mjbase::spi::GlobalAnalysisManager& am) override;

private:
    SemanticRenamerConfig config_;
};

}   // namespace mjbase::pass

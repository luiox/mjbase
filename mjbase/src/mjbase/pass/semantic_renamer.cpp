#include "mjbase/pass/semantic_renamer.hpp"

#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "mjbase/mapping/mapping_format_registry.hpp"
#include "mjbase/renamer/rename_engine.hpp"

namespace mjbase::pass {

SemanticRenamer::SemanticRenamer(SemanticRenamerConfig config)
    : config_(std::move(config))
{}

mjbase::spi::PreservedAnalyses SemanticRenamer::run(mjbase::model::ResourceContainer&     container,
                                                   mjbase::spi::GlobalAnalysisManager& am)
{
    (void)am;

    // 引擎 run：provider 持指针进建议流（引擎只在本调用内使用 provider）。
    mjbase::renamer::EvidenceNameProvider provider(config_.provider);
    mjbase::renamer::RenamerEngine        engine;
    const std::vector<mjbase::renamer::NameProvider*> providers = {&provider};
    auto result = engine.run(container, providers, config_.renamer);
    if (!result.ok) {
        throw std::runtime_error("SemanticRenamer: engine run failed: " +
                                 std::string(std::string_view(result.error)));
    }

    // 映射文本导出（配置了输出路径时；plan 为空同样写盘，格式头文件供下游
    // 消费面统一处理）。导出格式未注册/导出失败/写盘失败即失败。
    if (!config_.mappingOutputPath.empty()) {
        const mjbase::mapping::MappingFormatRegistry registry =
            mjbase::mapping::MappingFormatRegistry::withStandardFormats();
        auto exported = result.record.exportMapping(config_.mappingFormat, registry);
        if (exported.is_err()) {
            throw std::runtime_error("SemanticRenamer: mapping export failed: " +
                                     std::string(std::string_view(std::move(exported).unwrap_err())));
        }
        const auto payload = std::move(exported).unwrap();

        std::ofstream out(config_.mappingOutputPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            throw std::runtime_error("SemanticRenamer: cannot open mapping output path: " +
                                     config_.mappingOutputPath);
        }
        out.write(reinterpret_cast<const char*>(payload.data()),
                  static_cast<std::streamsize>(payload.byte_length()));
        out.flush();
        if (!out) {
            throw std::runtime_error("SemanticRenamer: failed to write mapping file: " +
                                     config_.mappingOutputPath);
        }
    }

    // 保留集合：改名发生（计划非空且已应用）→ 全局分析失效；计划为空或
    // plan-only → 容器未变，全保留。
    const bool containerChanged = !config_.renamer.planOnly && !result.plan.empty();
    return containerChanged ? mjbase::spi::PreservedAnalyses::none()
                            : mjbase::spi::PreservedAnalyses::all();
}

}   // namespace mjbase::pass

/// @file        semantic_renamer_test.cpp
/// @brief       SemanticRenamer pass 单测：注册面（名字/scope/描述）、端到端
///              应用（引擎 + 证据 provider → 容器改名）、映射文本落盘、
///              plan-only 门、失败通道。
///
/// 夹具纪律：类字节一律 jasm 文本装配（renamer_fixture 同款装配惯例，
/// 本文件自带等价 helper——pass 域测试不依赖 renamer 测试夹具头）。
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "jbc/core/class_file.hpp"
#include "jbc/core/reader.hpp"
#include "libca/core/tag_cast.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/mapping/mapping_format_registry.hpp"
#include "mjbase/model/resource_model.hpp"
#include "mjbase/pass/semantic_renamer.hpp"
#include "mjbase/spi/analysis_manager.hpp"
#include "mjbase/spi/pass_name_registry.hpp"
#include "mjbase/spi/preserved_analyses.hpp"

#include "shared/jasm_fixture.hpp"

using namespace mjbase::test;

namespace {

/// jasm 源 → 字节（失败逐条报诊断，夹具错误不静默）。
std::vector<ca::u8> assemble(const std::string& source)
{
    const auto bytes = assembleJasm(source);
    EXPECT_FALSE(bytes.empty());
    return bytes;
}

/// 正面夹具类 a：短名 + 特征 API 调用窗（特征类不进容器）。
std::vector<ca::u8> buildTargetA()
{
    return assemble(R"JASM(.super java/lang/Object
.class public super a {
  .field public b Lsample/Reader;
  .method public <init> ()V {
    code: {
      return
    }
  }
  .method public c ()V {
    code: {
      invokestatic sample/Reader.open ()V
      return
    }
  }
  .method public d ()V {
    code: {
      invokestatic sample/Reader.open ()V
      invokestatic sample/Reader.openStream ()V
      return
    }
  }
}
)JASM");
}

void addClass(mjbase::model::ResourceContainer& container, const std::string& uri,
              const std::vector<ca::u8>& bytes)
{
    container.addResource(uri, std::make_unique<mjbase::model::ClassResource>(uri, bytes));
}

const jbc::core::ClassFile& readBack(mjbase::model::ResourceContainer& container, const char* uri)
{
    static std::unique_ptr<jbc::core::ClassFile> keeper;
    auto* resource = container.getResource(uri);
    EXPECT_NE(resource, nullptr);
    auto* cls = ca::core::tag_cast::cast<mjbase::model::ClassResource>(resource);
    EXPECT_NE(cls, nullptr);
    keeper = nullptr;
    if (cls != nullptr) {
        auto read = jbc::core::readClass(jbc::core::ByteView(cls->get()));
        EXPECT_TRUE(read.is_ok());
        if (read.is_ok()) keeper = std::move(read).unwrap().file;
    }
    return *keeper;
}

bool declaresMethod(const jbc::core::ClassFile& cf, std::string_view name)
{
    for (const auto& method : cf.methods) {
        if (cf.cp.utf8Equals(method.nameCp, name)) return true;
    }
    return false;
}

/// 测试专用映射输出路径（系统临时目录；用例末清理）。
std::string tempMappingPath(const char* tag)
{
    const auto base =
        std::filesystem::temp_directory_path() / ("mjbase-semantic-renamer-" +
                                                  std::string(tag) + ".tinyv2.txt");
    return base.string();
}

}   // namespace

// ── 注册面：opt-in 全局挂点 ──

TEST(MjPassSemanticRenamerTest, registryEntryIsGlobalOptIn)
{
    auto&      registry = mjbase::spi::defaultPassRegistry();
    const auto found    = registry.find("SemanticRenamer");
    ASSERT_TRUE(found.is_ok());
    EXPECT_EQ(found.unwrap().scope, mjbase::spi::PassScope::Global);
    EXPECT_FALSE(found.unwrap().description.empty());
    // 默认工厂可用（零参构造）。
    auto created = registry.createGlobalPass("SemanticRenamer");
    ASSERT_TRUE(created.is_ok());
    EXPECT_NE(std::move(created).unwrap(), nullptr);
}

// ── 端到端：应用 + 映射落盘 ──

TEST(MjPassSemanticRenamerTest, appliesRenamesAndWritesTinyV2Mapping)
{
    mjbase::model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", assemble(R"JASM(.class public super java/lang/Object {
}
)JASM"));
    addClass(container, "a.class", buildTargetA());

    const std::string mappingPath = tempMappingPath("apply");
    std::remove(mappingPath.c_str());

    mjbase::pass::SemanticRenamerConfig config;
    config.mappingOutputPath = mappingPath;

    mjbase::pass::SemanticRenamer      pass(std::move(config));
    ca::str::Utf8StringArena           arena;
    mjbase::spi::GlobalAnalysisManager gam(arena);
    const auto                         pa = pass.run(container, gam);

    // 改名发生 → 全局分析失效（none()）。
    EXPECT_TRUE(pa.changed());
    EXPECT_FALSE(pa.areAllPreserved());

    // 容器读回：类 URI 随改名移动，方法同步（token open 频次第一 + Reader 次之
    // → Pascal 组合 OpenReader）。
    const auto& cf = readBack(container, "OpenReader.class");
    EXPECT_TRUE(declaresMethod(cf, "openStream"));   // d
    EXPECT_TRUE(declaresMethod(cf, "c"));            // 证据不足未提议
    EXPECT_EQ(container.getResource("a.class"), nullptr);

    // 映射文件落盘且可解析回读（Tiny-V2 往返）。
    std::ifstream                 in(mappingPath, std::ios::binary);
    ASSERT_TRUE(in.is_open());
    std::ostringstream            buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    EXPECT_FALSE(text.empty());
    const mjbase::mapping::MappingFormatRegistry registry =
        mjbase::mapping::MappingFormatRegistry::withStandardFormats();
    auto reparsed =
        registry.parse(ca::str::Utf8StringRef::from_cstr("Tiny-V2"),
                       ca::str::Utf8StringRef::from_data(
                           reinterpret_cast<const ca::u8*>(text.data()), text.size()));
    ASSERT_TRUE(reparsed.is_ok());
    EXPECT_EQ(std::move(reparsed).unwrap()
                  .getMappedClassName(ca::str::Utf8StringRef::from_cstr("a"))
                  .to_std_string(),
              "OpenReader");

    std::remove(mappingPath.c_str());
}

// ── plan-only 门 + 空映射落盘 ──

TEST(MjPassSemanticRenamerTest, planOnlyKeepsContainerAndStillExportsMapping)
{
    mjbase::model::ResourceContainer container;
    addClass(container, "a.class", buildTargetA());

    const std::string mappingPath = tempMappingPath("planonly");
    std::remove(mappingPath.c_str());

    mjbase::pass::SemanticRenamerConfig config;
    config.mappingOutputPath          = mappingPath;
    config.renamer.planOnly           = true;

    mjbase::pass::SemanticRenamer      pass(std::move(config));
    ca::str::Utf8StringArena           arena;
    mjbase::spi::GlobalAnalysisManager gam(arena);
    const auto                         pa = pass.run(container, gam);

    // plan-only：容器未动（全保留），映射文件仍按配置落盘。
    EXPECT_TRUE(pa.areAllPreserved());
    EXPECT_NE(container.getResource("a.class"), nullptr);
    std::ifstream in(mappingPath, std::ios::binary);
    ASSERT_TRUE(in.is_open());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    EXPECT_FALSE(buffer.str().empty());

    std::remove(mappingPath.c_str());
}

// ── 失败通道：映射输出路径不可开 → 抛错（导出面失败发生在改名应用后，
//    只向上报、不回滚改名，见 pass 头注失败语义段） ──

TEST(MjPassSemanticRenamerTest, unmappableOutputPathFailsLoud)
{
    mjbase::model::ResourceContainer container;
    addClass(container, "a.class", buildTargetA());

    mjbase::pass::SemanticRenamerConfig config;
    // 目录路径当文件路径开：ofstream 打不开（目录存在语义）→ fail loud。
    config.mappingOutputPath = std::filesystem::temp_directory_path().string();

    mjbase::pass::SemanticRenamer      pass(std::move(config));
    ca::str::Utf8StringArena           arena;
    mjbase::spi::GlobalAnalysisManager gam(arena);
    EXPECT_THROW(pass.run(container, gam), std::runtime_error);
}

// ── 无证据容器：零建议 zero-applied 成功口径 ──

TEST(MjPassSemanticRenamerTest, evidencePoorContainerIsZeroAppliedSuccess)
{
    mjbase::model::ResourceContainer container;
    addClass(container, "z.class", assemble(R"JASM(.super java/lang/Object
.class public super z {
  .method public <init> ()V {
    code: {
      return
    }
  }
}
)JASM"));

    mjbase::pass::SemanticRenamer      pass;
    ca::str::Utf8StringArena           arena;
    mjbase::spi::GlobalAnalysisManager gam(arena);
    const auto                         pa = pass.run(container, gam);
    // 计划为空 → 容器未变（all()），run 成功（zero-applied）。
    EXPECT_TRUE(pa.areAllPreserved());
    EXPECT_NE(container.getResource("z.class"), nullptr);
}

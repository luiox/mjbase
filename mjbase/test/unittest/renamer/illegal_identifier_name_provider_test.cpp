/// @file        illegal_identifier_name_provider_test.cpp
/// @brief       IllegalIdentifierNameProvider 单测 + 引擎端到端：
///              正面（关键字/数字/非法字符成员的确定性兜底名）、跳过面
///              （合法名、保留名）、反射阻断（自身槽位）、证据建议让位
///              （同槽 confidence 裁决证据优先）。
///
/// 夹具纪律：类字节一律 jasm 文本装配（renamer_fixture 同款 JvmJasmService）。
#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "libca/core/result.hpp"

#include "mjbase/model/resource_container.hpp"
#include "mjbase/model/resource_model.hpp"
#include "mjbase/renamer/evidence_name_provider.hpp"
#include "mjbase/renamer/illegal_identifier_name_provider.hpp"
#include "mjbase/renamer/rename_engine.hpp"

#include "renamer_fixture.hpp"

namespace mjbase::renamer {

namespace {

namespace fixture = renamer::test_support;

/// 把 jasm 字节登记进容器。
void addClass(model::ResourceContainer& container, const std::string& uri,
              const std::vector<ca::u8>& bytes)
{
    container.addResource(uri, std::make_unique<model::ClassResource>(uri, bytes));
}

/// 建上下文 + 跑 provider，返回建议批。
ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String> proposeOf(
    model::ResourceContainer& container)
{
    auto context = RenameContext::build(container);
    if (context.is_err()) {
        return ca::core::Err(std::move(context).unwrap_err());
    }
    IllegalIdentifierNameProvider provider;
    return provider.propose(*std::move(context).unwrap());
}

const NameProposal* findProposal(const std::vector<NameProposal>& proposals, ProposalKind kind,
                                 std::string_view owner, std::string_view oldName)
{
    for (const auto& proposal : proposals) {
        if (proposal.kind == kind && proposal.owner == owner && proposal.oldName == oldName) {
            return &proposal;
        }
    }
    return nullptr;
}

/// 反射查找窗：getDeclaredMethod/getDeclaredField 常量调用。
std::vector<ca::u8> buildReflectUser(const std::string& ownerInternal,
                                     const std::string& methodName,
                                     const std::string& fieldName)
{
    const std::string members =
        "  .method public probe ()V {\n"
        "    code: {\n"
        "      ldc L" + ownerInternal + ";\n"
        "      ldc \"" + methodName + "\"\n"
        "      aconst_null\n"
        "      invokevirtual java/lang/Class.getDeclaredMethod "
        "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;\n"
        "      pop\n"
        "      ldc L" + ownerInternal + ";\n"
        "      ldc \"" + fieldName + "\"\n"
        "      invokevirtual java/lang/Class.getDeclaredField "
        "(Ljava/lang/String;)Ljava/lang/reflect/Field;\n"
        "      pop\n"
        "      return\n"
        "    }\n"
        "  }\n";
    return fixture::assembleClass("sample/ReflectUser", "java/lang/Object", members);
}

}   // namespace

// ── 正面：非法名成员产确定性兜底名 ──

TEST(MjRenamerIllegalIdentifierTest, proposesSanitizedFallbackNames)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    {
        const std::string members =
            fixture::voidMethod("public", "<init>", "()V")
            + "  .field public a2 I\n"                       // 合法字段：跳过
              "  .field public 2 I\n"                        // 数字名：_2
              "  .field public do Ljava/lang/String;\n"      // 关键字名：do_
              + fixture::voidMethod("public", "ok", "()V")   // 合法方法：跳过
              + "  .method public 2 ()V {\n"
                "    code: { return }\n"
                "  }\n"
                "  .method public do ()V {\n"
                "    code: { return }\n"
                "  }\n";
        addClass(container, "a.class", fixture::assembleClass("a", "java/lang/Object", members));
    }

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();

    const NameProposal* method2 = findProposal(batch, ProposalKind::Method, "a", "2");
    ASSERT_NE(method2, nullptr);
    EXPECT_EQ(std::string(method2->desc), "()V");
    EXPECT_EQ(std::string(method2->newName), "_2");
    EXPECT_DOUBLE_EQ(method2->confidence, 0.2);

    const NameProposal* methodDo = findProposal(batch, ProposalKind::Method, "a", "do");
    ASSERT_NE(methodDo, nullptr);
    EXPECT_EQ(std::string(methodDo->newName), "do_");
    EXPECT_DOUBLE_EQ(methodDo->confidence, 0.2);

    const NameProposal* field2 = findProposal(batch, ProposalKind::Field, "a", "2");
    ASSERT_NE(field2, nullptr);
    EXPECT_EQ(std::string(field2->desc), "I");
    EXPECT_EQ(std::string(field2->newName), "_2");

    const NameProposal* fieldDo = findProposal(batch, ProposalKind::Field, "a", "do");
    ASSERT_NE(fieldDo, nullptr);
    EXPECT_EQ(std::string(fieldDo->newName), "do_");

    // 合法名与 <init> 不产出：批内共 4 条（2 方法 + 2 字段）。
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "a", "ok"), nullptr);
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "a", "<init>"), nullptr);
    EXPECT_EQ(findProposal(batch, ProposalKind::Field, "a", "a2"), nullptr);
    EXPECT_EQ(batch.size(), 4U);
}

TEST(MjRenamerIllegalIdentifierTest, proposalsAreDeterministicAcrossContexts)
{
    for (int i = 0; i < 2; ++i) {
        model::ResourceContainer container;
        addClass(container, "java/lang/Object.class", fixture::buildBareObject());
        {
            const std::string members = fixture::voidMethod("public", "<init>", "()V")
                                        + "  .method public 2 ()V {\n"
                                          "    code: { return }\n"
                                          "  }\n";
            addClass(container, "a.class",
                     fixture::assembleClass("a", "java/lang/Object", members));
        }
        auto proposals = proposeOf(container);
        ASSERT_TRUE(proposals.is_ok());
        const auto batch = std::move(proposals).unwrap();
        ASSERT_EQ(batch.size(), 1U);
        EXPECT_EQ(std::string(batch[0].newName), "_2");
    }
}

// ── 拒绝形状：反射触碰面 ──

TEST(MjRenamerIllegalIdentifierTest, reflectionTouchedIllegalNameIsNotProposed)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    {
        const std::string members = fixture::voidMethod("public", "<init>", "()V")
                                    + "  .field public 2 I\n"
                                      + fixture::voidMethod("public", "2", "()V");
        addClass(container, "a.class",
                 fixture::assembleClass("a", "java/lang/Object", members));
    }
    // 反射窗点 method "2" 与 field "2"：两者都被反射触碰，均不产出。
    addClass(container, "sample/ReflectUser.class",
             buildReflectUser("a", "2", "2"));

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "a", "2"), nullptr);
    EXPECT_EQ(findProposal(batch, ProposalKind::Field, "a", "2"), nullptr);
    EXPECT_TRUE(batch.empty());
}

// ── 引擎端到端：兜底名落 plan；证据建议同槽让位 ──

TEST(MjRenamerIllegalIdentifierTest, engineAppliesSanitizerAndEvidenceWinsSameSlot)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    {
        // 方法 "2" 带特征 API 证据窗（证据 provider 提议，confidence 高于兜底
        // 0.2，同槽裁决证据赢）；方法 "do" 无证据（兜底名生效）。
        const std::string members =
            fixture::voidMethod("public", "<init>", "()V")
            + "  .method public 2 ()V {\n"
              "    code: {\n"
              "      invokestatic sample/Reader.open ()V\n"
              "      invokestatic sample/Reader.openStream ()V\n"
              "      return\n"
              "    }\n"
              "  }\n"
              "  .method public do ()V {\n"
              "    code: { return }\n"
              "  }\n";
        addClass(container, "a.class", fixture::assembleClass("a", "java/lang/Object", members));
    }

    EvidenceNameProviderConfig evidenceCfg;
    EvidenceNameProvider      evidence(evidenceCfg);
    IllegalIdentifierNameProvider sanitizer;
    RenamerEngine             engine;
    RenamerOptions            options;   // plan-only
    auto providers = std::vector<NameProvider*>{&evidence, &sanitizer};
    const auto result = engine.run(container, providers, options);

    ASSERT_TRUE(result.ok);
    // 证据赢同槽："2" → 证据名（openStream），不是兜底 _2。
    ASSERT_NE(result.plan.findMethod("a", "2", "()V"), nullptr);
    EXPECT_EQ(result.plan.findMethod("a", "2", "()V")->newName, "openStream");
    // 无证据的关键字名走兜底。
    ASSERT_NE(result.plan.findMethod("a", "do", "()V"), nullptr);
    EXPECT_EQ(result.plan.findMethod("a", "do", "()V")->newName, "do_");
}

}   // namespace mjbase::renamer

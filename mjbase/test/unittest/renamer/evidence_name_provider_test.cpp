/// @file        evidence_name_provider_test.cpp
/// @brief       EvidenceNameProvider 单测 + 引擎端到端（建议 → 应用 → 映射）：
///              正面（类/方法/字段建议、override 闭包整组同改、Tiny-V2 往返、
///              拒因流水）与拒绝形状（真实名/库前缀/证据不足、反射字符串、
///              反射成员查找、闭包阻断、继承别名槽阻断、确定性）。
///
/// 夹具纪律：类字节一律 jasm 文本装配（renamer_fixture 同款 JvmJasmService）。
/// 反射事实经 ldc 类常量/字符串 + getDeclaredMethod/getDeclaredField 调用窗
/// 产出（ReferenceIndex build 内建别名分析消费）。
#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "jbc/core/class_file.hpp"
#include "jbc/core/reader.hpp"
#include "libca/core/tag_cast.hpp"

#include "mjbase/mapping/mapping_format_registry.hpp"
#include "mjbase/model/resource_container.hpp"
#include "mjbase/model/resource_model.hpp"
#include "mjbase/renamer/evidence_name_provider.hpp"
#include "mjbase/renamer/rename_engine.hpp"

#include "renamer_fixture.hpp"

namespace mjbase::renamer {

namespace {

namespace fixture = renamer::test_support;

/// 正面夹具类 a：短名类 + 特征 API 调用窗（特征类不进容器，避免撞名空间）。
/// 字段 b/e 同型（同建议新名 → 引擎同 target 裁决），字段 g 换型。
std::vector<ca::u8> buildEvidenceTargetA()
{
    const std::string members =
        "  .field public b Lsample/Reader;\n"
        "  .field public e Lsample/Reader;\n"
        "  .field public g Lsample/ReaderConfig;\n"
        + fixture::voidMethod("public", "<init>", "()V")
        + "  .method public c ()V {\n"
          "    code: {\n"
          "      invokestatic sample/Reader.open ()V\n"
          "      return\n"
          "    }\n"
          "  }\n"
        + "  .method public d ()V {\n"
          "    code: {\n"
          "      invokestatic sample/Reader.open ()V\n"
          "      invokestatic sample/Reader.openStream ()V\n"
          "      return\n"
          "    }\n"
          "  }\n";
    return fixture::assembleClass("a", "java/lang/Object", members);
}

/// 反射用户类：forName("t.U") 字符串 + getDeclaredMethod/getDeclaredField 常量
/// 查找窗（成员名与类名由用例文本指定）。
std::vector<ca::u8> buildReflectUser(const std::string& methodOwnerInternal,
                                     const std::string& methodName,
                                     const std::string& fieldName)
{
    const std::string members =
        "  .method public probe ()V {\n"
        "    code: {\n"
        "      ldc L" + methodOwnerInternal + ";\n"
        "      ldc \"" + methodName + "\"\n"
        "      aconst_null\n"
        "      invokevirtual java/lang/Class.getDeclaredMethod "
        "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;\n"
        "      pop\n"
        "      ldc L" + methodOwnerInternal + ";\n"
        "      ldc \"" + fieldName + "\"\n"
        "      invokevirtual java/lang/Class.getDeclaredField "
        "(Ljava/lang/String;)Ljava/lang/reflect/Field;\n"
        "      pop\n"
        "      return\n"
        "    }\n"
        "  }\n";
    return fixture::assembleClass("sample/ReflectUser", "java/lang/Object", members);
}

/// 反射字符串用户类：Class.forName("t.U") 字符串窗。
std::vector<ca::u8> buildForNameUser(const std::string& dottedName)
{
    const std::string members =
        "  .method public probe ()V {\n"
        "    code: {\n"
        "      ldc \"" + dottedName + "\"\n"
        "      invokestatic java/lang/Class.forName "
        "(Ljava/lang/String;)Ljava/lang/Class;\n"
        "      pop\n"
        "      return\n"
        "    }\n"
        "  }\n";
    return fixture::assembleClass("sample/ForNameUser", "java/lang/Object", members);
}

/// 带方法证据的短名类（n()V 调两个特征 API → 方法建议权重达标）。
std::vector<ca::u8> buildShortClassWithMethodEvidence(const std::string& internalName)
{
    const std::string members =
        fixture::voidMethod("public", "<init>", "()V")
        + "  .method public n ()V {\n"
          "    code: {\n"
          "      invokestatic sample/Reader.open ()V\n"
          "      invokestatic sample/Reader.openStream ()V\n"
          "      return\n"
          "    }\n"
          "  }\n";
    return fixture::assembleClass(internalName, "java/lang/Object", members);
}

/// 把 jasm 字节登记进容器。
void addClass(model::ResourceContainer& container, const std::string& uri,
              const std::vector<ca::u8>& bytes)
{
    container.addResource(uri, std::make_unique<model::ClassResource>(uri, bytes));
}

/// 建上下文 + 跑 provider，返回建议批。
ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String> proposeOf(
    model::ResourceContainer& container, const EvidenceNameProviderConfig& config = {})
{
    auto context = RenameContext::build(container);
    if (context.is_err()) {
        return ca::core::Err(std::move(context).unwrap_err());
    }
    EvidenceNameProvider provider(config);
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

const NameProposal* findClassProposal(const std::vector<NameProposal>& proposals,
                                      std::string_view oldName)
{
    for (const auto& proposal : proposals) {
        if (proposal.kind == ProposalKind::Class && proposal.oldName == oldName) return &proposal;
    }
    return nullptr;
}

/// 容器内 class 资源读回（不可解析即断言失败；静态 keeper 持模型）。
const jbc::core::ClassFile& readBack(model::ResourceContainer& container, const char* uri)
{
    static std::unique_ptr<jbc::core::ClassFile> keeper;
    auto* resource = container.getResource(uri);
    EXPECT_NE(resource, nullptr);
    auto* cls = ca::core::tag_cast::cast<model::ClassResource>(resource);
    EXPECT_NE(cls, nullptr);
    keeper = nullptr;
    if (cls != nullptr) {
        auto read = jbc::core::readClass(jbc::core::ByteView(cls->get()));
        EXPECT_TRUE(read.is_ok());
        if (read.is_ok()) keeper = std::move(read).unwrap().file;
    }
    return *keeper;
}

bool declaresField(const jbc::core::ClassFile& cf, std::string_view name)
{
    for (const auto& field : cf.fields) {
        if (cf.cp.utf8Equals(field.nameCp, name)) return true;
    }
    return false;
}

bool declaresMethod(const jbc::core::ClassFile& cf, std::string_view name)
{
    for (const auto& method : cf.methods) {
        if (cf.cp.utf8Equals(method.nameCp, name)) return true;
    }
    return false;
}

/// 正面夹具容器（Object + a），供多处复用。
struct PositiveFixture
{
    model::ResourceContainer container;

    PositiveFixture()
    {
        addClass(container, "java/lang/Object.class", fixture::buildBareObject());
        addClass(container, "a.class", buildEvidenceTargetA());
    }
};

}   // namespace

// ── 正面：证据驱动的类/方法/字段建议 ──

TEST(MjRenamerEvidenceTest, proposesClassFieldMethodNamesFromReferenceEvidence)
{
    PositiveFixture fixture;
    auto            proposals = proposeOf(fixture.container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();

    // 类建议：a → ReaderOpen（token Reader/open 频次并列第一，字典序决胜）。
    const NameProposal* classA = findClassProposal(batch, "a");
    ASSERT_NE(classA, nullptr);
    EXPECT_EQ(std::string(classA->newName), "ReaderOpen");
    EXPECT_DOUBLE_EQ(classA->confidence, 0.70);   // 0.5 + 0.05 * weight(4)
    EXPECT_FALSE(classA->rationale.empty());
    EXPECT_EQ(std::string(classA->evidence), "Reader:2,open:2 (weight=4)");

    // 方法建议：d 调两个特征 API（open/openStream → token open 频次 2 达标）；
    // c 只调一个 API（权重 1 < 2，低置信不提议）。
    const NameProposal* methodD = findProposal(batch, ProposalKind::Method, "a", "d");
    ASSERT_NE(methodD, nullptr);
    EXPECT_EQ(std::string(methodD->desc), "()V");
    EXPECT_EQ(std::string(methodD->newName), "openStream");
    EXPECT_DOUBLE_EQ(methodD->confidence, 0.55);   // 0.4 + 0.05 * weight(3)
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "a", "c"), nullptr);

    // 字段建议：字段类型 token 优先（b/e → reader；g → readerConfig）。
    const NameProposal* fieldB = findProposal(batch, ProposalKind::Field, "a", "b");
    ASSERT_NE(fieldB, nullptr);
    EXPECT_EQ(std::string(fieldB->desc), "Lsample/Reader;");
    EXPECT_EQ(std::string(fieldB->newName), "reader");
    const NameProposal* fieldE = findProposal(batch, ProposalKind::Field, "a", "e");
    ASSERT_NE(fieldE, nullptr);
    EXPECT_EQ(std::string(fieldE->newName), "reader");
    const NameProposal* fieldG = findProposal(batch, ProposalKind::Field, "a", "g");
    ASSERT_NE(fieldG, nullptr);
    EXPECT_EQ(std::string(fieldG->desc), "Lsample/ReaderConfig;");
    EXPECT_EQ(std::string(fieldG->newName), "readerConfig");

    // 批内共 5 条建议：1 类 + 1 方法 + 3 字段（<init> 豁免不产出）。
    EXPECT_EQ(batch.size(), 5U);
}

TEST(MjRenamerEvidenceTest, proposalsAreDeterministicAcrossContexts)
{
    PositiveFixture fixture;
    auto            first  = proposeOf(fixture.container);
    auto            second = proposeOf(fixture.container);
    ASSERT_TRUE(first.is_ok());
    ASSERT_TRUE(second.is_ok());
    const auto left  = std::move(first).unwrap();
    const auto right = std::move(second).unwrap();

    ASSERT_EQ(left.size(), right.size());
    for (ca::usize i = 0; i < left.size(); ++i) {
        EXPECT_EQ(left[i].kind, right[i].kind);
        EXPECT_EQ(left[i].owner, right[i].owner);
        EXPECT_EQ(left[i].oldName, right[i].oldName);
        EXPECT_EQ(left[i].desc, right[i].desc);
        EXPECT_EQ(left[i].newName, right[i].newName);
        EXPECT_DOUBLE_EQ(left[i].confidence, right[i].confidence);
    }
}

// ── 拒绝形状：真实名 / 库前缀 / 证据不足 ──

TEST(MjRenamerEvidenceTest, skipsRealNamesLibraryPrefixesAndEvidencePoorClasses)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    // 真实名：简单名长度超阈值。
    addClass(container, "sample/LongName.class",
             fixture::assembleClass("sample/LongName", "java/lang/Object",
                                    fixture::voidMethod("public", "<init>", "()V")));
    // 库前缀：短名但命中内建前缀表。
    addClass(container, "javax/q.class",
             fixture::assembleClass("javax/q", "java/lang/Object",
                                    fixture::voidMethod("public", "<init>", "()V")));
    // 证据不足：短名但无任何引用事实。
    addClass(container, "z.class",
             fixture::assembleClass("z", "java/lang/Object",
                                    fixture::voidMethod("public", "<init>", "()V")));

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    EXPECT_TRUE(std::move(proposals).unwrap().empty());
}

// ── 拒绝形状：反射字符串触碰类 ──

TEST(MjRenamerEvidenceTest, reflectionStringBlocksClassRename)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    // t/U：短名 + 强类证据（若非阻断会产出类建议），成员全部长名（成员面不产建议）。
    addClass(container, "t/U.class",
             fixture::assembleClass(
                 "t/U", "java/lang/Object",
                 "  .field public data Lsample/Reader;\n"
                     + fixture::voidMethod("public", "<init>", "()V")
                     + fixture::voidMethod("public", "work", "()V")));
    addClass(container, "sample/ForNameUser.class", buildForNameUser("t.U"));

    // 夹具自检：forName 字符串确实落了 ReflectionString 事实。
    {
        auto contextResult = RenameContext::build(container);
        ASSERT_TRUE(contextResult.is_ok());
        const auto context = std::move(contextResult).unwrap();
        const auto& index = context->references();
        bool        saw   = false;
        for (const auto& ref : index.typeReferencesTo("t/U")) {
            if (ref.kind == mjbase::reference::TypeReferenceKind::ReflectionString) saw = true;
        }
        ASSERT_TRUE(saw);
    }

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();
    // t/U 成员全部长名：整批零建议（类面阻断是唯一撤回点）。
    EXPECT_EQ(findClassProposal(batch, "t/U"), nullptr);
    EXPECT_TRUE(batch.empty());
}

// ── 拒绝形状：反射成员查找触碰字段/方法 ──

TEST(MjRenamerEvidenceTest, reflectionLookupBlocksMemberRename)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    // t/V：短名 + 强类证据（类建议不受成员反射事实阻断）；m/f 会被反射查找。
    const std::string members =
        "  .field public f I\n"
        + fixture::voidMethod("public", "<init>", "()V")
        + "  .method public m ()V {\n"
          "    code: {\n"
          "      invokestatic sample/Reader.open ()V\n"
          "      invokestatic sample/Reader.openStream ()V\n"
          "      return\n"
          "    }\n"
          "  }\n";
    addClass(container, "t/V.class", fixture::assembleClass("t/V", "java/lang/Object", members));
    addClass(container, "sample/ReflectUser.class", buildReflectUser("t/V", "m", "f"));

    // 夹具自检：成员查找确实落了 Reflection 事实（desc 经唯一声明匹配补全）。
    {
        auto contextResult = RenameContext::build(container);
        ASSERT_TRUE(contextResult.is_ok());
        const auto context = std::move(contextResult).unwrap();
        const auto& index = context->references();
        ASSERT_FALSE(index.methodReferencesTo("t/V", "m", "()V").empty());
        EXPECT_EQ(index.methodReferencesTo("t/V", "m", "()V").front().kind,
                  mjbase::reference::MethodReferenceKind::Reflection);
        ASSERT_FALSE(index.fieldReferencesTo("t/V", "f", "I").empty());
        EXPECT_EQ(index.fieldReferencesTo("t/V", "f", "I").front().kind,
                  mjbase::reference::FieldReferenceKind::Reflection);
    }

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();
    // 成员面全阻断。
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "t/V", "m"), nullptr);
    EXPECT_EQ(findProposal(batch, ProposalKind::Field, "t/V", "f"), nullptr);
    // 类面不受成员反射事实阻断（反射字符串未触碰 t/V）。
    const NameProposal* classV = findClassProposal(batch, "t/V");
    ASSERT_NE(classV, nullptr);
    EXPECT_EQ(std::string(classV->newName), "t/OpenReader");
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "sample/ReflectUser", "probe"), nullptr);
}

// ── 拒绝形状：override 闭包整组阻断 ──

TEST(MjRenamerEvidenceTest, reflectionOnClosureMemberSuppressesFamilyRename)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    addClass(container, "t/P.class", buildShortClassWithMethodEvidence("t/P"));
    // t/Q 重声明 n（与 P.n 同 override 组件）。
    addClass(container, "t/Q.class",
             fixture::assembleClass("t/Q", "t/P",
                                    fixture::voidMethod("public", "<init>", "()V")
                                        + fixture::voidMethod("public", "n", "()V")));
    addClass(container, "sample/ReflectUser.class", buildReflectUser("t/Q", "n", "zz"));

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();
    // 闭包任一成员被反射触碰 → 整组不产出（P.n 主建议与 Q.n 闭包成员同改面）。
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "t/P", "n"), nullptr);
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "t/Q", "n"), nullptr);
}

// ── 拒绝形状：继承别名槽阻断（子类未声明 + 反射事实） ──

TEST(MjRenamerEvidenceTest, reflectionOnInheritingSubclassSuppressesParentRename)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    addClass(container, "t/P.class", buildShortClassWithMethodEvidence("t/P"));
    // t/Q 只继承 n（不声明）；反射查找落在 Q 上 → desc 无法经声明匹配 → 通配阻断。
    addClass(container, "t/Q.class",
             fixture::assembleClass("t/Q", "t/P",
                                    fixture::voidMethod("public", "<init>", "()V")));
    addClass(container, "sample/ReflectUser.class", buildReflectUser("t/Q", "n", "zz"));

    // 夹具自检：Q 上的查找事实为通配 desc（Q 未声明 n）。
    {
        auto contextResult = RenameContext::build(container);
        ASSERT_TRUE(contextResult.is_ok());
        const auto context = std::move(contextResult).unwrap();
        const auto& index = context->references();
        ASSERT_FALSE(index.methodReferencesTo("t/Q", "n", "").empty());
    }

    auto proposals = proposeOf(container);
    ASSERT_TRUE(proposals.is_ok());
    const auto batch = std::move(proposals).unwrap();
    // P.n 本体无反射事实，但应用面的继承别名规则会改写 (Q, n) 槽 → 整条不产出。
    EXPECT_EQ(findProposal(batch, ProposalKind::Method, "t/P", "n"), nullptr);
}

// ── 引擎端到端：建议 → 应用 → 容器一致性 + 映射导出 + 拒因流水 ──

TEST(MjRenamerEvidenceTest, engineAppliesEvidenceProposalsAndKeepsContainerConsistent)
{
    PositiveFixture fixture;
    EvidenceNameProvider  provider;
    RenamerEngine         engine;
    RenamerOptions        options;
    options.planOnly = false;

    std::vector<NameProvider*> providers = {&provider};
    const auto                 result    = engine.run(fixture.container, providers, options);
    ASSERT_TRUE(result.ok) << std::string(std::string_view(result.error));
    EXPECT_TRUE(result.applied);
    // 接受 4 条建议（类 a + 方法 d + 字段 b/g）；字段 e 与 b 同新名 → Conflict。
    EXPECT_EQ(result.stats.proposed, 5U);
    EXPECT_EQ(result.stats.accepted, 4U);
    EXPECT_EQ(result.stats.rejected, 1U);

    // 类 URI 随改名移动；读回断言成员同步。
    const auto& cf = readBack(fixture.container, "ReaderOpen.class");
    EXPECT_TRUE(declaresField(cf, "reader"));        // b
    EXPECT_TRUE(declaresField(cf, "e"));             // 同 target 裁决败者保持原名
    EXPECT_TRUE(declaresField(cf, "readerConfig"));  // g
    EXPECT_TRUE(declaresMethod(cf, "c"));            // 证据不足未提议
    EXPECT_TRUE(declaresMethod(cf, "openStream"));   // d
    EXPECT_FALSE(declaresMethod(cf, "d"));
    EXPECT_EQ(fixture.container.getResource("a.class"), nullptr);
}

TEST(MjRenamerEvidenceTest, engineExportsTinyV2RoundtripAndRejectionLedger)
{
    PositiveFixture fixture;
    EvidenceNameProvider  provider;
    RenamerEngine         engine;
    RenamerOptions        options;   // 默认 plan-only：容器零写入

    std::vector<NameProvider*> providers = {&provider};
    const auto                 result    = engine.run(fixture.container, providers, options);
    ASSERT_TRUE(result.ok);

    mapping::MappingFormatRegistry registry = mapping::MappingFormatRegistry::withStandardFormats();
    auto                           exported = result.record.exportMapping("Tiny-V2", registry);
    ASSERT_TRUE(exported.is_ok());
    const auto text = std::move(exported).unwrap();
    auto       reparsedResult =
        registry.parse(ca::str::Utf8StringRef::from_cstr("Tiny-V2"), text.ref());
    ASSERT_TRUE(reparsedResult.is_ok());
    auto reparsed = std::move(reparsedResult).unwrap();

    EXPECT_EQ(reparsed
                  .getMappedClassName(ca::str::Utf8StringRef::from_cstr("a"))
                  .to_std_string(),
              "ReaderOpen");
    EXPECT_EQ(reparsed
                  .getMappedFieldName(ca::str::Utf8StringRef::from_cstr("a"),
                                      ca::str::Utf8StringRef::from_cstr("b"),
                                      ca::str::Utf8StringRef::from_cstr("Lsample/Reader;"))
                  .to_std_string(),
              "reader");
    EXPECT_EQ(reparsed
                  .getMappedFieldName(ca::str::Utf8StringRef::from_cstr("a"),
                                      ca::str::Utf8StringRef::from_cstr("g"),
                                      ca::str::Utf8StringRef::from_cstr("Lsample/ReaderConfig;"))
                  .to_std_string(),
              "readerConfig");
    EXPECT_EQ(reparsed
                  .getMappedMethodName(ca::str::Utf8StringRef::from_cstr("a"),
                                       ca::str::Utf8StringRef::from_cstr("d"),
                                       ca::str::Utf8StringRef::from_cstr("()V"))
                  .to_std_string(),
              "openStream");
    // 被拒流水：同 target 裁决败者带完整建议原文与双侧坐标。
    ASSERT_EQ(result.record.rejected().size(), 1U);
    EXPECT_EQ(result.record.rejected().front().reason, RejectionReason::Conflict);
    EXPECT_EQ(std::string(result.record.rejected().front().proposal.owner), "a");
    EXPECT_EQ(std::string(result.record.rejected().front().proposal.oldName), "e");
    EXPECT_EQ(std::string(result.record.rejected().front().proposal.newName), "reader");
    EXPECT_FALSE(result.record.rejected().front().detail.is_empty());
    // 溯源：source 由引擎回填 provider 名，rationale/evidence 透传。
    ASSERT_FALSE(result.record.accepted().empty());
    EXPECT_EQ(result.record.accepted().front().source, "evidence");
}

// ── 引擎端到端：override 闭包整组同改 ──

TEST(MjRenamerEvidenceTest, engineRenamesOverrideFamilyTogether)
{
    model::ResourceContainer container;
    addClass(container, "java/lang/Object.class", fixture::buildBareObject());
    addClass(container, "t/P.class", buildShortClassWithMethodEvidence("t/P"));
    addClass(container, "t/Q.class",
             fixture::assembleClass("t/Q", "t/P",
                                    fixture::voidMethod("public", "<init>", "()V")
                                        + fixture::voidMethod("public", "n", "()V")));

    EvidenceNameProvider provider;
    RenamerEngine        engine;
    RenamerOptions       options;
    options.planOnly = false;

    std::vector<NameProvider*> providers = {&provider};
    const auto                 result    = engine.run(container, providers, options);
    ASSERT_TRUE(result.ok) << std::string(std::string_view(result.error));

    // 批内建议 = 类 t/P（强证据 → t/OpenReader）+ 方法 P.n；Q.n 由闭包展开。
    EXPECT_EQ(result.stats.proposed, 2U);
    EXPECT_EQ(result.stats.accepted, 2U);
    // 闭包成员带 fromClosure 标记，与主建议同新名（P.n 证据组合 openStream）。
    bool sawPrimary  = false;
    bool sawClosure  = false;
    for (const auto& change : result.record.accepted()) {
        if (change.kind != ProposalKind::Method) continue;
        if (change.oldName != "n") continue;
        EXPECT_EQ(std::string(change.newName), "openStream");
        if (change.fromClosure) {
            sawClosure = true;
            EXPECT_EQ(std::string(change.owner), "t/Q");
        }
        else {
            sawPrimary = true;
            EXPECT_EQ(std::string(change.owner), "t/P");
        }
    }
    EXPECT_TRUE(sawPrimary);
    EXPECT_TRUE(sawClosure);

    // 读回：t/P 类改名后 URI 随移，两个类文件都声明新名、都不再声明旧名。
    {
        const auto& pf = readBack(container, "t/OpenReader.class");
        EXPECT_FALSE(declaresMethod(pf, "n"));
        EXPECT_TRUE(declaresMethod(pf, "openStream"));
    }
    {
        const auto& qf = readBack(container, "t/Q.class");
        EXPECT_FALSE(declaresMethod(qf, "n"));
        EXPECT_TRUE(declaresMethod(qf, "openStream"));
    }
}

}   // namespace mjbase::renamer

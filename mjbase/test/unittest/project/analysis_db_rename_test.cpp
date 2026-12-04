/// @file
/// @brief 重命名引擎单测：覆盖层的单条入口（`renameClass` / `renameMember`）、
///        类名口径（内部名，点分与描述符外壳 fail-loud）与零写入保证。
#include <gtest/gtest.h>

#include "mjbase/project/analysis_db.hpp"
#include "analysis_db_test_util.hpp"

namespace {

using namespace mjbase::project;
using namespace mjbase::project::db_test;

TEST(MjAnalysisDbRenameTest, SingleEntriesWriteOverlayAndRegisterIdentity)
{
    auto db = openOrDie(freshDbPath("rename_single"));

    ASSERT_TRUE(db.renameClass(S("example/Main"), S("example/App")).is_ok());
    ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("example/Main"), S("run"), S("()V"),
                                S("execute"))
                    .is_ok());

    auto classRename = db.findClassRename(S("example/Main"));
    ASSERT_TRUE(classRename.is_ok());
    const auto classRow = std::move(classRename).unwrap();
    ASSERT_TRUE(classRow.has_value());
    EXPECT_EQ("example/App", classRow->shadow.to_std_string());
    EXPECT_EQ("example/Main", classRow->owner.to_std_string());
    EXPECT_EQ(RenameTargetKind::Class, classRow->target);
    EXPECT_TRUE(classRow->token.is_empty());

    auto memberRename = db.findMemberRename(DbMemberKind::Method, S("example/Main"), S("run"),
                                            S("()V"));
    ASSERT_TRUE(memberRename.is_ok());
    const auto memberRow = std::move(memberRename).unwrap();
    ASSERT_TRUE(memberRow.has_value());
    EXPECT_EQ("execute", memberRow->shadow.to_std_string());
    EXPECT_EQ(RenameTargetKind::Member, memberRow->target);

    // 覆盖先于导入写入时，身份随之登记：类与成员都查得到事实行。
    EXPECT_TRUE(db.findClass(S("example/Main")).is_ok());
    auto registered = db.findClass(S("example/Main"));
    ASSERT_TRUE(registered.is_ok());
    EXPECT_TRUE(std::move(registered).unwrap().has_value());
    auto members = db.listMembers(S("example/Main"));
    ASSERT_TRUE(members.is_ok());
    EXPECT_EQ(1u, std::move(members).unwrap().size());
}

TEST(MjAnalysisDbRenameTest, SingleEntryOverwritesAndLeavesOtherRows)
{
    auto db = openOrDie(freshDbPath("rename_overwrite"));

    ASSERT_TRUE(db.renameClass(S("a/A"), S("A_one")).is_ok());
    ASSERT_TRUE(db.renameClass(S("b/B"), S("B_one")).is_ok());
    ASSERT_TRUE(db.renameClass(S("a/A"), S("A_two")).is_ok());

    auto listed = db.listRenames();
    ASSERT_TRUE(listed.is_ok());
    const auto rows = std::move(listed).unwrap();
    ASSERT_EQ(2u, rows.size());
    EXPECT_EQ("A_two", rows[0].shadow.to_std_string());
    EXPECT_EQ("B_one", rows[1].shadow.to_std_string());

    bool cleared = false;
    auto clearResult = db.clearClassRename(S("a/A"));
    ASSERT_TRUE(clearResult.is_ok());
    cleared = std::move(clearResult).unwrap();
    EXPECT_TRUE(cleared);
    auto again = db.clearClassRename(S("a/A"));
    ASSERT_TRUE(again.is_ok());
    EXPECT_FALSE(std::move(again).unwrap());
}

TEST(MjAnalysisDbRenameTest, SingleEntryTokenConflictsAreRejected)
{
    auto db = openOrDie(freshDbPath("rename_token"));

    ASSERT_TRUE(db.renameClass(S("a/A"), S("A_one"), S("deadbeef")).is_ok());
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("b/B"), S("B_one"), S("deadbeef"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameMember(DbMemberKind::Field, S("a/A"), S("x"), S("I"),
                                            S("X"), S("DEADBEEF"))));

    // 冲突与非法 token 都不落行。
    auto listed = db.listRenames();
    ASSERT_TRUE(listed.is_ok());
    EXPECT_EQ(1u, std::move(listed).unwrap().size());
}

TEST(MjAnalysisDbRenameTest, DottedAndDescriptorNamesAreRejectedWithoutWriting)
{
    auto db = openOrDie(freshDbPath("rename_name_convention"));
    ASSERT_TRUE(db.renameClass(S("example/Main"), S("example/App")).is_ok());

    // 原名：点分写法与描述符外壳都不是内部名。
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("example.Main"), S("Main2"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("Lexample/Main;"), S("Main2"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("[Lexample/Main;"), S("Main2"))));
    // 新名同口径。
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("example/Other"), S("example.Other2"))));
    // 成员入口的 owner、读入口与撤销入口一律同口径。
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameMember(DbMemberKind::Method, S("example.Main"), S("run"),
                                            S("()V"), S("execute"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.findClassRename(S("example.Main"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.clearClassRename(S("example.Main"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.findMemberRename(DbMemberKind::Method, S("example.Main"),
                                                S("run"), S("()V"))));

    // 批量入口：一条非法整批不写。
    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("example/Live", "Live2"));
    records.push_back(classRecord("example.Dotted", "Dotted2"));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.setRenames(records)));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.replaceRenames(records)));
    auto listed = db.listRenames();
    ASSERT_TRUE(listed.is_ok());
    const auto rows = std::move(listed).unwrap();
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ("example/Main", rows[0].owner.to_std_string());

    // 真改名同步同口径。
    DbIdentityRename spec;
    spec.target  = RenameTargetKind::Class;
    spec.name    = Utf8String::from_cstr("example.Main");
    spec.newName = Utf8String::from_cstr("example/App2");
    std::vector<DbIdentityRename> specs;
    specs.push_back(std::move(spec));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.migrateIdentities(std::move(specs))));

    // 点分名从未被登记成幽灵身份。
    auto classes = db.listClasses();
    ASSERT_TRUE(classes.is_ok());
    const auto names = std::move(classes).unwrap();
    ASSERT_EQ(1u, names.size());
    EXPECT_EQ("example/Main", names[0].internalName.to_std_string());
}

}   // namespace

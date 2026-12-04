/// @file
/// @brief AnalysisDb 基础层：建库/重开、稳定身份上的重命名覆盖、token 约束、
///         只读拒写、原子替换与非法输入零写入、真改名后的身份迁移、
///         版本门对非分析库与异构版本库的拒绝。
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db.hpp"
#include "test_helper.hpp"
#include "analysis_db_test_util.hpp"

using namespace mjbase::project;
using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::db_test;

TEST(MjAnalysisDbTest, CreatesSchemaAndReopensReadOnly)
{
    const auto path = freshDbPath("create");
    {
        auto db = openOrDie(path);
        EXPECT_TRUE(db.isOpen());
        EXPECT_FALSE(db.isReadOnly());
        EXPECT_EQ(kAnalysisDbSchemaVersion, db.schemaVersion());
        EXPECT_TRUE(db.save().is_ok());
        EXPECT_TRUE(db.close().is_ok());
        EXPECT_FALSE(db.isOpen());
    }

    ASSERT_TRUE(std::filesystem::is_regular_file(path));
    EXPECT_FALSE(std::filesystem::exists(path.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(path.string() + "-shm"));

    auto readOnly = openOrDie(path, AnalysisDbOpenMode::ReadOnly);
    EXPECT_TRUE(readOnly.isReadOnly());
    EXPECT_EQ(kAnalysisDbSchemaVersion, readOnly.schemaVersion());
}

TEST(MjAnalysisDbTest, RenamesPersistAcrossReopen)
{
    const auto path = freshDbPath("roundtrip");
    {
        auto db = openOrDie(path);
        ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());
        ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S("()V"),
                                       S("Method_1"), S("00000001"))
                        .is_ok());
        ASSERT_TRUE(db.renameMember(DbMemberKind::Field, S("a/A"), S("run"), S("()V"),
                                       S("Field_1"), S("00000002"))
                        .is_ok());
        EXPECT_TRUE(db.save().is_ok());
    }

    auto reopened = openOrDie(path, AnalysisDbOpenMode::ReadOnly);

    auto classFound = reopened.findClassRename(S("a/A"));
    ASSERT_TRUE(classFound.is_ok());
    auto classRecordValue = std::move(classFound).unwrap();
    ASSERT_TRUE(classRecordValue.has_value());
    EXPECT_EQ("Class_1", classRecordValue->shadow.to_std_string());
    EXPECT_EQ("deadbeef", classRecordValue->token.to_std_string());
    EXPECT_EQ("a/A", classRecordValue->owner.to_std_string());
    EXPECT_FALSE(classRecordValue->updatedAt.is_empty());

    auto methodFound = reopened.findMemberRename(DbMemberKind::Method, S("a/A"), S("run"), S("()V"));
    ASSERT_TRUE(methodFound.is_ok());
    auto methodRecordValue = std::move(methodFound).unwrap();
    ASSERT_TRUE(methodRecordValue.has_value());
    EXPECT_EQ(DbMemberKind::Method, methodRecordValue->memberKind);
    EXPECT_EQ("Method_1", methodRecordValue->shadow.to_std_string());

    auto fieldFound = reopened.findMemberRename(DbMemberKind::Field, S("a/A"), S("run"), S("()V"));
    ASSERT_TRUE(fieldFound.is_ok());
    auto fieldRecordValue = std::move(fieldFound).unwrap();
    ASSERT_TRUE(fieldRecordValue.has_value());
    EXPECT_EQ(DbMemberKind::Field, fieldRecordValue->memberKind);
    EXPECT_EQ("Field_1", fieldRecordValue->shadow.to_std_string());

    auto all = reopened.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(3U, std::move(all).unwrap().size());
}

TEST(MjAnalysisDbTest, OverwriteKeepsOneRow)
{
    const auto path = freshDbPath("overwrite");
    auto       db   = openOrDie(path);

    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_2"), S("deadbeef")).is_ok());

    auto found = db.findClassRename(S("a/A"));
    ASSERT_TRUE(found.is_ok());
    auto value = std::move(found).unwrap();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ("Class_2", value->shadow.to_std_string());

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(1U, std::move(all).unwrap().size());
}

TEST(MjAnalysisDbTest, ClearDropsRenameButKeepsIdentityUsable)
{
    const auto path = freshDbPath("clear");
    auto       db   = openOrDie(path);

    ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S("()V"),
                                   S("Method_1"), S("00000001"))
                    .is_ok());

    auto cleared = db.clearMemberRename(DbMemberKind::Method, S("a/A"), S("run"), S("()V"));
    ASSERT_TRUE(cleared.is_ok());
    EXPECT_TRUE(cleared.unwrap());

    auto missing = db.findMemberRename(DbMemberKind::Method, S("a/A"), S("run"), S("()V"));
    ASSERT_TRUE(missing.is_ok());
    EXPECT_FALSE(std::move(missing).unwrap().has_value());

    auto again = db.clearMemberRename(DbMemberKind::Method, S("a/A"), S("run"), S("()V"));
    ASSERT_TRUE(again.is_ok());
    EXPECT_FALSE(again.unwrap());

    EXPECT_TRUE(db.renameClass(S("a/A"), S("Class_1")).is_ok());
    auto classCleared = db.clearClassRename(S("a/A"));
    ASSERT_TRUE(classCleared.is_ok());
    EXPECT_TRUE(classCleared.unwrap());
}

TEST(MjAnalysisDbTest, InvalidArgumentsRejected)
{
    const auto path = freshDbPath("invalid");
    auto       db   = openOrDie(path);

    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S(""), S("Class_1"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("a/A"), S(""))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("a/A"), S("Class_1"), S("DEADBEEF"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("a/A"), S("Class_1"), S("deadbee"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameMember(static_cast<DbMemberKind>(7), S("a/A"), S("run"),
                                               S("()V"), S("Method_1"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S(""),
                                               S("Method_1"))));
    EXPECT_TRUE(db.listRenames().is_ok());
    EXPECT_EQ(0U, db.listRenames().unwrap().size());
}

TEST(MjAnalysisDbTest, DuplicateTokenRejectedWithoutClobbering)
{
    const auto path = freshDbPath("token");
    auto       db   = openOrDie(path);

    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.renameClass(S("b/B"), S("Class_2"), S("deadbeef"))));

    auto found = db.findClassRename(S("a/A"));
    ASSERT_TRUE(found.is_ok());
    auto value = std::move(found).unwrap();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ("Class_1", value->shadow.to_std_string());

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(1U, std::move(all).unwrap().size());
}

TEST(MjAnalysisDbTest, ReplaceRenamesIsAtomicOnValidationFailure)
{
    const auto path = freshDbPath("replace_invalid");
    auto       db   = openOrDie(path);
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1")).is_ok());

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("b/B", "Class_2", "00000001"));
    records.push_back(classRecord("c/C", "Class_3", "00000001"));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.replaceRenames(std::move(records))));

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    auto rows = std::move(all).unwrap();
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("a/A", rows.front().owner.to_std_string());
}

TEST(MjAnalysisDbTest, ReplaceRenamesSwapsAllRows)
{
    const auto path = freshDbPath("replace");
    auto       db   = openOrDie(path);
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1")).is_ok());

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("b/B", "Class_2", "00000001"));
    records.push_back(memberRecord(DbMemberKind::Method, "b/B", "run", "()V", "Method_1",
                                   "00000002"));
    ASSERT_TRUE(db.replaceRenames(std::move(records)).is_ok());

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    auto rows = std::move(all).unwrap();
    ASSERT_EQ(2U, rows.size());
    EXPECT_EQ("b/B", rows[0].owner.to_std_string());
    EXPECT_EQ("b/B", rows[1].owner.to_std_string());

    auto old = db.findClassRename(S("a/A"));
    ASSERT_TRUE(old.is_ok());
    EXPECT_FALSE(std::move(old).unwrap().has_value());
}

TEST(MjAnalysisDbTest, BatchSetRenamesUpsertsWithoutDeletingOthers)
{
    const auto path = freshDbPath("batch_upsert");
    auto       db   = openOrDie(path);

    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("a/A", "Class_1b", "deadbeef"));
    records.push_back(classRecord("b/B", "Class_2", "00000001"));
    records.push_back(
        memberRecord(DbMemberKind::Method, "b/B", "run", "()V", "Method_1", "00000002"));
    ASSERT_TRUE(db.setRenames(std::move(records)).is_ok());

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(3U, std::move(all).unwrap().size());

    auto found = db.findClassRename(S("a/A"));
    ASSERT_TRUE(found.is_ok());
    auto value = std::move(found).unwrap();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ("Class_1b", value->shadow.to_std_string());
}

TEST(MjAnalysisDbTest, BatchSetRenamesIsAtomicOnDuplicateTargets)
{
    const auto path = freshDbPath("batch_duplicate");
    auto       db   = openOrDie(path);
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1")).is_ok());

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("b/B", "Class_2", "00000001"));
    records.push_back(classRecord("b/B", "Class_3", "00000002"));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.setRenames(std::move(records))));

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(1U, std::move(all).unwrap().size());

    auto missing = db.findClassRename(S("b/B"));
    ASSERT_TRUE(missing.is_ok());
    EXPECT_FALSE(std::move(missing).unwrap().has_value());
}

TEST(MjAnalysisDbTest, BatchSetRenamesRollsBackOnTokenConflict)
{
    const auto path = freshDbPath("batch_token_conflict");
    auto       db   = openOrDie(path);
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("b/B", "Class_2", "00000001"));
    records.push_back(classRecord("c/C", "Class_3", "deadbeef"));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.setRenames(std::move(records))));

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    auto rows = std::move(all).unwrap();
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("a/A", rows.front().owner.to_std_string());

    auto missing = db.findClassRename(S("b/B"));
    ASSERT_TRUE(missing.is_ok());
    EXPECT_FALSE(std::move(missing).unwrap().has_value());
}

TEST(MjAnalysisDbTest, MigrateClassIdentityKeepsIdAndOverlayIntact)
{
    const auto path = freshDbPath("migrate_class");
    auto       db   = openOrDie(path);

    DbClassInput input;
    input.internalName = Utf8String::from_cstr("a/A");
    input.superName    = Utf8String::from_cstr("java/lang/Object");
    input.interfaces.push_back(Utf8String::from_cstr("a/I"));
    DbMemberInput run;
    run.kind       = DbMemberKind::Method;
    run.name       = Utf8String::from_cstr("run");
    run.descriptor = Utf8String::from_cstr("(La/A;)V");
    input.members.push_back(std::move(run));
    DbClassInput implementor;
    implementor.internalName = Utf8String::from_cstr("a/Impl");
    implementor.superName    = Utf8String::from_cstr("a/A");
    implementor.interfaces.push_back(Utf8String::from_cstr("a/A"));
    std::vector<DbClassInput> classes;
    classes.push_back(std::move(input));
    classes.push_back(std::move(implementor));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());
    ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S("(La/A;)V"),
                                   S("Method_1"), S("00000001"))
                    .is_ok());

    std::vector<DbIdentityRename> migrations;
    DbIdentityRename             spec;
    spec.target  = RenameTargetKind::Class;
    spec.name    = Utf8String::from_cstr("a/A");
    spec.newName = Utf8String::from_cstr("b/B");
    migrations.push_back(std::move(spec));
    auto migrated = db.migrateIdentities(std::move(migrations));
    ASSERT_TRUE(migrated.is_ok());
    auto stats = std::move(migrated).unwrap();
    EXPECT_EQ(1U, stats.migratedClasses);
    EXPECT_EQ(0U, stats.migratedMembers);
    EXPECT_EQ(0U, stats.skipped);

    //覆盖层按稳定 ID 键控：shadow 与 token 原样，查找键换到新内部名。
    auto overlay = db.findClassRename(S("b/B"));
    ASSERT_TRUE(overlay.is_ok());
    auto record = std::move(overlay).unwrap();
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ("Class_1", record->shadow.to_std_string());
    EXPECT_EQ("deadbeef", record->token.to_std_string());

    auto gone = db.findClassRename(S("a/A"));
    ASSERT_TRUE(gone.is_ok());
    EXPECT_FALSE(std::move(gone).unwrap().has_value());

    //成员行 class_id 不动：owner 键经 join 走新类名，overlay 原样。
    auto memberOverlay =
        db.findMemberRename(DbMemberKind::Method, S("b/B"), S("run"), S("(La/A;)V"));
    ASSERT_TRUE(memberOverlay.is_ok());
    auto memberRecord = std::move(memberOverlay).unwrap();
    ASSERT_TRUE(memberRecord.has_value());
    EXPECT_EQ("Method_1", memberRecord->shadow.to_std_string());
    EXPECT_EQ("00000001", memberRecord->token.to_std_string());

    //名字属性的非规范化副本连带：super_name 与 interfaces 跟随新名。
    auto impl = db.findClass(S("a/Impl"));
    ASSERT_TRUE(impl.is_ok());
    auto implInfo = std::move(impl).unwrap();
    ASSERT_TRUE(implInfo.has_value());
    EXPECT_EQ("b/B", implInfo->superName.to_std_string());
    ASSERT_EQ(1U, implInfo->interfaces.size());
    EXPECT_EQ("b/B", implInfo->interfaces.front().to_std_string());

    //undo 对称：反向规格迁移回去，overlay 仍原样。
    std::vector<DbIdentityRename> revert;
    DbIdentityRename             back;
    back.target  = RenameTargetKind::Class;
    back.name    = Utf8String::from_cstr("b/B");
    back.newName = Utf8String::from_cstr("a/A");
    revert.push_back(std::move(back));
    auto reverted = db.migrateIdentities(std::move(revert));
    ASSERT_TRUE(reverted.is_ok());
    EXPECT_EQ(1U, std::move(reverted).unwrap().migratedClasses);
    auto roundTrip = db.findClassRename(S("a/A"));
    ASSERT_TRUE(roundTrip.is_ok());
    auto roundTripRecord = std::move(roundTrip).unwrap();
    ASSERT_TRUE(roundTripRecord.has_value());
    EXPECT_EQ("Class_1", roundTripRecord->shadow.to_std_string());
    EXPECT_EQ("deadbeef", roundTripRecord->token.to_std_string());
}

TEST(MjAnalysisDbTest, MigrateMemberIdentityKeepsIdAndRewritesDescriptor)
{
    const auto path = freshDbPath("migrate_member");
    auto       db   = openOrDie(path);

    DbClassInput input;
    input.internalName = Utf8String::from_cstr("a/A");
    DbMemberInput run;
    run.kind       = DbMemberKind::Method;
    run.name       = Utf8String::from_cstr("run");
    run.descriptor = Utf8String::from_cstr("(La/Gift;)V");
    input.members.push_back(std::move(run));
    DbMemberInput value;
    value.kind       = DbMemberKind::Field;
    value.name       = Utf8String::from_cstr("value");
    value.descriptor = Utf8String::from_cstr("La/Gift;");
    input.members.push_back(std::move(value));
    std::vector<DbClassInput> classes;
    classes.push_back(std::move(input));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S("(La/Gift;)V"),
                                   S("Method_1"), S("00000001"))
                    .is_ok());
    ASSERT_TRUE(db.renameMember(DbMemberKind::Field, S("a/A"), S("value"), S("La/Gift;"),
                                   S("Field_1"), S("00000002"))
                    .is_ok());

    std::vector<DbIdentityRename> migrations;
    DbIdentityRename             method;
    method.target     = RenameTargetKind::Member;
    method.memberKind = DbMemberKind::Method;
    method.owner      = Utf8String::from_cstr("a/A");
    method.name       = Utf8String::from_cstr("run");
    method.desc       = Utf8String::from_cstr("(La/Gift;)V");
    method.newName    = Utf8String::from_cstr("walk");
    method.newDesc    = Utf8String::from_cstr("(La/Present;)V");
    migrations.push_back(std::move(method));
    DbIdentityRename field;
    field.target     = RenameTargetKind::Member;
    field.memberKind = DbMemberKind::Field;
    field.owner      = Utf8String::from_cstr("a/A");
    field.name       = Utf8String::from_cstr("value");
    field.desc       = Utf8String::from_cstr("La/Gift;");
    field.newName    = Utf8String::from_cstr("payload");
    //newDesc 空 = 保持旧描述符。
    migrations.push_back(std::move(field));
    auto migrated = db.migrateIdentities(std::move(migrations));
    ASSERT_TRUE(migrated.is_ok());
    auto stats = std::move(migrated).unwrap();
    EXPECT_EQ(0U, stats.migratedClasses);
    EXPECT_EQ(2U, stats.migratedMembers);

    auto methodOverlay =
        db.findMemberRename(DbMemberKind::Method, S("a/A"), S("walk"), S("(La/Present;)V"));
    ASSERT_TRUE(methodOverlay.is_ok());
    auto methodRecord = std::move(methodOverlay).unwrap();
    ASSERT_TRUE(methodRecord.has_value());
    EXPECT_EQ("Method_1", methodRecord->shadow.to_std_string());
    EXPECT_EQ("00000001", methodRecord->token.to_std_string());

    auto fieldOverlay =
        db.findMemberRename(DbMemberKind::Field, S("a/A"), S("payload"), S("La/Gift;"));
    ASSERT_TRUE(fieldOverlay.is_ok());
    auto fieldRecord = std::move(fieldOverlay).unwrap();
    ASSERT_TRUE(fieldRecord.has_value());
    EXPECT_EQ("Field_1", fieldRecord->shadow.to_std_string());
}

TEST(MjAnalysisDbTest, MigrateIdentitiesRejectsCollisionAtomically)
{
    const auto path = freshDbPath("migrate_collision");
    auto       db   = openOrDie(path);

    DbClassInput first;
    first.internalName = Utf8String::from_cstr("a/A");
    DbClassInput second;
    second.internalName = Utf8String::from_cstr("b/B");
    std::vector<DbClassInput> classes;
    classes.push_back(std::move(first));
    classes.push_back(std::move(second));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());
    ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1"), S("deadbeef")).is_ok());

    std::vector<DbIdentityRename> migrations;
    DbIdentityRename             spec;
    spec.target  = RenameTargetKind::Class;
    spec.name    = Utf8String::from_cstr("a/A");
    spec.newName = Utf8String::from_cstr("b/B");
    migrations.push_back(std::move(spec));
    auto failed = db.migrateIdentities(std::move(migrations));
    ASSERT_TRUE(failed.is_err());
    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(std::move(failed)));

    //整批回滚：旧身份与 overlay 全部原样。
    auto intact = db.findClassRename(S("a/A"));
    ASSERT_TRUE(intact.is_ok());
    auto record = std::move(intact).unwrap();
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ("Class_1", record->shadow.to_std_string());
}

TEST(MjAnalysisDbTest, MigrateIdentitiesSkipsUnregisteredAndRejectsDuplicates)
{
    const auto path = freshDbPath("migrate_skip");
    auto       db   = openOrDie(path);

    DbClassInput input;
    input.internalName = Utf8String::from_cstr("a/A");
    std::vector<DbClassInput> classes;
    classes.push_back(std::move(input));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    std::vector<DbIdentityRename> migrations;
    DbIdentityRename             absent;
    absent.target  = RenameTargetKind::Class;
    absent.name    = Utf8String::from_cstr("x/X");
    absent.newName = Utf8String::from_cstr("y/Y");
    migrations.push_back(std::move(absent));
    DbIdentityRename present;
    present.target  = RenameTargetKind::Class;
    present.name    = Utf8String::from_cstr("a/A");
    present.newName = Utf8String::from_cstr("a/A2");
    migrations.push_back(std::move(present));
    auto migrated = db.migrateIdentities(std::move(migrations));
    ASSERT_TRUE(migrated.is_ok());
    auto stats = std::move(migrated).unwrap();
    EXPECT_EQ(1U, stats.migratedClasses);
    EXPECT_EQ(1U, stats.skipped);

    auto found = db.findClass(S("a/A2"));
    ASSERT_TRUE(found.is_ok());
    EXPECT_TRUE(std::move(found).unwrap().has_value());

    std::vector<DbIdentityRename> duplicates;
    DbIdentityRename             forward;
    forward.target  = RenameTargetKind::Class;
    forward.name    = Utf8String::from_cstr("a/A2");
    forward.newName = Utf8String::from_cstr("a/A3");
    duplicates.push_back(std::move(forward));
    DbIdentityRename forwardAgain;
    forwardAgain.target  = RenameTargetKind::Class;
    forwardAgain.name    = Utf8String::from_cstr("a/A2");
    forwardAgain.newName = Utf8String::from_cstr("a/A3");
    duplicates.push_back(std::move(forwardAgain));
    auto rejected = db.migrateIdentities(std::move(duplicates));
    ASSERT_TRUE(rejected.is_err());
    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(std::move(rejected)));
}

TEST(MjAnalysisDbTest, BatchSetRenamesHandlesManyRecords)
{
    const auto path = freshDbPath("batch_many");
    auto       db   = openOrDie(path);

    constexpr int               kCount = 2000;
    std::vector<DbRenameRecord> records;
    records.reserve(kCount);
    char owner[32]  = {};
    char shadow[32] = {};
    char token[16]  = {};
    for (int i = 0; i < kCount; ++i) {
        std::snprintf(owner, sizeof(owner), "pkg/C%04d", i);
        std::snprintf(shadow, sizeof(shadow), "Class_%04d", i);
        std::snprintf(token, sizeof(token), "%08x", i);
        records.push_back(classRecord(owner, shadow, token));
    }
    ASSERT_TRUE(db.setRenames(std::move(records)).is_ok());

    auto all = db.listRenames();
    ASSERT_TRUE(all.is_ok());
    EXPECT_EQ(static_cast<ca::usize>(kCount), std::move(all).unwrap().size());
}

TEST(MjAnalysisDbTest, ReverseLookupByShadow)
{
    const auto path = freshDbPath("reverse");
    auto       db   = openOrDie(path);

    ASSERT_TRUE(db.renameClass(S("a/A"), S("Shared"), S("deadbeef")).is_ok());
    ASSERT_TRUE(db.renameClass(S("b/B"), S("Shared"), S("00000001")).is_ok());
    ASSERT_TRUE(db.renameMember(DbMemberKind::Method, S("a/A"), S("run"), S("()V"),
                                   S("Method_1"), S("00000002"))
                    .is_ok());
    ASSERT_TRUE(db.renameMember(DbMemberKind::Field, S("b/B"), S("run"), S("()V"),
                                   S("Field_1"), S("00000003"))
                    .is_ok());

    auto classes = db.findRenamesByShadow(S("Shared"));
    ASSERT_TRUE(classes.is_ok());
    auto classRows = std::move(classes).unwrap();
    ASSERT_EQ(2U, classRows.size());
    EXPECT_EQ(RenameTargetKind::Class, classRows[0].target);
    EXPECT_EQ("a/A", classRows[0].owner.to_std_string());
    EXPECT_EQ("b/B", classRows[1].owner.to_std_string());

    auto methods = db.findRenamesByShadow(S("Method_1"));
    ASSERT_TRUE(methods.is_ok());
    auto methodRows = std::move(methods).unwrap();
    ASSERT_EQ(1U, methodRows.size());
    EXPECT_EQ(RenameTargetKind::Member, methodRows[0].target);
    EXPECT_EQ(DbMemberKind::Method, methodRows[0].memberKind);
    EXPECT_EQ("a/A", methodRows[0].owner.to_std_string());
    EXPECT_EQ("run", methodRows[0].name.to_std_string());
    EXPECT_EQ("()V", methodRows[0].desc.to_std_string());

    auto missing = db.findRenamesByShadow(S("Nope"));
    ASSERT_TRUE(missing.is_ok());
    EXPECT_TRUE(std::move(missing).unwrap().empty());

    std::vector<Utf8StringRef> shadows{S("Shared"), S("Method_1"), S("Field_1")};
    auto                       batch = db.findRenamesByShadows(shadows);
    ASSERT_TRUE(batch.is_ok());
    EXPECT_EQ(4U, std::move(batch).unwrap().size());
}

TEST(MjAnalysisDbTest, ReadOnlyRejectsWrites)
{
    const auto path = freshDbPath("readonly");
    {
        auto db = openOrDie(path);
        ASSERT_TRUE(db.renameClass(S("a/A"), S("Class_1")).is_ok());
        ASSERT_TRUE(db.save().is_ok());
    }

    auto readOnly = openOrDie(path, AnalysisDbOpenMode::ReadOnly);
    EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
              takeErrorKind(readOnly.renameClass(S("b/B"), S("Class_2"))));
    EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
              takeErrorKind(readOnly.clearClassRename(S("a/A"))));

    std::vector<DbRenameRecord> records;
    records.push_back(classRecord("b/B", "Class_2"));
    EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
              takeErrorKind(readOnly.replaceRenames(std::move(records))));

    std::vector<DbRenameRecord> batch;
    batch.push_back(classRecord("b/B", "Class_2"));
    EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
              takeErrorKind(readOnly.setRenames(std::move(batch))));

    auto reverse = readOnly.findRenamesByShadow(S("Class_1"));
    ASSERT_TRUE(reverse.is_ok());
    EXPECT_EQ(1U, std::move(reverse).unwrap().size());
}

TEST(MjAnalysisDbTest, RejectsNonDatabaseFile)
{
    const auto path = freshDbPath("not_a_db");
    {
        std::ofstream out(path, std::ios::binary);
        out << "this is not an sqlite database";
    }

    auto result = AnalysisDb::open(refOf(path.string()));
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(AnalysisDbErrorKind::Open, std::move(result).unwrap_err().kind);
}

TEST(MjAnalysisDbTest, ReadOnlyMissingPathFails)
{
    const auto path = freshDbPath("missing");
    auto       result = AnalysisDb::open(refOf(path.string()), AnalysisDbOpenMode::ReadOnly);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(AnalysisDbErrorKind::Open, std::move(result).unwrap_err().kind);
}

#include "mjbase/project/analysis_db/rename_overlay.hpp"

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/identity.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {

constexpr const char* kUpsertClassSql =
    "INSERT INTO classes(internal_name) VALUES(?1) ON CONFLICT(internal_name) DO NOTHING";
constexpr const char* kSelectClassSql = "SELECT class_id FROM classes WHERE internal_name=?1";
constexpr const char* kUpsertMemberSql =
    "INSERT INTO members(class_id, kind, name, descriptor) VALUES(?1, ?2, ?3, ?4) "
    "ON CONFLICT(class_id, kind, name, descriptor) DO NOTHING";
constexpr const char* kSelectMemberSql =
    "SELECT member_id FROM members WHERE class_id=?1 AND kind=?2 AND name=?3 AND descriptor=?4";
constexpr const char* kUpsertRenameSql =
    "INSERT INTO renames(target_kind, target_id, new_name, token, updated_at, producer_id) "
    "VALUES(?1, ?2, ?3, ?4, ?5, ?6) "
    "ON CONFLICT(target_kind, target_id) DO UPDATE SET "
    "new_name=excluded.new_name, token=excluded.token, updated_at=excluded.updated_at, "
    "producer_id=excluded.producer_id";

constexpr const char* kRenameSelectSql =
    "SELECT r.target_kind, r.new_name, r.token, r.updated_at, "
    "       c.internal_name, m.kind, m.name, m.descriptor, mc.internal_name, r.producer_id "
    "FROM renames r "
    "LEFT JOIN classes c ON r.target_kind=0 AND c.class_id=r.target_id "
    "LEFT JOIN members m ON r.target_kind=1 AND m.member_id=r.target_id "
    "LEFT JOIN classes mc ON m.class_id=mc.class_id ";

constexpr const char* kRenameOrderSql =
    "ORDER BY r.target_kind, COALESCE(c.internal_name, mc.internal_name), "
    "         m.kind, m.name, m.descriptor";

ca::Result<void, AnalysisDbError> validateToken(const ca::str::Utf8StringRef& token)
{
    if (token.is_empty()) return ca::Ok();
    if (token.byte_length() != 8) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "token must be 8 lowercase hex characters"));
    }
    for (ca::usize i = 0; i < token.byte_length(); ++i) {
        const ca::u8 c     = token.data()[i];
        const bool   digit = c >= '0' && c <= '9';
        const bool   lower = c >= 'a' && c <= 'f';
        if (!digit && !lower) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "token must be 8 lowercase hex characters"));
        }
    }
    return ca::Ok();
}

/// @brief 单条覆盖记录的字段校验（批内重复门在 `validateRenameSet`）。
ca::Result<void, AnalysisDbError> validateRenameRecord(const DbRenameRecord& record)
{
    if (record.target == RenameTargetKind::Class) {
        if (!record.name.is_empty() || !record.desc.is_empty()) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Invalid,
                "class rename must not carry a member name or descriptor"));
        }
        if (auto result = validateInternalName(record.owner.ref(), "owner"); result.is_err()) {
            return result;
        }
        if (auto result = validateInternalName(record.shadow.ref(), "new class name");
            result.is_err()) {
            return result;
        }
        return validateToken(record.token.ref());
    }
    if (record.target == RenameTargetKind::Member) {
        if (auto result = validateMemberKind(record.memberKind); result.is_err()) {
            return result;
        }
        if (auto result = validateInternalName(record.owner.ref(), "owner"); result.is_err()) {
            return result;
        }
        if (auto result = validateRequiredText(record.name.ref(), "member name");
            result.is_err()) {
            return result;
        }
        if (auto result = validateRequiredText(record.desc.ref(), "member descriptor");
            result.is_err()) {
            return result;
        }
        if (auto result = validateRequiredText(record.shadow.ref(), "new member name");
            result.is_err()) {
            return result;
        }
        return validateToken(record.token.ref());
    }
    return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "rename target kind is invalid"));
}

/// @brief 整批校验：逐条字段 + 批内目标去重 + 批内非空 token 去重。
ca::Result<void, AnalysisDbError> validateRenameSet(const std::vector<DbRenameRecord>& records)
{
    std::set<std::tuple<int, std::string, int, std::string, std::string>> targets;
    std::set<std::string>                                               tokens;
    for (const auto& record : records) {
        if (auto result = validateRenameRecord(record); result.is_err()) {
            return result;
        }

        std::tuple<int, std::string, int, std::string, std::string> key;
        if (record.target == RenameTargetKind::Class) {
            key = std::make_tuple(static_cast<int>(record.target), record.owner.to_std_string(), 0,
                                  std::string(), std::string());
        }
        else {
            key = std::make_tuple(static_cast<int>(record.target), record.owner.to_std_string(),
                                  static_cast<int>(record.memberKind),
                                  record.name.to_std_string(), record.desc.to_std_string());
        }
        if (!targets.insert(std::move(key)).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "duplicate rename target in batch"));
        }

        if (!record.token.is_empty() && !tokens.insert(record.token.to_std_string()).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "duplicate token in batch"));
        }
    }
    return ca::Ok();
}

/// @brief 视图 → 拥有串（单条入口拼 `DbRenameRecord` 用）。
ca::str::Utf8String owned(const ca::str::Utf8StringRef& text)
{
    if (text.is_empty()) return ca::str::Utf8String();
    return ca::str::Utf8String::from_data_unchecked(text.data(), text.byte_length());
}

/// @brief 批内复用的预编译语句（身份登记 + 覆盖 upsert）。
struct RenameBatchStatements
{
    Statement upsertClass;
    Statement selectClass;
    Statement upsertMember;
    Statement selectMember;
    Statement upsertRename;
};

ca::Result<RenameBatchStatements, AnalysisDbError> prepareRenameBatch(sqlite3* db)
{
    RenameBatchStatements statements;

    auto upsertClass = prepare(db, kUpsertClassSql);
    if (upsertClass.is_err()) return errorOf(std::move(upsertClass));
    statements.upsertClass = std::move(upsertClass).unwrap();

    auto selectClass = prepare(db, kSelectClassSql);
    if (selectClass.is_err()) return errorOf(std::move(selectClass));
    statements.selectClass = std::move(selectClass).unwrap();

    auto upsertMember = prepare(db, kUpsertMemberSql);
    if (upsertMember.is_err()) return errorOf(std::move(upsertMember));
    statements.upsertMember = std::move(upsertMember).unwrap();

    auto selectMember = prepare(db, kSelectMemberSql);
    if (selectMember.is_err()) return errorOf(std::move(selectMember));
    statements.selectMember = std::move(selectMember).unwrap();

    auto upsertRename = prepare(db, kUpsertRenameSql);
    if (upsertRename.is_err()) return errorOf(std::move(upsertRename));
    statements.upsertRename = std::move(upsertRename).unwrap();

    return ca::Ok(std::move(statements));
}

/// @brief 读单行单列 id 并复位语句；登记后查不到行说明库内自相矛盾。
ca::Result<ca::i64, AnalysisDbError> takeIdRow(sqlite3* db, Statement& statement,
                                               const char* what)
{
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Sqlite,
                                 std::string(what) + " identity vanished after registration"));
    }
    const ca::i64 id = sqlite3_column_int64(statement.raw, 0);
    resetStatement(statement);
    return ca::Ok(id);
}

/// @brief 登记类身份（已登记则命中既有行），返回 class_id。
ca::Result<ca::i64, AnalysisDbError> ensureClassId(sqlite3*                      db,
                                                   RenameBatchStatements&        batch,
                                                   const ca::str::Utf8StringRef& owner)
{
    if (auto result = bindText(db, batch.upsertClass.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto inserted = step(db, batch.upsertClass.raw);
    if (inserted.is_err()) return errorOf(std::move(inserted));
    resetStatement(batch.upsertClass);

    if (auto result = bindText(db, batch.selectClass.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    return takeIdRow(db, batch.selectClass, "class");
}

/// @brief 登记成员身份（已登记则命中既有行），返回 member_id。
ca::Result<ca::i64, AnalysisDbError> ensureMemberId(sqlite3*                      db,
                                                    RenameBatchStatements&        batch,
                                                    ca::i64                       classId,
                                                    DbMemberKind                  kind,
                                                    const ca::str::Utf8StringRef& name,
                                                    const ca::str::Utf8StringRef& desc)
{
    if (auto result = bindInt(db, batch.upsertMember.raw, 1, classId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, batch.upsertMember.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, batch.upsertMember.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, batch.upsertMember.raw, 4, desc); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto inserted = step(db, batch.upsertMember.raw);
    if (inserted.is_err()) return errorOf(std::move(inserted));
    resetStatement(batch.upsertMember);

    if (auto result = bindInt(db, batch.selectMember.raw, 1, classId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, batch.selectMember.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, batch.selectMember.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, batch.selectMember.raw, 4, desc); result.is_err()) {
        return errorOf(std::move(result));
    }
    return takeIdRow(db, batch.selectMember, "member");
}

/// @brief 批量写入已校验的覆盖记录；调用方负责事务边界。
///
/// 语句在批内预编译复用，class_id 按 owner 缓存——这是批量重命名的热路径，
/// 不要退回逐条 prepare。@p producerId 对全部行盖章（0 = 匿名，落 NULL）。
ca::Result<void, AnalysisDbError> applyRenameBatch(sqlite3*                          db,
                                                   const std::vector<DbRenameRecord>& records,
                                                   ca::i64 producerId)
{
    auto preparedBatch = prepareRenameBatch(db);
    if (preparedBatch.is_err()) return errorOf(std::move(preparedBatch));
    auto batch = std::move(preparedBatch).unwrap();

    std::unordered_map<std::string_view, ca::i64> classIds;
    const std::string                            updatedAt = nowIso8601();

    for (const auto& record : records) {
        const ca::str::Utf8StringRef owner(record.owner);

        ca::i64 classId = 0;
        if (const auto it = classIds.find(std::string_view(owner)); it != classIds.end()) {
            classId = it->second;
        }
        else {
            auto resolved = ensureClassId(db, batch, owner);
            if (resolved.is_err()) return errorOf(std::move(resolved));
            classId = resolved.unwrap();
            classIds.emplace(std::string_view(owner), classId);
        }

        ca::i64 targetId = classId;
        if (record.target == RenameTargetKind::Member) {
            auto resolved = ensureMemberId(db, batch, classId, record.memberKind,
                                           ca::str::Utf8StringRef(record.name),
                                           ca::str::Utf8StringRef(record.desc));
            if (resolved.is_err()) return errorOf(std::move(resolved));
            targetId = resolved.unwrap();
        }

        if (auto result =
                bindInt(db, batch.upsertRename.raw, 1, static_cast<ca::i64>(record.target));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, batch.upsertRename.raw, 2, targetId); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result =
                bindText(db, batch.upsertRename.raw, 3, ca::str::Utf8StringRef(record.shadow));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindOptionalText(db, batch.upsertRename.raw, 4,
                                           ca::str::Utf8StringRef(record.token));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(db, batch.upsertRename.raw, 5,
                                   ca::str::Utf8StringRef::from_string_view(updatedAt));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = producerId > 0 ? bindInt(db, batch.upsertRename.raw, 6, producerId)
                                         : bindNull(db, batch.upsertRename.raw, 6);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto upserted = step(db, batch.upsertRename.raw);
        if (upserted.is_err()) return errorOf(std::move(upserted));
        resetStatement(batch.upsertRename);
    }
    return ca::Ok();
}

ca::Result<DbRenameRecord, AnalysisDbError> readRenameRow(sqlite3_stmt* statement)
{
    DbRenameRecord record;
    record.shadow     = utf8Column(statement, 1);
    record.token      = utf8Column(statement, 2);
    record.updatedAt  = utf8Column(statement, 3);
    record.producerId = sqlite3_column_int64(statement, 9);

    const ca::i64 targetKind = sqlite3_column_int64(statement, 0);
    if (targetKind == static_cast<ca::i64>(RenameTargetKind::Class)) {
        record.target = RenameTargetKind::Class;
        record.owner  = utf8Column(statement, 4);
    }
    else if (targetKind == static_cast<ca::i64>(RenameTargetKind::Member)) {
        record.target     = RenameTargetKind::Member;
        record.memberKind = static_cast<DbMemberKind>(sqlite3_column_int(statement, 5));
        record.name       = utf8Column(statement, 6);
        record.desc       = utf8Column(statement, 7);
        record.owner      = utf8Column(statement, 8);
    }
    else {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "renames row has an unknown target kind"));
    }
    return ca::Ok(std::move(record));
}

}   // namespace

ca::Result<void, AnalysisDbError> RenameOverlay::renameClass(
    const ca::str::Utf8StringRef& className, const ca::str::Utf8StringRef& newName,
    const ca::str::Utf8StringRef& token, ca::i64 producerId)
{
    DbRenameRecord record;
    record.target = RenameTargetKind::Class;
    record.owner  = owned(className);
    record.shadow = owned(newName);
    record.token  = owned(token);

    std::vector<DbRenameRecord> records;
    records.push_back(std::move(record));
    return setRenames(records, producerId);
}

ca::Result<void, AnalysisDbError> RenameOverlay::renameMember(
    DbMemberKind kind, const ca::str::Utf8StringRef& className, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor, const ca::str::Utf8StringRef& newName,
    const ca::str::Utf8StringRef& token, ca::i64 producerId)
{
    DbRenameRecord record;
    record.target     = RenameTargetKind::Member;
    record.memberKind = kind;
    record.owner      = owned(className);
    record.name       = owned(name);
    record.desc       = owned(descriptor);
    record.shadow     = owned(newName);
    record.token      = owned(token);

    std::vector<DbRenameRecord> records;
    records.push_back(std::move(record));
    return setRenames(records, producerId);
}

ca::Result<void, AnalysisDbError> RenameOverlay::setRenames(
    const std::vector<DbRenameRecord>& records, ca::i64 producerId)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRenameSet(records); result.is_err()) {
        return result;
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    if (auto result = validateRegisteredProducer(handle(), producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = applyRenameBatch(handle(), records, producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    return txn.commit();
}

ca::Result<void, AnalysisDbError> RenameOverlay::replaceRenames(
    const std::vector<DbRenameRecord>& records, ca::i64 producerId)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRenameSet(records); result.is_err()) {
        return result;
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    if (auto result = validateRegisteredProducer(handle(), producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = exec(handle(), "DELETE FROM renames"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = applyRenameBatch(handle(), records, producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    return txn.commit();
}

ca::Result<bool, AnalysisDbError> RenameOverlay::clearClassRename(
    const ca::str::Utf8StringRef& className)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateInternalName(className, "owner"); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto classId = classIdByName(handle(), className);
    if (classId.is_err()) return errorOf(std::move(classId));
    if (classId.unwrap() == 0) return ca::Ok(false);

    auto prepared = prepare(handle(), "DELETE FROM renames WHERE target_kind=?1 AND target_id=?2");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result =
            bindInt(handle(), statement.raw, 1, static_cast<ca::i64>(RenameTargetKind::Class));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, classId.unwrap()); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto done = step(handle(), statement.raw);
    if (done.is_err()) return errorOf(std::move(done));
    return ca::Ok(sqlite3_changes(handle()) > 0);
}

ca::Result<bool, AnalysisDbError> RenameOverlay::clearMemberRename(
    DbMemberKind kind, const ca::str::Utf8StringRef& className, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateMemberKind(kind); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateInternalName(className, "owner"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(name, "member name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(descriptor, "member descriptor"); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto memberId = memberIdByName(handle(), kind, className, name, descriptor);
    if (memberId.is_err()) return errorOf(std::move(memberId));
    if (memberId.unwrap() == 0) return ca::Ok(false);

    auto prepared = prepare(handle(), "DELETE FROM renames WHERE target_kind=?1 AND target_id=?2");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result =
            bindInt(handle(), statement.raw, 1, static_cast<ca::i64>(RenameTargetKind::Member));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, memberId.unwrap()); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto done = step(handle(), statement.raw);
    if (done.is_err()) return errorOf(std::move(done));
    return ca::Ok(sqlite3_changes(handle()) > 0);
}

ca::Result<std::optional<DbRenameRecord>, AnalysisDbError> RenameOverlay::findClassRename(
    const ca::str::Utf8StringRef& className) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateInternalName(className, "owner"); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto prepared = prepare(
        handle(),
        "SELECT r.new_name, r.token, r.updated_at, c.internal_name, r.producer_id "
        "FROM renames r JOIN classes c ON r.target_kind=0 AND c.class_id=r.target_id "
        "WHERE c.internal_name=?1");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, className); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto hasRow = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(std::optional<DbRenameRecord>());

    DbRenameRecord record;
    record.target     = RenameTargetKind::Class;
    record.shadow     = utf8Column(statement.raw, 0);
    record.token      = utf8Column(statement.raw, 1);
    record.updatedAt  = utf8Column(statement.raw, 2);
    record.owner      = utf8Column(statement.raw, 3);
    record.producerId = sqlite3_column_int64(statement.raw, 4);
    return ca::Ok(std::optional<DbRenameRecord>(std::move(record)));
}

ca::Result<std::optional<DbRenameRecord>, AnalysisDbError> RenameOverlay::findMemberRename(
    DbMemberKind kind, const ca::str::Utf8StringRef& className, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateMemberKind(kind); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateInternalName(className, "owner"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(name, "member name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(descriptor, "member descriptor"); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto prepared = prepare(
        handle(),
        "SELECT r.new_name, r.token, r.updated_at, c.internal_name, m.kind, m.name, "
        "m.descriptor, r.producer_id "
        "FROM renames r "
        "JOIN members m ON r.target_kind=1 AND m.member_id=r.target_id "
        "JOIN classes c ON c.class_id=m.class_id "
        "WHERE c.internal_name=?1 AND m.kind=?2 AND m.name=?3 AND m.descriptor=?4");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, className); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(handle(), statement.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(handle(), statement.raw, 4, descriptor); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto hasRow = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(std::optional<DbRenameRecord>());

    DbRenameRecord record;
    record.target     = RenameTargetKind::Member;
    record.memberKind = static_cast<DbMemberKind>(sqlite3_column_int(statement.raw, 4));
    record.shadow     = utf8Column(statement.raw, 0);
    record.token      = utf8Column(statement.raw, 1);
    record.updatedAt  = utf8Column(statement.raw, 2);
    record.owner      = utf8Column(statement.raw, 3);
    record.name       = utf8Column(statement.raw, 5);
    record.desc       = utf8Column(statement.raw, 6);
    record.producerId = sqlite3_column_int64(statement.raw, 7);
    return ca::Ok(std::optional<DbRenameRecord>(std::move(record)));
}

ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> RenameOverlay::listRenames() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    const std::string sql = std::string(kRenameSelectSql) + kRenameOrderSql;
    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbRenameRecord> records;
    while (true) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;

        auto row = readRenameRow(statement.raw);
        if (row.is_err()) return errorOf(std::move(row));
        records.push_back(std::move(row).unwrap());
    }
    return ca::Ok(std::move(records));
}

ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> RenameOverlay::findRenamesByShadows(
    const std::vector<ca::str::Utf8StringRef>& shadows) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (shadows.empty()) return ca::Ok(std::vector<DbRenameRecord>());

    const std::string sql = std::string(kRenameSelectSql) + "WHERE r.new_name=?1 " + kRenameOrderSql;
    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbRenameRecord> records;
    for (const auto& shadow : shadows) {
        if (auto result = bindText(handle(), statement.raw, 1, shadow); result.is_err()) {
            return errorOf(std::move(result));
        }
        while (true) {
            auto hasRow = step(handle(), statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;

            auto row = readRenameRow(statement.raw);
            if (row.is_err()) return errorOf(std::move(row));
            records.push_back(std::move(row).unwrap());
        }
        resetStatement(statement);
    }
    return ca::Ok(std::move(records));
}

ca::Result<std::vector<DbRenameRecord>, AnalysisDbError> RenameOverlay::findRenamesByShadow(
    const ca::str::Utf8StringRef& shadow) const
{
    return findRenamesByShadows(std::vector<ca::str::Utf8StringRef>{shadow});
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

/// @brief 覆盖层 DDL：`renames` 一表。
///
/// 行 = 一条覆盖，(target_kind, target_id) 为主键（last-write-wins）。行级归属
/// 即语义（这条覆盖是谁、何时挂的）：`producer_id` 可空，NULL = 匿名写入，
/// 随覆盖整体刷新。`token` 表内唯一（部分索引，空 token 不参与）；`new_name`
/// 建索引供按显示名反查。
const char* const kRenameOverlaySql[] = {
    "CREATE TABLE IF NOT EXISTS renames("
    "  target_kind INTEGER NOT NULL CHECK(target_kind IN (0,1)),"
    "  target_id INTEGER NOT NULL,"
    "  new_name TEXT NOT NULL,"
    "  token TEXT,"
    "  updated_at TEXT NOT NULL,"
    "  producer_id INTEGER REFERENCES producers(producer_id),"
    "  PRIMARY KEY(target_kind, target_id)"
    ") WITHOUT ROWID",
    "CREATE UNIQUE INDEX IF NOT EXISTS renames_token ON renames(token) WHERE token IS NOT NULL",
    "CREATE INDEX IF NOT EXISTS renames_new_name ON renames(new_name)",
};

extern const DdlGroup kRenameOverlayDdl{kRenameOverlaySql};

}   // namespace mjbase::project::db_detail

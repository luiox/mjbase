#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/references.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {

ca::Result<void, AnalysisDbError> validateReference(const DbReferenceRecord& reference)
{
    switch (reference.kind) {
    case DbReferenceKind::Type:
    case DbReferenceKind::Field:
    case DbReferenceKind::Method: break;
    default:
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "reference kind is invalid"));
    }

    if (auto result = validateRequiredText(reference.sourceClass.ref(), "reference source class");
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(reference.targetClass.ref(), "reference target class");
        result.is_err()) {
        return errorOf(std::move(result));
    }
    const bool classLevel = reference.sourceMethod.is_empty();
    if (classLevel) {
        if (!reference.sourceDescriptor.is_empty()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "class-level reference must not carry a method descriptor"));
        }
        if (reference.insnIndex != -1) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "class-level reference must use instruction index -1"));
        }
        if (reference.kind != DbReferenceKind::Type) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "field/method reference must have a source method"));
        }
    }
    else {
        if (auto result =
                validateRequiredText(reference.sourceDescriptor.ref(), "source method descriptor");
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (reference.insnIndex < 0) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "method reference must have a non-negative instruction index"));
        }
    }

    if (reference.kind == DbReferenceKind::Type) {
        if (!reference.targetName.is_empty() || !reference.targetDescriptor.is_empty()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "type reference must not carry target name or descriptor"));
        }
        return ca::Ok();
    }
    if (auto result = validateRequiredText(reference.targetName.ref(), "reference target name");
        result.is_err()) {
        return errorOf(std::move(result));
    }
    return validateRequiredText(reference.targetDescriptor.ref(), "reference target descriptor");
}

ca::Result<void, AnalysisDbError> validateReferences(
    const std::vector<DbReferenceRecord>& references)
{
    for (const auto& reference : references) {
        if (auto result = validateReference(reference); result.is_err()) {
            return errorOf(std::move(result));
        }
    }
    return ca::Ok();
}

/// @brief 目标 owner 名 → class_id（批内 memo；未登记 memo 0）。
///
/// 与 source 解析共用同一条 select 语句（bind→step→reset 串行复用）；与
/// source 侧「未登记即报错」不同，目标自由是 replaceReferences 的合同，未
/// 登记是合法状态（落文本分支），memo 记 0。每个不同目标至多两次唯一索引
/// 探测，批内 memo 后总量受不同目标数约束。
ca::Result<ca::i64, AnalysisDbError> resolveTargetClassId(
    sqlite3* db, Statement& selectClass,
    std::unordered_map<std::string_view, ca::i64>& memo, const ca::str::Utf8StringRef& owner)
{
    const std::string_view ownerView = owner;
    auto                   it        = memo.find(ownerView);
    if (it != memo.end()) return ca::Ok(it->second);

    if (auto result = bindText(db, selectClass.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, selectClass.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    const ca::i64 classId = hasRow.unwrap() ? sqlite3_column_int64(selectClass.raw, 0) : 0;
    resetStatement(selectClass);
    memo.emplace(ownerView, classId);
    return ca::Ok(classId);
}

/// @brief (class_id, member kind, name, desc) → member_id（批内 memo；未登记
///        memo 0）。kind 区分字段与方法，与 members 的类内唯一键同形。
ca::Result<ca::i64, AnalysisDbError> resolveTargetMemberId(
    sqlite3* db, Statement& selectMember,
    std::map<std::tuple<ca::i64, ca::i64, std::string_view, std::string_view>, ca::i64>& memo,
    ca::i64 classId, DbMemberKind kind, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& desc)
{
    auto key = std::make_tuple(classId, static_cast<ca::i64>(kind), std::string_view(name),
                               std::string_view(desc));
    auto it  = memo.find(key);
    if (it != memo.end()) return ca::Ok(it->second);

    if (auto result = bindInt(db, selectMember.raw, 1, classId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, selectMember.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, selectMember.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, selectMember.raw, 4, desc); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, selectMember.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    const ca::i64 memberId = hasRow.unwrap() ? sqlite3_column_int64(selectMember.raw, 0) : 0;
    resetStatement(selectMember);
    memo.emplace(std::move(key), memberId);
    return ca::Ok(memberId);
}

/// @brief 批量写入已校验的引用记录；调用方负责事务边界与 refs 清理。
///
/// 目标整体二元化：owner 名与 (class_id, kind, name, desc) 成员各自
/// memo 化解析，共解析则整目标落 id（文本三列清空、target_class 为 NULL），
/// 任一未命中整体落文本（两个 id 列为 NULL）——无「owner 走 id、成员走文本」
/// 的混合行。目标文本列按字节语义绑定（带长度 bind_text，不做 UTF-8 校验），
/// 对抗名原样入库。
ca::Result<void, AnalysisDbError> applyReferenceBatch(
    sqlite3* db, const std::vector<DbReferenceRecord>& references)
{
    auto insert = prepare(
        db,
        "INSERT INTO refs(source_class_id, source_member_id, insn_index, ref_kind, "
        "                 target_class_id, target_member_id, "
        "                 target_class, target_name, target_desc) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)");
    if (insert.is_err()) return errorOf(std::move(insert));
    auto insertStatement = std::move(insert).unwrap();

    auto selectClass = prepare(db, "SELECT class_id FROM classes WHERE internal_name=?1");
    if (selectClass.is_err()) return errorOf(std::move(selectClass));
    auto selectClassStatement = std::move(selectClass).unwrap();

    auto selectMember = prepare(
        db, "SELECT member_id FROM members WHERE class_id=?1 AND kind=1 AND name=?2 AND descriptor=?3");
    if (selectMember.is_err()) return errorOf(std::move(selectMember));
    auto selectMemberStatement = std::move(selectMember).unwrap();

    auto selectTargetMember = prepare(
        db, "SELECT member_id FROM members WHERE class_id=?1 AND kind=?2 AND name=?3 AND descriptor=?4");
    if (selectTargetMember.is_err()) return errorOf(std::move(selectTargetMember));
    auto selectTargetMemberStatement = std::move(selectTargetMember).unwrap();

    std::unordered_map<std::string_view, ca::i64> classIds;
    std::map<std::tuple<ca::i64, std::string_view, std::string_view>, ca::i64> memberIds;
    // target memo：owner 名 → class_id（0 = 未登记），(class_id, kind, name,
    // desc) → member_id（0 = 未登记）。与 source memo 并列、各管各的。
    std::unordered_map<std::string_view, ca::i64> targetClassIds;
    std::map<std::tuple<ca::i64, ca::i64, std::string_view, std::string_view>, ca::i64>
        targetMemberIds;

    for (const DbReferenceRecord& reference : references) {
        const std::string_view sourceClass = reference.sourceClass.ref();
        auto                   classIt     = classIds.find(sourceClass);
        if (classIt == classIds.end()) {
            if (auto result = bindText(db, selectClassStatement.raw, 1, reference.sourceClass.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto hasRow = step(db, selectClassStatement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) {
                resetStatement(selectClassStatement);
                return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                         "reference source class is not registered: " +
                                             reference.sourceClass.to_std_string()));
            }
            classIt = classIds.emplace(sourceClass,
                                       sqlite3_column_int64(selectClassStatement.raw, 0))
                          .first;
            resetStatement(selectClassStatement);
        }
        const ca::i64 classId = classIt->second;

        ca::i64 memberId = 0;
        if (!reference.sourceMethod.is_empty()) {
            auto key = std::make_tuple(classId, std::string_view(reference.sourceMethod.ref()),
                                       std::string_view(reference.sourceDescriptor.ref()));
            auto memberIt = memberIds.find(key);
            if (memberIt == memberIds.end()) {
                if (auto result = bindInt(db, selectMemberStatement.raw, 1, classId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result =
                        bindText(db, selectMemberStatement.raw, 2, reference.sourceMethod.ref());
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindText(db, selectMemberStatement.raw, 3,
                                           reference.sourceDescriptor.ref());
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                auto hasRow = step(db, selectMemberStatement.raw);
                if (hasRow.is_err()) return errorOf(std::move(hasRow));
                if (!hasRow.unwrap()) {
                    resetStatement(selectMemberStatement);
                    return ca::Err(makeError(
                        AnalysisDbErrorKind::Invalid,
                        "reference source member is not registered: " +
                            reference.sourceClass.to_std_string() + "." +
                            reference.sourceMethod.to_std_string() + "(" +
                            reference.sourceDescriptor.to_std_string() + ")"));
                }
                memberIt = memberIds.emplace(key,
                                             sqlite3_column_int64(selectMemberStatement.raw, 0))
                               .first;
                resetStatement(selectMemberStatement);
            }
            memberId = memberIt->second;
        }

        // 目标解析：owner 与成员共解析则整目标落 id，任一未命中整体落文本。
        auto targetClassId = resolveTargetClassId(db, selectClassStatement, targetClassIds,
                                                  reference.targetClass.ref());
        if (targetClassId.is_err()) return errorOf(std::move(targetClassId));

        ca::i64 targetMemberId = 0;
        if (reference.kind != DbReferenceKind::Type && targetClassId.unwrap() != 0) {
            const auto memberKind = static_cast<DbMemberKind>(static_cast<int>(reference.kind) - 1);
            auto resolved = resolveTargetMemberId(db, selectTargetMemberStatement, targetMemberIds,
                                                  targetClassId.unwrap(), memberKind,
                                                  reference.targetName.ref(),
                                                  reference.targetDescriptor.ref());
            if (resolved.is_err()) return errorOf(std::move(resolved));
            targetMemberId = resolved.unwrap();
        }
        const bool targetOnIds = targetClassId.unwrap() != 0 &&
                                 (reference.kind == DbReferenceKind::Type || targetMemberId != 0);

        if (auto result = bindInt(db, insertStatement.raw, 1, classId); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (memberId == 0) {
            if (auto result = bindNull(db, insertStatement.raw, 2); result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindInt(db, insertStatement.raw, 2, memberId); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, insertStatement.raw, 3, reference.insnIndex);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, insertStatement.raw, 4,
                                  static_cast<ca::i64>(reference.kind));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (targetOnIds) {
            if (auto result = bindInt(db, insertStatement.raw, 5, targetClassId.unwrap());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (targetMemberId == 0) {
                if (auto result = bindNull(db, insertStatement.raw, 6); result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
            else if (auto result = bindInt(db, insertStatement.raw, 6, targetMemberId);
                     result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindNull(db, insertStatement.raw, 7); result.is_err()) {
                return errorOf(std::move(result));
            }
            // 文本三列清空（''非 NULL）：成员 id 行不携带名字与描述符文本，
            // CHECK 拒绝混合行。
            if (auto result = bindEmptyText(db, insertStatement.raw, 8); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindEmptyText(db, insertStatement.raw, 9); result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else {
            if (auto result = bindNull(db, insertStatement.raw, 5); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindNull(db, insertStatement.raw, 6); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, insertStatement.raw, 7, reference.targetClass.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, insertStatement.raw, 8, reference.targetName.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, insertStatement.raw, 9, reference.targetDescriptor.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        auto done = step(db, insertStatement.raw);
        resetStatement(insertStatement);
        if (done.is_err()) return errorOf(std::move(done));
    }
    return ca::Ok();
}

}   // namespace

ca::Result<ca::usize, AnalysisDbError> ReferenceFacts::replaceReferences(
    ca::i64 batchId, std::vector<DbReferenceRecord> references)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }
    if (auto result = validateReferences(references); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    if (batchId != 0) {
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    if (auto result = exec(handle(), "DELETE FROM refs"); result.is_err()) {
        return errorOf(std::move(result));
    }

    if (batchId != 0) {
        // refs_all 锚（scope_id 恒 0）：整库替换覆盖全部引用切片，此前的
        // 成员级归属由解析规则取大后被本批盖过。
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::RefsAll, 0);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    if (auto result = applyReferenceBatch(handle(), references); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(references.size());
}

ca::Result<ca::usize, AnalysisDbError> ReferenceFacts::replaceReferencesFromMember(
    ca::i64 batchId, ca::i64 sourceMemberId, std::vector<DbReferenceRecord> references)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }
    if (auto result = validateReferences(references); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 切片身份先落定：取成员行（连同宿主类内部名），行内 source 字段必须与
    // 之一致，DELETE 的 member_id 才对准要替换的切片（refs 的来源成员恒为
    // 方法，kind=1 一并锁进查询）。
    auto member = prepare(
        handle(),
        "SELECT c.internal_name, m.name, m.descriptor FROM members m "
        "JOIN classes c ON c.class_id=m.class_id WHERE m.member_id=?1 AND m.kind=1");
    if (member.is_err()) return errorOf(std::move(member));
    auto memberStatement = std::move(member).unwrap();
    if (auto result = bindInt(handle(), memberStatement.raw, 1, sourceMemberId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasMember = step(handle(), memberStatement.raw);
    if (hasMember.is_err()) return errorOf(std::move(hasMember));
    if (!hasMember.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "reference source member is not a registered method: " +
                                     std::to_string(sourceMemberId)));
    }
    const std::string ownerClass = textColumn(memberStatement.raw, 0);
    const std::string memberName = textColumn(memberStatement.raw, 1);
    const std::string memberDesc = textColumn(memberStatement.raw, 2);
    resetStatement(memberStatement);

    for (const DbReferenceRecord& reference : references) {
        const bool sameMember = reference.sourceClass.ref() == ownerClass &&
                                reference.sourceMethod.ref() == memberName &&
                                reference.sourceDescriptor.ref() == memberDesc;
        if (!sameMember) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Invalid,
                "reference source member does not match the replaced member: " +
                    reference.sourceClass.to_std_string() + "." +
                    reference.sourceMethod.to_std_string() + "(" +
                    reference.sourceDescriptor.to_std_string() + ")"));
        }
    }

    if (batchId != 0) {
        // 成员切片锚：类事实未触碰，不落 class 作用域行——
        // classOwnership 只认类事实 upsert 与 class 头引用切片。
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::Member, sourceMemberId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    auto erase = prepare(handle(), "DELETE FROM refs WHERE source_member_id=?1");
    if (erase.is_err()) return errorOf(std::move(erase));
    auto eraseStatement = std::move(erase).unwrap();
    if (auto result = bindInt(handle(), eraseStatement.raw, 1, sourceMemberId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto erased = step(handle(), eraseStatement.raw);
    if (erased.is_err()) return errorOf(std::move(erased));

    if (auto result = applyReferenceBatch(handle(), references); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(references.size());
}

ca::Result<ca::usize, AnalysisDbError> ReferenceFacts::replaceReferencesFromClass(
    ca::i64 batchId, ca::i64 sourceClassId, std::vector<DbReferenceRecord> references)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }
    if (auto result = validateReferences(references); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 切片身份先落定：取类内部名，行内 source 字段必须与之一致且不带方法源
    // （类头切片只含 source_member 为 NULL 的行；方法体切片归
    // replaceReferencesFromMember，混入即报错）。class-level 的形状约束
    // （Type kind、insn -1、空描述符）已由 validateReferences 前置把守。
    auto cls = prepare(
        handle(), "SELECT internal_name FROM classes WHERE class_id=?1");
    if (cls.is_err()) return errorOf(std::move(cls));
    auto clsStatement = std::move(cls).unwrap();
    if (auto result = bindInt(handle(), clsStatement.raw, 1, sourceClassId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasClass = step(handle(), clsStatement.raw);
    if (hasClass.is_err()) return errorOf(std::move(hasClass));
    if (!hasClass.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "reference source class is not registered: " +
                                     std::to_string(sourceClassId)));
    }
    const std::string ownerClass = textColumn(clsStatement.raw, 0);
    resetStatement(clsStatement);

    for (const DbReferenceRecord& reference : references) {
        const bool sameClassHeader = reference.sourceClass.ref() == ownerClass &&
                                     reference.sourceMethod.is_empty();
        if (!sameClassHeader) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Invalid,
                "reference record does not match the replaced class header slice: " +
                    reference.sourceClass.to_std_string() + "." +
                    reference.sourceMethod.to_std_string() + "(" +
                    reference.sourceDescriptor.to_std_string() + ")"));
        }
    }

    if (batchId != 0) {
        // 类作用域锚：与 ingestClasses 同 (2, class_id) 锚——类头切片与类事实
        // upsert 在归属解析上是同一事实区间，两处写入合流到同一锚。
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::Class, sourceClassId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    auto erase = prepare(
        handle(), "DELETE FROM refs WHERE source_class_id=?1 AND source_member_id IS NULL");
    if (erase.is_err()) return errorOf(std::move(erase));
    auto eraseStatement = std::move(erase).unwrap();
    if (auto result = bindInt(handle(), eraseStatement.raw, 1, sourceClassId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto erased = step(handle(), eraseStatement.raw);
    if (erased.is_err()) return errorOf(std::move(erased));

    if (auto result = applyReferenceBatch(handle(), references); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(references.size());
}

}   // namespace mjbase::project


namespace mjbase::project::db_detail {

const char* const kReferenceFactsSql[] = {
    // 引用目标整体二元化：写入时 owner 与成员共解析则整目标落 id（文本三列
    // 清空，target_class 为 NULL），任一未命中整体落文本（两个 id 列为 NULL）；
    // 三条 CHECK 与代码校验同源，混合行拒写。target_class_id / target_member_id
    // 就是身份层的 classes.class_id / members.member_id，没有独立的引用目标 id。
    "CREATE TABLE IF NOT EXISTS refs("
    "  ref_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  source_class_id INTEGER NOT NULL REFERENCES classes(class_id) ON DELETE CASCADE,"
    "  source_member_id INTEGER REFERENCES members(member_id) ON DELETE CASCADE,"
    "  insn_index INTEGER NOT NULL DEFAULT -1,"
    "  ref_kind INTEGER NOT NULL CHECK(ref_kind IN (0,1,2)),"
    "  target_class_id INTEGER REFERENCES classes(class_id),"
    "  target_member_id INTEGER REFERENCES members(member_id),"
    "  target_class TEXT,"
    "  target_name TEXT NOT NULL DEFAULT '',"
    "  target_desc TEXT NOT NULL DEFAULT '',"
    "  CHECK((target_class_id IS NULL) != (target_class IS NULL)),"
    "  CHECK(target_member_id IS NULL OR ref_kind != 0),"
    "  CHECK(target_member_id IS NULL OR (target_name = '' AND target_desc = ''))"
    ")",
    // id 分支索引：目标已登记的行按 (owner, member) 双列精确下探；文本分支
    // 索引只携带目标未登记的行（外部符号等）。
    "CREATE INDEX IF NOT EXISTS refs_target_id ON refs(target_class_id, target_member_id) "
    "  WHERE target_class_id IS NOT NULL",
    "CREATE INDEX IF NOT EXISTS refs_target_text ON refs(ref_kind, target_class, target_name, target_desc) "
    "  WHERE target_class_id IS NULL",
    "CREATE INDEX IF NOT EXISTS refs_source_member ON refs(source_member_id)",
    // 按源类 / 按源成员反查（referencesFromClass / referencesFromMember）走这
    // 两条索引；没有它们只能全表扫 refs。
    "CREATE INDEX IF NOT EXISTS refs_source_class ON refs(source_class_id)",
};

extern const DdlGroup kReferenceFactsDdl{kReferenceFactsSql};

}   // namespace mjbase::project::db_detail

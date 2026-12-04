#include "mjbase/project/analysis_db/references.hpp"

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/identity.hpp"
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
/// 目标整体二元化（v5）：owner 名与 (class_id, kind, name, desc) 成员各自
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

DbReferenceRecord readReferenceRow(sqlite3_stmt* statement)
{
    DbReferenceRecord record;
    record.sourceClass      = utf8Column(statement, 0);
    record.sourceMethod     = utf8Column(statement, 1);
    record.sourceDescriptor = utf8Column(statement, 2);
    record.insnIndex        = sqlite3_column_int64(statement, 3);
    record.kind             = static_cast<DbReferenceKind>(sqlite3_column_int(statement, 4));
    record.targetClass      = utf8Column(statement, 5);
    record.targetName       = utf8Column(statement, 6);
    record.targetDescriptor = utf8Column(statement, 7);
    return record;
}

/// @brief 引用查询输出投影：显示列 8 个（DbReferenceRecord 字段序）。
///
/// 目标 id 化（v5）：目标文本经两个 LEFT JOIN 从身份层重建，COALESCE 回退
/// refs 内联文本列——id 行（文本三列清空）由 JOIN 补出名字，文本行（id 列
/// NULL，JOIN 不命中）回退原文本；目标文本按字节语义透传，不做 UTF-8 解码。
constexpr const char* kReferenceSelectSql =
    "SELECT c.internal_name, COALESCE(m.name, ''), COALESCE(m.descriptor, ''), "
    "       r.insn_index, r.ref_kind, "
    "       COALESCE(tc.internal_name, r.target_class), "
    "       COALESCE(tm.name, r.target_name), "
    "       COALESCE(tm.descriptor, r.target_desc) "
    "FROM refs r "
    "JOIN classes c ON c.class_id=r.source_class_id "
    "LEFT JOIN members m ON m.member_id=r.source_member_id "
    "LEFT JOIN classes tc ON tc.class_id=r.target_class_id "
    "LEFT JOIN members tm ON tm.member_id=r.target_member_id ";

constexpr const char* kReferenceOrderSql =
    "ORDER BY r.source_class_id, r.source_member_id, r.insn_index, r.ref_id";

/// @brief 目标侧两分支共用的分支 select/join 形状（UNION ALL 各带一份）。
///
/// 显示列与 kReferenceSelectSql 同序同义，尾随 4 个排序键列；别名供外层
/// 引用——复合 SELECT 的 ORDER BY 只能引用输出列，不能引用表别名限定名。
constexpr const char* kReferenceTargetBranchSql =
    "SELECT c.internal_name AS source_class, COALESCE(m.name, '') AS source_member, "
    "       COALESCE(m.descriptor, '') AS source_descriptor, "
    "       r.insn_index AS insn_index, r.ref_kind AS ref_kind, "
    "       COALESCE(tc.internal_name, r.target_class) AS target_class, "
    "       COALESCE(tm.name, r.target_name) AS target_name, "
    "       COALESCE(tm.descriptor, r.target_desc) AS target_desc, "
    "       r.source_class_id AS order_class, r.source_member_id AS order_member, "
    "       r.insn_index AS order_insn, r.ref_id AS order_ref "
    "FROM refs r "
    "JOIN classes c ON c.class_id=r.source_class_id "
    "LEFT JOIN members m ON m.member_id=r.source_member_id "
    "LEFT JOIN classes tc ON tc.class_id=r.target_class_id "
    "LEFT JOIN members tm ON tm.member_id=r.target_member_id ";

constexpr const char* kReferenceUnionHeadSql =
    "SELECT v.source_class, v.source_member, v.source_descriptor, v.insn_index, v.ref_kind, "
    "       v.target_class, v.target_name, v.target_desc FROM (";

constexpr const char* kReferenceUnionTailSql =
    ") v ORDER BY v.order_class, v.order_member, v.order_insn, v.order_ref ";

/// @brief 组装目标侧两分支 UNION ALL 查询：id 分支走 refs_target_id（解析
///        id 后双列/前缀下探），文本分支走 refs_target_text——两分支按
///        target_class_id 是否 NULL 互斥（任一行只会是 id 形状或文本形状），
///        UNION ALL 不重不漏；外层按源侧同键排序，分页窗口追加在其后。
std::string makeTargetReferenceSql(const char* idBranchWhere, const char* textBranchWhere)
{
    return std::string(kReferenceUnionHeadSql) + kReferenceTargetBranchSql + idBranchWhere +
           "UNION ALL " + kReferenceTargetBranchSql + textBranchWhere + kReferenceUnionTailSql;
}

/// @brief 执行引用查询并按行序收集；@p pageLimit 非负时在 SQL 末尾追加
///        LIMIT/OFFSET 窗口（参数号紧跟既有绑定之后，绑 @p pageLimit /
///        @p pageOffset）。@p pageLimit < 0 表示无窗口（@p pageOffset 被忽
///        略）——内部调用方约定：分页入口必须先过 `validatePageWindow`。
ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> runReferenceQuery(
    sqlite3* db, const std::string& sql, int bindCount, ca::i64 pageLimit, ca::i64 pageOffset,
    const std::function<ca::Result<void, AnalysisDbError>(sqlite3_stmt*)>& bind)
{
    std::string windowSql = sql;
    if (pageLimit >= 0) {
        windowSql += " LIMIT ?" + std::to_string(bindCount + 1) +
                     " OFFSET ?" + std::to_string(bindCount + 2);
    }
    auto prepared = prepare(db, windowSql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (bindCount > 0) {
        if (auto result = bind(statement.raw); result.is_err()) {
            return errorOf(std::move(result));
        }
    }
    if (pageLimit >= 0) {
        if (auto result = bindInt(db, statement.raw, bindCount + 1, pageLimit);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, statement.raw, bindCount + 2, pageOffset);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    std::vector<DbReferenceRecord> references;
    for (;;) {
        auto hasRow = step(db, statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        references.push_back(readReferenceRow(statement.raw));
    }
    return ca::Ok(std::move(references));
}

/// @brief 目标成员引用查询（referencesToMethod / referencesToField 共用）：
///        先解析 id 再索引下探（同 referencesFrom* 的两步走）。id 分支
///        refs_target_id 双列精确探（owner 与成员共登记的引用行），文本分支
///        refs_target_text 四元组精确探（写入时未登记的存量行与始终未登记
///        的外部符号）；id 解析未命中（0）时对应分支自然为空，文本分支兜底。
template <DbReferenceKind kRefKind>
ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> referencesToMemberTarget(
    sqlite3* db, const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor, ca::i64 pageLimit, ca::i64 pageOffset)
{
    constexpr bool kIsMethod = kRefKind == DbReferenceKind::Method;
    auto classId = classIdByName(db, owner);
    if (classId.is_err()) return errorOf(std::move(classId));
    auto memberId = memberIdByName(db, kIsMethod ? DbMemberKind::Method : DbMemberKind::Field,
                                   owner, name, descriptor);
    if (memberId.is_err()) return errorOf(std::move(memberId));

    const std::string sql = makeTargetReferenceSql(
        kIsMethod ? "WHERE r.ref_kind=2 AND r.target_class_id=?1 AND r.target_member_id=?2 "
                  : "WHERE r.ref_kind=1 AND r.target_class_id=?1 AND r.target_member_id=?2 ",
        kIsMethod ? "WHERE r.ref_kind=2 AND r.target_class_id IS NULL AND r.target_class=?3 "
                    "AND r.target_name=?4 AND r.target_desc=?5 "
                  : "WHERE r.ref_kind=1 AND r.target_class_id IS NULL AND r.target_class=?3 "
                    "AND r.target_name=?4 AND r.target_desc=?5 ");
    return runReferenceQuery(
        db, sql, 5, pageLimit, pageOffset,
        [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
            if (auto result = bindInt(db, statement, 1, classId.unwrap()); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(db, statement, 2, memberId.unwrap()); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, statement, 3, owner); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, statement, 4, name); result.is_err()) {
                return errorOf(std::move(result));
            }
            return bindText(db, statement, 5, descriptor);
        });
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
        // 成员切片锚（#143 批 3）：类事实未触碰，不落 class 作用域行——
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

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToMethod(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    return referencesToMemberTarget<DbReferenceKind::Method>(handle(), owner, name,
                                                             descriptor, -1, -1);
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToMethodPaged(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }
    return referencesToMemberTarget<DbReferenceKind::Method>(handle(), owner, name,
                                                             descriptor, limit, offset);
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToField(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    return referencesToMemberTarget<DbReferenceKind::Field>(handle(), owner, name,
                                                            descriptor, -1, -1);
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToFieldPaged(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }
    return referencesToMemberTarget<DbReferenceKind::Field>(handle(), owner, name,
                                                            descriptor, limit, offset);
}

/// @brief 目标类引用查询：id 分支 refs_target_id 前缀探（owner 登记的全部
///        type/field/method 引用行），文本分支 refs_target_text——文本分支
///        承接始终未登记 owner（包括 owner 其后才登记的存量行，此时行仍是
///        文本形状，身份只增不删不改既有编码）。
ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToClass(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    auto classId = classIdByName(handle(), owner);
    if (classId.is_err()) return errorOf(std::move(classId));
    const std::string sql =
        makeTargetReferenceSql("WHERE r.target_class_id=?1 ",
                               "WHERE r.target_class_id IS NULL AND r.target_class=?2 ");
    return runReferenceQuery(
        handle(), sql, 2, -1, -1,
        [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
            if (auto result = bindInt(handle(), statement, 1, classId.unwrap());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            return bindText(handle(), statement, 2, owner);
        });
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesToClassPaged(
    const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto classId = classIdByName(handle(), owner);
    if (classId.is_err()) return errorOf(std::move(classId));
    const std::string sql =
        makeTargetReferenceSql("WHERE r.target_class_id=?1 ",
                               "WHERE r.target_class_id IS NULL AND r.target_class=?2 ");
    return runReferenceQuery(
        handle(), sql, 2, limit, offset,
        [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
            if (auto result = bindInt(handle(), statement, 1, classId.unwrap());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            return bindText(handle(), statement, 2, owner);
        });
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesFromMember(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    // 两步走：先解析 member_id 再下探 refs_source_member 索引（JOIN 形状
    // 会让规划器全索引扫 refs，见 classIdByName 注）。
    auto memberId = memberIdByName(handle(), DbMemberKind::Method, owner, name, descriptor);
    if (memberId.is_err()) return errorOf(std::move(memberId));
    if (memberId.unwrap() == 0) return ca::Ok(std::vector<DbReferenceRecord>());
    const std::string sql = std::string(kReferenceSelectSql) +
                            "WHERE r.source_member_id=?1 " + kReferenceOrderSql;
    return runReferenceQuery(handle(), sql, 1, -1, -1,
                             [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
                                 return bindInt(handle(), statement, 1,
                                                memberId.unwrap());
                             });
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesFromMemberPaged(
    const ca::str::Utf8StringRef& owner, const ca::str::Utf8StringRef& name,
    const ca::str::Utf8StringRef& descriptor, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }
    // 两步走（同 referencesFromMember）：先解析 member_id 再下探索引。
    auto memberId = memberIdByName(handle(), DbMemberKind::Method, owner, name, descriptor);
    if (memberId.is_err()) return errorOf(std::move(memberId));
    if (memberId.unwrap() == 0) return ca::Ok(std::vector<DbReferenceRecord>());
    const std::string sql = std::string(kReferenceSelectSql) +
                            "WHERE r.source_member_id=?1 " + kReferenceOrderSql;
    return runReferenceQuery(handle(), sql, 1, limit, offset,
                             [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
                                 return bindInt(handle(), statement, 1,
                                                memberId.unwrap());
                             });
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesFromClass(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    auto classId = classIdByName(handle(), owner);
    if (classId.is_err()) return errorOf(std::move(classId));
    if (classId.unwrap() == 0) return ca::Ok(std::vector<DbReferenceRecord>());
    const std::string sql = std::string(kReferenceSelectSql) +
                            "WHERE r.source_class_id=?1 " + kReferenceOrderSql;
    return runReferenceQuery(handle(), sql, 1, -1, -1,
                             [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
                                 return bindInt(handle(), statement, 1,
                                                classId.unwrap());
                             });
}

ca::Result<std::vector<DbReferenceRecord>, AnalysisDbError> ReferenceFacts::referencesFromClassPaged(
    const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }
    // 两步走（同 referencesFromClass）：先解析 class_id 再下探索引。
    auto classId = classIdByName(handle(), owner);
    if (classId.is_err()) return errorOf(std::move(classId));
    if (classId.unwrap() == 0) return ca::Ok(std::vector<DbReferenceRecord>());
    const std::string sql = std::string(kReferenceSelectSql) +
                            "WHERE r.source_class_id=?1 " + kReferenceOrderSql;
    return runReferenceQuery(handle(), sql, 1, limit, offset,
                             [&](sqlite3_stmt* statement) -> ca::Result<void, AnalysisDbError> {
                                 return bindInt(handle(), statement, 1,
                                                classId.unwrap());
                             });
}

ca::Result<ca::usize, AnalysisDbError> ReferenceFacts::referenceCount() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    auto count = queryScalarInt(handle(), "SELECT COUNT(*) FROM refs");
    if (count.is_err()) return errorOf(std::move(count));
    return ca::Ok(static_cast<ca::usize>(count.unwrap()));
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

const char* const kReferenceFactsSql[] = {
    // 引用目标 id 化（v5）：目标整体二元化——写入时 owner 与成员共解析则整
    // 目标落 id（文本三列清空，target_class 为 NULL），任一未命中整体落文本
    // （两个 id 列为 NULL）；三条 CHECK 与代码校验同源，混合行拒写。target_
    // class_id / target_member_id 复用身份层既有稳定 id，不引入第三套 id。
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
    // id 分支索引：目标登记行（基准语料稳态下的主体）按 (owner, member) 双列
    // 精确下探；文本分支索引只携带未登记行——外部符号与对抗文本集中于此，
    // 基准语料稳态下近似为空。
    "CREATE INDEX IF NOT EXISTS refs_target_id ON refs(target_class_id, target_member_id) "
    "  WHERE target_class_id IS NOT NULL",
    "CREATE INDEX IF NOT EXISTS refs_target_text ON refs(ref_kind, target_class, target_name, target_desc) "
    "  WHERE target_class_id IS NULL",
    "CREATE INDEX IF NOT EXISTS refs_source_member ON refs(source_member_id)",
    // 按源类反查（referencesFromClass）：无此索引时按 c.internal_name 驱动
    // 只能全表扫 refs（B6 实测 rt.jar 语料 2.3M 行 565ms）。重建 refs 表时
    // 两条 source 侧索引必须照抄——PoC 实测漏建后 referencesFromMember 从
    // 0.575ms 退化为 1.672ms 全表扫。
    "CREATE INDEX IF NOT EXISTS refs_source_class ON refs(source_class_id)",
};

extern const DdlGroup kReferenceFactsDdl{kReferenceFactsSql};

}   // namespace mjbase::project::db_detail

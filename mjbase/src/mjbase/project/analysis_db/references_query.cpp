#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/references.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/identity.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {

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
/// 目标 id 化：目标文本经两个 LEFT JOIN 从身份层重建，COALESCE 回退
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

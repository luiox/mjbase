#include "mjbase/project/analysis_db/detail/identity.hpp"

#include <utility>
#include <sqlite3.h>

namespace mjbase::project::db_detail {

/// @brief 内部名 → class_id；未登记返回 0。
///
/// 引用按源反查分两步：先经本函数按名字解析出 id，再按 id 下探
/// refs_source_class 索引。不直接以 c.internal_name 过滤 refs 的 JOIN 形状
/// 查询——那会让规划器为免排序选「全索引扫 refs + 逐行回表探 classes」。
ca::Result<ca::i64, AnalysisDbError> classIdByName(sqlite3*                     db,
                                                   const ca::str::Utf8StringRef& owner)
{
    auto prepared = prepare(db, "SELECT class_id FROM classes WHERE internal_name=?1");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(db, statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(static_cast<ca::i64>(0));
    return ca::Ok(static_cast<ca::i64>(sqlite3_column_int64(statement.raw, 0)));
}

/// @brief (owner, member kind, name, descriptor) → member_id；未登记返回 0。
///
/// 引用按源反查分两步：先经本函数按名字解析出 id，再按 id 下探 refs 索引
/// （来源成员恒为方法）；目标侧 id 分支解析同用此形状（kind 与写入侧
/// target memo 同源），字段与方法同名同描述符的病态输入也解析到与引用
/// ref_kind 一致的成员行。
ca::Result<ca::i64, AnalysisDbError> memberIdByName(sqlite3*                     db,
                                                    DbMemberKind                 kind,
                                                    const ca::str::Utf8StringRef& owner,
                                                    const ca::str::Utf8StringRef& name,
                                                    const ca::str::Utf8StringRef& desc)
{
    auto prepared = prepare(
        db, "SELECT m.member_id FROM members m JOIN classes c ON c.class_id=m.class_id "
            "WHERE c.internal_name=?1 AND m.kind=?2 AND m.name=?3 AND m.descriptor=?4");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(db, statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, statement.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, statement.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(db, statement.raw, 4, desc); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(static_cast<ca::i64>(0));
    return ca::Ok(static_cast<ca::i64>(sqlite3_column_int64(statement.raw, 0)));
}

}   // namespace mjbase::project::db_detail

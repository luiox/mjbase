#include "mjbase/project/analysis_db/constant_faces.hpp"

#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/text_match.hpp"

namespace mjbase::project {

using namespace db_detail;

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceNumbersFromMember(
    ca::i64 batchId, ca::i64 memberId, std::vector<DbNumberRecord> records)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 切片身份先落定：取成员宿主类（数值行 class_id 由此携带——行不重复
    // 携带文本源）；成员不存在或不是方法 → Invalid（refs 成员切片同款口径）。
    auto member = prepare(
        handle(),
        "SELECT class_id FROM members WHERE member_id=?1 AND kind=1");
    if (member.is_err()) return errorOf(std::move(member));
    auto memberStatement = std::move(member).unwrap();
    if (auto result = bindInt(handle(), memberStatement.raw, 1, memberId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasMember = step(handle(), memberStatement.raw);
    if (hasMember.is_err()) return errorOf(std::move(hasMember));
    if (!hasMember.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "number literal member is not a registered method: " +
                                     std::to_string(memberId)));
    }
    const ca::i64 ownerClassId = sqlite3_column_int64(memberStatement.raw, 0);
    resetStatement(memberStatement);

    if (batchId != 0) {
        // 成员切片锚：类事实未触碰，不落 class 作用域行（refs 成员切片同款）。
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::Member, memberId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    // member_id 非 0 定向删——常量池行（member_id = 0 哨兵）不被方法体切片
    // 触碰；空输入即清空该方法的数值切片（消失方法清切片口径）。
    // 字面量 member_id != 0 谓词看似冗余实不可删：number_literals_member 是
    // 部分索引（WHERE member_id != 0），SQLite 只对能静态蕴含其谓词的 WHERE
    // 启用部分索引，参数化等值 member_id=?1 蕴含不了 != 0——少了它计划退化
    // 为全表扫（计划断言见 NumberLiteralQueryPlansProbePartialIndex）。谓词
    // 同时守住语义边界：member 级调用永远清不掉 member_id = 0 常量池行。
    auto erase = prepare(
        handle(),
        "DELETE FROM number_literals WHERE member_id=?1 AND member_id != 0");
    if (erase.is_err()) return errorOf(std::move(erase));
    auto eraseStatement = std::move(erase).unwrap();
    if (auto result = bindInt(handle(), eraseStatement.raw, 1, memberId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto erased = step(handle(), eraseStatement.raw);
    if (erased.is_err()) return errorOf(std::move(erased));

    auto insert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (insert.is_err()) return errorOf(std::move(insert));
    auto insertStatement = std::move(insert).unwrap();
    for (const DbNumberRecord& record : records) {
        if (auto result = bindInt(handle(), insertStatement.raw, 1, ownerClassId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 2, memberId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 3, record.insnIndex);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (record.opcode >= 0) {
            if (auto result = bindInt(handle(), insertStatement.raw, 4, record.opcode);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(handle(), insertStatement.raw, 4);
                 result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 5,
                                  static_cast<ca::i64>(record.kind));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (record.valueInt.has_value()) {
            if (auto result = bindInt(handle(), insertStatement.raw, 6, *record.valueInt);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(handle(), insertStatement.raw, 6);
                 result.is_err()) {
            return errorOf(std::move(result));
        }
        if (record.valueBits.has_value()) {
            if (auto result = bindInt(handle(), insertStatement.raw, 7,
                                      *record.valueBits);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(handle(), insertStatement.raw, 7);
                 result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), insertStatement.raw, 8, record.valueText.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto inserted = step(handle(), insertStatement.raw);
        if (inserted.is_err()) return errorOf(std::move(inserted));
        resetStatement(insertStatement);
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(records.size());
}

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceCpNumbersFromClass(
    ca::i64 batchId, ca::i64 classId, std::vector<DbNumberRecord> records)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    auto cls = prepare(handle(), "SELECT internal_name FROM classes WHERE class_id=?1");
    if (cls.is_err()) return errorOf(std::move(cls));
    auto clsStatement = std::move(cls).unwrap();
    if (auto result = bindInt(handle(), clsStatement.raw, 1, classId); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasClass = step(handle(), clsStatement.raw);
    if (hasClass.is_err()) return errorOf(std::move(hasClass));
    if (!hasClass.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "cp numbers class is not registered: " +
                                     std::to_string(classId)));
    }
    resetStatement(clsStatement);

    if (batchId != 0) {
        // 类作用域锚：与 ingestClasses 同 (2, class_id) 锚。
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::Class, classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    // member_id = 0 哨兵定向删——方法体数值切片不被类常量池替换触碰。
    auto erase = prepare(
        handle(), "DELETE FROM number_literals WHERE class_id=?1 AND member_id=0");
    if (erase.is_err()) return errorOf(std::move(erase));
    auto eraseStatement = std::move(erase).unwrap();
    if (auto result = bindInt(handle(), eraseStatement.raw, 1, classId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto erased = step(handle(), eraseStatement.raw);
    if (erased.is_err()) return errorOf(std::move(erased));

    auto insert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, 0, ?2, NULL, ?3, ?4, ?5, ?6) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (insert.is_err()) return errorOf(std::move(insert));
    auto insertStatement = std::move(insert).unwrap();
    for (const DbNumberRecord& record : records) {
        if (auto result = bindInt(handle(), insertStatement.raw, 1, classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 2, record.insnIndex);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 3,
                                  static_cast<ca::i64>(record.kind));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (record.valueInt.has_value()) {
            if (auto result = bindInt(handle(), insertStatement.raw, 4, *record.valueInt);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(handle(), insertStatement.raw, 4);
                 result.is_err()) {
            return errorOf(std::move(result));
        }
        if (record.valueBits.has_value()) {
            if (auto result = bindInt(handle(), insertStatement.raw, 5,
                                      *record.valueBits);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(handle(), insertStatement.raw, 5);
                 result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), insertStatement.raw, 6, record.valueText.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto inserted = step(handle(), insertStatement.raw);
        if (inserted.is_err()) return errorOf(std::move(inserted));
        resetStatement(insertStatement);
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(records.size());
}

ca::Result<std::vector<DbNumberRow>, AnalysisDbError> ConstantFaces::searchNumbers(
    const DbNumberQuery& query) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (query.needle.is_empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "number needle must not be empty"));
    }

    //值收窄三键 OR（value_text 字节等值 / value_int / value_bits）——候选
    //超集，数值等值语义（消费方 stold 等值）SQL 不可表达，终审在消费方。
    std::vector<std::string> params;
    std::string              predicate;
    const auto addParam = [&params](std::string value) {
        params.push_back(std::move(value));
        return "?" + std::to_string(params.size());
    };

    predicate = "n.value_text = " + addParam(query.needle.to_std_string());
    if (query.valueInt.has_value()) {
        predicate += " OR n.value_int = " + addParam(std::to_string(*query.valueInt));
    }
    if (query.valueBits.has_value()) {
        predicate += " OR n.value_bits = " + addParam(std::to_string(*query.valueBits));
    }
    predicate = "(" + predicate + ")";
    if (query.opcode >= 0) {
        //opcode 门：常量池行 opcode 为 NULL 自动出局——与消费方「opcode 门
        //排除常量池来源」同口径。
        predicate += " AND n.opcode = " + addParam(std::to_string(query.opcode));
    }
    if (!query.owner.is_empty()) {
        predicate += " AND c.internal_name = " + addParam(query.owner.to_std_string());
    }
    if (!query.packagePrefix.is_empty()) {
        predicate += " AND c.internal_name GLOB " +
                     addParam(globEscape(query.packagePrefix.to_std_string()) + "*");
    }

    //可见域同字符串/成员面；方法体行 LEFT JOIN members 补成员名（常量池行
    // member_id = 0 不命中，两名列回空）。
    const std::string sql =
        "SELECT c.internal_name, e.path, m.name, m.descriptor, n.insn_index, n.opcode, "
        "n.kind, n.value_text"
        " FROM number_literals n"
        " JOIN classes c ON c.class_id = n.class_id"
        " JOIN entries e ON e.entry_id = c.entry_id AND e.tombstoned = 0"
        " LEFT JOIN members m ON m.member_id = n.member_id"
        " WHERE " +
        predicate +
        " ORDER BY e.path, c.internal_name, n.member_id, n.insn_index, n.literal_id";
    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    for (ca::usize i = 0; i < params.size(); ++i) {
        if (auto result = bindText(handle(), statement.raw,
                                   static_cast<int>(i + 1), refOfText(params[i]));
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    std::vector<DbNumberRow> rows;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbNumberRow row;
        row.internalName     = utf8Column(statement.raw, 0);
        row.entryPath        = utf8Column(statement.raw, 1);
        row.memberName       = utf8Column(statement.raw, 2);
        row.memberDescriptor = utf8Column(statement.raw, 3);
        row.insnIndex        = sqlite3_column_int64(statement.raw, 4);
        //常量池行 opcode 列 NULL——column_int 对 NULL 回 0，显式判型回 -1
        //（与 DbNumberRecord 的哨兵口径一致）。
        row.opcode           = sqlite3_column_type(statement.raw, 5) == SQLITE_NULL
                                   ? -1
                                   : sqlite3_column_int(statement.raw, 5);
        row.kind             = static_cast<DbNumberKind>(sqlite3_column_int(statement.raw, 6));
        row.valueText        = utf8Column(statement.raw, 7);
        rows.push_back(std::move(row));
    }
    return ca::Ok(std::move(rows));
}

}   // namespace mjbase::project

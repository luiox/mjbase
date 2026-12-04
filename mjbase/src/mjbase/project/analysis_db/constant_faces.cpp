#include "mjbase/project/analysis_db/constant_faces.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/text_match.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceCpStringsFromClass(
    ca::i64 batchId, ca::i64 classId, std::vector<DbStringRecord> records)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 切片身份先落定：类不存在 → Invalid，旧切片保持不动。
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
                                 "cp strings class is not registered: " +
                                     std::to_string(classId)));
    }
    resetStatement(clsStatement);

    if (batchId != 0) {
        // 类作用域锚：与 ingestClasses 同 (2, class_id) 锚——类常量池与类事实
        // 在归属解析上是同一事实区间。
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

    auto erase = prepare(handle(), "DELETE FROM cp_strings WHERE class_id=?1");
    if (erase.is_err()) return errorOf(std::move(erase));
    auto eraseStatement = std::move(erase).unwrap();
    if (auto result = bindInt(handle(), eraseStatement.raw, 1, classId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto erased = step(handle(), eraseStatement.raw);
    if (erased.is_err()) return errorOf(std::move(erased));

    // 同形重复行 ON CONFLICT DO NOTHING 折叠——与消费方命中行去重同口径。
    auto insert = prepare(
        handle(),
        "INSERT INTO cp_strings(class_id, kind, facet, value) VALUES(?1, ?2, ?3, ?4) "
        "ON CONFLICT(class_id, kind, facet, value) DO NOTHING");
    if (insert.is_err()) return errorOf(std::move(insert));
    auto insertStatement = std::move(insert).unwrap();
    for (const DbStringRecord& record : records) {
        if (auto result = bindInt(handle(), insertStatement.raw, 1, classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 2,
                                  static_cast<ca::i64>(record.kind));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 3,
                                  //String 行 facet 归一为 0——facet 只对裸 UTF8
                                  //行有意义，防等值 String 行因 facet 裂行（与
                                  //引擎同类同值折叠口径漂移）。
                                  record.kind == DbStringKind::String
                                      ? 0
                                      : static_cast<ca::i64>(record.facet));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), insertStatement.raw, 4, record.value.ref());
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
    // 为全表扫（消费方整库导入逐成员替换 4 万次实测约 47 分钟；计划断言见
    // NumberLiteralQueryPlansProbePartialIndex）。谓词同时守住语义边界：member
    // 级调用永远清不掉 member_id = 0 常量池行。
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

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceConstantFaces(
    ca::i64 batchId, std::vector<DbClassConstantFaces> classes)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 身份校验（事务内，任一失败整批回滚返错）：每个类必须已注册——
    // 逐切片入口同款探针。
    auto cls = prepare(handle(), "SELECT internal_name FROM classes WHERE class_id=?1");
    if (cls.is_err()) return errorOf(std::move(cls));
    auto clsStatement = std::move(cls).unwrap();
    for (const DbClassConstantFaces& classFaces : classes) {
        if (auto result = bindInt(handle(), clsStatement.raw, 1, classFaces.classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasClass = step(handle(), clsStatement.raw);
        if (hasClass.is_err()) return errorOf(std::move(hasClass));
        if (!hasClass.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "constant faces class is not registered: " +
                                         std::to_string(classFaces.classId)));
        }
        resetStatement(clsStatement);
    }

    // memberNumbers 身份：每个 memberId 必须存在且 kind=1 方法，宿主类须
    // 等于所在切片组的 classId（数值行 class_id 取宿主类——行不重复携带
    // 文本源）。
    auto member = prepare(
        handle(),
        "SELECT class_id FROM members WHERE member_id=?1 AND kind=1");
    if (member.is_err()) return errorOf(std::move(member));
    auto memberStatement = std::move(member).unwrap();
    for (const DbClassConstantFaces& classFaces : classes) {
        for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
            if (auto result = bindInt(handle(), memberStatement.raw, 1, slice.memberId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto hasMember = step(handle(), memberStatement.raw);
            if (hasMember.is_err()) return errorOf(std::move(hasMember));
            if (!hasMember.unwrap()) {
                return ca::Err(makeError(
                    AnalysisDbErrorKind::Invalid,
                    "number literal member is not a registered method: " +
                        std::to_string(slice.memberId)));
            }
            const ca::i64 ownerClassId = sqlite3_column_int64(memberStatement.raw, 0);
            resetStatement(memberStatement);
            if (ownerClassId != classFaces.classId) {
                return ca::Err(makeError(
                    AnalysisDbErrorKind::Invalid,
                    "constant faces member does not belong to class: member " +
                        std::to_string(slice.memberId) + " class " +
                        std::to_string(ownerClassId) + " expected " +
                        std::to_string(classFaces.classId)));
            }
        }
    }

    if (batchId != 0) {
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    // 整库替换：两表全表清空（replaceReferences 对 refs 的同款做法）；
    // 空输入 = 清空两表。
    if (auto result = exec(handle(), "DELETE FROM cp_strings"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = exec(handle(), "DELETE FROM number_literals"); result.is_err()) {
        return errorOf(std::move(result));
    }

    if (batchId != 0) {
        // 作用域锚：把逐切片调用本会写的锚行合批写——每类 (2, class_id)、
        // 每个出现的方法 (3, member_id)；INSERT OR IGNORE 集合语义，重复
        // 出现幂等。不加新 scope 种类、零 schema 变更。
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        for (const DbClassConstantFaces& classFaces : classes) {
            if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                            DbBatchScopeKind::Class, classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
                if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                                DbBatchScopeKind::Member, slice.memberId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
        }
    }

    // 三段 INSERT 复用逐切片入口的语句形状（prepare 一次循环 bind/step）。
    auto stringInsert = prepare(
        handle(),
        "INSERT INTO cp_strings(class_id, kind, facet, value) VALUES(?1, ?2, ?3, ?4) "
        "ON CONFLICT(class_id, kind, facet, value) DO NOTHING");
    if (stringInsert.is_err()) return errorOf(std::move(stringInsert));
    auto stringStatement = std::move(stringInsert).unwrap();

    auto cpNumberInsert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, 0, ?2, NULL, ?3, ?4, ?5, ?6) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (cpNumberInsert.is_err()) return errorOf(std::move(cpNumberInsert));
    auto cpNumberStatement = std::move(cpNumberInsert).unwrap();

    auto memberNumberInsert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (memberNumberInsert.is_err()) return errorOf(std::move(memberNumberInsert));
    auto memberNumberStatement = std::move(memberNumberInsert).unwrap();

    ca::usize written = 0;
    for (const DbClassConstantFaces& classFaces : classes) {
        for (const DbStringRecord& record : classFaces.cpStrings) {
            if (auto result = bindInt(handle(), stringStatement.raw, 1,
                                      classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), stringStatement.raw, 2,
                                      static_cast<ca::i64>(record.kind));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), stringStatement.raw, 3,
                                      // String 行 facet 归一为 0——防等值
                                      // String 行因 facet 裂行（逐切片入口
                                      // 同款）。
                                      record.kind == DbStringKind::String
                                          ? 0
                                          : static_cast<ca::i64>(record.facet));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), stringStatement.raw, 4,
                                       record.value.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto stringRow = step(handle(), stringStatement.raw);
            if (stringRow.is_err()) return errorOf(std::move(stringRow));
            resetStatement(stringStatement);
            ++written;
        }
        for (const DbNumberRecord& record : classFaces.cpNumbers) {
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 1,
                                      classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 2,
                                      record.insnIndex);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 3,
                                      static_cast<ca::i64>(record.kind));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (record.valueInt.has_value()) {
                if (auto result = bindInt(handle(), cpNumberStatement.raw, 4,
                                          *record.valueInt);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
            else if (auto result = bindNull(handle(), cpNumberStatement.raw, 4);
                     result.is_err()) {
                return errorOf(std::move(result));
            }
            if (record.valueBits.has_value()) {
                if (auto result = bindInt(handle(), cpNumberStatement.raw, 5,
                                          *record.valueBits);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
            else if (auto result = bindNull(handle(), cpNumberStatement.raw, 5);
                     result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), cpNumberStatement.raw, 6,
                                       record.valueText.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto cpNumberRow = step(handle(), cpNumberStatement.raw);
            if (cpNumberRow.is_err()) return errorOf(std::move(cpNumberRow));
            resetStatement(cpNumberStatement);
            ++written;
        }
        for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
            for (const DbNumberRecord& record : slice.records) {
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 1,
                                          classFaces.classId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 2,
                                          slice.memberId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 3,
                                          record.insnIndex);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.opcode >= 0) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 4,
                                              record.opcode);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 4);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 5,
                                          static_cast<ca::i64>(record.kind));
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.valueInt.has_value()) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 6,
                                              *record.valueInt);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 6);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.valueBits.has_value()) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 7,
                                              *record.valueBits);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 7);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindText(handle(), memberNumberStatement.raw, 8,
                                           record.valueText.ref());
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                auto memberNumberRow = step(handle(), memberNumberStatement.raw);
                if (memberNumberRow.is_err()) return errorOf(std::move(memberNumberRow));
                resetStatement(memberNumberStatement);
                ++written;
            }
        }
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(written);
}

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceConstantFaceSlices(
    ca::i64 batchId, const std::vector<DbClassConstantFaces>& classes)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 身份校验（事务内，任一失败整批回滚返错）：每个类必须已注册——整库版
    // 同款探针。
    auto cls = prepare(handle(), "SELECT internal_name FROM classes WHERE class_id=?1");
    if (cls.is_err()) return errorOf(std::move(cls));
    auto clsStatement = std::move(cls).unwrap();
    for (const DbClassConstantFaces& classFaces : classes) {
        if (auto result = bindInt(handle(), clsStatement.raw, 1, classFaces.classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasClass = step(handle(), clsStatement.raw);
        if (hasClass.is_err()) return errorOf(std::move(hasClass));
        if (!hasClass.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "constant face slices class is not registered: " +
                                         std::to_string(classFaces.classId)));
        }
        resetStatement(clsStatement);
    }

    // memberNumbers 身份（整库版同款）：每个 memberId 必须存在且 kind=1 方法，
    // 宿主类须等于所在切片组的 classId（数值行 class_id 取宿主类——行不重复
    // 携带文本源）。
    auto member = prepare(
        handle(),
        "SELECT class_id FROM members WHERE member_id=?1 AND kind=1");
    if (member.is_err()) return errorOf(std::move(member));
    auto memberStatement = std::move(member).unwrap();
    for (const DbClassConstantFaces& classFaces : classes) {
        for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
            if (auto result = bindInt(handle(), memberStatement.raw, 1, slice.memberId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto hasMember = step(handle(), memberStatement.raw);
            if (hasMember.is_err()) return errorOf(std::move(hasMember));
            if (!hasMember.unwrap()) {
                return ca::Err(makeError(
                    AnalysisDbErrorKind::Invalid,
                    "number literal member is not a registered method: " +
                        std::to_string(slice.memberId)));
            }
            const ca::i64 ownerClassId = sqlite3_column_int64(memberStatement.raw, 0);
            resetStatement(memberStatement);
            if (ownerClassId != classFaces.classId) {
                return ca::Err(makeError(
                    AnalysisDbErrorKind::Invalid,
                    "constant face slices member does not belong to class: member " +
                        std::to_string(slice.memberId) + " class " +
                        std::to_string(ownerClassId) + " expected " +
                        std::to_string(classFaces.classId)));
            }
        }
    }

    if (batchId != 0) {
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        // 锚行合批（逐切片入口同款锚纪律——每调用一枚的锚行合成本批一次写）：
        // 每类组 (2, class_id)、每个出现的切片 (3, member_id)；INSERT OR IGNORE
        // 集合语义幂等。不加新 scope 种类、零 schema 变更。
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        for (const DbClassConstantFaces& classFaces : classes) {
            if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                            DbBatchScopeKind::Class, classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
                if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                                DbBatchScopeKind::Member, slice.memberId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
        }
    }

    // 切片语句预编译一次（组/切片循环 bind/step）：
    // - 类级两切片 DELETE 与三段 INSERT 形状和逐切片/整库入口逐字节同款；
    // - 方法体 DELETE 带 member_id != 0 字面量谓词（#214 同款）：number_literals_
    //   member 是部分索引（WHERE member_id != 0），SQLite 只对能静态蕴含其谓词
    //   的 WHERE 启用，参数化等值 member_id=?1 蕴含不了 != 0——少了它计划退化
    //   为全表扫；谓词同时守住语义边界，member 级调用永远清不掉 member_id = 0
    //   常量池行。
    auto eraseStrings = prepare(handle(), "DELETE FROM cp_strings WHERE class_id=?1");
    if (eraseStrings.is_err()) return errorOf(std::move(eraseStrings));
    auto eraseStringsStatement = std::move(eraseStrings).unwrap();

    auto eraseCpNumbers = prepare(
        handle(), "DELETE FROM number_literals WHERE class_id=?1 AND member_id=0");
    if (eraseCpNumbers.is_err()) return errorOf(std::move(eraseCpNumbers));
    auto eraseCpNumbersStatement = std::move(eraseCpNumbers).unwrap();

    auto eraseMemberNumbers = prepare(
        handle(),
        "DELETE FROM number_literals WHERE member_id=?1 AND member_id != 0");
    if (eraseMemberNumbers.is_err()) return errorOf(std::move(eraseMemberNumbers));
    auto eraseMemberNumbersStatement = std::move(eraseMemberNumbers).unwrap();

    auto stringInsert = prepare(
        handle(),
        "INSERT INTO cp_strings(class_id, kind, facet, value) VALUES(?1, ?2, ?3, ?4) "
        "ON CONFLICT(class_id, kind, facet, value) DO NOTHING");
    if (stringInsert.is_err()) return errorOf(std::move(stringInsert));
    auto stringStatement = std::move(stringInsert).unwrap();

    auto cpNumberInsert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, 0, ?2, NULL, ?3, ?4, ?5, ?6) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (cpNumberInsert.is_err()) return errorOf(std::move(cpNumberInsert));
    auto cpNumberStatement = std::move(cpNumberInsert).unwrap();

    auto memberNumberInsert = prepare(
        handle(),
        "INSERT INTO number_literals(class_id, member_id, insn_index, opcode, kind, "
        "value_int, value_bits, value_text) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
        "ON CONFLICT(class_id, member_id, insn_index, kind, value_text) DO NOTHING");
    if (memberNumberInsert.is_err()) return errorOf(std::move(memberNumberInsert));
    auto memberNumberStatement = std::move(memberNumberInsert).unwrap();

    // 逐组落定：先清后写，组序即调用序——逐切片调用的顺序语义原样合批
    //（同组多次出现时后组覆盖前组，与连续调用同款）。
    ca::usize written = 0;
    for (const DbClassConstantFaces& classFaces : classes) {
        // 类级切片一：cp_strings 全清 + 写入（空输入组 = 清空，逐切片入口
        // "空输入即清空"同款）。
        if (auto result = bindInt(handle(), eraseStringsStatement.raw, 1,
                                  classFaces.classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto stringsErased = step(handle(), eraseStringsStatement.raw);
        if (stringsErased.is_err()) return errorOf(std::move(stringsErased));
        resetStatement(eraseStringsStatement);
        for (const DbStringRecord& record : classFaces.cpStrings) {
            if (auto result = bindInt(handle(), stringStatement.raw, 1,
                                      classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), stringStatement.raw, 2,
                                      static_cast<ca::i64>(record.kind));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), stringStatement.raw, 3,
                                      // String 行 facet 归一为 0——防等值
                                      // String 行因 facet 裂行（逐切片入口
                                      // 同款）。
                                      record.kind == DbStringKind::String
                                          ? 0
                                          : static_cast<ca::i64>(record.facet));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), stringStatement.raw, 4,
                                       record.value.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto stringRow = step(handle(), stringStatement.raw);
            if (stringRow.is_err()) return errorOf(std::move(stringRow));
            resetStatement(stringStatement);
            ++written;
        }

        // 类级切片二：常量池数值（member_id = 0 哨兵）清 + 写入。
        if (auto result = bindInt(handle(), eraseCpNumbersStatement.raw, 1,
                                  classFaces.classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto cpNumbersErased = step(handle(), eraseCpNumbersStatement.raw);
        if (cpNumbersErased.is_err()) return errorOf(std::move(cpNumbersErased));
        resetStatement(eraseCpNumbersStatement);
        for (const DbNumberRecord& record : classFaces.cpNumbers) {
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 1,
                                      classFaces.classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 2,
                                      record.insnIndex);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), cpNumberStatement.raw, 3,
                                      static_cast<ca::i64>(record.kind));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (record.valueInt.has_value()) {
                if (auto result = bindInt(handle(), cpNumberStatement.raw, 4,
                                          *record.valueInt);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
            else if (auto result = bindNull(handle(), cpNumberStatement.raw, 4);
                     result.is_err()) {
                return errorOf(std::move(result));
            }
            if (record.valueBits.has_value()) {
                if (auto result = bindInt(handle(), cpNumberStatement.raw, 5,
                                          *record.valueBits);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
            }
            else if (auto result = bindNull(handle(), cpNumberStatement.raw, 5);
                     result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), cpNumberStatement.raw, 6,
                                       record.valueText.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto cpNumberRow = step(handle(), cpNumberStatement.raw);
            if (cpNumberRow.is_err()) return errorOf(std::move(cpNumberRow));
            resetStatement(cpNumberStatement);
            ++written;
        }

        // 方法体切片：member_id 定向删（!= 0 字面量谓词见上）+ 写入；未列出
        // 的成员行不被触碰——不能类级 DELETE number_literals 的原因。
        for (const DbMemberNumberSlices& slice : classFaces.memberNumbers) {
            if (auto result = bindInt(handle(), eraseMemberNumbersStatement.raw, 1,
                                      slice.memberId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto memberErased = step(handle(), eraseMemberNumbersStatement.raw);
            if (memberErased.is_err()) return errorOf(std::move(memberErased));
            resetStatement(eraseMemberNumbersStatement);
            for (const DbNumberRecord& record : slice.records) {
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 1,
                                          classFaces.classId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 2,
                                          slice.memberId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 3,
                                          record.insnIndex);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.opcode >= 0) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 4,
                                              record.opcode);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 4);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), memberNumberStatement.raw, 5,
                                          static_cast<ca::i64>(record.kind));
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.valueInt.has_value()) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 6,
                                              *record.valueInt);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 6);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (record.valueBits.has_value()) {
                    if (auto result = bindInt(handle(), memberNumberStatement.raw, 7,
                                              *record.valueBits);
                        result.is_err()) {
                        return errorOf(std::move(result));
                    }
                }
                else if (auto result = bindNull(handle(), memberNumberStatement.raw, 7);
                         result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindText(handle(), memberNumberStatement.raw, 8,
                                           record.valueText.ref());
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                auto memberNumberRow = step(handle(), memberNumberStatement.raw);
                if (memberNumberRow.is_err()) return errorOf(std::move(memberNumberRow));
                resetStatement(memberNumberStatement);
                ++written;
            }
        }
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(written);
}

ca::Result<ca::usize, AnalysisDbError> ConstantFaces::replaceResources(
    ca::i64 batchId, std::vector<DbResourceEntryInput> entries)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    // 身份校验（事务内，任一失败整批回滚返错）：每个条目必须已登记——
    // 顺手取归属 input_id，锚行去重用。
    auto entryProbe = prepare(handle(),
                              "SELECT input_id FROM entries WHERE entry_id=?1");
    if (entryProbe.is_err()) return errorOf(std::move(entryProbe));
    auto entryStatement = std::move(entryProbe).unwrap();
    std::set<ca::i64>   inputIds;
    for (const DbResourceEntryInput& input : entries) {
        if (auto result = bindInt(handle(), entryStatement.raw, 1, input.entryId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasEntry = step(handle(), entryStatement.raw);
        if (hasEntry.is_err()) return errorOf(std::move(hasEntry));
        if (!hasEntry.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "resources entry is not registered: " +
                                         std::to_string(input.entryId)));
        }
        const ca::i64 inputId = sqlite3_column_int64(entryStatement.raw, 0);
        resetStatement(entryStatement);
        inputIds.insert(inputId);
    }

    if (batchId != 0) {
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    // 整库替换：全表清空（replaceConstantFaces 对常量两表的同款做法）；
    // 空输入 = 清空全表。
    if (auto result = exec(handle(), "DELETE FROM resources"); result.is_err()) {
        return errorOf(std::move(result));
    }

    if (batchId != 0) {
        // 作用域锚：复用 input 词表值——每条目归属 input 去重后各一行
        // (1, input_id)，INSERT OR IGNORE 幂等。不加新 scope 种类、零
        // schema 变更（整库替换无逐条目写粒度，input 锚已携带本次运行的
        // 覆盖区间审计）。
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        for (const ca::i64 inputId : inputIds) {
            if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                            DbBatchScopeKind::Input, inputId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
    }

    auto valueInsert = prepare(
        handle(),
        "INSERT INTO resources(entry_id, value) VALUES(?1, ?2) "
        "ON CONFLICT(entry_id, value) DO NOTHING");
    if (valueInsert.is_err()) return errorOf(std::move(valueInsert));
    auto valueStatement = std::move(valueInsert).unwrap();

    ca::usize written = 0;
    for (const DbResourceEntryInput& input : entries) {
        for (const ca::str::Utf8String& value : input.values) {
            if (auto result = bindInt(handle(), valueStatement.raw, 1, input.entryId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), valueStatement.raw, 2, value.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto valueRow = step(handle(), valueStatement.raw);
            if (valueRow.is_err()) return errorOf(std::move(valueRow));
            resetStatement(valueStatement);
            ++written;
        }
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(written);
}

ca::Result<DbStringSearchPage, AnalysisDbError> ConstantFaces::searchStringsPaged(
    const DbStringSearchQuery& query, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    //谓词与参数按声明序编号（?1..?n），跨 COUNT 与窗口 SELECT 复用。
    std::vector<std::string> params;
    std::string              predicate;
    const auto addParam = [&params](std::string value) {
        params.push_back(std::move(value));
        return "?" + std::to_string(params.size());
    };
    const auto addPredicate = [&predicate](std::string fragment) {
        if (predicate.empty()) predicate = std::move(fragment);
        else predicate += " AND " + fragment;
    };

    //单文本面（value）——与消费方 strings 扫描面同形：只对 value 匹配，
    //owner 只作作用域。三档语义与 searchMembersPaged 的 faceClause 同款。
    const std::string needle = query.needle.to_std_string();
    if (!needle.empty()) {
        std::string clause;
        const char* face = "s.value";
        if (query.caseSensitive) {
            if (query.match == DbTextMatchKind::Exact) {
                clause = std::string(face) + " = " + addParam(needle);
            }
            else {
                std::string glob = globEscape(needle);
                glob = query.match == DbTextMatchKind::Contains ? "*" + glob + "*"
                                                                : glob + "*";
                clause = std::string(face) + " GLOB " + addParam(std::move(glob));
            }
        }
        else if (query.match == DbTextMatchKind::Exact) {
            clause = "LOWER(" + std::string(face) + ") = " + addParam(asciiLower(needle));
        }
        else {
            std::string like = likeEscape(asciiLower(needle));
            like = query.match == DbTextMatchKind::Contains ? "%" + like + "%"
                                                            : like + "%";
            clause = "LOWER(" + std::string(face) + ") LIKE " + addParam(std::move(like)) +
                     " ESCAPE '\\'";
        }
        addPredicate(std::move(clause));
    }
    if (query.stringKind.has_value()) {
        switch (*query.stringKind) {
        case DbStringKindFilter::StringLiteral:
            addPredicate("s.kind = 1");
            break;
        case DbStringKindFilter::Utf8Name:
            addPredicate("s.kind = 0 AND s.facet = 0");
            break;
        case DbStringKindFilter::Utf8Descriptor:
            addPredicate("s.kind = 0 AND s.facet = 1");
            break;
        case DbStringKindFilter::Utf8ClassRef:
            addPredicate("s.kind = 0 AND s.facet = 2");
            break;
        }
    }
    if (!query.owner.is_empty()) {
        const std::string p = addParam(query.owner.to_std_string());
        addPredicate("c.internal_name = " + p);
    }
    if (!query.packagePrefix.is_empty()) {
        const std::string p =
            addParam(globEscape(query.packagePrefix.to_std_string()) + "*");
        addPredicate("c.internal_name GLOB " + p);
    }

    //可见域：活跃锚类的常量池字符串行（与类/成员搜索同一域）。
    const std::string from =
        " FROM cp_strings s"
        " JOIN classes c ON c.class_id = s.class_id"
        " JOIN entries e ON e.entry_id = c.entry_id AND e.tombstoned = 0";
    const std::string where = predicate.empty() ? std::string() : " WHERE " + predicate;

    //全量命中数（窗口外行不进 rows）。
    DbStringSearchPage page;
    {
        const std::string countSql = "SELECT COUNT(*)" + from + where;
        auto prepared = prepare(handle(), countSql.c_str());
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (ca::usize i = 0; i < params.size(); ++i) {
            if (auto result = bindText(handle(), statement.raw,
                                       static_cast<int>(i + 1), refOfText(params[i]));
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) return ca::Ok(std::move(page));
        page.total = static_cast<ca::u64>(sqlite3_column_int64(statement.raw, 0));
    }

    //窗口行：(entry path, internal_name, 类别文本序, value) BINARY 升序 =
    //消费方命中行全序——类别文本 "constant_pool_string"(kind=1) 字典序先于
    //"constant_pool_utf8"(kind=0)，CASE 显式落定，不用 kind 数值序。
    {
        const std::string rowsSql =
            "SELECT c.internal_name, e.path, s.kind, s.facet, s.value" + from + where +
            " ORDER BY e.path, c.internal_name,"
            " CASE WHEN s.kind=1 THEN 0 ELSE 1 END, s.value LIMIT ?" +
            std::to_string(params.size() + 1) + " OFFSET ?" +
            std::to_string(params.size() + 2);
        auto prepared = prepare(handle(), rowsSql.c_str());
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (ca::usize i = 0; i < params.size(); ++i) {
            if (auto result = bindText(handle(), statement.raw,
                                       static_cast<int>(i + 1), refOfText(params[i]));
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        if (auto result = bindInt(handle(), statement.raw,
                                  static_cast<int>(params.size() + 1), limit);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), statement.raw,
                                  static_cast<int>(params.size() + 2), offset);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        for (;;) {
            auto hasRow = step(handle(), statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;
            DbStringSearchRow row;
            row.internalName = utf8Column(statement.raw, 0);
            row.entryPath    = utf8Column(statement.raw, 1);
            row.kind         = static_cast<DbStringKind>(sqlite3_column_int(statement.raw, 2));
            row.facet        = static_cast<DbUtf8Facet>(sqlite3_column_int(statement.raw, 3));
            row.value        = utf8Column(statement.raw, 4);
            page.rows.push_back(std::move(row));
        }
    }
    return ca::Ok(std::move(page));
}

ca::Result<DbResourceSearchPage, AnalysisDbError> ConstantFaces::searchResourceStringsPaged(
    const DbResourceSearchQuery& query, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    //谓词与参数按声明序编号（?1..?n），跨 COUNT 与窗口 SELECT 复用。
    std::vector<std::string> params;
    std::string              predicate;
    const auto addParam = [&params](std::string value) {
        params.push_back(std::move(value));
        return "?" + std::to_string(params.size());
    };
    const auto addPredicate = [&predicate](std::string fragment) {
        if (predicate.empty()) predicate = std::move(fragment);
        else predicate += " AND " + fragment;
    };

    //单文本面（value）——与消费方资源串扫描面同形：只对 value 匹配，资源
    //行无 owner 语义。三档语义与 searchStringsPaged 的 faceClause 同款。
    const std::string needle = query.needle.to_std_string();
    if (!needle.empty()) {
        std::string clause;
        const char* face = "r.value";
        if (query.caseSensitive) {
            if (query.match == DbTextMatchKind::Exact) {
                clause = std::string(face) + " = " + addParam(needle);
            }
            else {
                std::string glob = globEscape(needle);
                glob = query.match == DbTextMatchKind::Contains ? "*" + glob + "*"
                                                                : glob + "*";
                clause = std::string(face) + " GLOB " + addParam(std::move(glob));
            }
        }
        else if (query.match == DbTextMatchKind::Exact) {
            clause = "LOWER(" + std::string(face) + ") = " + addParam(asciiLower(needle));
        }
        else {
            std::string like = likeEscape(asciiLower(needle));
            like = query.match == DbTextMatchKind::Contains ? "%" + like + "%"
                                                            : like + "%";
            clause = "LOWER(" + std::string(face) + ") LIKE " + addParam(std::move(like)) +
                     " ESCAPE '\\'";
        }
        addPredicate(std::move(clause));
    }

    //可见域：活跃条目（墓碑除外）的资源串行。
    const std::string from =
        " FROM resources r"
        " JOIN entries e ON e.entry_id = r.entry_id AND e.tombstoned = 0";
    const std::string where = predicate.empty() ? std::string() : " WHERE " + predicate;

    //全量命中数（窗口外行不进 rows）。
    DbResourceSearchPage page;
    {
        const std::string countSql = "SELECT COUNT(*)" + from + where;
        auto prepared = prepare(handle(), countSql.c_str());
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (ca::usize i = 0; i < params.size(); ++i) {
            if (auto result = bindText(handle(), statement.raw,
                                       static_cast<int>(i + 1), refOfText(params[i]));
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) return ca::Ok(std::move(page));
        page.total = static_cast<ca::u64>(sqlite3_column_int64(statement.raw, 0));
    }

    //窗口行：(entry path, value) BINARY 升序 = 消费方资源串命中行的确定序。
    {
        const std::string rowsSql =
            "SELECT e.path, r.value" + from + where +
            " ORDER BY e.path, r.value LIMIT ?" +
            std::to_string(params.size() + 1) + " OFFSET ?" +
            std::to_string(params.size() + 2);
        auto prepared = prepare(handle(), rowsSql.c_str());
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        for (ca::usize i = 0; i < params.size(); ++i) {
            if (auto result = bindText(handle(), statement.raw,
                                       static_cast<int>(i + 1), refOfText(params[i]));
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        if (auto result = bindInt(handle(), statement.raw,
                                  static_cast<int>(params.size() + 1), limit);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), statement.raw,
                                  static_cast<int>(params.size() + 2), offset);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        for (;;) {
            auto hasRow = step(handle(), statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;
            DbResourceSearchRow row;
            row.entryPath = utf8Column(statement.raw, 0);
            row.value     = utf8Column(statement.raw, 1);
            page.rows.push_back(std::move(row));
        }
    }
    return ca::Ok(std::move(page));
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

namespace mjbase::project::db_detail {

/// @brief 常量事实面 DDL：cp_strings / number_literals / resources 三表及索引。
///
/// cp_strings：类常量池字符串。kind 二分（1 = CONSTANT_String 字面量，0 = 未被
/// String 引用的裸 UTF8）；facet 是生产方按消费方同款形状规则入库时算好的预分
/// （name/descriptor/classref），SQL 侧不复刻形状判定。UNIQUE 即引擎命中行去重
/// 口径（同类同值折叠一行）；切片替换按 class_id 前缀下探走 UNIQUE 索引。
///
/// number_literals：数值字面量。member_id = 0 哨兵 = 常量池行（无 FK——哨兵不
/// 在 members 表，归属由写入口解析承载），非 0 = 方法体行（members 只增不删
/// 保证不悬垂）。value_int / value_bits 是等值收窄键（整型值 / IEEE 位型），
/// 查询 OR 三键下推后消费方仍须数值等值终审；UNIQUE 与引擎命中行去重同口径。
/// 方法体切片替换按 member_id 下探；两条等值收窄键各建部分索引（NULL / 0 行
/// 不参与等值探）。
///
/// resources：非 class 条目的可打印串。行 = (entry_id, value)，UNIQUE 折叠与
/// 消费方命中行去重同口径；不存 offset——搜索输出不消费字节位置。value 搜索
/// 走 LIKE/GLOB 扫描，无独立索引。
const char* const kConstantFacesSql[] = {
    "CREATE TABLE IF NOT EXISTS cp_strings("
    "  string_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  class_id INTEGER NOT NULL REFERENCES classes(class_id) ON DELETE CASCADE,"
    "  kind INTEGER NOT NULL CHECK(kind IN (0,1)),"
    "  facet INTEGER NOT NULL CHECK(facet IN (0,1,2)),"
    "  value TEXT NOT NULL,"
    "  UNIQUE(class_id, kind, facet, value)"
    ")",
    "CREATE TABLE IF NOT EXISTS number_literals("
    "  literal_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  class_id INTEGER NOT NULL REFERENCES classes(class_id) ON DELETE CASCADE,"
    "  member_id INTEGER NOT NULL DEFAULT 0,"
    "  insn_index INTEGER NOT NULL DEFAULT -1,"
    "  opcode INTEGER,"
    "  kind INTEGER NOT NULL CHECK(kind IN (0,1,2,3)),"
    "  value_int INTEGER,"
    "  value_bits INTEGER,"
    "  value_text TEXT NOT NULL,"
    "  UNIQUE(class_id, member_id, insn_index, kind, value_text)"
    ")",
    "CREATE INDEX IF NOT EXISTS number_literals_member ON number_literals(member_id) "
    "  WHERE member_id != 0",
    "CREATE INDEX IF NOT EXISTS number_literals_value_int ON number_literals(value_int) "
    "  WHERE value_int IS NOT NULL",
    "CREATE INDEX IF NOT EXISTS number_literals_value_bits ON number_literals(value_bits) "
    "  WHERE value_bits IS NOT NULL",
    "CREATE TABLE IF NOT EXISTS resources("
    "  resource_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  entry_id INTEGER NOT NULL REFERENCES entries(entry_id) ON DELETE CASCADE,"
    "  value TEXT NOT NULL,"
    "  UNIQUE(entry_id, value)"
    ")",
};

extern const DdlGroup kConstantFacesDdl{kConstantFacesSql};

}   // namespace mjbase::project::db_detail

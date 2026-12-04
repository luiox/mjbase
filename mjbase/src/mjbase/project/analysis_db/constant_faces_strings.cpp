#include "mjbase/project/analysis_db/constant_faces.hpp"

#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/text_match.hpp"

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

}   // namespace mjbase::project

#include "mjbase/project/analysis_db/constant_faces.hpp"

#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/text_match.hpp"

namespace mjbase::project {

using namespace db_detail;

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
    // 探针同时取归属 input_id，供锚行去重用。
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
        // 作用域锚：每条目归属 input 去重后各一行 (1, input_id)，INSERT OR
        // IGNORE 幂等——整库替换无逐条目写粒度，input 锚已携带本次运行的
        // 覆盖区间审计。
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

}   // namespace mjbase::project

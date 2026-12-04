#include "mjbase/project/analysis_db/search.hpp"

#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/text_match.hpp"

namespace mjbase::project {

using namespace db_detail;

ca::Result<DbClassSearchPage, AnalysisDbError> FactSearch::searchClassesPaged(
    const DbClassSearchQuery& query, ca::i64 limit, ca::i64 offset) const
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

    const std::string needle = query.needle.to_std_string();
    if (!needle.empty()) {
        if (query.caseSensitive) {
            if (query.match == DbTextMatchKind::Exact) {
                const std::string p = addParam(needle);
                addPredicate("(c.internal_name = " + p + " OR e.path = " + p + ")");
            }
            else {
                std::string glob = globEscape(needle);
                glob = query.match == DbTextMatchKind::Contains ? "*" + glob + "*" : glob + "*";
                const std::string p = addParam(std::move(glob));
                addPredicate("(c.internal_name GLOB " + p + " OR e.path GLOB " + p + ")");
            }
        }
        else if (query.match == DbTextMatchKind::Exact) {
            const std::string p = addParam(asciiLower(needle));
            addPredicate("(LOWER(c.internal_name) = " + p + " OR LOWER(e.path) = " + p + ")");
        }
        else {
            std::string like = likeEscape(asciiLower(needle));
            like = query.match == DbTextMatchKind::Contains ? "%" + like + "%" : like + "%";
            const std::string p = addParam(std::move(like));
            addPredicate("(LOWER(c.internal_name) LIKE " + p + " ESCAPE '\\' OR"
                         " LOWER(e.path) LIKE " + p + " ESCAPE '\\')");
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

    //可见域：关联活跃条目的类（跨输入并集；墓碑/无锚不在面内）。
    const std::string from =
        " FROM classes c JOIN entries e ON e.entry_id = c.entry_id AND e.tombstoned = 0";
    const std::string where = predicate.empty() ? std::string() : " WHERE " + predicate;

    //全量命中数（窗口外行不进 rows）。
    DbClassSearchPage page;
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

    //窗口行：(entry path, internal_name) BINARY 升序 = 消费方命中行全序。
    {
        const std::string rowsSql = "SELECT c.internal_name, e.path" + from + where +
                                    " ORDER BY e.path, c.internal_name LIMIT ?" +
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
            DbClassSearchRow row;
            row.internalName = utf8Column(statement.raw, 0);
            row.entryPath    = utf8Column(statement.raw, 1);
            page.rows.push_back(std::move(row));
        }
    }
    return ca::Ok(std::move(page));
}

ca::Result<DbMemberSearchPage, AnalysisDbError> FactSearch::searchMembersPaged(
    const DbMemberSearchQuery& query, ca::i64 limit, ca::i64 offset) const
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

    //五个文本面（类内部名 / 成员 name / descriptor / signature / 空接复合
    //串）与消费方扫描面逐面同形：同一匹配档下任一面命中即命中。复合串按
    //单空格拼接（signature 为空时尾部留一个空格——与扫描面的拼接字节序
    //逐字节一致，contains 跨面查询的命中域不漂移）。
    const std::string composite =
        "c.internal_name || ' ' || m.name || ' ' || m.descriptor || ' ' || m.signature";
    const std::string needle = query.needle.to_std_string();
    if (!needle.empty()) {
        //同一档的匹配子句模板 × 五面 OR。
        const auto faceClause = [&](const std::string& face) -> std::string {
            if (query.caseSensitive) {
                if (query.match == DbTextMatchKind::Exact) {
                    return face + " = " + addParam(needle);
                }
                std::string glob = globEscape(needle);
                glob = query.match == DbTextMatchKind::Contains ? "*" + glob + "*" : glob + "*";
                return face + " GLOB " + addParam(std::move(glob));
            }
            if (query.match == DbTextMatchKind::Exact) {
                return "LOWER(" + face + ") = " + addParam(asciiLower(needle));
            }
            std::string like = likeEscape(asciiLower(needle));
            like = query.match == DbTextMatchKind::Contains ? "%" + like + "%" : like + "%";
            return "LOWER(" + face + ") LIKE " + addParam(std::move(like)) + " ESCAPE '\\'";
        };
        addPredicate("(" + faceClause("c.internal_name") + " OR" +
                     " " + faceClause("m.name") + " OR" +
                     " " + faceClause("m.descriptor") + " OR" +
                     " " + faceClause("m.signature") + " OR" +
                     " " + faceClause(composite) + ")");
    }
    if (query.memberKind.has_value()) {
        addPredicate("m.kind = " +
                     std::to_string(static_cast<int>(*query.memberKind)));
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

    //可见域：关联活跃条目的类之成员（跨输入并集；墓碑/无锚类不在面内）。
    const std::string from =
        " FROM members m"
        " JOIN classes c ON c.class_id = m.class_id"
        " JOIN entries e ON e.entry_id = c.entry_id AND e.tombstoned = 0";
    const std::string where = predicate.empty() ? std::string() : " WHERE " + predicate;

    //全量命中数（窗口外行不进 rows）。
    DbMemberSearchPage page;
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

    //窗口行：(entry path, internal_name, name, descriptor, kind) BINARY 升序
    //= 消费方命中行全序（field 字典序先于 method 与 kind 数值序一致）。
    {
        const std::string rowsSql =
            "SELECT c.internal_name, e.path, m.kind, m.name, m.descriptor, m.signature" +
            from + where +
            " ORDER BY e.path, c.internal_name, m.name, m.descriptor, m.kind LIMIT ?" +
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
            DbMemberSearchRow row;
            row.internalName = utf8Column(statement.raw, 0);
            row.entryPath    = utf8Column(statement.raw, 1);
            row.kind = static_cast<DbMemberKind>(sqlite3_column_int(statement.raw, 2));
            row.name        = utf8Column(statement.raw, 3);
            row.descriptor  = utf8Column(statement.raw, 4);
            row.signature   = utf8Column(statement.raw, 5);
            page.rows.push_back(std::move(row));
        }
    }
    return ca::Ok(std::move(page));
}

}   // namespace mjbase::project

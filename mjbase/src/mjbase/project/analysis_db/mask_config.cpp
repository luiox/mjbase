#include "mjbase/project/analysis_db/mask_config.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/mask_regex_engine.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

ca::Result<DbMaskRuleReplaceStats, AnalysisDbError> MaskConfig::replaceMaskRules(
    std::vector<DbMaskRuleInput> rules, ca::i64 producerId)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRegisteredProducer(handle(), producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    // 整批校验前置（含编译性，与求值器 MaskEvaluator::build 同源）：任何
    // 一条非法整批不写库。
    if (rules.size() > kMaximumMaskRules) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "mask rule count " + std::to_string(rules.size()) +
                                     " exceeds maximum " + std::to_string(kMaximumMaskRules)));
    }
    for (ca::usize index = 0; index < rules.size(); ++index) {
        const DbMaskRuleInput& rule = rules[index];
        const std::string where = "mask rule[" + std::to_string(index) + "]";
        if (rule.pattern.is_empty()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid, where + ": pattern is empty"));
        }
        if (hasNul(rule.pattern)) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     where + ": pattern must not contain NUL"));
        }
        if (rule.pattern.byte_length() > kMaximumMaskPatternBytes) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Invalid,
                where + ": pattern length " + std::to_string(rule.pattern.byte_length()) +
                    " exceeds maximum " + std::to_string(kMaximumMaskPatternBytes)));
        }
        auto compiled = MaskRegex::compile(std::string_view(
            reinterpret_cast<const char*>(rule.pattern.data()), rule.pattern.byte_length()));
        if (compiled.is_err()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     where + ": pattern failed to compile: " +
                                         std::move(compiled).unwrap_err().message.to_std_string()));
        }
        if (hasNul(rule.note)) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     where + ": note must not contain NUL"));
        }
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    DbMaskRuleReplaceStats stats;
    {
        auto prepared = prepare(handle(), "SELECT COUNT(*) FROM mask_rules");
        if (prepared.is_err()) return errorOf(std::move(prepared));
        auto statement = std::move(prepared).unwrap();
        auto hasRow    = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        stats.retired = hasRow.unwrap() ? sqlite3_column_int64(statement.raw, 0) : 0;
    }
    if (auto result = exec(handle(), "DELETE FROM mask_rules"); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto insert = prepare(handle(),
                          "INSERT INTO mask_rules(priority, pattern, action, note, producer_id) "
                          "VALUES(?1, ?2, ?3, ?4, ?5)");
    if (insert.is_err()) return errorOf(std::move(insert));
    auto insertStatement = std::move(insert).unwrap();
    for (const DbMaskRuleInput& rule : rules) {
        // 语句批次内复用：上一轮 step 至 DONE 后必须 reset 才能重新绑定。
        resetStatement(insertStatement);
        if (auto result = bindInt(handle(), insertStatement.raw, 1, rule.priority);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), insertStatement.raw, 2, rule.pattern);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), insertStatement.raw, 3,
                                  static_cast<ca::i64>(rule.action));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), insertStatement.raw, 4, rule.note);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        // 行级归属：0 = 匿名写入（producer_id 落 NULL），非 0 整批统一盖章。
        if (auto result = producerId > 0 ? bindInt(handle(), insertStatement.raw, 5, producerId)
                                         : bindNull(handle(), insertStatement.raw, 5);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), insertStatement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        ++stats.total;
        ++stats.created;
    }
    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(stats);
}

ca::Result<std::vector<DbMaskRule>, AnalysisDbError> MaskConfig::listMaskRules() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(handle(),
                            "SELECT rule_id, priority, pattern, action, note, hit_count, "
                            "producer_id FROM mask_rules ORDER BY priority, rule_id");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbMaskRule> rules;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbMaskRule rule;
        rule.ruleId     = sqlite3_column_int64(statement.raw, 0);
        rule.priority   = sqlite3_column_int(statement.raw, 1);
        rule.pattern    = utf8Column(statement.raw, 2);
        rule.action     = sqlite3_column_int(statement.raw, 3) != 0 ? MaskAction::Mask
                                                                    : MaskAction::Allow;
        rule.note       = utf8Column(statement.raw, 4);
        rule.hitCount   = sqlite3_column_int64(statement.raw, 5);
        // NULL = 匿名写入，读回 0（与 renames 行级归属同口径）。
        rule.producerId = sqlite3_column_int64(statement.raw, 6);
        rules.push_back(std::move(rule));
    }
    return ca::Ok(std::move(rules));
}

ca::Result<void, AnalysisDbError> MaskConfig::setMaskTrustLevel(MaskTrustLevel level,
                                                                ca::i64        producerId)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRegisteredProducer(handle(), producerId); result.is_err()) {
        return errorOf(std::move(result));
    }

    // 信任级别值与归属伴随键（v7 #143）同事务落库：归属随每次设置整体刷新
    // （last-write-wins 口径同 renames），匿名写入清除伴随键。
    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    auto prepared = prepare(handle(),
                            "INSERT INTO meta(key, value) VALUES('mask_trust_level', ?1) "
                            "ON CONFLICT(key) DO UPDATE SET value=excluded.value");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    const char*    value = level == MaskTrustLevel::Untrusted ? "untrusted" : "trusted";
    if (auto result = bindText(handle(), statement.raw, 1,
                               ca::str::Utf8StringRef::from_cstr(value));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));

    if (producerId > 0) {
        auto stampPrepared = prepare(
            handle(),
            "INSERT INTO meta(key, value) VALUES('mask_trust_level_producer', ?1) "
            "ON CONFLICT(key) DO UPDATE SET value=excluded.value");
        if (stampPrepared.is_err()) return errorOf(std::move(stampPrepared));
        auto stampStatement = std::move(stampPrepared).unwrap();
        if (auto result = bindText(handle(), stampStatement.raw, 1,
                                   ca::str::Utf8StringRef::from_string_view(
                                       std::to_string(producerId)));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto stamped = step(handle(), stampStatement.raw);
        if (stamped.is_err()) return errorOf(std::move(stamped));
    }
    else {
        // 匿名写入 = 回到无归属态：伴随键整行清除（缺键即匿名，读路径无歧义）。
        if (auto result = exec(handle(),
                               "DELETE FROM meta WHERE key='mask_trust_level_producer'");
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }
    return txn.commit();
}

ca::Result<MaskTrustLevel, AnalysisDbError> MaskConfig::maskTrustLevel() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared =
        prepare(handle(), "SELECT value FROM meta WHERE key='mask_trust_level'");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    auto hasRow    = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(MaskTrustLevel::Trusted);

    const auto value = textColumn(statement.raw, 0);
    if (value == "untrusted") return ca::Ok(MaskTrustLevel::Untrusted);
    if (value == "trusted") return ca::Ok(MaskTrustLevel::Trusted);
    return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                             "mask trust level marker is invalid: " + value));
}

ca::Result<void, AnalysisDbError> MaskConfig::recordMaskRuleHits(
    const std::vector<ca::i64>& ruleIds)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (ruleIds.empty()) return ca::Ok();

    // 按出现次数逐 id 累加：出口按行记账，同批重复 id 各计一次。
    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    auto prepared = prepare(handle(),
                            "UPDATE mask_rules SET hit_count = hit_count + 1 "
                            "WHERE rule_id = ?1");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    for (const ca::i64 ruleId : ruleIds) {
        // 语句批次内复用：上一轮 step 至 DONE 后必须 reset 才能重新绑定。
        resetStatement(statement);
        if (auto result = bindInt(handle(), statement.raw, 1, ruleId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        // 未知 rule_id 的 0 行更新静默跳过：命中记账不因规则替换竞态失败。
    }
    return txn.commit();
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

const char* const kMaskConfigSql[] = {
    // 出口遮蔽层（v4）：规则是项目级配置（整体替换、rule_id 单调分配），
    // hit_count 是命中记账（含被 suspect 压制的 allow 命中），查询序与
    // 求值器装载序同源：(priority, rule_id) 升序。
    // 行级归属（v7 #143 遗留回填）：与 renames 同为覆盖层与配置型小表，
    // 行级归属即语义。可空外键追加在列序末位，既有列序与既有索引保持
    // 不动；NULL = 匿名写入（写入口 producerId 缺省 0），整体替换后新行
    // 统一盖章，覆盖来源事后可查。
    "CREATE TABLE IF NOT EXISTS mask_rules("
    "  rule_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  priority INTEGER NOT NULL DEFAULT 0,"
    "  pattern TEXT NOT NULL,"
    "  action INTEGER NOT NULL CHECK(action IN (0,1)),"
    "  note TEXT NOT NULL DEFAULT '',"
    "  hit_count INTEGER NOT NULL DEFAULT 0,"
    "  producer_id INTEGER REFERENCES producers(producer_id)"
    ")",
    "CREATE INDEX IF NOT EXISTS mask_rules_order ON mask_rules(priority, rule_id)",
};

extern const DdlGroup kMaskConfigDdl{kMaskConfigSql};

}   // namespace mjbase::project::db_detail

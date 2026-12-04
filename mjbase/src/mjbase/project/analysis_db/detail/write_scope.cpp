#include "mjbase/project/analysis_db/detail/write_scope.hpp"

#include <string>
#include <utility>
#include <sqlite3.h>

namespace mjbase::project::db_detail {

/// @brief 行级归属写入口共用的生产者门（renames 覆盖层与 mask 配置面）：
///        0 = 匿名写入放行；非 0 必须已注册（FK 也拦，但先查给出可诊断
///        错误）；负值是调用方契约错误。
ca::Result<void, AnalysisDbError> validateRegisteredProducer(sqlite3* db, ca::i64 producerId)
{
    if (producerId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "producer id must not be negative"));
    }
    if (producerId == 0) return ca::Ok();

    auto selected = prepare(db, "SELECT 1 FROM producers WHERE producer_id=?1");
    if (selected.is_err()) return errorOf(std::move(selected));
    auto statement = std::move(selected).unwrap();
    if (auto result = bindInt(db, statement.raw, 1, producerId); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "producer is not registered: " + std::to_string(producerId)));
    }
    return ca::Ok();
}

/// @brief 写入口的批次挂靠门（#143 批 3 fail-loud 拒绝面）：batchId 必须
///        已注册且未收尾；调用方保证 batchId != 0（0 = 无批写入，不调本门）。
///        在调用方事务内执行：BEGIN IMMEDIATE 持写锁后校验与写入原子。
ca::Result<void, AnalysisDbError> validateOpenBatchForWrite(sqlite3* db, ca::i64 batchId)
{
    auto selected = prepare(db, "SELECT finished_at FROM batches WHERE batch_id=?1");
    if (selected.is_err()) return errorOf(std::move(selected));
    auto statement = std::move(selected).unwrap();
    if (auto result = bindInt(db, statement.raw, 1, batchId); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch is not registered: " + std::to_string(batchId)));
    }
    if (!textColumn(statement.raw, 0).empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch is already closed: " + std::to_string(batchId)));
    }
    return ca::Ok();
}

/// @brief 单条作用域锚写入（INSERT OR IGNORE：作用域是集合语义，同批重复
///        覆盖同一区间幂等，不是日志）。调用方负责事务边界。
ca::Result<void, AnalysisDbError> writeScopeRow(sqlite3*        db,
                                                sqlite3_stmt*   statement,
                                                ca::i64         batchId,
                                                DbBatchScopeKind scopeKind,
                                                ca::i64         scopeId)
{
    // 语句批次内复用：上一轮 step 至 DONE 后必须 reset 才能重新绑定。
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    if (auto result = bindInt(db, statement, 1, batchId); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, statement, 2, static_cast<ca::i64>(scopeKind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, statement, 3, scopeId); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto done = step(db, statement);
    if (done.is_err()) return errorOf(std::move(done));
    return ca::Ok();
}

}   // namespace mjbase::project::db_detail

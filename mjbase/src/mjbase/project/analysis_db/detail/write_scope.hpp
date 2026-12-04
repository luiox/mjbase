#pragma once

#include <sqlite3.h>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/producer_registry.hpp"

namespace mjbase::project::db_detail {

/// @brief 事实写入口的共用门：生产者已注册、批次可挂靠、作用域锚落行。
///
/// 挂靠纪律：写入口以 `batchId` 首参挂靠批次——0 = 无批写入（不落作用域
/// 行）；非 0 必须是未收尾的已注册批次，命中后落对应作用域行。

/// @brief 行级归属写入口共用的生产者门：0 = 匿名写入放行；非 0 必须已注册
///        （外键也拦，但先查给出可诊断错误）；负值是调用方契约错误。
ca::Result<void, AnalysisDbError> validateRegisteredProducer(sqlite3* db, ca::i64 producerId);

/// @brief 批次挂靠门：batchId 必须是未收尾的已注册批次。调用方保证 batchId 非 0
///        （0 = 无批写入，不调本门）；在调用方事务内执行，校验与写入原子。
ca::Result<void, AnalysisDbError> validateOpenBatchForWrite(sqlite3* db, ca::i64 batchId);

/// @brief 作用域锚落行语句（调用方预编译后在批内复用）。
constexpr const char* kScopeRowInsertSql =
    "INSERT OR IGNORE INTO batch_scopes(batch_id, scope_kind, scope_id) VALUES(?1, ?2, ?3)";

/// @brief 单条作用域锚写入（INSERT OR IGNORE：作用域是集合语义，同批重复覆盖
///        同一区间幂等）。调用方负责事务边界。
ca::Result<void, AnalysisDbError> writeScopeRow(sqlite3*         db,
                                                sqlite3_stmt*    statement,
                                                ca::i64          batchId,
                                                DbBatchScopeKind scopeKind,
                                                ca::i64          scopeId);

}   // namespace mjbase::project::db_detail

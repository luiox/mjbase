#pragma once

#include <sqlite3.h>

#include <string>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/producer_registry.hpp"

namespace mjbase::project::db_detail {

/// @brief 批次行的开批与收尾（`batches` 表的唯一写入口）。
///
/// 批次是逻辑写入运行，不是事务：开批只落 started 行，各写入口在各自事务内
/// 写事实与作用域行，收尾写 finished_at 与计数。中途失败留下 finished_at 为空
/// 的残批——合法审计状态，不算脏数据。

/// @brief 批次种类 → `batches.kind` 词表（与 DDL 的 CHECK 约束逐字同源）；
///        词表外返回 nullptr。
const char* batchKindToSql(DbBatchKind kind);

/// @brief `batches.kind` 词表 → 批次种类；词表外视为库损坏。
ca::Result<DbBatchKind, AnalysisDbError> batchKindFromSql(const std::string& text);

/// @brief 开批：校验生产者已注册后落 started 行。
///
/// @p producerId 必须为正且已注册、@p kind 在词表内、@p note 不含 NUL，
/// 否则 `Invalid` 且不开批。
/// @return 批次 id。
ca::Result<ca::i64, AnalysisDbError> beginBatch(sqlite3*                      db,
                                                ca::i64                        producerId,
                                                DbBatchKind                    kind,
                                                const ca::str::Utf8StringRef& note);

/// @brief 收尾批：写 finished_at 与写入计数。
///
/// 批次不存在或已收尾 → `Invalid`（重复收尾是调用方契约错误）；计数为负 →
/// `Invalid`。
ca::Result<void, AnalysisDbError> finishBatch(sqlite3* db, ca::i64 batchId,
                                              const DbBatchCounts& counts);

}   // namespace mjbase::project::db_detail

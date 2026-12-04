#pragma once

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"

#include "mjbase/project/analysis_db/common.hpp"

struct sqlite3;

namespace mjbase::project::db_detail {

/// @brief 建库与原地迁移的 DDL 登记。
///
/// 每个分面自带自己表的 DDL（定义在分面的 .cpp）；新库按 `kSchemaGroups`
/// 的顺序逐组执行，旧库原地迁移按 `kSchemaMigrations` 重放对应的组。语句
/// 一律带 `IF NOT EXISTS`——建库与迁移重放是同一个动作。

/// @brief 一组建表语句。
struct DdlGroup
{
    const char* const* statements = nullptr;
    ca::usize         count      = 0;

    template <ca::usize N>
    constexpr DdlGroup(const char* const (&sql)[N]) : statements(sql), count(N) {}
    constexpr DdlGroup() = default;
};

extern const DdlGroup kMetaDdl;           ///< 连接核心：meta 自描述表
extern const DdlGroup kEntryIdentityDdl;  ///< inputs / entries
extern const DdlGroup kClassFactsDdl;     ///< classes / interfaces / members
extern const DdlGroup kReferenceFactsDdl; ///< refs
extern const DdlGroup kRenameOverlayDdl;  ///< renames
extern const DdlGroup kMaskConfigDdl;     ///< mask_rules
extern const DdlGroup kProducerRegistryDdl; ///< producers / batches / batch_scopes
extern const DdlGroup kMethodVersionsDdl; ///< method_versions
extern const DdlGroup kClosureStoreDdl;   ///< closure_batches / closure_members
extern const DdlGroup kConstantFacesDdl;  ///< cp_strings / number_literals / resources

/// @brief 建库序（全部分面的 DDL 组）；新分面在末尾追加一行。
extern const DdlGroup* const kSchemaGroups[];
extern const ca::usize      kSchemaGroupCount;

/// @brief 原地迁移步：以 `fromVersion` 打开的 ReadWrite 库执行 `ddl` 后升到
///        `toVersion`。只登记紧邻上一版的一步。
struct SchemaMigration
{
    ca::u32         fromVersion;
    ca::u32         toVersion;
    const DdlGroup* ddl;
};

extern const SchemaMigration kSchemaMigrations[];
extern const ca::usize      kSchemaMigrationCount;

/// @brief 顺序执行一组 DDL；调用方负责事务边界。
ca::Result<void, AnalysisDbError> applyDdlGroup(sqlite3* db, const DdlGroup& group);

}   // namespace mjbase::project::db_detail

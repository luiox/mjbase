#pragma once

#include <memory>

#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/class_facts.hpp"
#include "mjbase/project/analysis_db/class_relevance.hpp"
#include "mjbase/project/analysis_db/closure_store.hpp"
#include "mjbase/project/analysis_db/census.hpp"
#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/constant_faces.hpp"
#include "mjbase/project/analysis_db/entry_identity.hpp"
#include "mjbase/project/analysis_db/identity_migration.hpp"
#include "mjbase/project/analysis_db/mask_config.hpp"
#include "mjbase/project/analysis_db/method_versions.hpp"
#include "mjbase/project/analysis_db/producer_registry.hpp"
#include "mjbase/project/analysis_db/references.hpp"
#include "mjbase/project/analysis_db/rename_overlay.hpp"
#include "mjbase/project/analysis_db/search.hpp"

namespace mjbase::project {

/// @file
/// @brief 分析数据库：单文件 SQLite 工程库，承载稳定身份、重命名覆盖层与分析事实。
///
/// - 单文件 `.mjdb`，打开期间由 SQLite 维护 `-wal` / `-shm` 伴随文件；
///   `save()` / `close()` 做 checkpoint，收敛回单文件。
/// - `classes` / `members` 在首次登记时分配单调 ID，只增不删；显示名重命名只动
///   `renames` 覆盖层，不改身份、不触发分析；真改名落盘后经
///   `migrateIdentities` 把新名写回身份登记，ID 不变，分析事实继续复用。
/// - 分析事实层是原始字节码的直接编码事实（类头、成员清单、指令级引用）；
///   解析、重写与增量失效由上层负责，本层只做批量入库与索引查询。
/// - 批量写入口都走单事务 + 预编译语句复用；任一行失败整批回滚，不留半截事实。
/// - SQL 只出现在 `analysis_db/` 的实现与 `detail/` 头里，公开面不暴露句柄或
///   表结构；错误统一走 `ca::Result<T, AnalysisDbError>`，不抛异常。
///
/// 结构：一个事实层一个分面（`analysis_db/<层>.hpp`，各自带 DTO 与 DDL），
/// `AnalysisDb` 把全部分面拼成一个具体类，调用面是平的：
/// `db.renameClass("example/Main", "example/App")`。新增一个层 = 新增一对
/// hpp/cpp + 在本类基类列表与 `db_detail::kSchemaGroups` 各加一行，既有分面
/// 不动。
///
/// 线程模型：一个 `AnalysisDb` 实例持有一个连接，不是线程安全的；写由单连接
/// 串行化。只读打开不获取写锁、不触发任何分析。

/// @brief 分析数据库连接（单文件、单连接、非线程安全）。
///
/// 各事实层的方法按分面拆在各基类里，全部经本类平铺暴露：
/// `RenameOverlay`、`IdentityMigration`、`EntryIdentity`、`ClassFacts`、
/// `ReferenceFacts`、`FactSearch`、`ClassRelevance`、`ConstantFaces`、
/// `CensusProjection`、`MaskConfig`、`ProducerRegistry`、`MethodVersions`、
/// `ClosureStore`。
class AnalysisDb final : public virtual db_detail::Facet,
                         public RenameOverlay,
                         public IdentityMigration,
                         public EntryIdentity,
                         public ClassFacts,
                         public ReferenceFacts,
                         public FactSearch,
                         public ClassRelevance,
                         public ConstantFaces,
                         public CensusProjection,
                         public MaskConfig,
                         public ProducerRegistry,
                         public MethodVersions,
                         public ClosureStore
{
public:
    /// @brief 打开或创建数据库。
    ///
    /// - `ReadWrite`：文件不存在时创建空库并写入 schema；
    /// - `ReadOnly`：文件必须已存在且是已保存的分析库，不创建、不写；
    /// - 已存在但 application_id / user_version / meta.kind 不匹配 → `Schema`；
    ///   非 SQLite 文件 → `Open`。
    ///
    /// 返回的连接析构时自动 checkpoint 并关闭；需要可观测错误时显式调用 `close()`。
    static ca::Result<AnalysisDb, AnalysisDbError> open(
        const ca::str::Utf8StringRef& path,
        AnalysisDbOpenMode            mode = AnalysisDbOpenMode::ReadWrite);

    AnalysisDb(AnalysisDb&&) noexcept;
    AnalysisDb& operator=(AnalysisDb&&) noexcept;
    AnalysisDb(const AnalysisDb&) = delete;
    AnalysisDb& operator=(const AnalysisDb&) = delete;
    ~AnalysisDb();

private:
    explicit AnalysisDb(std::unique_ptr<db_detail::Connection> connection) noexcept;

    db_detail::Connection* connection() const noexcept override;

    std::unique_ptr<db_detail::Connection> connection_;
};

}   // namespace mjbase::project

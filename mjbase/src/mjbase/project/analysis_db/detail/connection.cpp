#include "mjbase/project/analysis_db/detail/connection.hpp"

#include <memory>
#include <string>
#include <utility>

#include "mjbase/project/analysis_db/detail/schema.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project::db_detail {

namespace {

/// 等锁上限（毫秒）：单写连接串行化，第二写者等到这里超时再报 `Io`。
constexpr int kBusyTimeoutMs = 5000;

}   // namespace

/// 连接核心自有的唯一一张表：数据库自描述。
const char* const kMetaSql[] = {
    "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID",
};

extern const DdlGroup kMetaDdl{kMetaSql};

Connection::~Connection()
{
    if (handle_ != nullptr) sqlite3_close_v2(handle_);
}

ca::Result<std::unique_ptr<Connection>, AnalysisDbError> Connection::open(
    const ca::str::Utf8StringRef& path, AnalysisDbOpenMode mode)
{
    if (path.is_empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "database path must not be empty"));
    }
    if (hasNul(path)) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "database path must not contain NUL"));
    }

    const std::string filePath = path.to_std_string();
    int               flags    = SQLITE_OPEN_FULLMUTEX;
    if (mode == AnalysisDbOpenMode::ReadOnly) {
        flags |= SQLITE_OPEN_READONLY;
    }
    else {
        flags |= SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    }

    sqlite3*  handle = nullptr;
    const int rc     = sqlite3_open_v2(filePath.c_str(), &handle, flags, nullptr);
    if (rc != SQLITE_OK) {
        std::string detail =
            handle != nullptr ? sqlite3_errmsg(handle) : std::string("out of memory");
        if (handle != nullptr) sqlite3_close_v2(handle);
        return ca::Err(makeError(kindOf(rc), "open '" + filePath + "' failed: " + detail));
    }

    auto connection     = std::make_unique<Connection>(Construction{});
    connection->handle_ = handle;
    connection->mode_   = mode;

    if (sqlite3_busy_timeout(handle, kBusyTimeoutMs) != SQLITE_OK) {
        return ca::Err(sqliteFailure(handle, "set busy timeout failed"));
    }
    if (auto result = exec(handle, "PRAGMA foreign_keys=ON"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (mode == AnalysisDbOpenMode::ReadWrite) {
        if (auto result = exec(handle, "PRAGMA journal_mode=WAL"); result.is_err()) {
            return errorOf(std::move(result));
        }
        // NORMAL（WAL）：应用崩溃不丢已提交事务，断电最多丢最近 checkpoint
        // 之后的提交——分析工作库的正确权衡；FULL 的每次提交 fsync 在大批量
        // 导入场景无观测收益。
        if (auto result = exec(handle, "PRAGMA synchronous=NORMAL"); result.is_err()) {
            return errorOf(std::move(result));
        }
        // 默认 2MB page cache 在整库导入（数百万行引用、二级索引随机落页）下
        // 持续颠簸；给到 256MB 后索引维护基本全内存。temp_store 同理服务
        // 排序与临时 B-tree。
        if (auto result = exec(handle, "PRAGMA cache_size=-262144"); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = exec(handle, "PRAGMA temp_store=MEMORY"); result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    auto applicationId = queryScalarInt(handle, "PRAGMA application_id");
    if (applicationId.is_err()) return errorOf(std::move(applicationId));
    auto userVersion = queryScalarInt(handle, "PRAGMA user_version");
    if (userVersion.is_err()) return errorOf(std::move(userVersion));

    const ca::i64 appId = applicationId.unwrap();
    ca::i64       version = userVersion.unwrap();

    if (appId == 0 && version == 0) {
        auto tableCount = queryScalarInt(
            handle,
            "SELECT COUNT(*) FROM sqlite_master "
            "WHERE type='table' AND name NOT LIKE 'sqlite_%'");
        if (tableCount.is_err()) return errorOf(std::move(tableCount));

        if (tableCount.unwrap() > 0) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Schema,
                "database has user tables but no mjbase analysis database marker"));
        }
        if (mode == AnalysisDbOpenMode::ReadOnly) {
            return ca::Err(makeError(AnalysisDbErrorKind::Open,
                                     "database is not initialized: " + filePath));
        }

        auto transaction = Transaction::begin(handle);
        if (transaction.is_err()) return errorOf(std::move(transaction));
        auto txn = std::move(transaction).unwrap();

        for (ca::usize i = 0; i < kSchemaGroupCount; ++i) {
            if (auto result = applyDdlGroup(handle, *kSchemaGroups[i]); result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        if (auto result = exec(handle,
                               "INSERT INTO meta(key, value) VALUES('kind', 'mjbase-analysis-db')");
            result.is_err()) {
            return errorOf(std::move(result));
        }
        const std::string applicationIdSql =
            "PRAGMA application_id = " + std::to_string(kAnalysisDbApplicationId);
        if (auto result = exec(handle, applicationIdSql.c_str()); result.is_err()) {
            return errorOf(std::move(result));
        }
        const std::string userVersionSql =
            "PRAGMA user_version = " + std::to_string(kAnalysisDbSchemaVersion);
        if (auto result = exec(handle, userVersionSql.c_str()); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = txn.commit(); result.is_err()) {
            return errorOf(std::move(result));
        }
        connection->schemaVersion_ = kAnalysisDbSchemaVersion;
        return ca::Ok(std::move(connection));
    }

    if (appId != static_cast<ca::i64>(kAnalysisDbApplicationId)) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "not an mjbase analysis database (application_id=" +
                                     std::to_string(appId) + ")"));
    }

    // 原地迁移：只收编紧邻上一版；建表与版本号同事务提交（user_version 存
    // 数据库头）。ReadOnly 连接不写库，旧版只读开库维持 fail-loud。
    for (ca::usize i = 0; i < kSchemaMigrationCount; ++i) {
        const SchemaMigration& step = kSchemaMigrations[i];
        if (static_cast<ca::i64>(step.fromVersion) != version) continue;

        if (mode == AnalysisDbOpenMode::ReadOnly) {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Schema,
                "analysis database schema v" + std::to_string(step.fromVersion) +
                    " needs an in-place migration; reopen read-write to upgrade"));
        }
        auto transaction = Transaction::begin(handle);
        if (transaction.is_err()) return errorOf(std::move(transaction));
        auto txn = std::move(transaction).unwrap();
        if (auto result = applyDdlGroup(handle, *step.ddl); result.is_err()) {
            return errorOf(std::move(result));
        }
        const std::string userVersionSql =
            "PRAGMA user_version = " + std::to_string(step.toVersion);
        if (auto result = exec(handle, userVersionSql.c_str()); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = txn.commit(); result.is_err()) return errorOf(std::move(result));
        version = step.toVersion;
    }
    if (version != static_cast<ca::i64>(kAnalysisDbSchemaVersion)) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "unsupported analysis database schema version " +
                                     std::to_string(version) + " (supported " +
                                     std::to_string(kAnalysisDbSchemaVersion) + ")"));
    }

    auto kindStatement = prepare(handle, "SELECT value FROM meta WHERE key='kind'");
    if (kindStatement.is_err()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "analysis database meta table is missing"));
    }
    auto statement = std::move(kindStatement).unwrap();
    auto hasRow    = step(handle, statement.raw);
    if (hasRow.is_err()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "analysis database meta table is unreadable"));
    }
    if (!hasRow.unwrap() || textColumn(statement.raw, 0) != kAnalysisDbKind) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 "analysis database kind marker is missing or invalid"));
    }

    connection->schemaVersion_ = kAnalysisDbSchemaVersion;
    return ca::Ok(std::move(connection));
}

ca::Result<void, AnalysisDbError> Connection::save()
{
    if (isReadOnly()) return ca::Ok();

    int       logFrames    = 0;
    int       checkpointed = 0;
    const int rc = sqlite3_wal_checkpoint_v2(handle_, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                             &logFrames, &checkpointed);
    if (rc != SQLITE_OK) {
        return ca::Err(makeError(
            kindOf(rc), "WAL checkpoint failed: " + std::string(sqlite3_errmsg(handle_)) +
                            " (log=" + std::to_string(logFrames) +
                            ", checkpointed=" + std::to_string(checkpointed) + ")"));
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> Connection::close()
{
    ca::Result<void, AnalysisDbError> checkpoint = ca::Ok();
    if (!isReadOnly()) checkpoint = save();

    const int rc = sqlite3_close_v2(handle_);
    if (rc != SQLITE_OK) {
        return ca::Err(sqliteFailure(handle_, "close failed"));
    }
    handle_        = nullptr;
    schemaVersion_ = 0;

    return checkpoint;
}

}   // namespace mjbase::project::db_detail

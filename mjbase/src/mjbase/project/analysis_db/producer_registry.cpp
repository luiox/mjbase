#include "mjbase/project/analysis_db/producer_registry.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/batch.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {

/// @brief 归属解析的单前缀探取（#143 3.2）：(scope_kind, scope_id) 前缀下
///        batch_id 最大的批次 + 生产者身份。走 batch_scopes_owner 覆盖索引
///        前缀下探，ORDER BY batch_id DESC LIMIT 1 无排序；单条 OR 形态实测
///        慢 2.8 倍，勿合并。
constexpr const char* kScopeOwnershipProbeSql =
    "SELECT s.batch_id, b.producer_id, p.key, b.kind "
    "FROM batch_scopes s "
    "JOIN batches b ON b.batch_id = s.batch_id "
    "JOIN producers p ON p.producer_id = b.producer_id "
    "WHERE s.scope_kind = ?1 AND s.scope_id = ?2 "
    "ORDER BY s.batch_id DESC LIMIT 1";

ca::Result<std::optional<DbOwnershipInfo>, AnalysisDbError> probeScopeOwnership(
    sqlite3* db, DbBatchScopeKind scopeKind, ca::i64 scopeId)
{
    auto prepared = prepare(db, kScopeOwnershipProbeSql);
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindInt(db, statement.raw, 1, static_cast<ca::i64>(scopeKind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(db, statement.raw, 2, scopeId); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(std::optional<DbOwnershipInfo>());

    auto kind = batchKindFromSql(textColumn(statement.raw, 3));
    if (kind.is_err()) return errorOf(std::move(kind));
    DbOwnershipInfo info;
    info.batchId    = sqlite3_column_int64(statement.raw, 0);
    info.producerId = sqlite3_column_int64(statement.raw, 1);
    info.producerKey = utf8Column(statement.raw, 2);
    info.kind       = kind.unwrap();
    return ca::Ok(std::optional<DbOwnershipInfo>(std::move(info)));
}

}   // namespace

ca::Result<ca::i64, AnalysisDbError> ProducerRegistry::registerProducer(const DbProducerInput& input)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRequiredText(input.key.ref(), "producer key"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(input.name.ref(), "producer name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (hasNul(input.toolFingerprint.ref())) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "producer tool fingerprint must not contain NUL"));
    }
    if (input.trustLevel != DbProducerTrustLevel::Untrusted &&
        input.trustLevel != DbProducerTrustLevel::Trusted) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "producer trust level is invalid"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    {
        // key 是身份键：重注册刷新元数据并复用 id（created_at 只在首注写入）。
        auto upserted = prepare(
            handle(),
            "INSERT INTO producers(key, name, tool_fingerprint, trust_level, created_at, "
            "updated_at) VALUES(?1, ?2, ?3, ?4, ?5, ?6) "
            "ON CONFLICT(key) DO UPDATE SET name=excluded.name, "
            "tool_fingerprint=excluded.tool_fingerprint, trust_level=excluded.trust_level, "
            "updated_at=excluded.updated_at");
        if (upserted.is_err()) return errorOf(std::move(upserted));
        auto statement = std::move(upserted).unwrap();
        if (auto result = bindText(handle(), statement.raw, 1, input.key.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), statement.raw, 2, input.name.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result =
                bindText(handle(), statement.raw, 3, input.toolFingerprint.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), statement.raw, 4,
                                  static_cast<ca::i64>(input.trustLevel));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        // nowIso8601() 的临时串在本语句末销毁：视图必须挂在具名串上，
        // 挂临时串是悬空读（Windows 上凑巧读到未覆盖栈字节，Linux 上读到
        // 乱码，CI 实证）。
        const std::string nowStamp = nowIso8601();
        const auto       now       = ca::str::Utf8StringRef::from_string_view(nowStamp);
        if (auto result = bindText(handle(), statement.raw, 5, now); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), statement.raw, 6, now); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto done = step(handle(), statement.raw);
        if (done.is_err()) return errorOf(std::move(done));
    }

    ca::i64 producerId = 0;
    {
        auto selected = prepare(handle(),
                                "SELECT producer_id FROM producers WHERE key=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindText(handle(), statement.raw, 1, input.key.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Sqlite,
                                     "producer identity vanished after registration"));
        }
        producerId = sqlite3_column_int64(statement.raw, 0);
    }

    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(producerId);
}

ca::Result<ca::i64, AnalysisDbError> ProducerRegistry::openBatch(ca::i64                       producerId,
                                                                  DbBatchKind                   kind,
                                                                  const ca::str::Utf8StringRef& note)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    return beginBatch(handle(), producerId, kind, note);
}

ca::Result<void, AnalysisDbError> ProducerRegistry::closeBatch(ca::i64              batchId,
                                                                const DbBatchCounts& counts)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    return finishBatch(handle(), batchId, counts);
}

ca::Result<std::vector<DbProducerInfo>, AnalysisDbError> ProducerRegistry::listProducers() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(handle(),
                            "SELECT producer_id, key, name, tool_fingerprint, trust_level, "
                            "created_at, updated_at FROM producers ORDER BY producer_id");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbProducerInfo> producers;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbProducerInfo info;
        info.producerId      = sqlite3_column_int64(statement.raw, 0);
        info.key             = utf8Column(statement.raw, 1);
        info.name            = utf8Column(statement.raw, 2);
        info.toolFingerprint = utf8Column(statement.raw, 3);
        info.trustLevel = sqlite3_column_int(statement.raw, 4) != 0
                              ? DbProducerTrustLevel::Trusted
                              : DbProducerTrustLevel::Untrusted;
        info.createdAt  = utf8Column(statement.raw, 5);
        info.updatedAt  = utf8Column(statement.raw, 6);
        producers.push_back(std::move(info));
    }
    return ca::Ok(std::move(producers));
}

ca::Result<std::vector<DbBatchInfo>, AnalysisDbError> ProducerRegistry::listBatches(
    std::optional<ca::i64> producerId) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (producerId.has_value() && producerId.value() <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "producer id must be positive"));
    }

    if (producerId.has_value()) {
        // 过滤键未注册与「已注册但无批」区分开：前者是调用方错误。
        auto selected =
            prepare(handle(), "SELECT 1 FROM producers WHERE producer_id=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto existsStatement = std::move(selected).unwrap();
        if (auto result = bindInt(handle(), existsStatement.raw, 1, producerId.value());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasProducer = step(handle(), existsStatement.raw);
        if (hasProducer.is_err()) return errorOf(std::move(hasProducer));
        if (!hasProducer.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "producer is not registered: " +
                                         std::to_string(producerId.value())));
        }
    }

    // 作用域数走 batch_scopes 聚合子查询（批数量级远小于作用域行量级）。
    std::string sql =
        "SELECT b.batch_id, b.producer_id, p.key, b.kind, b.started_at, b.finished_at, "
        "       b.class_count, b.entry_count, b.member_count, b.ref_count, "
        "       COALESCE(sc.scope_count, 0), b.note "
        "FROM batches b "
        "JOIN producers p ON p.producer_id = b.producer_id "
        "LEFT JOIN (SELECT batch_id, COUNT(*) AS scope_count FROM batch_scopes "
        "           GROUP BY batch_id) sc ON sc.batch_id = b.batch_id ";
    if (producerId.has_value()) sql += "WHERE b.producer_id=?1 ";
    sql += "ORDER BY b.batch_id";

    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (producerId.has_value()) {
        if (auto result = bindInt(handle(), statement.raw, 1, producerId.value());
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    std::vector<DbBatchInfo> batches;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        auto kind = batchKindFromSql(textColumn(statement.raw, 3));
        if (kind.is_err()) return errorOf(std::move(kind));
        DbBatchInfo info;
        info.batchId     = sqlite3_column_int64(statement.raw, 0);
        info.producerId  = sqlite3_column_int64(statement.raw, 1);
        info.producerKey = utf8Column(statement.raw, 2);
        info.kind        = kind.unwrap();
        info.startedAt   = utf8Column(statement.raw, 4);
        info.finishedAt  = utf8Column(statement.raw, 5);
        info.classCount  = sqlite3_column_int64(statement.raw, 6);
        info.entryCount  = sqlite3_column_int64(statement.raw, 7);
        info.memberCount = sqlite3_column_int64(statement.raw, 8);
        info.refCount    = sqlite3_column_int64(statement.raw, 9);
        info.scopeCount  = sqlite3_column_int64(statement.raw, 10);
        info.note        = utf8Column(statement.raw, 11);
        batches.push_back(std::move(info));
    }
    return ca::Ok(std::move(batches));
}

ca::Result<std::vector<DbBatchScope>, AnalysisDbError> ProducerRegistry::batchScopes(
    ca::i64 batchId) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "batch id must be positive"));
    }

    {
        // 批次不存在与「已登记但无作用域行」区分开：前者是调用方错误。
        auto selected = prepare(handle(), "SELECT 1 FROM batches WHERE batch_id=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindInt(handle(), statement.raw, 1, batchId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "batch is not registered: " + std::to_string(batchId)));
        }
    }

    auto prepared = prepare(handle(),
                            "SELECT scope_kind, scope_id FROM batch_scopes "
                            "WHERE batch_id=?1 ORDER BY scope_kind, scope_id");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindInt(handle(), statement.raw, 1, batchId); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<DbBatchScope> scopes;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbBatchScope scope;
        scope.batchId = batchId;
        scope.kind    = static_cast<DbBatchScopeKind>(sqlite3_column_int(statement.raw, 0));
        scope.scopeId = sqlite3_column_int64(statement.raw, 1);
        scopes.push_back(std::move(scope));
    }
    return ca::Ok(std::move(scopes));
}

ca::Result<std::optional<DbOwnershipInfo>, AnalysisDbError> ProducerRegistry::refSliceOwnership(
    DbMemberKind kind, ca::i64 memberId) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateMemberKind(kind); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (memberId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "member id must be positive"));
    }

    // 取大规则：成员级锚与 refs_all 锚两个前缀各探一次，batch_id 大者胜。
    // 探测结果先 move 出 Result（optional 携带 Utf8String，只移不可拷，
    // 左值 unwrap 的按值返回路径不可用）。
    auto member = probeScopeOwnership(handle(), DbBatchScopeKind::Member, memberId);
    if (member.is_err()) return errorOf(std::move(member));
    auto refsAll = probeScopeOwnership(handle(), DbBatchScopeKind::RefsAll, 0);
    if (refsAll.is_err()) return errorOf(std::move(refsAll));

    std::optional<DbOwnershipInfo> memberInfo  = std::move(member).unwrap();
    std::optional<DbOwnershipInfo> refsAllInfo = std::move(refsAll).unwrap();

    if (!memberInfo.has_value() && !refsAllInfo.has_value()) {
        return ca::Ok(std::optional<DbOwnershipInfo>());
    }
    if (!memberInfo.has_value()) return ca::Ok(std::move(refsAllInfo));
    if (!refsAllInfo.has_value()) return ca::Ok(std::move(memberInfo));
    if (memberInfo->batchId >= refsAllInfo->batchId) {
        return ca::Ok(std::move(memberInfo));
    }
    return ca::Ok(std::move(refsAllInfo));
}

ca::Result<std::optional<DbOwnershipInfo>, AnalysisDbError> ProducerRegistry::classOwnership(
    ca::i64 classId) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (classId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "class id must be positive"));
    }

    // 类事实归属只探 (2, class_id)：refs_all 不回退参与类事实归属（整库
    // 引用替换不触碰类行）；缺逐类作用域行 = 类归属为空（契约，非回退）。
    return probeScopeOwnership(handle(), DbBatchScopeKind::Class, classId);
}

ca::Result<std::vector<DbProducerStats>, AnalysisDbError> ProducerRegistry::producerStats() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT p.producer_id, p.key, p.name, p.trust_level, COUNT(b.batch_id), "
        "       COALESCE(SUM(b.class_count), 0), COALESCE(SUM(b.entry_count), 0), "
        "       COALESCE(SUM(b.member_count), 0), COALESCE(SUM(b.ref_count), 0), "
        "       COALESCE(MIN(b.started_at), ''), COALESCE(MAX(NULLIF(b.finished_at, '')), '') "
        "FROM producers p LEFT JOIN batches b ON b.producer_id = p.producer_id "
        "GROUP BY p.producer_id ORDER BY p.producer_id");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbProducerStats> stats;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbProducerStats row;
        row.producerId  = sqlite3_column_int64(statement.raw, 0);
        row.key         = utf8Column(statement.raw, 1);
        row.name        = utf8Column(statement.raw, 2);
        row.trustLevel  = sqlite3_column_int(statement.raw, 3) != 0
                              ? DbProducerTrustLevel::Trusted
                              : DbProducerTrustLevel::Untrusted;
        row.batchCount  = sqlite3_column_int64(statement.raw, 4);
        row.classCount  = sqlite3_column_int64(statement.raw, 5);
        row.entryCount  = sqlite3_column_int64(statement.raw, 6);
        row.memberCount = sqlite3_column_int64(statement.raw, 7);
        row.refCount    = sqlite3_column_int64(statement.raw, 8);
        row.firstBatchAt = utf8Column(statement.raw, 9);
        row.lastBatchAt  = utf8Column(statement.raw, 10);
        stats.push_back(std::move(row));
    }
    return ca::Ok(std::move(stats));
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

const char* const kProducerRegistrySql[] = {
    // producer 注册表（v6，#143）：登记向本库写事实的身份与逻辑写入运行。
    // producers 注册幂等（key 唯一）、id 单调只增不删；trust_level 两档，
    // 词表对齐 MaskTrustLevel 但语义独立（事实来源可信级别 vs 项目出口默认
    // 动作），不复用同一 C++ 枚举。tool_fingerprint 由注册方自报，mjbase
    // 不解析其内部结构。
    "CREATE TABLE IF NOT EXISTS producers("
    "  producer_id      INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  key              TEXT NOT NULL UNIQUE,"
    "  name             TEXT NOT NULL,"
    "  tool_fingerprint TEXT NOT NULL DEFAULT '',"
    "  trust_level      INTEGER NOT NULL CHECK(trust_level IN (0,1)),"
    "  created_at       TEXT NOT NULL,"
    "  updated_at       TEXT NOT NULL"
    ")",
    // 批次是逻辑写入运行，不是事务：openBatch 落 started 行，各写入口在各自
    // 事务内写事实与作用域行，closeBatch 收尾。finished_at 空串 = 未收尾的
    // 残批（失败/中断），是合法审计状态，可读可见。kind 词表与 DbBatchKind
    // 同源；renames_write / rules_write 为覆盖层与规则面消费方预留，
    // closure_write 为可达闭包派生事实写入（v9 #159）。
    "CREATE TABLE IF NOT EXISTS batches("
    "  batch_id     INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  producer_id  INTEGER NOT NULL REFERENCES producers(producer_id),"
    "  kind         TEXT NOT NULL CHECK(kind IN ('full_import','refs_replace',"
    "               'refs_slice_replace','renames_write','rules_write','closure_write')),"
    "  started_at   TEXT NOT NULL,"
    "  finished_at  TEXT NOT NULL DEFAULT '',"
    "  class_count  INTEGER NOT NULL DEFAULT 0,"
    "  entry_count  INTEGER NOT NULL DEFAULT 0,"
    "  member_count INTEGER NOT NULL DEFAULT 0,"
    "  ref_count    INTEGER NOT NULL DEFAULT 0,"
    "  note         TEXT NOT NULL DEFAULT ''"
    ")",
    // 作用域锚（v6 #143 3.2）：归属单位是写入运行，作用域锚记录这次运行
    // 覆盖的事实区间；逐行归属经作用域解析回答，事实表不加归属列。
    // scope_kind：0=refs_all（scope_id 恒 0）、1=input、2=class、3=member；
    // 成员登记的归属并入其所在类（ingestClasses 的 class 作用域行）。
    "CREATE TABLE IF NOT EXISTS batch_scopes("
    "  batch_id   INTEGER NOT NULL REFERENCES batches(batch_id),"
    "  scope_kind INTEGER NOT NULL CHECK(scope_kind IN (0,1,2,3)),"
    "  scope_id   INTEGER NOT NULL,"
    "  PRIMARY KEY(batch_id, scope_kind, scope_id)"
    ") WITHOUT ROWID",
    // 归属解析的反向探取索引：按 (scope_kind, scope_id) 前缀取最大 batch_id
    // （两次索引前缀探 + 取大，无全表扫；单条 OR 形态实测慢 2.8 倍）。
    "CREATE INDEX IF NOT EXISTS batch_scopes_owner ON batch_scopes(scope_kind, scope_id, batch_id)",
};

extern const DdlGroup kProducerRegistryDdl{kProducerRegistrySql};

}   // namespace mjbase::project::db_detail

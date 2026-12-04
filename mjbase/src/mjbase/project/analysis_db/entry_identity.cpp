#include "mjbase/project/analysis_db/entry_identity.hpp"

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {
ca::Result<void, AnalysisDbError> validateSha256Hex(const ca::str::Utf8StringRef& value,
                                                    const char*                   field)
{
    if (value.byte_length() != 64) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 std::string(field) + " must be 64 lowercase hex characters"));
    }
    for (ca::usize i = 0; i < value.byte_length(); ++i) {
        const ca::u8 c = value.byte_at(i);
        const bool   digit = c >= '0' && c <= '9';
        const bool   lower = c >= 'a' && c <= 'f';
        if (!digit && !lower) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     std::string(field) + " must be 64 lowercase hex characters"));
        }
    }
    return ca::Ok();
}

}   // namespace

ca::Result<ca::i64, AnalysisDbError> EntryIdentity::ensureInput(
    const ca::str::Utf8StringRef& path, const ca::str::Utf8StringRef& sha256, ca::i64 size)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validateRequiredText(path, "input path"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateSha256Hex(sha256, "input sha256"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (size < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "input size must not be negative"));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    {
        // path 是身份键：重登记刷新内容锚，input_id 保持不变。
        auto upserted = prepare(
            handle(),
            "INSERT INTO inputs(path, size, sha256) VALUES(?1, ?2, ?3) "
            "ON CONFLICT(path) DO UPDATE SET size=excluded.size, sha256=excluded.sha256");
        if (upserted.is_err()) return errorOf(std::move(upserted));
        auto statement = std::move(upserted).unwrap();
        if (auto result = bindText(handle(), statement.raw, 1, path); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(handle(), statement.raw, 2, size); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(handle(), statement.raw, 3, sha256); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto done = step(handle(), statement.raw);
        if (done.is_err()) return errorOf(std::move(done));
    }

    ca::i64 inputId = 0;
    {
        auto selected = prepare(handle(), "SELECT input_id FROM inputs WHERE path=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindText(handle(), statement.raw, 1, path); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Sqlite,
                                     "input identity vanished after registration"));
        }
        inputId = sqlite3_column_int64(statement.raw, 0);
    }

    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(inputId);
}

ca::Result<DbEntryIngestStats, AnalysisDbError> EntryIdentity::ingestEntries(
    ca::i64 batchId, ca::i64 inputId, std::vector<DbEntryInput> entries)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }
    if (inputId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "input id must be positive"));
    }

    std::set<std::string> paths;
    for (const DbEntryInput& entry : entries) {
        if (auto result = validateRequiredText(entry.path.ref(), "entry path"); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = validateRequiredText(entry.kind.ref(), "entry kind"); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = validateSha256Hex(entry.sha256.ref(), "entry sha256");
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (entry.size < 0) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "entry size must not be negative"));
        }
        if (!paths.insert(entry.path.to_std_string()).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "duplicate entry path in batch: " +
                                         entry.path.to_std_string()));
        }
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    {
        // 输入必须已登记（ensureInput 先行）；不存在整批拒绝。
        auto selected = prepare(handle(), "SELECT input_id FROM inputs WHERE input_id=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindInt(handle(), statement.raw, 1, inputId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "input is not registered: " + std::to_string(inputId)));
        }
    }

    if (batchId != 0) {
        // 批次挂靠（#143 批 3）：门校验 + input 作用域行，与事实同事务。
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                        DbBatchScopeKind::Input, inputId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    // 载入该输入全部既有行（含墓碑）；匹配/复活判定在内存做，SQL 只承担
    // 单行写。行数 = 该输入历史条目总数，量级与单 jar 条目数相当。
    struct ExistingRow
    {
        ca::i64     entryId = 0;
        std::string path;
        std::string sha256;
        bool        live = false;
    };
    std::vector<ExistingRow> existing;
    {
        auto selected = prepare(
            handle(),
            "SELECT entry_id, path, sha256, tombstoned FROM entries "
            "WHERE input_id=?1 ORDER BY entry_id");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindInt(handle(), statement.raw, 1, inputId); result.is_err()) {
            return errorOf(std::move(result));
        }
        for (;;) {
            auto hasRow = step(handle(), statement.raw);
            if (hasRow.is_err()) return errorOf(std::move(hasRow));
            if (!hasRow.unwrap()) break;
            ExistingRow row;
            row.entryId = sqlite3_column_int64(statement.raw, 0);
            row.path    = textColumn(statement.raw, 1);
            row.sha256  = textColumn(statement.raw, 2);
            row.live    = sqlite3_column_int(statement.raw, 3) == 0;
            existing.push_back(std::move(row));
        }
    }

    using EntryAnchor = std::pair<std::string, std::string>;   // (path, sha256)

    // 本批锚集合：墓碑判定与匹配共用。
    std::set<EntryAnchor> batchAnchors;
    for (const DbEntryInput& entry : entries) {
        batchAnchors.insert(EntryAnchor(entry.path.to_std_string(), entry.sha256.to_std_string()));
    }

    DbEntryIngestStats stats;
    stats.total = entries.size();

    // 阶段一：墓碑——本批未出现的既有活跃条目标记消失（只改旗标，不删行）。
    {
        auto markDead = prepare(handle(),
                                "UPDATE entries SET tombstoned=1 WHERE entry_id=?1");
        if (markDead.is_err()) return errorOf(std::move(markDead));
        auto statement = std::move(markDead).unwrap();
        for (const ExistingRow& row : existing) {
            if (!row.live || batchAnchors.count(EntryAnchor(row.path, row.sha256)) > 0) continue;
            if (auto result = bindInt(handle(), statement.raw, 1, row.entryId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto done = step(handle(), statement.raw);
            resetStatement(statement);
            if (done.is_err()) return errorOf(std::move(done));
            ++stats.tombstoned;
        }
    }

    // 阶段二：锚匹配——命中复用 id（活跃行刷新元数据，墓碑行复活），未命中
    // 新建。同 (input, path) 至多一行活跃由 entries_live 部分唯一索引兜底。
    std::map<EntryAnchor, std::pair<const ExistingRow*, bool>> byAnchor;
    for (const ExistingRow& row : existing) {
        if (row.live || batchAnchors.count(EntryAnchor(row.path, row.sha256)) > 0) {
            byAnchor.emplace(EntryAnchor(row.path, row.sha256),
                             std::make_pair(&row, row.live));
        }
    }

    {
        auto refresh = prepare(
            handle(),
            "UPDATE entries SET kind=?2, size=?3, regular=?4, tombstoned=0 WHERE entry_id=?1");
        if (refresh.is_err()) return errorOf(std::move(refresh));
        auto refreshStatement = std::move(refresh).unwrap();

        auto insert = prepare(
            handle(),
            "INSERT INTO entries(input_id, path, kind, size, sha256, regular) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6)");
        if (insert.is_err()) return errorOf(std::move(insert));
        auto insertStatement = std::move(insert).unwrap();

        for (const DbEntryInput& entry : entries) {
            const EntryAnchor   anchor(entry.path.to_std_string(), entry.sha256.to_std_string());
            const auto          found = byAnchor.find(anchor);
            const ca::str::Utf8StringRef shaRef(entry.sha256);
            if (found != byAnchor.end()) {
                const ca::i64 entryId = found->second.first->entryId;
                if (auto result = bindInt(handle(), refreshStatement.raw, 1, entryId);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result =
                        bindText(handle(), refreshStatement.raw, 2,
                                 ca::str::Utf8StringRef(entry.kind));
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), refreshStatement.raw, 3, entry.size);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                if (auto result = bindInt(handle(), refreshStatement.raw, 4,
                                          entry.regular ? 1 : 0);
                    result.is_err()) {
                    return errorOf(std::move(result));
                }
                auto done = step(handle(), refreshStatement.raw);
                resetStatement(refreshStatement);
                if (done.is_err()) return errorOf(std::move(done));

                if (found->second.second) {
                    ++stats.reused;
                }
                else {
                    ++stats.resurrected;
                }
                continue;
            }

            if (auto result = bindInt(handle(), insertStatement.raw, 1, inputId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), insertStatement.raw, 2, entry.path.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), insertStatement.raw, 3, entry.kind.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), insertStatement.raw, 4, entry.size);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(handle(), insertStatement.raw, 5, shaRef);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(handle(), insertStatement.raw, 6,
                                      entry.regular ? 1 : 0);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            auto done = step(handle(), insertStatement.raw);
            resetStatement(insertStatement);
            if (done.is_err()) return errorOf(std::move(done));
            ++stats.created;
        }
    }

    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(stats);
}

ca::Result<std::vector<DbInputInfo>, AnalysisDbError> EntryIdentity::listInputs() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(handle(),
                            "SELECT input_id, path, size, sha256 FROM inputs ORDER BY path");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbInputInfo> inputs;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbInputInfo info;
        info.inputId = sqlite3_column_int64(statement.raw, 0);
        info.path    = utf8Column(statement.raw, 1);
        info.size    = sqlite3_column_int64(statement.raw, 2);
        info.sha256  = utf8Column(statement.raw, 3);
        inputs.push_back(std::move(info));
    }
    return ca::Ok(std::move(inputs));
}

ca::Result<std::vector<DbEntryInfo>, AnalysisDbError> EntryIdentity::listEntries(
    ca::i64 inputId) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (inputId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "input id must be positive"));
    }

    {
        // 输入不存在与「已登记但无条目」区分开：前者是调用方错误。
        auto selected = prepare(handle(), "SELECT input_id FROM inputs WHERE input_id=?1");
        if (selected.is_err()) return errorOf(std::move(selected));
        auto statement = std::move(selected).unwrap();
        if (auto result = bindInt(handle(), statement.raw, 1, inputId); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "input is not registered: " + std::to_string(inputId)));
        }
    }

    auto prepared = prepare(
        handle(),
        "SELECT entry_id, input_id, path, kind, size, sha256, regular, tombstoned "
        "FROM entries WHERE input_id=?1 ORDER BY path, entry_id");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindInt(handle(), statement.raw, 1, inputId); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<DbEntryInfo> entries;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        DbEntryInfo info;
        info.entryId    = sqlite3_column_int64(statement.raw, 0);
        info.inputId    = sqlite3_column_int64(statement.raw, 1);
        info.path       = utf8Column(statement.raw, 2);
        info.kind       = utf8Column(statement.raw, 3);
        info.size       = sqlite3_column_int64(statement.raw, 4);
        info.sha256     = utf8Column(statement.raw, 5);
        info.regular    = sqlite3_column_int(statement.raw, 6) != 0;
        info.tombstoned = sqlite3_column_int(statement.raw, 7) != 0;
        entries.push_back(std::move(info));
    }
    return ca::Ok(std::move(entries));
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

const char* const kEntryIdentitySql[] = {
    // 条目身份层（v3）：inputs 以 path 为身份键；entries 以 entry_id 单调
    // 分配、只增不删。同 (input_id, path) 同时至多一行活跃（partial unique
    // index），历史行靠墓碑保留。
    "CREATE TABLE IF NOT EXISTS inputs("
    "  input_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  path TEXT NOT NULL UNIQUE,"
    "  size INTEGER NOT NULL DEFAULT 0,"
    "  sha256 TEXT NOT NULL DEFAULT ''"
    ")",
    "CREATE TABLE IF NOT EXISTS entries("
    "  entry_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  input_id INTEGER NOT NULL REFERENCES inputs(input_id),"
    "  path TEXT NOT NULL,"
    "  kind TEXT NOT NULL,"
    "  size INTEGER NOT NULL DEFAULT 0,"
    "  sha256 TEXT NOT NULL,"
    "  regular INTEGER NOT NULL DEFAULT 1,"
    "  tombstoned INTEGER NOT NULL DEFAULT 0,"
    "  UNIQUE(input_id, path, sha256)"
    ")",
    "CREATE UNIQUE INDEX IF NOT EXISTS entries_live ON entries(input_id, path) WHERE tombstoned=0",
};

extern const DdlGroup kEntryIdentityDdl{kEntryIdentitySql};

}   // namespace mjbase::project::db_detail

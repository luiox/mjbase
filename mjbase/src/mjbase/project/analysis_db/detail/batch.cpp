#include <string>
#include <utility>

#include "mjbase/project/analysis_db/detail/batch.hpp"

namespace mjbase::project::db_detail {

const char* batchKindToSql(DbBatchKind kind)
{
    switch (kind) {
    case DbBatchKind::FullImport: return "full_import";
    case DbBatchKind::RefsReplace: return "refs_replace";
    case DbBatchKind::RefsSliceReplace: return "refs_slice_replace";
    case DbBatchKind::RenamesWrite: return "renames_write";
    case DbBatchKind::RulesWrite: return "rules_write";
    case DbBatchKind::ClosureWrite: return "closure_write";
    }
    return nullptr;
}

ca::Result<DbBatchKind, AnalysisDbError> batchKindFromSql(const std::string& text)
{
    if (text == "full_import") return ca::Ok(DbBatchKind::FullImport);
    if (text == "refs_replace") return ca::Ok(DbBatchKind::RefsReplace);
    if (text == "refs_slice_replace") return ca::Ok(DbBatchKind::RefsSliceReplace);
    if (text == "renames_write") return ca::Ok(DbBatchKind::RenamesWrite);
    if (text == "rules_write") return ca::Ok(DbBatchKind::RulesWrite);
    if (text == "closure_write") return ca::Ok(DbBatchKind::ClosureWrite);
    return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                             "batches row has an unknown kind: " + text));
}

ca::Result<ca::i64, AnalysisDbError> beginBatch(sqlite3*                      db,
                                                ca::i64                        producerId,
                                                DbBatchKind                    kind,
                                                const ca::str::Utf8StringRef& note)
{
    if (producerId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "producer id must be positive"));
    }
    if (hasNul(note)) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "batch note must not contain NUL"));
    }
    const char* kindSql = batchKindToSql(kind);
    if (kindSql == nullptr) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "batch kind is invalid"));
    }

    auto transaction = Transaction::begin(db);
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    {
        // 生产者必须已注册；FK 也拦，但先查给出可诊断错误。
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
                                     "producer is not registered: " +
                                         std::to_string(producerId)));
        }
    }

    ca::i64 batchId = 0;
    {
        auto inserted = prepare(
            db, "INSERT INTO batches(producer_id, kind, started_at, note) VALUES(?1, ?2, ?3, ?4)");
        if (inserted.is_err()) return errorOf(std::move(inserted));
        auto statement = std::move(inserted).unwrap();
        if (auto result = bindInt(db, statement.raw, 1, producerId); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(db, statement.raw, 2,
                                   ca::str::Utf8StringRef::from_cstr(kindSql));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result =
                bindText(db, statement.raw, 3,
                         ca::str::Utf8StringRef::from_string_view(nowIso8601()));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        // note 允许为空串：缺省构造的视图 data() 为空指针，bind_text(NULL, 0)
        // 会落 SQL NULL 而违反 NOT NULL；空串显式绑 ''。
        if (auto result = note.is_empty() ? bindEmptyText(db, statement.raw, 4)
                                          : bindText(db, statement.raw, 4, note);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto done = step(db, statement.raw);
        if (done.is_err()) return errorOf(std::move(done));
        batchId = sqlite3_last_insert_rowid(db);
    }

    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(batchId);
}

ca::Result<void, AnalysisDbError> finishBatch(sqlite3* db, ca::i64 batchId,
                                              const DbBatchCounts& counts)
{
    if (batchId <= 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "batch id must be positive"));
    }
    if (counts.classCount < 0 || counts.entryCount < 0 || counts.memberCount < 0 ||
        counts.refCount < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch counts must not be negative"));
    }

    auto transaction = Transaction::begin(db);
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    {
        // 收尾门：批次必须存在且未收尾（重复收尾与残批不存在都是契约错误）。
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
    }

    {
        auto updated = prepare(db,
                               "UPDATE batches SET finished_at=?2, class_count=?3, "
                               "entry_count=?4, member_count=?5, ref_count=?6 "
                               "WHERE batch_id=?1");
        if (updated.is_err()) return errorOf(std::move(updated));
        auto statement = std::move(updated).unwrap();
        if (auto result = bindInt(db, statement.raw, 1, batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result =
                bindText(db, statement.raw, 2,
                         ca::str::Utf8StringRef::from_string_view(nowIso8601()));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, statement.raw, 3, counts.classCount);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, statement.raw, 4, counts.entryCount);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, statement.raw, 5, counts.memberCount);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, statement.raw, 6, counts.refCount); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto done = step(db, statement.raw);
        if (done.is_err()) return errorOf(std::move(done));
    }

    return txn.commit();
}

}   // namespace mjbase::project::db_detail

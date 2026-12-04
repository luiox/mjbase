#include "edit_ledger_store.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mjbase/project/edit_ledger_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project {

using ca::str::Utf8String;

using ledger_detail::makeSectionEntry;

bool EditLedgerStore::shouldAutoCompact() const
{
    if (!bound() || !config_.autoCompact) return false;
    if (transactionCount() >= config_.compactMaxTransactions) return true;
    if (ledgerBytes() >= config_.compactMaxLedgerBytes) return true;
    if (undoDepth() >= config_.compactMaxDistance) return true;
    return false;
}

ca::u64 EditLedgerStore::retentionPoint(const LedgerCompactRequest& request, bool automatic,
                                        std::vector<ca::str::Utf8String>* droppedBookmarks) const
{
    std::vector<LedgerBookmark> surviving;
    surviving.reserve(bookmarkOrder_.size());
    for (const auto& bookmark : bookmarkOrder_) surviving.push_back(bookmark.clone());
    if (!automatic && request.keepRecentBookmarks < surviving.size()) {
        const ca::usize keep = static_cast<ca::usize>(request.keepRecentBookmarks);
        if (droppedBookmarks != nullptr) {
            for (ca::usize index = 0; index + keep < surviving.size(); ++index) {
                droppedBookmarks->push_back(surviving[index].name.clone());
            }
        }
        surviving.erase(surviving.begin(),
                        surviving.end() - static_cast<std::ptrdiff_t>(keep));
    }
    ca::u64 oldestBookmark = 0;
    for (const auto& bookmark : surviving) {
        if (oldestBookmark == 0 || bookmark.txn < oldestBookmark) oldestBookmark = bookmark.txn;
    }
    const ca::u64 keepDepth = automatic ? config_.minUndoDepth : request.keepUndoDepth;
    const ca::u64 newestAllowed = head_ >= keepDepth ? head_ - keepDepth : 0;
    ca::u64 upper = newestAllowed;
    if (oldestBookmark != 0) upper = std::min(upper, oldestBookmark);
    upper = std::min(upper, head_);
    return std::max(baseTxn(), upper);
}

ca::Result<LedgerCompactReport, ProjectStoreError> EditLedgerStore::compact(
    const LedgerCompactRequest& request, const std::vector<ca::u8>& baselineCanonicalBytes,
    std::string_view createdAt, bool automatic)
{
    LedgerCompactReport report;
    if (!bound()) {
        report.skippedReason = copyOf("ledger store is not bound to a bundle");
        return ca::Ok(std::move(report));
    }
    if (pendingTxns_ != 0) {
        return ca::Err(ProjectStoreDiag::make(ProjectStoreErrorKind::Schema,
                                 "compact: flush pending transactions first (pending " +
                                     std::to_string(pendingTxns_) + ")"));
    }
    std::vector<Utf8String> droppedBookmarks;
    const ca::u64           point = retentionPoint(request, automatic, &droppedBookmarks);
    if (point <= baseTxn()) {
        report.skippedReason = automatic
                                   ? copyOf("retention point cannot advance past anchor")
                                   : copyOf("retention point " + std::to_string(point) +
                                            " does not advance past anchor " +
                                            std::to_string(baseTxn()));
        return ca::Ok(std::move(report));
    }

    //-- 1/2. 新基线 + 新代台账原子写（孤儿安全；任一步崩溃旧基线旧台账完整） ----
    const ca::u32 nextGeneration = generation_ + 1;
    const auto    baselineName   = baselineSectionNameOf(nextGeneration);
    auto baselineWritten = writeSectionBytes(
        bundleDir_, baselineName.ref(), SectionFormat::Opaque,
        baselineCanonicalBytes.data(),
        baselineCanonicalBytes.size());
    if (baselineWritten.is_err()) return ca::Err(std::move(baselineWritten).unwrap_err());
    auto baselinePublished = std::move(baselineWritten).unwrap();
    const auto baselineDigest = baselinePublished.contentHash.clone();

    ca::u64 droppedTxns = 0;
    std::vector<LedgerRow> rows;
    LedgerRow anchorRow;
    anchorRow.kind               = LedgerRow::Kind::Anchor;
    anchorRow.anchor.txn             = point;
    anchorRow.anchor.baselineSection = baselineName.clone();
    anchorRow.anchor.container       = baselineDigest.clone();
    anchorRow.anchor.previousTxn     = baseTxn();
    anchorRow.anchor.previousContainer = baseTxn() != 0 ? baseContainerDigest_.clone() : Utf8String();
    for (const auto& txn : txns_) {
        if (txn.txn <= point) ++droppedTxns;
    }
    anchorRow.anchor.compactedTxns = droppedTxns;
    anchorRow.anchor.createdAt     = copyOf(createdAt);
    rows.push_back(std::move(anchorRow));
    for (const auto& txn : txns_) {
        if (txn.txn <= point) continue;
        LedgerRow row;
        row.kind        = LedgerRow::Kind::Transaction;
        row.transaction = txn.clone();
        rows.push_back(std::move(row));
    }
    // 头指针行（仅 undo 态）：隐含头按新代口径——保留集空 = 新锚事务 point
    // （本代基线态），否则保留集链尾；head ≠ 隐含头才落行（与 flush 同纪律，
    // 常态不落本行）。head ≥ point 由保留点钳制恒成立。
    const ca::u64 compactImpliedHead = [&] {
        for (auto it = txns_.rbegin(); it != txns_.rend(); ++it) {
            if (it->txn > point) return it->txn;
        }
        return point;
    }();
    if (head_ != compactImpliedHead) {
        LedgerRow headRow;
        headRow.kind     = LedgerRow::Kind::Head;
        headRow.head.txn = head_;
        rows.push_back(std::move(headRow));
    }
    //-- 存活书签：自动路径全保留；手动路径按 keepRecentBookmarks 裁剪 ------------
    std::vector<LedgerBookmark> surviving;
    surviving.reserve(bookmarkOrder_.size());
    for (const auto& bookmark : bookmarkOrder_) surviving.push_back(bookmark.clone());
    if (!automatic && request.keepRecentBookmarks < surviving.size()) {
        const ca::usize keep = static_cast<ca::usize>(request.keepRecentBookmarks);
        surviving.erase(surviving.begin(), surviving.end() - static_cast<std::ptrdiff_t>(keep));
    }
    //-- 保留点以内的书签失效（手动丢弃列表之外的唯一失效源：state(P) = 基线） --
    for (auto it = surviving.begin(); it != surviving.end();) {
        if (it->txn < point) {
            droppedBookmarks.push_back(it->name.clone());
            it = surviving.erase(it);
        }
        else {
            ++it;
        }
    }
    for (const auto& bookmark : surviving) {
        LedgerRow row;
        row.kind     = LedgerRow::Kind::Bookmark;
        row.bookmark = bookmark.clone();
        rows.push_back(std::move(row));
    }
    auto ledgerText = serializeLedgerRows(rows);
    if (ledgerText.is_err()) return ca::Err(std::move(ledgerText).unwrap_err());
    const auto ledgerBody = std::move(ledgerText).unwrap();
    const auto ledgerName = ledgerSectionName(nextGeneration);
    auto ledgerWritten = writeSectionBytes(bundleDir_, ledgerName.ref(), SectionFormat::Jsonl,
                                           ledgerBody.ref());
    if (ledgerWritten.is_err()) return ca::Err(std::move(ledgerWritten).unwrap_err());
    auto ledgerPublished = std::move(ledgerWritten).unwrap();

    //-- 3. manifest 换代（仅 upsert 新对；旧对在提交后入待释放） --------------
    StoreManifestMutation mutation;
    mutation.upserts.push_back(makeSectionEntry(baselineName.ref(), SectionFormat::Opaque,
                                                baselinePublished, 0, createdAt));
    mutation.upserts.push_back(makeSectionEntry(ledgerName.ref(), SectionFormat::Jsonl,
                                                ledgerPublished,
                                                static_cast<ca::u64>(rows.size()), createdAt));
    // 待释放名单随换代事务一并退役（upsert 相交的名字以重写收场，见 flush）。
    std::set<std::string> compactUpsertNames;
    for (const auto& entry : mutation.upserts) {
        compactUpsertNames.insert(toStd(entry.name.ref()));
    }
    for (const auto& name : pendingReleases_) {
        if (compactUpsertNames.count(toStd(name.ref())) == 0) {
            mutation.removals.push_back(name.clone());
        }
    }
    auto committed = commitStoreManifestTransaction(bundleDir_, mutation);
    if (committed.is_err()) return ca::Err(std::move(committed).unwrap_err());
    for (const auto& name : pendingReleases_) report.released.push_back(name.clone());
    pendingReleases_.clear();

    //-- 4. 内存换锚换代；旧台账/旧基线/失引 overlay 入待释放 -------------------
    std::set<std::string> survivingRefs;
    for (const auto& txn : txns_) {
        if (txn.txn <= point) continue;
        for (const auto& entry : txn.entries) {
            if (!entry.payloadRef.is_empty()) {
                survivingRefs.insert(toStd(entry.payloadRef.ref()));
            }
        }
    }
    for (const auto& txn : txns_) {
        if (txn.txn > point) continue;
        for (const auto& entry : txn.entries) {
            if (!entry.payloadRef.is_empty() &&
                survivingRefs.count(toStd(entry.payloadRef.ref())) == 0) {
                pendingReleases_.push_back(entry.payloadRef.clone());
            }
        }
    }
    if (generation_ >= 1) pendingReleases_.push_back(ledgerSectionName(generation_));
    if (anchor_.has_value()) {
        pendingReleases_.push_back(anchor_->baselineSection.clone());
    }

    report.executed           = true;
    report.retentionTxn       = point;
    report.droppedTransactions = droppedTxns;
    report.baselineSection    = baselineName.clone();
    report.baselineDigest     = baselineDigest.clone();
    report.droppedBookmarks   = std::move(droppedBookmarks);

    anchor_              = rows[0].anchor.clone();
    baseContainerDigest_ = baselineDigest.clone();
    txns_.erase(std::remove_if(txns_.begin(), txns_.end(),
                               [point](const LedgerTransaction& txn) { return txn.txn <= point; }),
                txns_.end());
    bookmarkOrder_  = std::move(surviving);
    generation_     = nextGeneration;
    persistedHead_  = head_;   // 新代已含头指针行（仅 undo 态），落盘态头位对齐

    auto cleaned = cleanupSuperseded(&report.released, createdAt);
    if (cleaned.is_err()) return ca::Err(std::move(cleaned).unwrap_err());
    return ca::Ok(std::move(report));
}

ca::Result<void, ProjectStoreError> EditLedgerStore::cleanupSuperseded(
    std::vector<Utf8String>* released, std::string_view createdAt)
{
    (void)createdAt;
    if (pendingReleases_.empty()) return ca::Ok();
    StoreManifestMutation mutation;
    for (const auto& name : pendingReleases_) mutation.removals.push_back(name.clone());
    auto committed = commitStoreManifestTransaction(bundleDir_, mutation);
    if (committed.is_err()) return ca::Err(std::move(committed).unwrap_err());
    if (released != nullptr) {
        for (const auto& name : pendingReleases_) released->push_back(name.clone());
    }
    pendingReleases_.clear();
    return ca::Ok();
}

}   // namespace mjbase::project

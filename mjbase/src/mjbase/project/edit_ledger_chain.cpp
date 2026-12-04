#include "edit_ledger.hpp"

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "mjbase/project/edit_ledger_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project {

using ledger_detail::makeRowError;

bool isValidLedgerDigest(std::string_view text)
{
    constexpr std::string_view kPrefix = "sha256:";
    if (text.size() != kPrefix.size() + 64) return false;
    if (text.substr(0, kPrefix.size()) != kPrefix) return false;
    for (const char c : text.substr(kPrefix.size())) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return true;
}

ca::Result<void, ProjectStoreError> validateLedgerChain(const std::vector<LedgerRow>& rows)
{
    std::set<ca::u64> txnIds;
    ca::usize         lineNumber = 0;
    bool              anchorSeen = false;
    bool              headSeen   = false;
    ca::u64           headTxn    = 0;
    ca::usize         headLine   = 0;
    ca::u64           minTxn     = 0;
    for (const auto& row : rows) {
        ++lineNumber;
        if (row.kind == LedgerRow::Kind::Anchor) {
            if (lineNumber != 1) {
                return ca::Err(makeRowError(lineNumber, "anchor row must be the first row"));
            }
            anchorSeen = true;
            minTxn     = row.anchor.txn;
            continue;
        }
        if (row.kind == LedgerRow::Kind::Head) {
            if (headSeen) {
                return ca::Err(makeRowError(lineNumber, "duplicate head row"));
            }
            headSeen = true;
            headTxn  = row.head.txn;
            headLine = lineNumber;
            continue;
        }
        if (row.kind == LedgerRow::Kind::Transaction) {
            const auto& txn = row.transaction;
            if (!txnIds.insert(txn.txn).second) {
                return ca::Err(makeRowError(lineNumber, "duplicate txn id: " +
                                                            std::to_string(txn.txn)));
            }
            // parent 指向段内更早事务、锚事务（压缩后的链基点 = 基线态）或 0。
            if (txn.parent != 0 && txnIds.count(txn.parent) == 0 &&
                !(anchorSeen && txn.parent == minTxn)) {
                return ca::Err(makeRowError(lineNumber, "txn " + std::to_string(txn.txn) +
                                                            " references unresolved parent " +
                                                            std::to_string(txn.parent)));
            }
            // 行序按 txn 升序装载后，parent 必须已出现过（更早行）。
            if (txn.parent != 0 && txn.parent >= txn.txn) {
                return ca::Err(makeRowError(lineNumber, "txn " + std::to_string(txn.txn) +
                                                            " parent must precede it"));
            }
            if (anchorSeen && txn.txn <= minTxn) {
                return ca::Err(makeRowError(lineNumber,
                                            "txn " + std::to_string(txn.txn) +
                                                " must be newer than anchor " +
                                                std::to_string(minTxn)));
            }
            continue;
        }
        // 书签：txn 必须指向段内事务（锚事务也在段内语义中——书签指向基线态）。
        if (row.bookmark.txn != 0 && row.bookmark.txn != minTxn &&
            txnIds.count(row.bookmark.txn) == 0) {
            return ca::Err(makeRowError(lineNumber, "bookmark '" + toStd(row.bookmark.name.ref()) +
                                                        "' references unknown txn " +
                                                        std::to_string(row.bookmark.txn)));
        }
    }
    // 头位终检（循环后）：行位与事务行解耦，段内成员集齐后一口径校验——
    // 0（基线态）、锚事务（压缩后基线态）或段内事务。
    if (headSeen && headTxn != 0 && headTxn != minTxn && txnIds.count(headTxn) == 0) {
        return ca::Err(makeRowError(headLine,
                                    "head references unknown txn " + std::to_string(headTxn)));
    }
    return ca::Ok();
}


}   // namespace mjbase::project

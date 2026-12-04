#include "edit_ledger.hpp"

#include <algorithm>
#include <set>
#include <sstream>
#include <string>
#include <utility>

#include "libca/json/json_reader.hpp"
#include "libca/json/json_value.hpp"
#include "libca/json/json_writer.hpp"

#include "mjbase/project/edit_ledger_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project::ledger_detail {

ProjectStoreError makeRowError(ca::usize lineNumber, const std::string& message)
{
    return ProjectStoreDiag::make(ProjectStoreErrorKind::Section,
                                  "edit-ledger line " + std::to_string(lineNumber) + ": " +
                                  message);
}

}   // namespace mjbase::project::ledger_detail

namespace mjbase::project {
namespace {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;

using ledger_detail::makeRowError;

/// digest 形状校验 + 小写归一（载入面：行内 digest 统一小写存储）。
bool normalizedDigest(const Utf8StringRef& text, Utf8String& out)
{
    const std::string raw = toStd(text);
    if (!isValidLedgerDigest(raw)) return false;
    std::string lowered = raw;
    for (char& c : lowered) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    out = copyOf(lowered);
    return true;
}

/// 必填非空字符串槽。
bool requiredString(const ca::json::JsonValue* slot, const char* field, Utf8String& out,
                    ca::usize line, std::string* message)
{
    if (slot == nullptr) {
        *message = std::string("missing ") + field;
        return false;
    }
    if (!slot->is_string() || slot->as_string().is_empty()) {
        *message = std::string(field) + " must be a non-empty string";
        return false;
    }
    out = copyOf(toStd(slot->as_string()));
    return true;
}

/// 必填 digest 槽（非空 + 形状 + 小写归一）。
bool requiredDigest(const ca::json::JsonValue* slot, const char* field, Utf8String& out,
                    ca::usize line, std::string* message)
{
    if (!requiredString(slot, field, out, line, message)) return false;
    if (!isValidLedgerDigest(toStd(out.ref()))) {
        *message = std::string(field) + " must be \"sha256:\" + 64 hex (got \"" + toStd(out.ref()) +
                   "\")";
        return false;
    }
    Utf8String lowered;
    normalizedDigest(out.ref(), lowered);
    out = std::move(lowered);
    return true;
}

/// 可空 digest 槽（出现即校验；缺席 = ok）。
bool optionalDigest(const ca::json::JsonValue* slot, const char* field, Utf8String& out,
                    ca::usize line, std::string* message)
{
    if (slot == nullptr) return true;
    return requiredDigest(slot, field, out, line, message);
}

const char* opTag(LedgerEntryOp op)
{
    switch (op) {
    case LedgerEntryOp::Replace: return "replace";
    case LedgerEntryOp::Add: return "add";
    case LedgerEntryOp::Remove: return "remove";
    }
    return "replace";
}

bool parseOp(const Utf8StringRef& tag, LedgerEntryOp& op)
{
    if (tag.equals(refOf("replace"))) {
        op = LedgerEntryOp::Replace;
        return true;
    }
    if (tag.equals(refOf("add"))) {
        op = LedgerEntryOp::Add;
        return true;
    }
    if (tag.equals(refOf("remove"))) {
        op = LedgerEntryOp::Remove;
        return true;
    }
    return false;
}

ca::Result<LedgerEntry, ProjectStoreError> parseEntry(const ca::json::JsonValue& value,
                                                      ca::usize                  line,
                                                      const std::string&         context)
{
    if (!value.is_object()) {
        return ca::Err(makeRowError(line, context + "entry must be an object"));
    }
    const ca::json::JsonValue* uri     = nullptr;
    const ca::json::JsonValue* before  = nullptr;
    const ca::json::JsonValue* after   = nullptr;
    const ca::json::JsonValue* op      = nullptr;
    const ca::json::JsonValue* payload = nullptr;
    for (const auto& [key, member] : value.as_object()) {
        const ca::json::JsonValue** slot  = nullptr;
        const char*                 known = nullptr;
        if (key.equals(refOf("uri"))) {
            slot  = &uri;
            known = "uri";
        }
        else if (key.equals(refOf("before"))) {
            slot  = &before;
            known = "before";
        }
        else if (key.equals(refOf("after"))) {
            slot  = &after;
            known = "after";
        }
        else if (key.equals(refOf("op"))) {
            slot  = &op;
            known = "op";
        }
        else if (key.equals(refOf("payload"))) {
            slot  = &payload;
            known = "payload";
        }
        else {
            return ca::Err(makeRowError(line, context + "unknown entry field: " + toStd(key)));
        }
        if (*slot != nullptr) {
            return ca::Err(
                makeRowError(line, context + std::string("duplicate entry field: ") + known));
        }
        *slot = &member;
    }

    LedgerEntry entry;
    std::string message;
    if (!requiredString(uri, "uri", entry.uri, line, &message)) {
        return ca::Err(makeRowError(line, context + message));
    }
    if (op == nullptr || !op->is_string()) {
        return ca::Err(makeRowError(line, context + "missing op"));
    }
    if (!parseOp(op->as_string(), entry.op)) {
        return ca::Err(makeRowError(line, context + "unknown op '" + toStd(op->as_string()) +
                                           "' (expected replace|add|remove)"));
    }
    // 语义侧 digest：缺席/空串合法（Add 的 before、Remove 的 after），出现则
    // 必须是合法 digest 且与 op 相容。
    if (before != nullptr && !before->is_string()) {
        return ca::Err(makeRowError(line, context + "before must be a string"));
    }
    if (after != nullptr && !after->is_string()) {
        return ca::Err(makeRowError(line, context + "after must be a string"));
    }
    if (before != nullptr && !before->as_string().is_empty()) {
        if (!requiredDigest(before, "before", entry.before, line, &message)) {
            return ca::Err(makeRowError(line, context + message));
        }
    }
    if (entry.op == LedgerEntryOp::Add && !entry.before.is_empty()) {
        return ca::Err(makeRowError(line, context + "add entry must not carry before"));
    }
    if (after != nullptr && !after->as_string().is_empty()) {
        if (!requiredDigest(after, "after", entry.after, line, &message)) {
            return ca::Err(makeRowError(line, context + message));
        }
    }
    if (entry.op == LedgerEntryOp::Remove && !entry.after.is_empty()) {
        return ca::Err(makeRowError(line, context + "remove entry must not carry after"));
    }
    if (entry.op == LedgerEntryOp::Remove && payload != nullptr) {
        return ca::Err(makeRowError(line, context + "remove entry must not carry payload"));
    }
    if (entry.op == LedgerEntryOp::Replace &&
        (entry.before.is_empty() || entry.after.is_empty())) {
        return ca::Err(makeRowError(line, context + "replace entry requires before and after"));
    }
    if (entry.op == LedgerEntryOp::Add && entry.after.is_empty()) {
        return ca::Err(makeRowError(line, context + "add entry requires after"));
    }
    if (entry.op == LedgerEntryOp::Remove && entry.before.is_empty()) {
        return ca::Err(makeRowError(line, context + "remove entry requires before"));
    }

    if (entry.op != LedgerEntryOp::Remove) {
        if (payload == nullptr) {
            return ca::Err(makeRowError(line, context + "missing payload"));
        }
        if (!payload->is_object()) {
            return ca::Err(makeRowError(line, context + "payload must be an object"));
        }
        const ca::json::JsonValue* kind = nullptr;
        const ca::json::JsonValue* ref  = nullptr;
        for (const auto& [key, member] : payload->as_object()) {
            if (key.equals(refOf("kind"))) {
                kind = &member;
            }
            else if (key.equals(refOf("ref"))) {
                ref = &member;
            }
            else {
                return ca::Err(
                    makeRowError(line, context + "unknown payload field: " + toStd(key)));
            }
        }
        if (kind == nullptr || !kind->is_string()) {
            return ca::Err(makeRowError(line, context + "missing payload kind"));
        }
        // 未知 payload kind 拒载：引擎解不开的载荷不能假装能重放（fail-closed）。
        if (!kind->as_string().equals(refOf("overlay"))) {
            return ca::Err(makeRowError(line, context + "unknown payload kind '" +
                                                    toStd(kind->as_string()) + "'"));
        }
        if (!requiredString(ref, "payload ref", entry.payloadRef, line, &message)) {
            return ca::Err(makeRowError(line, context + message));
        }
    }
    return ca::Ok(std::move(entry));
}

/// 身份注记元素解析（严格字段集：class = target/name/new_name；member =
/// target/member_kind/owner/name/desc/new_name + 可选 new_desc。target 决定
/// 字段集，错型/未知/重复/缺失即拒载——与行级严格口径一致）。
ca::Result<LedgerIdentityRename, ProjectStoreError> parseIdentityRename(
    const ca::json::JsonValue& item, ca::usize line)
{
    if (!item.is_object()) {
        return ca::Err(makeRowError(line, "identity element must be an object"));
    }
    const ca::json::JsonValue* target    = nullptr;
    const ca::json::JsonValue* memberKind = nullptr;
    const ca::json::JsonValue* owner     = nullptr;
    const ca::json::JsonValue* name      = nullptr;
    const ca::json::JsonValue* desc      = nullptr;
    const ca::json::JsonValue* newName   = nullptr;
    const ca::json::JsonValue* newDesc   = nullptr;
    for (const auto& [key, member] : item.as_object()) {
        if (key.equals(refOf("target"))) {
            if (target != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: target"));
            }
            target = &member;
        }
        else if (key.equals(refOf("member_kind"))) {
            if (memberKind != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: member_kind"));
            }
            memberKind = &member;
        }
        else if (key.equals(refOf("owner"))) {
            if (owner != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: owner"));
            }
            owner = &member;
        }
        else if (key.equals(refOf("name"))) {
            if (name != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: name"));
            }
            name = &member;
        }
        else if (key.equals(refOf("desc"))) {
            if (desc != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: desc"));
            }
            desc = &member;
        }
        else if (key.equals(refOf("new_name"))) {
            if (newName != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: new_name"));
            }
            newName = &member;
        }
        else if (key.equals(refOf("new_desc"))) {
            if (newDesc != nullptr) {
                return ca::Err(makeRowError(line, "duplicate identity field: new_desc"));
            }
            newDesc = &member;
        }
        else {
            return ca::Err(makeRowError(line, "unknown identity field: " + toStd(key)));
        }
    }
    if (target == nullptr || !target->is_string()) {
        return ca::Err(makeRowError(line, "identity target must be a string"));
    }
    LedgerIdentityRename spec;
    const bool isMember = target->as_string().equals(refOf("member"));
    if (!isMember && !target->as_string().equals(refOf("class"))) {
        return ca::Err(makeRowError(line, "identity target must be 'class' or 'member'"));
    }
    spec.isMember = isMember;
    std::string message;
    if (!isMember) {
        if (memberKind != nullptr || owner != nullptr || desc != nullptr || newDesc != nullptr) {
            return ca::Err(makeRowError(
                line, "class identity element must not carry member-only fields"));
        }
        if (!requiredString(name, "identity name", spec.name, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (!requiredString(newName, "identity new_name", spec.newName, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        return ca::Ok(std::move(spec));
    }
    if (memberKind == nullptr || !memberKind->is_string()) {
        return ca::Err(makeRowError(line, "member identity requires member_kind"));
    }
    spec.isMethod = memberKind->as_string().equals(refOf("method"));
    if (!spec.isMethod && !memberKind->as_string().equals(refOf("field"))) {
        return ca::Err(makeRowError(line, "identity member_kind must be 'field' or 'method'"));
    }
    if (!requiredString(owner, "identity owner", spec.owner, line, &message)) {
        return ca::Err(makeRowError(line, message));
    }
    if (!requiredString(name, "identity name", spec.name, line, &message)) {
        return ca::Err(makeRowError(line, message));
    }
    //desc 是身份键第三段但允许空串形态（无描述符规则在 append 方已消解；空 =
    ///按空描述符匹配，与 DbIdentityRename 的必填校验由消费方把关）。
    if (desc != nullptr) {
        if (!desc->is_string()) {
            return ca::Err(makeRowError(line, "identity desc must be a string"));
        }
        spec.desc = copyOf(toStd(desc->as_string()));
    }
    if (!requiredString(newName, "identity new_name", spec.newName, line, &message)) {
        return ca::Err(makeRowError(line, message));
    }
    if (newDesc != nullptr) {
        if (!newDesc->is_string()) {
            return ca::Err(makeRowError(line, "identity new_desc must be a string"));
        }
        spec.newDesc = copyOf(toStd(newDesc->as_string()));
    }
    return ca::Ok(std::move(spec));
}

ca::Result<LedgerRow, ProjectStoreError> parseTypedRow(const ca::json::JsonValue& root,
                                                       const ca::json::JsonValue& rowTag,
                                                       ca::usize                  line)
{
    LedgerRow parsed;
    if (rowTag.as_string().equals(refOf("txn"))) {
        parsed.kind = LedgerRow::Kind::Transaction;
        const ca::json::JsonValue* txn        = nullptr;
        const ca::json::JsonValue* parent     = nullptr;
        const ca::json::JsonValue* label      = nullptr;
        const ca::json::JsonValue* base       = nullptr;
        const ca::json::JsonValue* entries    = nullptr;
        const ca::json::JsonValue* producedBy = nullptr;
        const ca::json::JsonValue* createdAt  = nullptr;
        const ca::json::JsonValue* identity   = nullptr;
        for (const auto& [key, member] : root.as_object()) {
            const ca::json::JsonValue** slot  = nullptr;
            const char*                 known = nullptr;
            if (key.equals(refOf("v")) || key.equals(refOf("row"))) continue;
            if (key.equals(refOf("txn"))) {
                slot  = &txn;
                known = "txn";
            }
            else if (key.equals(refOf("parent"))) {
                slot  = &parent;
                known = "parent";
            }
            else if (key.equals(refOf("label"))) {
                slot  = &label;
                known = "label";
            }
            else if (key.equals(refOf("base_container"))) {
                slot  = &base;
                known = "base_container";
            }
            else if (key.equals(refOf("entries"))) {
                slot  = &entries;
                known = "entries";
            }
            else if (key.equals(refOf("produced_by"))) {
                slot  = &producedBy;
                known = "produced_by";
            }
            else if (key.equals(refOf("created_at"))) {
                slot  = &createdAt;
                known = "created_at";
            }
            else if (key.equals(refOf("identity"))) {
                slot  = &identity;
                known = "identity";
            }
            else {
                return ca::Err(makeRowError(line, "unknown txn row field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(
                    makeRowError(line, std::string("duplicate txn row field: ") + known));
            }
            *slot = &member;
        }
        auto& txnRow = parsed.transaction;
        if (txn == nullptr || !txn->is_int() || txn->as_int() < 1) {
            return ca::Err(makeRowError(line, "txn must be an integer >= 1"));
        }
        txnRow.txn = static_cast<ca::u64>(txn->as_int());
        if (parent != nullptr) {
            if (!parent->is_int() || parent->as_int() < 0) {
                return ca::Err(makeRowError(line, "parent must be an integer >= 0"));
            }
            txnRow.parent = static_cast<ca::u64>(parent->as_int());
        }
        std::string message;
        if (label != nullptr) {
            if (!label->is_string()) {
                return ca::Err(makeRowError(line, "label must be a string"));
            }
            txnRow.label = copyOf(toStd(label->as_string()));
        }
        if (!requiredDigest(base, "base_container", txnRow.baseContainer, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (entries == nullptr || !entries->is_array()) {
            return ca::Err(makeRowError(line, "entries must be an array"));
        }
        for (const auto& item : entries->as_array()) {
            auto entry = parseEntry(item, line, "");
            if (entry.is_err()) return ca::Err(std::move(entry).unwrap_err());
            txnRow.entries.push_back(std::move(entry).unwrap());
        }
        if (identity != nullptr) {
            if (!identity->is_array()) {
                return ca::Err(makeRowError(line, "identity must be an array"));
            }
            for (const auto& item : identity->as_array()) {
                auto spec = parseIdentityRename(item, line);
                if (spec.is_err()) return ca::Err(std::move(spec).unwrap_err());
                txnRow.identity.push_back(std::move(spec).unwrap());
            }
        }
        if (!requiredString(producedBy, "produced_by", txnRow.producedBy, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (!requiredString(createdAt, "created_at", txnRow.createdAt, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        return ca::Ok(std::move(parsed));
    }
    if (rowTag.as_string().equals(refOf("anchor"))) {
        parsed.kind = LedgerRow::Kind::Anchor;
        const ca::json::JsonValue* txn       = nullptr;
        const ca::json::JsonValue* baseline  = nullptr;
        const ca::json::JsonValue* container = nullptr;
        const ca::json::JsonValue* previous  = nullptr;
        const ca::json::JsonValue* compacted = nullptr;
        const ca::json::JsonValue* createdAt = nullptr;
        for (const auto& [key, member] : root.as_object()) {
            const ca::json::JsonValue** slot  = nullptr;
            const char*                 known = nullptr;
            if (key.equals(refOf("v")) || key.equals(refOf("row"))) continue;
            if (key.equals(refOf("txn"))) {
                slot  = &txn;
                known = "txn";
            }
            else if (key.equals(refOf("baseline"))) {
                slot  = &baseline;
                known = "baseline";
            }
            else if (key.equals(refOf("container"))) {
                slot  = &container;
                known = "container";
            }
            else if (key.equals(refOf("previous"))) {
                slot  = &previous;
                known = "previous";
            }
            else if (key.equals(refOf("compacted_txns"))) {
                slot  = &compacted;
                known = "compacted_txns";
            }
            else if (key.equals(refOf("created_at"))) {
                slot  = &createdAt;
                known = "created_at";
            }
            else {
                return ca::Err(makeRowError(line, "unknown anchor row field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(
                    makeRowError(line, std::string("duplicate anchor row field: ") + known));
            }
            *slot = &member;
        }
        auto& anchor = parsed.anchor;
        if (txn == nullptr || !txn->is_int() || txn->as_int() < 0) {
            return ca::Err(makeRowError(line, "anchor txn must be an integer >= 0"));
        }
        anchor.txn = static_cast<ca::u64>(txn->as_int());
        std::string message;
        if (!requiredString(baseline, "baseline", anchor.baselineSection, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (!requiredDigest(container, "container", anchor.container, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (previous != nullptr) {
            if (!previous->is_object()) {
                return ca::Err(makeRowError(line, "previous must be an object"));
            }
            for (const auto& [key, member] : previous->as_object()) {
                if (key.equals(refOf("txn"))) {
                    if (!member.is_int() || member.as_int() < 0) {
                        return ca::Err(makeRowError(line, "previous.txn must be an integer >= 0"));
                    }
                    anchor.previousTxn = static_cast<ca::u64>(member.as_int());
                }
                else if (key.equals(refOf("container"))) {
                    if (!requiredDigest(&member, "previous.container", anchor.previousContainer,
                                        line, &message)) {
                        return ca::Err(makeRowError(line, message));
                    }
                }
                else {
                    return ca::Err(
                        makeRowError(line, "unknown previous field: " + toStd(key)));
                }
            }
            if (anchor.previousTxn == 0 || anchor.previousContainer.is_empty()) {
                return ca::Err(
                    makeRowError(line, "previous requires txn and container"));
            }
        }
        if (compacted != nullptr) {
            if (!compacted->is_int() || compacted->as_int() < 0) {
                return ca::Err(makeRowError(line, "compacted_txns must be an integer >= 0"));
            }
            anchor.compactedTxns = static_cast<ca::u64>(compacted->as_int());
        }
        if (!requiredString(createdAt, "created_at", anchor.createdAt, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        return ca::Ok(std::move(parsed));
    }
    if (rowTag.as_string().equals(refOf("bookmark"))) {
        parsed.kind = LedgerRow::Kind::Bookmark;
        const ca::json::JsonValue* name      = nullptr;
        const ca::json::JsonValue* txn       = nullptr;
        const ca::json::JsonValue* createdAt = nullptr;
        for (const auto& [key, member] : root.as_object()) {
            const ca::json::JsonValue** slot  = nullptr;
            const char*                 known = nullptr;
            if (key.equals(refOf("v")) || key.equals(refOf("row"))) continue;
            if (key.equals(refOf("name"))) {
                slot  = &name;
                known = "name";
            }
            else if (key.equals(refOf("txn"))) {
                slot  = &txn;
                known = "txn";
            }
            else if (key.equals(refOf("created_at"))) {
                slot  = &createdAt;
                known = "created_at";
            }
            else {
                return ca::Err(makeRowError(line, "unknown bookmark row field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(
                    makeRowError(line, std::string("duplicate bookmark row field: ") + known));
            }
            *slot = &member;
        }
        auto& bookmark = parsed.bookmark;
        std::string    message;
        if (!requiredString(name, "name", bookmark.name, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        if (txn == nullptr || !txn->is_int() || txn->as_int() < 0) {
            return ca::Err(makeRowError(line, "bookmark txn must be an integer >= 0"));
        }
        bookmark.txn = static_cast<ca::u64>(txn->as_int());
        if (!requiredString(createdAt, "created_at", bookmark.createdAt, line, &message)) {
            return ca::Err(makeRowError(line, message));
        }
        return ca::Ok(std::move(parsed));
    }
    if (rowTag.as_string().equals(refOf("head"))) {
        parsed.kind = LedgerRow::Kind::Head;
        const ca::json::JsonValue* txn = nullptr;
        for (const auto& [key, member] : root.as_object()) {
            if (key.equals(refOf("v")) || key.equals(refOf("row"))) continue;
            if (key.equals(refOf("txn"))) {
                if (txn != nullptr) {
                    return ca::Err(makeRowError(line, "duplicate head row field: txn"));
                }
                txn = &member;
                continue;
            }
            return ca::Err(makeRowError(line, "unknown head row field: " + toStd(key)));
        }
        if (txn == nullptr || !txn->is_int() || txn->as_int() < 0) {
            return ca::Err(makeRowError(line, "head txn must be an integer >= 0"));
        }
        parsed.head.txn = static_cast<ca::u64>(txn->as_int());
        return ca::Ok(std::move(parsed));
    }
    return ca::Err(makeRowError(line, "unknown row type '" + toStd(rowTag.as_string()) +
                                           "' (expected txn|anchor|bookmark|head)"));
}

ca::json::JsonValue entryJson(const LedgerEntry& entry)
{
    ca::json::JsonValue::ObjectStorage members;
    members.emplace_back(refOf("uri"), ca::json::JsonValue::make_string(entry.uri.ref()));
    if (entry.op != LedgerEntryOp::Add) {
        members.emplace_back(refOf("before"),
                             ca::json::JsonValue::make_string(entry.before.ref()));
    }
    if (entry.op != LedgerEntryOp::Remove) {
        members.emplace_back(refOf("after"), ca::json::JsonValue::make_string(entry.after.ref()));
        ca::json::JsonValue::ObjectStorage payloadMembers;
        payloadMembers.emplace_back(refOf("kind"), ca::json::JsonValue::make_string(refOf("overlay")));
        payloadMembers.emplace_back(refOf("ref"),
                                    ca::json::JsonValue::make_string(entry.payloadRef.ref()));
        members.emplace_back(refOf("payload"),
                             ca::json::JsonValue::make_object_from(std::move(payloadMembers)));
    }
    members.emplace_back(refOf("op"), ca::json::JsonValue::make_string(refOf(opTag(entry.op))));
    return ca::json::JsonValue::make_object_from(std::move(members));
}

ca::Result<ca::str::Utf8String, ProjectStoreError> serializeRow(const LedgerRow& row)
{
    ca::json::JsonValue::ObjectStorage members;
    members.emplace_back(refOf("v"), ca::json::JsonValue::make_int(
                                          static_cast<ca::i64>(kLedgerRowVersion)));
    switch (row.kind) {
    case LedgerRow::Kind::Transaction: {
        const auto& txn = row.transaction;
        members.emplace_back(refOf("row"), ca::json::JsonValue::make_string(refOf("txn")));
        members.emplace_back(refOf("txn"), ca::json::JsonValue::make_int(
                                                static_cast<ca::i64>(txn.txn)));
        members.emplace_back(refOf("parent"), ca::json::JsonValue::make_int(
                                                   static_cast<ca::i64>(txn.parent)));
        if (!txn.label.is_empty()) {
            members.emplace_back(refOf("label"),
                                 ca::json::JsonValue::make_string(txn.label.ref()));
        }
        members.emplace_back(refOf("base_container"),
                             ca::json::JsonValue::make_string(txn.baseContainer.ref()));
        auto entries = ca::json::JsonValue::make_array();
        for (const auto& entry : txn.entries) entries.append(entryJson(entry));
        members.emplace_back(refOf("entries"), std::move(entries));
        if (!txn.identity.empty()) {
            auto identityArray = ca::json::JsonValue::make_array();
            for (const auto& spec : txn.identity) {
                ca::json::JsonValue::ObjectStorage specMembers;
                specMembers.emplace_back(
                    refOf("target"),
                    ca::json::JsonValue::make_string(
                        refOf(spec.isMember ? "member" : "class")));
                if (spec.isMember) {
                    specMembers.emplace_back(
                        refOf("member_kind"),
                        ca::json::JsonValue::make_string(
                            refOf(spec.isMethod ? "method" : "field")));
                    specMembers.emplace_back(refOf("owner"),
                                             ca::json::JsonValue::make_string(spec.owner.ref()));
                    specMembers.emplace_back(refOf("name"),
                                             ca::json::JsonValue::make_string(spec.name.ref()));
                    specMembers.emplace_back(refOf("desc"),
                                             ca::json::JsonValue::make_string(spec.desc.ref()));
                    specMembers.emplace_back(
                        refOf("new_name"),
                        ca::json::JsonValue::make_string(spec.newName.ref()));
                    if (!spec.newDesc.is_empty()) {
                        specMembers.emplace_back(
                            refOf("new_desc"),
                            ca::json::JsonValue::make_string(spec.newDesc.ref()));
                    }
                }
                else {
                    specMembers.emplace_back(refOf("name"),
                                             ca::json::JsonValue::make_string(spec.name.ref()));
                    specMembers.emplace_back(
                        refOf("new_name"),
                        ca::json::JsonValue::make_string(spec.newName.ref()));
                }
                identityArray.append(
                    ca::json::JsonValue::make_object_from(std::move(specMembers)));
            }
            members.emplace_back(refOf("identity"), std::move(identityArray));
        }
        members.emplace_back(refOf("produced_by"),
                             ca::json::JsonValue::make_string(txn.producedBy.ref()));
        members.emplace_back(refOf("created_at"),
                             ca::json::JsonValue::make_string(txn.createdAt.ref()));
        break;
    }
    case LedgerRow::Kind::Anchor: {
        const auto& anchor = row.anchor;
        members.emplace_back(refOf("row"), ca::json::JsonValue::make_string(refOf("anchor")));
        members.emplace_back(refOf("txn"), ca::json::JsonValue::make_int(
                                                static_cast<ca::i64>(anchor.txn)));
        members.emplace_back(refOf("baseline"),
                             ca::json::JsonValue::make_string(anchor.baselineSection.ref()));
        members.emplace_back(refOf("container"),
                             ca::json::JsonValue::make_string(anchor.container.ref()));
        if (anchor.previousTxn != 0) {
            ca::json::JsonValue::ObjectStorage previousMembers;
            previousMembers.emplace_back(
                refOf("txn"), ca::json::JsonValue::make_int(
                                   static_cast<ca::i64>(anchor.previousTxn)));
            previousMembers.emplace_back(
                refOf("container"),
                ca::json::JsonValue::make_string(anchor.previousContainer.ref()));
            members.emplace_back(refOf("previous"),
                                 ca::json::JsonValue::make_object_from(
                                     std::move(previousMembers)));
        }
        members.emplace_back(refOf("compacted_txns"),
                             ca::json::JsonValue::make_int(
                                 static_cast<ca::i64>(anchor.compactedTxns)));
        members.emplace_back(refOf("created_at"),
                             ca::json::JsonValue::make_string(anchor.createdAt.ref()));
        break;
    }
    case LedgerRow::Kind::Bookmark: {
        const auto& bookmark = row.bookmark;
        members.emplace_back(refOf("row"), ca::json::JsonValue::make_string(refOf("bookmark")));
        members.emplace_back(refOf("name"),
                             ca::json::JsonValue::make_string(bookmark.name.ref()));
        members.emplace_back(refOf("txn"), ca::json::JsonValue::make_int(
                                                static_cast<ca::i64>(bookmark.txn)));
        members.emplace_back(refOf("created_at"),
                             ca::json::JsonValue::make_string(bookmark.createdAt.ref()));
        break;
    }
    case LedgerRow::Kind::Head: {
        members.emplace_back(refOf("row"), ca::json::JsonValue::make_string(refOf("head")));
        members.emplace_back(refOf("txn"),
                             ca::json::JsonValue::make_int(static_cast<ca::i64>(row.head.txn)));
        break;
    }
    }
    ca::json::JsonDocument document;
    document.root() = ca::json::JsonValue::make_object_from(std::move(members));
    ca::json::JsonWriterOptions options;
    options.pretty = false;
    return ca::Ok(ca::json::JsonWriter::write(document, options));
}

}   // namespace

ca::Result<LedgerRow, ProjectStoreError> parseLedgerRow(std::string_view line, ca::usize lineNumber)
{
    auto document = ca::json::JsonReader::read(Utf8StringRef::from_string_view(line));
    if (document.is_err()) {
        auto       parseError = std::move(document).unwrap_err();
        const auto message    = "not valid JSON at column " +
                                std::to_string(parseError.location.column) + ": " +
                                toStd(parseError.message.ref());
        return ca::Err(makeRowError(lineNumber, message));
    }
    auto        parsedDocument = std::move(document).unwrap();
    const auto& root           = parsedDocument.root();
    if (!root.is_object()) {
        return ca::Err(makeRowError(lineNumber, "row must be a JSON object"));
    }
    const ca::json::JsonValue* version = nullptr;
    const ca::json::JsonValue* rowTag  = nullptr;
    for (const auto& [key, member] : root.as_object()) {
        if (key.equals(refOf("v"))) {
            version = &member;
        }
        else if (key.equals(refOf("row"))) {
            rowTag = &member;
        }
    }
    if (version == nullptr || !version->is_int()) {
        return ca::Err(makeRowError(lineNumber, "missing row version v"));
    }
    if (version->as_int() != static_cast<ca::i64>(kLedgerRowVersion)) {
        return ca::Err(makeRowError(lineNumber, "unsupported row version " +
                                                     std::to_string(version->as_int()) +
                                                     " (supported: " +
                                                     std::to_string(kLedgerRowVersion) + ")"));
    }
    if (rowTag == nullptr || !rowTag->is_string()) {
        return ca::Err(makeRowError(lineNumber, "missing row type"));
    }
    return parseTypedRow(root, *rowTag, lineNumber);
}

ca::Result<ca::str::Utf8String, ProjectStoreError> serializeLedgerRow(const LedgerRow& row)
{
    return serializeRow(row);
}

ca::Result<std::vector<LedgerRow>, ProjectStoreError> parseLedgerRows(
    const Utf8StringRef& text)
{
    const std::string body = toStd(text);
    std::vector<LedgerRow> rows;
    ca::usize              lineNumber = 0;
    ca::usize              start      = 0;
    while (start <= body.size()) {
        ca::usize end = body.find('\n', start);
        if (end == std::string::npos) end = body.size();
        ++lineNumber;
        if (end > start) {
            const std::string lineText = body.substr(start, end - start);
            auto              parsed   = parseLedgerRow(lineText, lineNumber);
            if (parsed.is_err()) return ca::Err(std::move(parsed).unwrap_err());
            rows.push_back(std::move(parsed).unwrap());
        }
        if (end == body.size()) break;
        start = end + 1;
    }
    return ca::Ok(std::move(rows));
}

ca::Result<ca::str::Utf8String, ProjectStoreError> serializeLedgerRows(
    const std::vector<LedgerRow>& rows)
{
    std::string body;
    for (const auto& row : rows) {
        auto serialized = serializeRow(row);
        if (serialized.is_err()) return ca::Err(std::move(serialized).unwrap_err());
        const auto line = std::move(serialized).unwrap();
        body.append(reinterpret_cast<const char*>(line.data()), line.byte_length());
        body.push_back('\n');
    }
    return ca::Ok(copyOf(body));
}

void sortLedgerRows(std::vector<LedgerRow>& rows)
{
    std::stable_sort(rows.begin(), rows.end(), [](const LedgerRow& a, const LedgerRow& b) {
        auto rank = [](const LedgerRow& row) {
            switch (row.kind) {
            case LedgerRow::Kind::Anchor: return 0;
            case LedgerRow::Kind::Transaction: return 1;
            case LedgerRow::Kind::Head: return 2;
            case LedgerRow::Kind::Bookmark: return 3;
            }
            return 4;
        };
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        if (rank(a) == 1) return a.transaction.txn < b.transaction.txn;
        if (rank(a) == 3) return toStd(a.bookmark.name.ref()) < toStd(b.bookmark.name.ref());
        return false;
    });
}

}   // namespace mjbase::project

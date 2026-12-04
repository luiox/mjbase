/// @file
/// @brief 清单与 section 条目：解析、写出校验、读写与事务提交。

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "libca/core/bytes.hpp"
#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"
#include "libca/json/json_document.hpp"
#include "libca/json/json_reader.hpp"
#include "libca/json/json_value.hpp"
#include "libca/json/json_writer.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

/// 条目定位前缀："sections[2]: "。DOM 无行号；清单由工具写出、JSON 语法
/// 错误本身已带行号，schema 定位到条目序号即可（analysis_project.cpp 同款）。
std::string atEntry(ca::usize index)
{
    return std::string("sections[") + std::to_string(index) + std::string("]: ");
}

const char* formatTagOf(SectionFormat format)
{
    switch (format) {
    case SectionFormat::Json: return "json";
    case SectionFormat::Jsonl: return "jsonl";
    case SectionFormat::Opaque: return "opaque";
    }
    return "opaque";
}

bool parseFormatTag(const Utf8StringRef& tag, SectionFormat& format)
{
    if (tag.equals(refOf("json"))) {
        format = SectionFormat::Json;
        return true;
    }
    if (tag.equals(refOf("jsonl"))) {
        format = SectionFormat::Jsonl;
        return true;
    }
    if (tag.equals(refOf("opaque"))) {
        format = SectionFormat::Opaque;
        return true;
    }
    return false;
}

//-- 通用槽位辅助（analysis_project.cpp 同款纪律） ----------------------------
ca::Result<const ca::json::JsonValue*, ProjectStoreError> requiredString(
    const ca::json::JsonValue* slot, const std::string& context, const char* field)
{
    if (slot == nullptr) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + std::string("missing ") + field));
    }
    if (!slot->is_string() || slot->as_string().is_empty()) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + std::string(field) + " must be a non-empty string"));
    }
    return ca::Ok(slot);
}

/// 可选字符串槽：未出现/空串 → nullptr。
ca::Result<const ca::json::JsonValue*, ProjectStoreError> optionalString(
    const ca::json::JsonValue* slot, const std::string& context, const char* field)
{
    if (slot == nullptr) return ca::Ok(static_cast<const ca::json::JsonValue*>(nullptr));
    if (!slot->is_string()) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + "field '" + std::string(field) + "' must be a string"));
    }
    if (slot->as_string().is_empty())
        return ca::Ok(static_cast<const ca::json::JsonValue*>(nullptr));
    return ca::Ok(slot);
}

/// 必填 int 槽，附带谓词校验（无捕获 lambda → 函数指针）。
ca::Result<ca::i64, ProjectStoreError> requiredInt(
    const ca::json::JsonValue* slot, const std::string& context, const char* field,
    bool (*valid)(ca::i64), const char* rule)
{
    if (slot == nullptr) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + std::string("missing ") + field));
    }
    if (!slot->is_int()) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + std::string(field) + " must be an integer"));
    }
    const ca::i64 value = slot->as_int();
    if (!valid(value)) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 context + std::string(field) + " " + rule + " (got " +
                                     std::to_string(value) + ")"));
    }
    return ca::Ok(value);
}

//-- content_hash 形状（"sha256:" + 64 hex）---------------------------------
bool isHexDigit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isValidContentHash(const std::string& hash)
{
    if (hash.size() != 7 + 64) return false;
    if (hash.compare(0, 7, "sha256:") != 0) return false;
    for (std::size_t i = 7; i < hash.size(); ++i) {
        if (!isHexDigit(hash[i])) return false;
    }
    return true;
}

ProjectStoreError badContentHashError(const std::string& context, const std::string& hash)
{
    return makeError(ProjectStoreErrorKind::Schema,
                     context + "content_hash must be \"sha256:\" + 64 hex (got \"" + hash + "\")");
}

//-- depends 条目解析 ------------------------------------------------------
ca::Result<SectionDep, ProjectStoreError> parseDepend(const ca::json::JsonValue& value,
                                                      const std::string& context)
{
    if (!value.is_object()) {
        return ca::Err(
            makeError(ProjectStoreErrorKind::Schema, context + "depend must be an object"));
    }
    const ca::json::JsonValue* path        = nullptr;
    const ca::json::JsonValue* fingerprint = nullptr;
    for (const auto& [key, member] : value.as_object()) {
        const ca::json::JsonValue** slot  = nullptr;
        const char*                 known = nullptr;
        if (key.equals(refOf("path"))) {
            slot  = &path;
            known = "path";
        }
        else if (key.equals(refOf("fingerprint"))) {
            slot  = &fingerprint;
            known = "fingerprint";
        }
        else {
            return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                     context + "unknown depend field: " + toStd(key)));
        }
        if (*slot != nullptr) {
            return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                     context + std::string("duplicate depend field: ") + known));
        }
        *slot = &member;
    }
    auto pathValue = requiredString(path, context, "path");
    if (pathValue.is_err()) return ca::Err(std::move(pathValue).unwrap_err());
    auto fingerprintValue = requiredString(fingerprint, context, "fingerprint");
    if (fingerprintValue.is_err()) return ca::Err(std::move(fingerprintValue).unwrap_err());

    SectionDep depend;
    depend.path        = copyOf(pathValue.unwrap()->as_string());
    depend.fingerprint = copyOf(fingerprintValue.unwrap()->as_string());
    return ca::Ok(std::move(depend));
}

ca::Result<StoreSectionEntry, ProjectStoreError> parseSectionEntry(
    const ca::json::JsonValue& value, const std::string& context)
{
    if (!value.is_object()) {
        return ca::Err(
            makeError(ProjectStoreErrorKind::Schema, context + "section entry must be an object"));
    }

    const ca::json::JsonValue* name        = nullptr;
    const ca::json::JsonValue* format      = nullptr;
    const ca::json::JsonValue* sectionVer  = nullptr;
    const ca::json::JsonValue* contentHash = nullptr;
    const ca::json::JsonValue* byteSize    = nullptr;
    const ca::json::JsonValue* recordCount = nullptr;
    const ca::json::JsonValue* profile     = nullptr;
    const ca::json::JsonValue* depends     = nullptr;
    const ca::json::JsonValue* producedBy  = nullptr;
    const ca::json::JsonValue* createdAt   = nullptr;
    const ca::json::JsonValue* updatedAt   = nullptr;
    for (const auto& [key, member] : value.as_object()) {
        const ca::json::JsonValue** slot  = nullptr;
        const char*                 known = nullptr;
        if (key.equals(refOf("name"))) {
            slot  = &name;
            known = "name";
        }
        else if (key.equals(refOf("format"))) {
            slot  = &format;
            known = "format";
        }
        else if (key.equals(refOf("section_version"))) {
            slot  = &sectionVer;
            known = "section_version";
        }
        else if (key.equals(refOf("content_hash"))) {
            slot  = &contentHash;
            known = "content_hash";
        }
        else if (key.equals(refOf("byte_size"))) {
            slot  = &byteSize;
            known = "byte_size";
        }
        else if (key.equals(refOf("record_count"))) {
            slot  = &recordCount;
            known = "record_count";
        }
        else if (key.equals(refOf("profile"))) {
            slot  = &profile;
            known = "profile";
        }
        else if (key.equals(refOf("depends"))) {
            slot  = &depends;
            known = "depends";
        }
        else if (key.equals(refOf("produced_by"))) {
            slot  = &producedBy;
            known = "produced_by";
        }
        else if (key.equals(refOf("created_at"))) {
            slot  = &createdAt;
            known = "created_at";
        }
        else if (key.equals(refOf("updated_at"))) {
            slot  = &updatedAt;
            known = "updated_at";
        }
        else {
            // 条目字段集严格：未知字段即整文件拒载。
            return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                     context + "unknown section entry field: " + toStd(key)));
        }
        if (*slot != nullptr) {
            return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                     context + std::string("duplicate section entry field: ") +
                                         known));
        }
        *slot = &member;
    }

    StoreSectionEntry entry;

    auto nameValue = requiredString(name, context, "name");
    if (nameValue.is_err()) return ca::Err(std::move(nameValue).unwrap_err());
    entry.name = copyOf(nameValue.unwrap()->as_string());
    auto nameValidated = validateSectionName(entry.name.ref());
    if (nameValidated.is_err()) {
        auto nameError = std::move(nameValidated).unwrap_err();
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, entry.name.ref(),
            context + "invalid section name: " + nameError.message.to_std_string()));
    }

    // format：值不识别 → opaque 收容保留，原载串存 formatTag。
    auto formatValue = requiredString(format, context, "format");
    if (formatValue.is_err()) return ca::Err(std::move(formatValue).unwrap_err());
    entry.formatTag = copyOf(formatValue.unwrap()->as_string());
    if (!parseFormatTag(entry.formatTag.ref(), entry.format)) {
        entry.format         = SectionFormat::Opaque;
        entry.formatRetained = true;
    }

    // 上界与字段类型 u32 对齐：u32 最大值 4294967295 合法，
    // 超出（含 u64 语义的更大值）按 Schema 拒载，不截断不静默收窄。
    auto versionValue = requiredInt(
        sectionVer, context, "section_version",
        [](ca::i64 v) { return v >= 1 && v <= 0xffffffffLL; },
        "must be a u32 in [1, 4294967295]");
    if (versionValue.is_err()) return ca::Err(std::move(versionValue).unwrap_err());
    entry.sectionVersion = static_cast<ca::u32>(versionValue.unwrap());

    auto hashValue = requiredString(contentHash, context, "content_hash");
    if (hashValue.is_err()) return ca::Err(std::move(hashValue).unwrap_err());
    entry.contentHash = copyOf(hashValue.unwrap()->as_string());
    if (!isValidContentHash(toStd(entry.contentHash.ref()))) {
        return ca::Err(badContentHashError(context, toStd(entry.contentHash.ref())));
    }

    auto sizeValue = requiredInt(
        byteSize, context, "byte_size", [](ca::i64 v) { return v >= 0; }, "must be >= 0");
    if (sizeValue.is_err()) return ca::Err(std::move(sizeValue).unwrap_err());
    entry.byteSize       = static_cast<ca::u64>(sizeValue.unwrap());
    entry.hasRecordCount = recordCount != nullptr;
    if (recordCount != nullptr) {
        auto recordsValue = requiredInt(
            recordCount, context, "record_count", [](ca::i64 v) { return v >= 0; },
            "must be >= 0");
        if (recordsValue.is_err()) return ca::Err(std::move(recordsValue).unwrap_err());
        entry.recordCount = static_cast<ca::u64>(recordsValue.unwrap());
    }
    // record_count 相容规则：jsonl 必有；json/opaque 禁止；收容条目透传。
    if (!entry.formatRetained) {
        if (entry.format == SectionFormat::Jsonl && !entry.hasRecordCount) {
            return ca::Err(makeError(
                ProjectStoreErrorKind::Schema,
                context + "missing record_count (required for jsonl sections)"));
        }
        if (entry.format != SectionFormat::Jsonl && entry.hasRecordCount) {
            return ca::Err(makeError(
                ProjectStoreErrorKind::Schema,
                context + "record_count is only allowed on jsonl sections (got one on \"" +
                    toStd(entry.formatTag.ref()) + "\")"));
        }
    }

    auto profileValue = optionalString(profile, context, "profile");
    if (profileValue.is_err()) return ca::Err(std::move(profileValue).unwrap_err());
    if (profileValue.unwrap() != nullptr) {
        entry.profile = copyOf(profileValue.unwrap()->as_string());
    }

    if (depends == nullptr || !depends->is_array()) {
        return ca::Err(
            makeError(ProjectStoreErrorKind::Schema, context + "depends must be an array"));
    }
    std::set<std::string> seenDepPaths;
    for (const auto& item : depends->as_array()) {
        auto depend = parseDepend(item, context);
        if (depend.is_err()) return ca::Err(std::move(depend).unwrap_err());
        auto parsed = std::move(depend).unwrap();
        if (!seenDepPaths.insert(toStd(parsed.path.ref())).second) {
            return ca::Err(makeError(
                ProjectStoreErrorKind::Schema,
                context + "duplicate depend path: " + toStd(parsed.path.ref())));
        }
        entry.depends.push_back(std::move(parsed));
    }

    auto producerValue = requiredString(producedBy, context, "produced_by");
    if (producerValue.is_err()) return ca::Err(std::move(producerValue).unwrap_err());
    entry.producedBy = copyOf(producerValue.unwrap()->as_string());

    auto createdValue = requiredString(createdAt, context, "created_at");
    if (createdValue.is_err()) return ca::Err(std::move(createdValue).unwrap_err());
    entry.createdAt = copyOf(createdValue.unwrap()->as_string());

    auto updatedValue = requiredString(updatedAt, context, "updated_at");
    if (updatedValue.is_err()) return ca::Err(std::move(updatedValue).unwrap_err());
    entry.updatedAt = copyOf(updatedValue.unwrap()->as_string());

    return ca::Ok(std::move(entry));
}

/// 写出前校验（Schema）：与解析纪律同口径，抓 writer bug。
ca::Result<void, ProjectStoreError> validateEntryForWrite(const StoreSectionEntry& entry,
                                                          const std::string& context)
{
    auto nameValidated = validateSectionName(entry.name.ref());
    if (nameValidated.is_err()) {
        auto nameError = std::move(nameValidated).unwrap_err();
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, entry.name.ref(),
            context + "invalid section name: " + nameError.message.to_std_string()));
    }
    const bool tagMatchesFormat =
        entry.formatRetained ? !entry.formatTag.is_empty()
                             : entry.formatTag.equals(refOf(formatTagOf(entry.format)));
    if (!tagMatchesFormat) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, entry.name.ref(),
            context + "formatTag must carry the manifest format string (retained entries keep "
                      "the original tag; known formats use the canonical tag)"));
    }
    if (!isValidContentHash(toStd(entry.contentHash.ref()))) {
        return ca::Err(badContentHashError(context, toStd(entry.contentHash.ref())));
    }
    if (!entry.formatRetained) {
        if (entry.format == SectionFormat::Jsonl && !entry.hasRecordCount) {
            return ca::Err(makeSectionError(ProjectStoreErrorKind::Schema, entry.name.ref(),
                                            context + "missing record_count (required for jsonl "
                                                      "sections)"));
        }
        if (entry.format != SectionFormat::Jsonl && entry.hasRecordCount) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                context + "record_count is only allowed on jsonl sections"));
        }
    }
    if (entry.producedBy.is_empty() || entry.createdAt.is_empty() || entry.updatedAt.is_empty()) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, entry.name.ref(),
            context + "produced_by/created_at/updated_at must be non-empty"));
    }
    std::set<std::string> seenDepPaths;
    for (const auto& depend : entry.depends) {
        if (depend.path.is_empty() || depend.fingerprint.is_empty()) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                context + "depend path/fingerprint must be non-empty"));
        }
        if (!seenDepPaths.insert(toStd(depend.path.ref())).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                context + "duplicate depend path: " + toStd(depend.path.ref())));
        }
    }
    return ca::Ok();
}

ca::json::JsonValue dependJson(const SectionDep& depend)
{
    ca::json::JsonValue::ObjectStorage members;
    members.emplace_back(refOf("path"), ca::json::JsonValue::make_string(depend.path.ref()));
    members.emplace_back(refOf("fingerprint"),
                         ca::json::JsonValue::make_string(depend.fingerprint.ref()));
    return ca::json::JsonValue::make_object_from(std::move(members));
}

//-- store.json manifest 事务----------------------------------------------------
/// manifest 提交：全量确定性字节落 txn staged → 单次换名（唯一提交点）→
/// 自清扫。三段式与 writeSectionBytes 同口径（txn 目录命名 txn-<pid>-<mono>、
/// tmp 恒在 bundle 内（与目标同卷）、撞读者句柄重试 3×50ms 耗尽 = Io、只清
/// 自己的 txn——盘上残留的清点归 scanBundleRecovery，它只盘点不代清）。
ca::Result<void, ProjectStoreError> stageAndCommitManifest(const std::string& bundleDir,
                                                           const std::string& manifestText)
{
    const auto  mono   = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string txnDir = ca::fs::PathUtil::join(
        ca::fs::PathUtil::join(bundleDir, kProjectStoreTmpDirName),
        "txn-" + std::to_string(currentPid()) + "-" + std::to_string(mono));
    std::error_code ec;
    if (std::filesystem::exists(nativePath(txnDir), ec) && !ec) {
        // pid+mono 跨 run 理论撞名：同名 txn 必为陈旧残留，先清后建。
        ec.clear();
        std::filesystem::remove_all(nativePath(txnDir), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "failed to clear stale staging directory '" + txnDir +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
    }
    ec.clear();
    std::filesystem::create_directories(nativePath(txnDir), ec);
    if (ec) {
        return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                 "failed to create staging directory '" + txnDir +
                                     "': " + utf8SafeSystemText(ec.message())));
    }

    // 写 staged：store.json 重写出（全量、确定性）→ staged/store.json。
    const std::string stagedPath = ca::fs::PathUtil::join(txnDir, kProjectStoreManifestName);
    auto written = ca::fs::FileUtil::write_bytes(
        stagedPath, ca::core::ByteSlice(reinterpret_cast<const ca::u8*>(manifestText.data()),
                                        manifestText.size()));
    if (written.is_err()) {
        auto       fsError = std::move(written).unwrap_err();
        const auto message = "failed to stage manifest bytes: " + ca::fs::to_string(fsError);
        std::error_code cleanupEc;
        std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }

    // 单次换名 staged/store.json → <bundle>/store.json = 提交点。
    // 不走 bundle 根的 atomic_write_text：其同目录临时残留游离于恢复扫描
    // 之外。失败清扫本次 txn——旧 store.json 完好，重试不依赖 staged 残留
    // （重跑全序列时 staged 按同字节重新写出，幂等）。
    const std::string targetPath = ca::fs::PathUtil::join(bundleDir, kProjectStoreManifestName);
    auto renamed = renameWithRetry(stagedPath, targetPath, "store manifest");
    std::error_code cleanupEc;
    std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
    if (renamed.is_err()) return ca::Err(std::move(renamed).unwrap_err());
    return ca::Ok();
}

}   // namespace

//-- store.json 严格解析----------------------------------------------------------
ca::Result<StoreManifest, ProjectStoreError> parseStoreManifestText(const Utf8StringRef& text)
{
    auto document = ca::json::JsonReader::read(text);
    if (document.is_err()) {
        auto       parseError = std::move(document).unwrap_err();
        const auto message    = "store manifest is not valid JSON at line " +
                                std::to_string(parseError.location.line) + ": " +
                                toStd(parseError.message.ref());
        return ca::Err(makeError(ProjectStoreErrorKind::Open, message));
    }
    auto        parsedDocument = std::move(document).unwrap();
    const auto& root           = parsedDocument.root();
    if (!root.is_object()) {
        return ca::Err(
            makeError(ProjectStoreErrorKind::Open, "store manifest root must be an object"));
    }

    const ca::json::JsonValue* version      = nullptr;
    const ca::json::JsonValue* kind         = nullptr;
    const ca::json::JsonValue* engine       = nullptr;
    const ca::json::JsonValue* ledgerConfig = nullptr;
    const ca::json::JsonValue* sections     = nullptr;
    // 顶层未知字段忽略（兼容加法演进），但重复键一律拒载——未知键重复也要抓。
    std::set<std::string>      seenIgnoredKeys;
    for (const auto& [key, value] : root.as_object()) {
        const ca::json::JsonValue** slot  = nullptr;
        const char*                 known = nullptr;
        if (key.equals(refOf("version"))) {
            slot  = &version;
            known = "version";
        }
        else if (key.equals(refOf("kind"))) {
            slot  = &kind;
            known = "kind";
        }
        else if (key.equals(refOf("engine"))) {
            slot  = &engine;
            known = "engine";
        }
        else if (key.equals(refOf("ledger_config"))) {
            slot  = &ledgerConfig;
            known = "ledger_config";
        }
        else if (key.equals(refOf("sections"))) {
            slot  = &sections;
            known = "sections";
        }
        else {
            const std::string ignored = toStd(key);
            if (!seenIgnoredKeys.insert(ignored).second) {
                return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                         "duplicate store manifest field: " + ignored));
            }
            continue;
        }
        if (*slot != nullptr) {
            return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                     std::string("duplicate store manifest field: ") + known));
        }
        *slot = &value;
    }

    // kind·版本不识别 / 结构缺件 → Open（打开期降级路径按 kind 路由）。
    if (version == nullptr) {
        return ca::Err(makeError(ProjectStoreErrorKind::Open, "missing version"));
    }
    if (!version->is_int() ||
        version->as_int() != static_cast<ca::i64>(kProjectStoreFileVersion)) {
        const ca::i64 actual = version->is_int() ? version->as_int() : -1;
        return ca::Err(makeError(
            ProjectStoreErrorKind::Open,
            "unsupported store manifest version " + std::to_string(actual) +
                " (supported: " + std::to_string(kProjectStoreFileVersion) +
                "); refusing to load (manifest-unloadable: section files degrade to orphans, "
                "never auto-pruned)"));
    }
    if (kind == nullptr || !kind->is_string() ||
        !kind->as_string().equals(refOf(kProjectStoreKind))) {
        return ca::Err(makeError(
            ProjectStoreErrorKind::Open,
            std::string("kind must be \"") + kProjectStoreKind + "\" (got " +
                (kind != nullptr && kind->is_string() ? "\"" + toStd(kind->as_string()) + "\""
                                                      : std::string("non-string")) +
                "); this is not a store manifest"));
    }
    if (sections == nullptr || !sections->is_array()) {
        return ca::Err(makeError(ProjectStoreErrorKind::Open, "sections must be an array"));
    }

    auto engineValue = optionalString(engine, "", "engine");
    if (engineValue.is_err()) return ca::Err(std::move(engineValue).unwrap_err());

    StoreManifest manifest;
    if (engineValue.unwrap() != nullptr) {
        manifest.engine = copyOf(engineValue.unwrap()->as_string());
    }

    //-- ledger_config（可选顶层字段；结构内部宽松——未知键忽略，值类型违约拒载）
    if (ledgerConfig != nullptr) {
        if (!ledgerConfig->is_object()) {
            return ca::Err(
                makeError(ProjectStoreErrorKind::Schema, "ledger_config must be an object"));
        }
        LedgerEngineConfig config;
        for (const auto& [key, value] : ledgerConfig->as_object()) {
            auto badType = [&](const char* field, const char* expected) {
                return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                         std::string("ledger_config field '") + field +
                                             "' must be " + expected));
            };
            if (key.equals(refOf("auto_compact"))) {
                if (!value.is_bool()) return badType("auto_compact", "a boolean");
                config.autoCompact = value.as_bool();
            }
            else if (key.equals(refOf("compact_max_transactions"))) {
                if (!value.is_int() || value.as_int() < 1) {
                    return badType("compact_max_transactions", "an integer >= 1");
                }
                config.compactMaxTransactions = static_cast<ca::u64>(value.as_int());
            }
            else if (key.equals(refOf("compact_max_ledger_bytes"))) {
                if (!value.is_int() || value.as_int() < 1) {
                    return badType("compact_max_ledger_bytes", "an integer >= 1");
                }
                config.compactMaxLedgerBytes = static_cast<ca::u64>(value.as_int());
            }
            else if (key.equals(refOf("compact_max_distance"))) {
                if (!value.is_int() || value.as_int() < 1) {
                    return badType("compact_max_distance", "an integer >= 1");
                }
                config.compactMaxDistance = static_cast<ca::u64>(value.as_int());
            }
            else if (key.equals(refOf("min_undo_depth"))) {
                if (!value.is_int() || value.as_int() < 0) {
                    return badType("min_undo_depth", "an integer >= 0");
                }
                config.minUndoDepth = static_cast<ca::u64>(value.as_int());
            }
            // 未知键忽略（结构宽松）。
        }
        manifest.ledgerConfig = config;
    }

    std::set<std::string> seenNames;
    ca::usize             entryIndex = 0;
    for (const auto& item : sections->as_array()) {
        const std::string context = atEntry(entryIndex);
        auto              entry   = parseSectionEntry(item, context);
        if (entry.is_err()) return ca::Err(std::move(entry).unwrap_err());
        auto parsed = std::move(entry).unwrap();
        if (!seenNames.insert(toStd(parsed.name.ref())).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, parsed.name.ref(),
                context + "duplicate section name: " + toStd(parsed.name.ref())));
        }
        if (parsed.formatRetained) {
            // format 值不识别时按 opaque 保留处理，记入 diagnostics，不拒载。
            manifest.diagnostics.push_back(copyOf(
                context + "section '" + toStd(parsed.name.ref()) + "': unrecognized format \"" +
                toStd(parsed.formatTag.ref()) + "\"; retained verbatim as opaque"));
        }
        manifest.sections.push_back(std::move(parsed));
        ++entryIndex;
    }
    return ca::Ok(std::move(manifest));
}

ca::Result<StoreManifest, ProjectStoreError> readStoreManifestFile(const Utf8StringRef& bundleDir)
{
    const std::string path = ca::fs::PathUtil::join(toStd(bundleDir), kProjectStoreManifestName);
    if (!ca::fs::FileUtil::exists(path)) {
        return ca::Err(makeError(
            ProjectStoreErrorKind::Open,
            std::string("bundle manifest missing: '") + path +
                "' (manifest-unloadable: section files degrade to orphans, never auto-pruned)"));
    }
    auto content = ca::fs::FileUtil::read_all_text(path);
    if (content.is_err()) {
        auto       fsError = std::move(content).unwrap_err();
        const auto message =
            "failed to read bundle manifest '" + path + "': " + ca::fs::to_string(fsError);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }
    const auto body = std::move(content).unwrap();
    auto       parsed = parseStoreManifestText(Utf8StringRef::from_string_view(
        std::string_view(body.data(), body.size())));
    if (parsed.is_err()) {
        auto                       error = std::move(parsed).unwrap_err();
        ca::str::Utf8StringBuilder builder;
        builder.append(copyOf(path)).append(": ").append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    return parsed;
}

//-- 确定性写出--------------------------------------------------------------------
ca::Result<ca::str::Utf8String, ProjectStoreError> writeStoreManifestText(
    const StoreManifest& manifest)
{
    if (manifest.version != kProjectStoreFileVersion) {
        return ca::Err(makeError(ProjectStoreErrorKind::Schema,
                                 "cannot write store manifest version " +
                                     std::to_string(manifest.version) + " (supported: " +
                                     std::to_string(kProjectStoreFileVersion) + ")"));
    }

    // name 字典序：sections 按字典序写出；解析容忍任意序，写出定序。
    std::vector<const StoreSectionEntry*> sorted;
    sorted.reserve(manifest.sections.size());
    for (const auto& entry : manifest.sections) sorted.push_back(&entry);
    std::sort(sorted.begin(), sorted.end(),
              [](const StoreSectionEntry* a, const StoreSectionEntry* b) {
                  return toStd(a->name.ref()) < toStd(b->name.ref());
              });

    ca::json::JsonValue::ObjectStorage rootMembers;
    rootMembers.emplace_back(
        refOf("version"),
        ca::json::JsonValue::make_int(static_cast<ca::i64>(kProjectStoreFileVersion)));
    rootMembers.emplace_back(refOf("kind"),
                             ca::json::JsonValue::make_string(refOf(kProjectStoreKind)));
    if (!manifest.engine.is_empty()) {
        rootMembers.emplace_back(refOf("engine"),
                                 ca::json::JsonValue::make_string(manifest.engine.ref()));
    }
    if (manifest.ledgerConfig.has_value()) {
        ca::json::JsonValue::ObjectStorage configMembers;
        configMembers.emplace_back(
            refOf("auto_compact"),
            ca::json::JsonValue::make_bool(manifest.ledgerConfig->autoCompact));
        configMembers.emplace_back(
            refOf("compact_max_transactions"),
            ca::json::JsonValue::make_int(
                static_cast<ca::i64>(manifest.ledgerConfig->compactMaxTransactions)));
        configMembers.emplace_back(
            refOf("compact_max_ledger_bytes"),
            ca::json::JsonValue::make_int(
                static_cast<ca::i64>(manifest.ledgerConfig->compactMaxLedgerBytes)));
        configMembers.emplace_back(
            refOf("compact_max_distance"),
            ca::json::JsonValue::make_int(
                static_cast<ca::i64>(manifest.ledgerConfig->compactMaxDistance)));
        configMembers.emplace_back(
            refOf("min_undo_depth"),
            ca::json::JsonValue::make_int(
                static_cast<ca::i64>(manifest.ledgerConfig->minUndoDepth)));
        rootMembers.emplace_back(refOf("ledger_config"),
                                 ca::json::JsonValue::make_object_from(std::move(configMembers)));
    }

    std::set<std::string> seenNames;
    auto                  sectionsJson = ca::json::JsonValue::make_array();
    for (const StoreSectionEntry* entry : sorted) {
        const std::string context = atEntry(sectionsJson.size());
        if (!seenNames.insert(toStd(entry->name.ref())).second) {
            return ca::Err(makeSectionError(ProjectStoreErrorKind::Schema, entry->name.ref(),
                                            context + "duplicate section name: " +
                                                           toStd(entry->name.ref())));
        }
        auto validated = validateEntryForWrite(*entry, context);
        if (validated.is_err()) return ca::Err(std::move(validated).unwrap_err());

        ca::json::JsonValue::ObjectStorage members;
        members.emplace_back(refOf("name"), ca::json::JsonValue::make_string(entry->name.ref()));
        members.emplace_back(refOf("format"),
                             ca::json::JsonValue::make_string(entry->formatTag.ref()));
        members.emplace_back(
            refOf("section_version"),
            ca::json::JsonValue::make_int(static_cast<ca::i64>(entry->sectionVersion)));
        members.emplace_back(refOf("content_hash"),
                             ca::json::JsonValue::make_string(entry->contentHash.ref()));
        members.emplace_back(
            refOf("byte_size"),
            ca::json::JsonValue::make_int(static_cast<ca::i64>(entry->byteSize)));
        if (entry->hasRecordCount) {
            members.emplace_back(
                refOf("record_count"),
                ca::json::JsonValue::make_int(static_cast<ca::i64>(entry->recordCount)));
        }
        if (entry->profile.has_value() && !entry->profile->is_empty()) {
            members.emplace_back(refOf("profile"),
                                 ca::json::JsonValue::make_string(entry->profile->ref()));
        }
        // depends 按 path 字典序写出。
        std::vector<const SectionDep*> sortedDeps;
        sortedDeps.reserve(entry->depends.size());
        for (const auto& depend : entry->depends) sortedDeps.push_back(&depend);
        std::sort(sortedDeps.begin(), sortedDeps.end(),
                  [](const SectionDep* a, const SectionDep* b) {
                      return toStd(a->path.ref()) < toStd(b->path.ref());
                  });
        auto dependsJson = ca::json::JsonValue::make_array();
        for (const SectionDep* depend : sortedDeps) dependsJson.append(dependJson(*depend));
        members.emplace_back(refOf("depends"), std::move(dependsJson));
        members.emplace_back(refOf("produced_by"),
                             ca::json::JsonValue::make_string(entry->producedBy.ref()));
        members.emplace_back(refOf("created_at"),
                             ca::json::JsonValue::make_string(entry->createdAt.ref()));
        members.emplace_back(refOf("updated_at"),
                             ca::json::JsonValue::make_string(entry->updatedAt.ref()));
        sectionsJson.append(ca::json::JsonValue::make_object_from(std::move(members)));
    }
    rootMembers.emplace_back(refOf("sections"), std::move(sectionsJson));

    ca::json::JsonDocument document;
    document.root() = ca::json::JsonValue::make_object_from(std::move(rootMembers));

    ca::json::JsonWriterOptions options;
    options.pretty = true;
    options.indent = 2;
    return ca::Ok(ca::json::JsonWriter::write(document, options));
}

ca::Result<StoreManifest, ProjectStoreError> commitStoreManifestTransaction(
    const Utf8StringRef& bundleDir, const StoreManifestMutation& mutation)
{
    const std::string dirArg = toStd(bundleDir);

    //-- 1. 读当前清单（前置：清单是唯一真清单，事务从可载状态出发）-------------
    //
    // isManifestUnloadableKind 判定"清单整笔不可载"（Open ∪ 解析期 Schema
    // 整笔拒载 ∪ Io 读取失败——证明不了清单可载，就不得把现存 section 文件
    // 定性为"可载场景半提交遗留"；宁可错判不可误 prune，理由见
    // isManifestUnloadableKind 注释）。unloadable → 降级孤儿态，拒绝事务：
    // 若在该状态覆写 store.json，现存 section 文件会被新清单重登记为"清单
    // 可载"场景的孤儿（首次 flush 成功后可自动 prune），"unloadable-manifest
    // 孤儿永不自动 prune"的约束即被绕过。错误 kind 原样上浮不吞并：合流的
    // 是处置政策，不改错误类别。
    auto current = readStoreManifestFile(bundleDir);
    if (current.is_err()) {
        auto        error = std::move(current).unwrap_err();
        const bool  unloadable = isManifestUnloadableKind(error.kind);
        const char* route =
            unloadable
                ? "manifest is unloadable (degraded-orphan state per design section 8.2-2; "
                  "CP-1 final ruling, C4: Open, parse-time Schema and Io read failures all "
                  "count - prefer false-unloadable over a wrong prune)"
                : "manifest error outside the unloadable surface (unexpected kind; fail-closed "
                  "refusal)";
        ca::str::Utf8StringBuilder builder;
        builder.append(copyOf("store manifest transaction refused: "))
               .append(route)
               .append("; store.json left untouched, unloadable-manifest orphans are never "
                       "auto-pruned (P1); original error: ")
               .append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    StoreManifest manifest = std::move(current).unwrap();

    //-- 2. 校验面（零触盘）：变更集自洽 ----------------------------------------
    std::set<std::string> upsertNames;
    for (const auto& entry : mutation.upserts) {
        const std::string name = toStd(entry.name.ref());
        // 一次 flush 周期内每名至多一个 writer。
        if (!upsertNames.insert(name).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                "manifest transaction: duplicate upsert for section '" + name +
                    "' (at most one writer per name per flush)"));
        }
        // 只保留纪律：收容段（清单载有不识别 format）字节不可解释，不可
        // 改写——先显式 remove，再另行登记新段。
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&entry](const StoreSectionEntry& registered) {
                                         return registered.name.equals(entry.name.ref());
                                     });
        if (existing != manifest.sections.end() && existing->formatRetained) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                "manifest transaction: section '" + name +
                    "' is retained verbatim (unrecognized manifest format); it cannot be "
                    "rewritten in place - remove it explicitly first, then register anew"));
        }
    }
    std::set<std::string> removalNames;
    for (const auto& tombstone : mutation.removals) {
        if (upsertNames.count(toStd(tombstone.ref())) > 0) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: section '" + toStd(tombstone.ref()) +
                    "' appears in both upserts and removals (contradictory mutation)"));
        }
        // 重复墓碑名 = 变更集自身含混（第二次删除无从谈起），前置拒绝。
        if (!removalNames.insert(toStd(tombstone.ref())).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: duplicate removal for section '" +
                    toStd(tombstone.ref()) + "'"));
        }
        const bool registered =
            std::any_of(manifest.sections.begin(), manifest.sections.end(),
                        [&tombstone](const StoreSectionEntry& entry) {
                            return entry.name.equals(tombstone.ref());
                        });
        if (!registered) {
            // 对不存在名报 Schema 错。
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: cannot remove unregistered section '" +
                    toStd(tombstone.ref()) + "' (unknown-name tombstone is a Schema error)"));
        }
    }

    //-- 3. upsert 与发布字节逐笔复核（先 size 后 hash；Damaged 判定路径）---------
    //
    // 挂接纪律：登记条目的 content_hash/byte_size 来自 writeSectionBytes 的
    // SectionWriteResult；此处对 sections/ 发布文件复核，失配/缺失 = Damaged
    // 判定当场拦截——清单是引擎自产封闭记录，writer bug / 发布中断在 flush
    // 当场抓住，不落成明日 Damaged。
    for (const auto& entry : mutation.upserts) {
        auto verified = verifySectionBytes(bundleDir, entry);
        if (verified.is_err()) {
            auto sectionError = std::move(verified).unwrap_err();
            ca::str::Utf8StringBuilder builder;
            builder.append(copyOf("manifest transaction: upsert registration does not match the "
                                  "published section bytes; "))
                   .append(sectionError.message.ref());
            sectionError.message = builder.build_or_empty();
            return ca::Err(std::move(sectionError));
        }
    }

    //-- 4. 删除墓碑文件（先删文件后提清单：中途崩溃则该段落 Damaged）-------------
    for (const auto& tombstone : mutation.removals) {
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&tombstone](const StoreSectionEntry& entry) {
                                         return entry.name.equals(tombstone.ref());
                                     });
        // 删除幂等：文件已缺（此前中断/损坏形态）视为已删，条目照常摘除
        // （Damaged 段的显式删除是设计认可的恢复路径）；失败 = Io，中止于
        // 清单提交之前（旧清单完好）。
        const std::string sectionFile = ca::fs::PathUtil::join(
            ca::fs::PathUtil::join(dirArg, kProjectStoreSectionsDirName),
            sectionFileName(existing->name.ref(), existing->format).to_std_string());
        std::error_code ec;
        std::filesystem::remove(nativePath(sectionFile), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "manifest transaction: failed to remove section file '" +
                                         sectionFile + "': " + utf8SafeSystemText(ec.message())));
        }
        manifest.sections.erase(existing);
    }

    //-- 5. 应用变更（写即替换）：同名整体替换，未登记追加 -----------------------
    for (const auto& entry : mutation.upserts) {
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&entry](const StoreSectionEntry& registered) {
                                         return registered.name.equals(entry.name.ref());
                                     });
        if (existing != manifest.sections.end()) {
            *existing = cloneEntry(entry);
        }
        else {
            manifest.sections.push_back(cloneEntry(entry));
        }
    }

    //-- 6. 全量确定性写出 → staged → 单次换名（提交点）→ 自清扫 -------------------
    auto text = writeStoreManifestText(manifest);
    if (text.is_err()) {
        auto error = std::move(text).unwrap_err();
        ca::str::Utf8StringBuilder builder;
        builder.append(copyOf("manifest transaction: ")).append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    auto committed = stageAndCommitManifest(dirArg, std::move(text).unwrap().to_std_string());
    if (committed.is_err()) return ca::Err(std::move(committed).unwrap_err());
    return ca::Ok(std::move(manifest));
}

}   // namespace mjbase::project

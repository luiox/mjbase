/// @file
/// @brief store.json 清单的严格解析：条目字段表、depends、顶层字段与 ledger_config。

#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"
#include "libca/json/json_reader.hpp"
#include "libca/json/json_value.hpp"
#include "libca/str/utf8_string.hpp"
#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

constexpr util::JsonSlotReader<ProjectStoreDiag> kSlotReader{};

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
    auto pathValue = kSlotReader.requiredString(path, context, "path");
    if (pathValue.is_err()) return ca::Err(std::move(pathValue).unwrap_err());
    auto fingerprintValue = kSlotReader.requiredString(fingerprint, context, "fingerprint");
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

    auto nameValue = kSlotReader.requiredString(name, context, "name");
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
    auto formatValue = kSlotReader.requiredString(format, context, "format");
    if (formatValue.is_err()) return ca::Err(std::move(formatValue).unwrap_err());
    entry.formatTag = copyOf(formatValue.unwrap()->as_string());
    if (!parseFormatTag(entry.formatTag.ref(), entry.format)) {
        entry.format         = SectionFormat::Opaque;
        entry.formatRetained = true;
    }

    // 上界与字段类型 u32 对齐：u32 最大值 4294967295 合法，
    // 超出（含 u64 语义的更大值）按 Schema 拒载，不截断不静默收窄。
    auto versionValue = kSlotReader.requiredInt(
        sectionVer, context, "section_version",
        [](ca::i64 v) { return v >= 1 && v <= 0xffffffffLL; },
        "must be a u32 in [1, 4294967295]");
    if (versionValue.is_err()) return ca::Err(std::move(versionValue).unwrap_err());
    entry.sectionVersion = static_cast<ca::u32>(versionValue.unwrap());

    auto hashValue = kSlotReader.requiredString(contentHash, context, "content_hash");
    if (hashValue.is_err()) return ca::Err(std::move(hashValue).unwrap_err());
    entry.contentHash = copyOf(hashValue.unwrap()->as_string());
    if (!isValidContentHash(toStd(entry.contentHash.ref()))) {
        return ca::Err(badContentHashError(context, toStd(entry.contentHash.ref())));
    }

    auto sizeValue = kSlotReader.requiredInt(
        byteSize, context, "byte_size", [](ca::i64 v) { return v >= 0; }, "must be >= 0");
    if (sizeValue.is_err()) return ca::Err(std::move(sizeValue).unwrap_err());
    entry.byteSize       = static_cast<ca::u64>(sizeValue.unwrap());
    entry.hasRecordCount = recordCount != nullptr;
    if (recordCount != nullptr) {
        auto recordsValue = kSlotReader.requiredInt(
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

    auto profileValue = kSlotReader.optionalString(profile, context, "profile");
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

    auto producerValue = kSlotReader.requiredString(producedBy, context, "produced_by");
    if (producerValue.is_err()) return ca::Err(std::move(producerValue).unwrap_err());
    entry.producedBy = copyOf(producerValue.unwrap()->as_string());

    auto createdValue = kSlotReader.requiredString(createdAt, context, "created_at");
    if (createdValue.is_err()) return ca::Err(std::move(createdValue).unwrap_err());
    entry.createdAt = copyOf(createdValue.unwrap()->as_string());

    auto updatedValue = kSlotReader.requiredString(updatedAt, context, "updated_at");
    if (updatedValue.is_err()) return ca::Err(std::move(updatedValue).unwrap_err());
    entry.updatedAt = copyOf(updatedValue.unwrap()->as_string());

    return ca::Ok(std::move(entry));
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

    auto engineValue = kSlotReader.optionalString(engine, "", "engine");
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
}   // namespace mjbase::project

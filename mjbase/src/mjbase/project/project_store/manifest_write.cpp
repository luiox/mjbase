/// @file
/// @brief store.json 清单的写出前校验与确定性写出。

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "libca/json/json_document.hpp"
#include "libca/json/json_value.hpp"
#include "libca/json/json_writer.hpp"
#include "libca/str/utf8_string.hpp"
#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using namespace mjbase::project::store_detail;

namespace {

const char* formatTagOf(SectionFormat format)
{
    switch (format) {
    case SectionFormat::Json: return "json";
    case SectionFormat::Jsonl: return "jsonl";
    case SectionFormat::Opaque: return "opaque";
    }
    return "opaque";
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

}   // namespace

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
}   // namespace mjbase::project

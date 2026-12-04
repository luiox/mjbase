#include "analysis_project.hpp"

#include <algorithm>
#include <fstream>
#include <utility>
#include <vector>

#include "libca/json/json_writer.hpp"
#include "mjbase/project/analysis_project_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project {
namespace {

using ca::str::Utf8StringRef;

constexpr auto makeError = &AnalysisProjectDiag::make;

using project_detail::targetKindTag;

const char* roleTag(AnalysisInputRole role)
{
    switch (role) {
    case AnalysisInputRole::Primary: return "primary";
    case AnalysisInputRole::Support: return "support";
    case AnalysisInputRole::Library: return "library";
    case AnalysisInputRole::Runtime: return "runtime";
    }
    return "primary";
}

//-- 写出装配辅助 ---------------------------------------------------------

ca::json::JsonValue targetJson(const AnnotationTarget& target)
{
    ca::json::JsonValue::ObjectStorage members;
    members.emplace_back(refOf("kind"),
                         ca::json::JsonValue::make_string(refOf(targetKindTag(target.kind))));
    members.emplace_back(refOf("owner"), ca::json::JsonValue::make_string(target.owner.ref()));
    if (target.kind != AnnotationTargetKind::Class) {
        members.emplace_back(refOf("name"), ca::json::JsonValue::make_string(target.name.ref()));
        members.emplace_back(refOf("desc"), ca::json::JsonValue::make_string(target.desc.ref()));
    }
    if (target.kind == AnnotationTargetKind::Instruction) {
        members.emplace_back(refOf("index"), ca::json::JsonValue::make_int(target.index));
    }
    return ca::json::JsonValue::make_object_from(std::move(members));
}

ca::json::JsonValue annotationJson(const AnalysisAnnotation& annotation)
{
    ca::json::JsonValue::ObjectStorage members;
    members.emplace_back(refOf("id"), ca::json::JsonValue::make_int(
                                          static_cast<ca::i64>(annotation.id)));
    members.emplace_back(refOf("target"), targetJson(annotation.target));
    members.emplace_back(refOf("text"), ca::json::JsonValue::make_string(annotation.text.ref()));
    members.emplace_back(refOf("author"), ca::json::JsonValue::make_string(annotation.author.ref()));
    members.emplace_back(refOf("created_at"),
                         ca::json::JsonValue::make_string(annotation.createdAt.ref()));
    return ca::json::JsonValue::make_object_from(std::move(members));
}

}   // namespace

//-- 写出 -------------------------------------------------------------------

ca::Result<ca::str::Utf8String, AnalysisProjectError> writeAnalysisProjectText(
    const AnalysisProject& project)
{
    // 确定序：inputs 按路径字典序、annotations 按 id 升序——与插入序无关。
    std::vector<const AnalysisInput*> sortedInputs;
    sortedInputs.reserve(project.inputCount());
    for (const auto& input : project.inputs()) sortedInputs.push_back(&input);
    std::sort(sortedInputs.begin(), sortedInputs.end(),
              [](const AnalysisInput* a, const AnalysisInput* b) {
                  return a->path.to_std_string() < b->path.to_std_string();
              });

    std::vector<const AnalysisAnnotation*> sortedAnnotations;
    sortedAnnotations.reserve(project.annotationCount());
    for (const auto& annotation : project.annotations()) sortedAnnotations.push_back(&annotation);
    std::sort(sortedAnnotations.begin(), sortedAnnotations.end(),
              [](const AnalysisAnnotation* a, const AnalysisAnnotation* b) {
                  return a->id < b->id;
              });

    // 实体携带 v2 特性才写 version 2，否则恒写 1：没用 v2 特性的工程按 v1
    // 写出，只认 v1 的读者照常可读。
    bool carriesV2 = false;
    for (const auto* input : sortedInputs) {
        if (isV2InputRole(input->role) || !input->parent.is_empty()) carriesV2 = true;
    }
    const ca::u32 emittedVersion =
        carriesV2 ? kAnalysisProjectFileVersion : kAnalysisProjectFileVersionBase;

    ca::json::JsonValue::ObjectStorage rootMembers;
    rootMembers.emplace_back(refOf("version"),
                             ca::json::JsonValue::make_int(static_cast<ca::i64>(emittedVersion)));
    rootMembers.emplace_back(refOf("kind"),
                             ca::json::JsonValue::make_string(refOf(kAnalysisProjectKind)));

    auto inputsJson = ca::json::JsonValue::make_array();
    for (const auto* input : sortedInputs) {
        ca::json::JsonValue::ObjectStorage members;
        members.emplace_back(refOf("path"), ca::json::JsonValue::make_string(input->path.ref()));
        members.emplace_back(refOf("fingerprint"),
                             ca::json::JsonValue::make_string(input->fingerprint.ref()));
        members.emplace_back(refOf("role"),
                             ca::json::JsonValue::make_string(refOf(roleTag(input->role))));
        if (!input->parent.is_empty()) {
            members.emplace_back(refOf("parent"),
                                 ca::json::JsonValue::make_string(input->parent.ref()));
        }
        inputsJson.append(ca::json::JsonValue::make_object_from(std::move(members)));
    }
    rootMembers.emplace_back(refOf("inputs"), std::move(inputsJson));

    if (project.shadowSidecar() != nullptr) {
        ca::json::JsonValue::ObjectStorage members;
        members.emplace_back(refOf("path"),
                             ca::json::JsonValue::make_string(project.shadowSidecar()->path.ref()));
        if (!project.shadowSidecar()->fingerprint.is_empty()) {
            members.emplace_back(
                refOf("fingerprint"),
                ca::json::JsonValue::make_string(project.shadowSidecar()->fingerprint.ref()));
        }
        rootMembers.emplace_back(refOf("shadow_sidecar"),
                                 ca::json::JsonValue::make_object_from(std::move(members)));
    }

    ca::u64 maxId = 0;
    auto    annotationsJson = ca::json::JsonValue::make_array();
    for (const auto* annotation : sortedAnnotations) {
        maxId = std::max(maxId, annotation->id);
        annotationsJson.append(annotationJson(*annotation));
    }
    rootMembers.emplace_back(refOf("next_annotation_id"),
                             ca::json::JsonValue::make_int(static_cast<ca::i64>(
                                 std::max(project.nextAnnotationId(), maxId + 1))));
    rootMembers.emplace_back(refOf("annotations"), std::move(annotationsJson));

    ca::json::JsonDocument document;
    document.root() = ca::json::JsonValue::make_object_from(std::move(rootMembers));

    ca::json::JsonWriterOptions options;
    options.pretty = true;
    return ca::Ok(ca::json::JsonWriter::write(document, options));
}

ca::Result<void, AnalysisProjectError> writeAnalysisProjectFile(const Utf8StringRef&   path,
                                                                const AnalysisProject& project)
{
    auto text = writeAnalysisProjectText(project);
    if (text.is_err()) return ca::Err(std::move(text).unwrap_err());

    std::ofstream out(path.to_std_string(), std::ios::binary | std::ios::trunc);
    if (!out) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Io,
                                 "failed to open analysis project file for writing: " +
                                     toStd(path)));
    }
    const auto& payload = std::move(text).unwrap();
    out.write(reinterpret_cast<const char*>(payload.data()),
              static_cast<std::streamsize>(payload.byte_length()));
    if (!out) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Io,
                                 "failed to write analysis project file: " + toStd(path)));
    }
    return ca::Ok();
}
}   // namespace mjbase::project

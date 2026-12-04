#include "analysis_project.hpp"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libca/json/json_reader.hpp"
#include "mjbase/project/analysis_project_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project {
namespace {

using ca::str::Utf8StringRef;

constexpr util::JsonSlotReader<AnalysisProjectDiag> kSlotReader{};

constexpr auto makeError = &AnalysisProjectDiag::make;

using project_detail::targetKindTag;

/// 条目定位前缀："inputs[2]: " / "annotations[5]: "。DOM 无行号；工程文件由
/// 工具写出、JSON 语法错误本身已带行号，schema 定位到条目序号即可。
std::string atEntry(const char* array, ca::usize index)
{
    return std::string(array) + "[" + std::to_string(index) + "]: ";
}

//-- 枚举互转 -------------------------------------------------------------

bool parseRole(const Utf8StringRef& tag, AnalysisInputRole& role)
{
    if (tag.equals(refOf("primary"))) {
        role = AnalysisInputRole::Primary;
        return true;
    }
    if (tag.equals(refOf("support"))) {
        role = AnalysisInputRole::Support;
        return true;
    }
    if (tag.equals(refOf("library"))) {
        role = AnalysisInputRole::Library;
        return true;
    }
    if (tag.equals(refOf("runtime"))) {
        role = AnalysisInputRole::Runtime;
        return true;
    }
    return false;
}

bool parseTargetKind(const Utf8StringRef& tag, AnnotationTargetKind& kind)
{
    if (tag.equals(refOf("class"))) {
        kind = AnnotationTargetKind::Class;
        return true;
    }
    if (tag.equals(refOf("method"))) {
        kind = AnnotationTargetKind::Method;
        return true;
    }
    if (tag.equals(refOf("field"))) {
        kind = AnnotationTargetKind::Field;
        return true;
    }
    if (tag.equals(refOf("instruction"))) {
        kind = AnnotationTargetKind::Instruction;
        return true;
    }
    return false;
}

//-- target 解析（addAnnotation 与此共用 isValidAnnotationTarget 校验） ----

struct TargetSlots
{
    const ca::json::JsonValue* kind   = nullptr;
    const ca::json::JsonValue* owner  = nullptr;
    const ca::json::JsonValue* name   = nullptr;
    const ca::json::JsonValue* desc   = nullptr;
    const ca::json::JsonValue* index  = nullptr;
};

ca::Result<AnnotationTarget, AnalysisProjectError> parseTarget(
    const ca::json::JsonValue& value, const std::string& context)
{
    if (!value.is_object()) {
        return ca::Err(
            makeError(AnalysisProjectErrorKind::Schema, context + "target must be an object"));
    }
    TargetSlots slots;
    for (const auto& [key, member] : value.as_object()) {
        const ca::json::JsonValue** slot  = nullptr;
        const char*                 known = nullptr;
        if (key.equals(refOf("kind"))) {
            slot  = &slots.kind;
            known = "kind";
        }
        else if (key.equals(refOf("owner"))) {
            slot  = &slots.owner;
            known = "owner";
        }
        else if (key.equals(refOf("name"))) {
            slot  = &slots.name;
            known = "name";
        }
        else if (key.equals(refOf("desc"))) {
            slot  = &slots.desc;
            known = "desc";
        }
        else if (key.equals(refOf("index"))) {
            slot  = &slots.index;
            known = "index";
        }
        else {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + "unknown target field: " + toStd(key)));
        }
        if (*slot != nullptr) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + std::string("duplicate target field: ") + known));
        }
        *slot = &member;
    }

    if (slots.kind == nullptr) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema, context + "missing target kind"));
    }
    if (!slots.kind->is_string()) {
        return ca::Err(
            makeError(AnalysisProjectErrorKind::Schema, context + "target kind must be a string"));
    }
    AnnotationTarget target;
    if (!parseTargetKind(slots.kind->as_string(), target.kind)) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                 context + "unknown target kind '" +
                                     toStd(slots.kind->as_string()) +
                                     "' (expected class|method|field|instruction)"));
    }

    auto owner = kSlotReader.requiredString(slots.owner, context, "target owner");
    if (owner.is_err()) return ca::Err(std::move(owner).unwrap_err());
    target.owner = copyOf(owner.unwrap()->as_string());

    // name/desc：member 类必填非空；class 必须缺省/空。
    auto name = kSlotReader.optionalString(slots.name, context, "name");
    if (name.is_err()) return ca::Err(std::move(name).unwrap_err());
    auto desc = kSlotReader.optionalString(slots.desc, context, "desc");
    if (desc.is_err()) return ca::Err(std::move(desc).unwrap_err());
    const bool isMember = target.kind != AnnotationTargetKind::Class;
    if (isMember) {
        if (name.unwrap() == nullptr || desc.unwrap() == nullptr) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + std::string(targetKindTag(target.kind)) +
                                         " target requires non-empty name and desc"));
        }
        target.name = copyOf(name.unwrap()->as_string());
        target.desc = copyOf(desc.unwrap()->as_string());
    }
    else if (name.unwrap() != nullptr || desc.unwrap() != nullptr) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                 context + "class target must not set name/desc"));
    }

    // index：instruction 必填 ≥0；其余必须缺省或 -1。
    if (target.kind == AnnotationTargetKind::Instruction) {
        auto index = kSlotReader.requiredInt(slots.index, context, "target index",
                                             [](ca::i64 v) { return v >= 0; }, "must be >= 0");
        if (index.is_err()) return ca::Err(std::move(index).unwrap_err());
        target.index = index.unwrap();
    }
    else if (slots.index != nullptr) {
        if (!slots.index->is_int() || slots.index->as_int() != -1) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context +
                                         "target index is only allowed on instruction targets"));
        }
    }
    return ca::Ok(std::move(target));
}

}   // namespace

//-- 严格解析 ---------------------------------------------------------------

ca::Result<AnalysisProject, AnalysisProjectError> parseAnalysisProjectText(
    const Utf8StringRef& text)
{
    auto document = ca::json::JsonReader::read(text);
    if (document.is_err()) {
        auto       parseError = std::move(document).unwrap_err();
        const auto message    = "invalid analysis project JSON at line " +
                                std::to_string(parseError.location.line) + ": " +
                                toStd(parseError.message.ref());
        return ca::Err(makeError(AnalysisProjectErrorKind::JsonRead, message));
    }
    auto parsedDocument = std::move(document).unwrap();
    const auto& root = parsedDocument.root();
    if (!root.is_object()) {
        return ca::Err(
            makeError(AnalysisProjectErrorKind::Schema, "analysis project root must be an object"));
    }

    const ca::json::JsonValue* version          = nullptr;
    const ca::json::JsonValue* kind             = nullptr;
    const ca::json::JsonValue* inputs           = nullptr;
    const ca::json::JsonValue* shadowSidecar    = nullptr;
    const ca::json::JsonValue* nextAnnotationId = nullptr;
    const ca::json::JsonValue* annotations      = nullptr;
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
        else if (key.equals(refOf("inputs"))) {
            slot  = &inputs;
            known = "inputs";
        }
        else if (key.equals(refOf("shadow_sidecar"))) {
            slot  = &shadowSidecar;
            known = "shadow_sidecar";
        }
        else if (key.equals(refOf("next_annotation_id"))) {
            slot  = &nextAnnotationId;
            known = "next_annotation_id";
        }
        else if (key.equals(refOf("annotations"))) {
            slot  = &annotations;
            known = "annotations";
        }
        else {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     "unknown analysis project field: " + toStd(key)));
        }
        if (*slot != nullptr) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     std::string("duplicate analysis project field: ") + known));
        }
        *slot = &value;
    }

    if (version == nullptr) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema, "missing version"));
    }
    if (!version->is_int()) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema, "version must be an integer"));
    }
    const ca::i64 fileVersion = version->as_int();
    if (fileVersion < static_cast<ca::i64>(kAnalysisProjectFileVersionBase) ||
        fileVersion > static_cast<ca::i64>(kAnalysisProjectFileVersion)) {
        return ca::Err(makeError(
            AnalysisProjectErrorKind::Schema,
            "unsupported schema version " + std::to_string(fileVersion) +
                " (supported: " + std::to_string(kAnalysisProjectFileVersionBase) + ".." +
                std::to_string(kAnalysisProjectFileVersion) + "); refusing to load"));
    }
    if (kind == nullptr || !kind->is_string() || !kind->as_string().equals(refOf(kAnalysisProjectKind))) {
        return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                 std::string("kind must be \"") + kAnalysisProjectKind + "\""));
    }
    if (inputs == nullptr || !inputs->is_array()) {
        return ca::Err(
            makeError(AnalysisProjectErrorKind::Schema, "inputs must be an array"));
    }
    if (annotations == nullptr || !annotations->is_array()) {
        return ca::Err(
            makeError(AnalysisProjectErrorKind::Schema, "annotations must be an array"));
    }

    AnalysisProject project;

    //-- inputs ------------------------------------------------------------
    std::set<std::string> seenPaths;
    ca::usize             inputIndex = 0;
    for (const auto& entry : inputs->as_array()) {
        const std::string context = atEntry("inputs", inputIndex);
        if (!entry.is_object()) {
            return ca::Err(
                makeError(AnalysisProjectErrorKind::Schema, context + "input must be an object"));
        }
        const ca::json::JsonValue* path        = nullptr;
        const ca::json::JsonValue* fingerprint = nullptr;
        const ca::json::JsonValue* role        = nullptr;
        const ca::json::JsonValue* parent      = nullptr;
        for (const auto& [key, value] : entry.as_object()) {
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
            else if (key.equals(refOf("role"))) {
                slot  = &role;
                known = "role";
            }
            else if (key.equals(refOf("parent"))) {
                slot  = &parent;
                known = "parent";
            }
            else {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         context + "unknown input field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         context + std::string("duplicate input field: ") + known));
            }
            *slot = &value;
        }
        auto pathValue = kSlotReader.requiredString(path, context, "path");
        if (pathValue.is_err()) return ca::Err(std::move(pathValue).unwrap_err());
        auto fingerprintValue = kSlotReader.requiredString(fingerprint, context, "fingerprint");
        if (fingerprintValue.is_err()) return ca::Err(std::move(fingerprintValue).unwrap_err());
        auto roleValue = kSlotReader.requiredString(role, context, "role");
        if (roleValue.is_err()) return ca::Err(std::move(roleValue).unwrap_err());

        AnalysisInput input;
        input.path        = copyOf(pathValue.unwrap()->as_string());
        input.fingerprint = copyOf(fingerprintValue.unwrap()->as_string());
        if (!parseRole(roleValue.unwrap()->as_string(), input.role)) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + "unknown role '" +
                                         toStd(roleValue.unwrap()->as_string()) +
                                         "' (expected primary|support|library|runtime)"));
        }
        // 版本门即兼容契约的边界：version 标 1 就必须真是 v1——v2 特有值
        // （library/runtime、非空 parent）出现在 v1 文件按 Schema 拒载。
        if (fileVersion == static_cast<ca::i64>(kAnalysisProjectFileVersionBase) &&
            isV2InputRole(input.role)) {
            return ca::Err(makeError(
                AnalysisProjectErrorKind::Schema,
                context + "role '" + toStd(roleValue.unwrap()->as_string()) +
                    "' requires schema version " +
                    std::to_string(kAnalysisProjectFileVersion) + " (file declares version " +
                    std::to_string(fileVersion) + ")"));
        }
        auto parentValue = kSlotReader.optionalString(parent, context, "parent");
        if (parentValue.is_err()) return ca::Err(std::move(parentValue).unwrap_err());
        if (parentValue.unwrap() != nullptr) {
            if (fileVersion == static_cast<ca::i64>(kAnalysisProjectFileVersionBase)) {
                return ca::Err(makeError(
                    AnalysisProjectErrorKind::Schema,
                    context + "input field 'parent' requires schema version " +
                        std::to_string(kAnalysisProjectFileVersion) + " (file declares version " +
                        std::to_string(fileVersion) + ")"));
            }
            if (parentValue.unwrap()->as_string().equals(input.path.ref())) {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         context + "input parent must not reference itself"));
            }
            input.parent = copyOf(parentValue.unwrap()->as_string());
        }
        if (!seenPaths.insert(input.path.to_std_string()).second) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + "duplicate input path: " + input.path.to_std_string()));
        }
        // 直插不入 addInput：文件内允许前向引用（子条目可先于父条目出现），
        // parent 存在性/无环由装载后的挂载树整表校验统一判定；addInput
        // 的增量 parent 检查只服务于增量 API，不适用于整文件装载。
        project.inputs_.push_back(std::move(input));
        project.inputIndex_[copyOf(project.inputs_.back().path)] = project.inputs_.size() - 1;
        ++inputIndex;
    }

    //-- 挂载树：parent 引用存在性 + 无环（整表装载后才可判） ------------------
    for (const auto& input : project.inputs_) {
        if (input.parent.is_empty()) continue;
        std::set<std::string> visited;
        std::string           cursor = toStd(input.path);
        while (true) {
            if (!visited.insert(cursor).second) {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         "inputs mount tree is cyclic at: " + cursor));
            }
            const auto  it = project.inputIndex_.find(copyOf(Utf8StringRef::from_string_view(cursor)));
            if (it == project.inputIndex_.end()) {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         "inputs mount tree references unregistered path: " +
                                             cursor));
            }
            const std::string next = toStd(project.inputs_[it->second].parent);
            if (next.empty()) break;
            cursor = next;
        }
    }

    //-- shadow_sidecar（可选单槽） ------------------------------------------
    if (shadowSidecar != nullptr) {
        if (!shadowSidecar->is_object()) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     "shadow_sidecar must be an object"));
        }
        const ca::json::JsonValue* sidecarPath        = nullptr;
        const ca::json::JsonValue* sidecarFingerprint = nullptr;
        for (const auto& [key, value] : shadowSidecar->as_object()) {
            const ca::json::JsonValue** slot  = nullptr;
            const char*                 known = nullptr;
            if (key.equals(refOf("path"))) {
                slot  = &sidecarPath;
                known = "path";
            }
            else if (key.equals(refOf("fingerprint"))) {
                slot  = &sidecarFingerprint;
                known = "fingerprint";
            }
            else {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         "unknown shadow_sidecar field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(
                    makeError(AnalysisProjectErrorKind::Schema,
                              std::string("duplicate shadow_sidecar field: ") + known));
            }
            *slot = &value;
        }
        auto pathValue = kSlotReader.requiredString(sidecarPath, "", "shadow_sidecar path");
        if (pathValue.is_err()) return ca::Err(std::move(pathValue).unwrap_err());
        auto fingerprintValue = kSlotReader.optionalString(sidecarFingerprint, "", "fingerprint");
        if (fingerprintValue.is_err()) return ca::Err(std::move(fingerprintValue).unwrap_err());

        ShadowSidecarRef ref;
        ref.path = copyOf(pathValue.unwrap()->as_string());
        if (fingerprintValue.unwrap() != nullptr) {
            ref.fingerprint = copyOf(fingerprintValue.unwrap()->as_string());
        }
        project.setShadowSidecar(std::move(ref));
    }

    //-- annotations（单遍收集；next_annotation_id 校验放在 id 集合之后） --------
    std::set<ca::u64>               seenIds;
    ca::u64                         maxId = 0;
    std::vector<AnalysisAnnotation> loaded;
    ca::usize                       annotationIndex = 0;
    for (const auto& entry : annotations->as_array()) {
        const std::string context = atEntry("annotations", annotationIndex);
        const ca::json::JsonValue* id        = nullptr;
        const ca::json::JsonValue* target    = nullptr;
        const ca::json::JsonValue* text      = nullptr;
        const ca::json::JsonValue* author    = nullptr;
        const ca::json::JsonValue* createdAt = nullptr;
        for (const auto& [key, value] : entry.as_object()) {
            const ca::json::JsonValue** slot  = nullptr;
            const char*                 known = nullptr;
            if (key.equals(refOf("id"))) {
                slot  = &id;
                known = "id";
            }
            else if (key.equals(refOf("target"))) {
                slot  = &target;
                known = "target";
            }
            else if (key.equals(refOf("text"))) {
                slot  = &text;
                known = "text";
            }
            else if (key.equals(refOf("author"))) {
                slot  = &author;
                known = "author";
            }
            else if (key.equals(refOf("created_at"))) {
                slot  = &createdAt;
                known = "created_at";
            }
            else {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         context + "unknown annotation field: " + toStd(key)));
            }
            if (*slot != nullptr) {
                return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                         context + std::string("duplicate annotation field: ") + known));
            }
            *slot = &value;
        }
        auto idValue = kSlotReader.requiredInt(id, context, "id", [](ca::i64 v) { return v > 0; },
                                               "must be > 0");
        if (idValue.is_err()) return ca::Err(std::move(idValue).unwrap_err());
        if (target == nullptr) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema, context + "missing target"));
        }
        auto parsedTarget = parseTarget(*target, context);
        if (parsedTarget.is_err()) return ca::Err(std::move(parsedTarget).unwrap_err());
        auto textValue = kSlotReader.requiredString(text, context, "text");
        if (textValue.is_err()) return ca::Err(std::move(textValue).unwrap_err());
        auto authorValue = kSlotReader.requiredString(author, context, "author");
        if (authorValue.is_err()) return ca::Err(std::move(authorValue).unwrap_err());
        auto createdAtValue = kSlotReader.requiredString(createdAt, context, "created_at");
        if (createdAtValue.is_err()) return ca::Err(std::move(createdAtValue).unwrap_err());

        const ca::u64 annotationId = static_cast<ca::u64>(idValue.unwrap());
        if (!seenIds.insert(annotationId).second) {
            return ca::Err(makeError(AnalysisProjectErrorKind::Schema,
                                     context + "duplicate annotation id: " +
                                         std::to_string(annotationId)));
        }
        maxId = std::max(maxId, annotationId);
        AnalysisAnnotation annotation;
        annotation.id        = annotationId;
        annotation.target    = std::move(parsedTarget).unwrap();
        annotation.text      = copyOf(textValue.unwrap()->as_string());
        annotation.author    = copyOf(authorValue.unwrap()->as_string());
        annotation.createdAt = copyOf(createdAtValue.unwrap()->as_string());
        loaded.push_back(std::move(annotation));
        ++annotationIndex;
    }

    //-- next_annotation_id（必填，≥ max(id)+1 防 id 复用） --------------------
    auto nextId = kSlotReader.requiredInt(nextAnnotationId, "", "next_annotation_id",
                                          [](ca::i64 v) { return v > 0; }, "must be > 0");
    if (nextId.is_err()) return ca::Err(std::move(nextId).unwrap_err());
    if (static_cast<ca::u64>(nextId.unwrap()) < maxId + 1) {
        return ca::Err(makeError(
            AnalysisProjectErrorKind::Schema,
            "next_annotation_id " + std::to_string(nextId.unwrap()) +
                " would reuse annotation ids (in-use max: " + std::to_string(maxId) + ")"));
    }

    // 文件 id 是事实（绕过 addAnnotation 的单调分配）；next_annotation_id 已校验。
    for (auto& annotation : loaded) {
        const auto  slot = project.annotations_.size();
        project.annotations_.push_back(std::move(annotation));
        project.annotationIndex_.emplace(project.annotations_[slot].id, slot);
        project.ownerIndex_[copyOf(project.annotations_[slot].target.owner)].push_back(slot);
    }
    project.nextAnnotationId_ = static_cast<ca::u64>(nextId.unwrap());

    return ca::Ok(std::move(project));
}

ca::Result<AnalysisProject, AnalysisProjectError> readAnalysisProjectFile(
    const Utf8StringRef& path)
{
    std::ifstream input(path.to_std_string(), std::ios::binary);
    if (!input.is_open()) {
        return ca::Err(makeError(AnalysisProjectErrorKind::JsonRead,
                                 "failed to open analysis project file: " + toStd(path)));
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string text = buffer.str();

    auto parsed = parseAnalysisProjectText(
        Utf8StringRef::from_string_view(std::string_view(text.data(), text.size())));
    if (parsed.is_err()) {
        auto                     error = std::move(parsed).unwrap_err();
        ca::str::Utf8StringBuilder builder;
        builder.append(path).append(": ").append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    return parsed;
}

}   // namespace mjbase::project

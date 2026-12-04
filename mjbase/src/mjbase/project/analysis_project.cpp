#include "analysis_project.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_project_detail.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project::project_detail {

/// 注解目标种类在 JSON 里的标签（class / method / field / instruction）。
const char* targetKindTag(AnnotationTargetKind kind)
{
    switch (kind) {
    case AnnotationTargetKind::Class: return "class";
    case AnnotationTargetKind::Method: return "method";
    case AnnotationTargetKind::Field: return "field";
    case AnnotationTargetKind::Instruction: return "instruction";
    }
    return "class";
}

}   // namespace mjbase::project::project_detail

namespace mjbase::project {

using ca::str::Utf8StringRef;

//-- AnalysisProject ------------------------------------------------------

AnalysisProject AnalysisProject::createEmpty()
{
    return AnalysisProject();
}

bool AnalysisProject::addInput(AnalysisInput input)
{
    if (input.path.is_empty() || inputIndex_.count(input.path.clone()) > 0) return false;
    // parent：引用必须已登记。挂载树无环不变量由归纳保证——已登记集
    // 合无环，新节点只有一条指向已有节点的出边，不可能引入环；解析期整表
    // 装载才需要显式查环（见 parseAnalysisProjectText）。
    if (!input.parent.is_empty() && inputIndex_.count(copyOf(input.parent)) == 0) return false;
    inputIndex_.emplace(input.path.clone(), inputs_.size());
    inputs_.push_back(std::move(input));
    return true;
}

ca::usize AnalysisProject::removeInput(const Utf8StringRef& path)
{
    const auto  it = inputIndex_.find(copyOf(path));
    if (it == inputIndex_.end()) return 0;
    // 挂载树：被其他条目 parent 引用时拒绝摘除（不构造悬垂引用）。
    for (const auto& input : inputs_) {
        if (input.parent.ref().equals(path)) return 0;
    }
    const auto  victim = it->second;
    inputs_.erase(inputs_.begin() + static_cast<std::ptrdiff_t>(victim));
    inputIndex_.clear();
    for (ca::usize i = 0; i < inputs_.size(); ++i) {
        inputIndex_.emplace(inputs_[i].path.clone(), i);
    }
    return 1;
}

const AnalysisInput* AnalysisProject::findInput(const Utf8StringRef& path) const
{
    const auto  it = inputIndex_.find(copyOf(path));
    if (it == inputIndex_.end()) return nullptr;
    return &inputs_[it->second];
}

void AnalysisProject::setShadowSidecar(ShadowSidecarRef ref)
{
    shadowSidecar_ = std::move(ref);
}

bool isValidAnnotationTarget(const AnnotationTarget& target)
{
    if (target.owner.is_empty()) return false;
    const bool isMember = target.kind != AnnotationTargetKind::Class;
    if (isMember) {
        if (target.name.is_empty() || target.desc.is_empty()) return false;
    }
    else {
        if (!target.name.is_empty() || !target.desc.is_empty()) return false;
    }
    if (target.kind == AnnotationTargetKind::Instruction) return target.index >= 0;
    return target.index == -1;
}

ca::u64 AnalysisProject::addAnnotation(AnnotationTarget              target,
                                       const Utf8StringRef&          text,
                                       const Utf8StringRef&          author,
                                       const Utf8StringRef&          createdAt)
{
    if (!isValidAnnotationTarget(target)) return 0;
    if (text.is_empty() || author.is_empty() || createdAt.is_empty()) return 0;

    AnalysisAnnotation annotation;
    annotation.id        = nextAnnotationId_++;
    annotation.target    = std::move(target);
    annotation.text      = copyOf(text);
    annotation.author    = copyOf(author);
    annotation.createdAt = copyOf(createdAt);

    const auto  index = annotations_.size();
    annotations_.push_back(std::move(annotation));
    annotationIndex_.emplace(annotations_[index].id, index);
    ownerIndex_[copyOf(annotations_[index].target.owner)].push_back(index);
    return annotations_[index].id;
}

bool AnalysisProject::removeAnnotation(ca::u64 id)
{
    const auto  it = annotationIndex_.find(id);
    if (it == annotationIndex_.end()) return false;
    const auto  victim = it->second;

    annotations_.erase(annotations_.begin() + static_cast<std::ptrdiff_t>(victim));
    // 人工规模实体量：重建索引换实现简单性（与 ShadowAliasTable 的 arena 纪律
    // 不同，本表值语义、无热路径）。
    annotationIndex_.clear();
    ownerIndex_.clear();
    for (ca::usize i = 0; i < annotations_.size(); ++i) {
        annotationIndex_.emplace(annotations_[i].id, i);
        ownerIndex_[copyOf(annotations_[i].target.owner)].push_back(i);
    }
    return true;
}

const AnalysisAnnotation* AnalysisProject::findAnnotation(ca::u64 id) const
{
    const auto  it = annotationIndex_.find(id);
    if (it == annotationIndex_.end()) return nullptr;
    return &annotations_[it->second];
}

std::vector<const AnalysisAnnotation*> AnalysisProject::annotationsOf(
    const Utf8StringRef& owner) const
{
    std::vector<const AnalysisAnnotation*> result;
    const auto                             it = ownerIndex_.find(copyOf(owner));
    if (it == ownerIndex_.end()) return result;
    result.reserve(it->second.size());
    for (const auto  index : it->second) result.push_back(&annotations_[index]);
    std::sort(result.begin(), result.end(),
              [](const AnalysisAnnotation* a, const AnalysisAnnotation* b) { return a->id < b->id; });
    return result;
}

void AnalysisProject::clear()
{
    inputs_.clear();
    inputIndex_.clear();
    shadowSidecar_.reset();
    annotations_.clear();
    annotationIndex_.clear();
    ownerIndex_.clear();
    nextAnnotationId_ = 1;
}

}   // namespace mjbase::project

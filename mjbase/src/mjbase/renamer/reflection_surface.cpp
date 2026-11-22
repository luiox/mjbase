/// @file        reflection_surface.cpp
/// @brief       反射触碰面收集与查询实现。
#include "mjbase/renamer/reflection_surface.hpp"

namespace mjbase::renamer {

std::string normalizeTypeTarget(std::string_view target)
{
    while (!target.empty() && target.front() == '[') target.remove_prefix(1);
    if (target.size() >= 2 && target.front() == 'L' && target.back() == ';') {
        target = target.substr(1, target.size() - 2);
    }
    return std::string(target);
}

ReflectionSurface ReflectionSurface::collect(const mjbase::reference::ReferenceIndex& index)
{
    ReflectionSurface surface;
    for (const auto& ref : index.methodReferences()) {
        if (ref.kind != mjbase::reference::MethodReferenceKind::Reflection &&
            ref.kind != mjbase::reference::MethodReferenceKind::ReflectionExecution) {
            continue;
        }
        if (ref.target.desc.empty()) {
            surface.methodWildcards_.emplace(std::string(ref.target.owner),
                                             std::string(ref.target.name));
        }
        else {
            surface.methodSlots_.emplace(std::string(ref.target.owner),
                                         std::string(ref.target.name),
                                         std::string(ref.target.desc));
        }
    }
    for (const auto& ref : index.fieldReferences()) {
        if (ref.kind != mjbase::reference::FieldReferenceKind::Reflection &&
            ref.kind != mjbase::reference::FieldReferenceKind::ReflectionAccess) {
            continue;
        }
        if (ref.target.desc.empty()) {
            surface.fieldWildcards_.emplace(std::string(ref.target.owner),
                                            std::string(ref.target.name));
        }
        else {
            surface.fieldSlots_.emplace(std::string(ref.target.owner),
                                        std::string(ref.target.name),
                                        std::string(ref.target.desc));
        }
    }
    for (const auto& ref : index.typeReferences()) {
        if (ref.kind != mjbase::reference::TypeReferenceKind::ReflectionString) continue;
        surface.classes_.insert(normalizeTypeTarget(ref.targetType));
    }
    return surface;
}

bool ReflectionSurface::classBlocked(std::string_view internalName) const
{
    return classes_.count(std::string(internalName)) != 0;
}

bool ReflectionSurface::methodBlocked(std::string_view owner, std::string_view name,
                                      std::string_view desc) const
{
    if (methodWildcards_.count({std::string(owner), std::string(name)}) != 0) return true;
    return methodSlots_.count({std::string(owner), std::string(name),
                               std::string(desc)}) != 0;
}

bool ReflectionSurface::fieldBlocked(std::string_view owner, std::string_view name,
                                     std::string_view desc) const
{
    if (fieldWildcards_.count({std::string(owner), std::string(name)}) != 0) return true;
    return fieldSlots_.count({std::string(owner), std::string(name),
                              std::string(desc)}) != 0;
}

const std::set<std::tuple<std::string, std::string, std::string>>&
ReflectionSurface::methodSlots() const
{
    return methodSlots_;
}
const std::set<std::pair<std::string, std::string>>& ReflectionSurface::methodWildcards() const
{
    return methodWildcards_;
}
const std::set<std::tuple<std::string, std::string, std::string>>&
ReflectionSurface::fieldSlots() const
{
    return fieldSlots_;
}
const std::set<std::pair<std::string, std::string>>& ReflectionSurface::fieldWildcards() const
{
    return fieldWildcards_;
}

}   // namespace mjbase::renamer

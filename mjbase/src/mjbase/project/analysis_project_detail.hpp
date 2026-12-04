/// @file
/// @brief analysis_project 各实现文件共用的内部助手。只在 analysis_project*.cpp 里包含。

#pragma once

#include "mjbase/project/analysis_project.hpp"

namespace mjbase::project::project_detail {

/// @brief 注解目标种类在 JSON 里的标签（class / method / field / instruction）。
const char* targetKindTag(AnnotationTargetKind kind);

}   // namespace mjbase::project::project_detail

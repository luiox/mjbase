/// @file
/// @brief edit_ledger 各实现文件共用的内部助手。只在 edit_ledger*.cpp 里包含。

#pragma once

#include <string>
#include <string_view>

#include "libca/core/datatype.hpp"

#include "mjbase/project/project_store.hpp"

namespace mjbase::project::ledger_detail {

/// @brief 清单条目装配（引擎自产 section；时间戳由调用方给定）。
StoreSectionEntry makeSectionEntry(const ca::str::Utf8StringRef& name, SectionFormat format,
                                   const SectionWriteResult& written, ca::u64 recordCount,
                                   std::string_view createdAt);

/// @brief ledger 行级错误：消息带 "edit-ledger line N: " 前缀。
ProjectStoreError makeRowError(ca::usize lineNumber, const std::string& message);

}   // namespace mjbase::project::ledger_detail

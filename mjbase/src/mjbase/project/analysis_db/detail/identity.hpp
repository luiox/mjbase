#pragma once

#include <sqlite3.h>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/sqlite.hpp"

namespace mjbase::project::db_detail {

/// @brief 类/成员名字 → 稳定 id 解析（未登记返回 0，不报错）。

/// @brief 内部名 → class_id；未登记返回 0。
ca::Result<ca::i64, AnalysisDbError> classIdByName(sqlite3*                     db,
                                                   const ca::str::Utf8StringRef& owner);

/// @brief (owner, kind, name, descriptor) → member_id；未登记返回 0。
ca::Result<ca::i64, AnalysisDbError> memberIdByName(sqlite3*                     db,
                                                    DbMemberKind                 kind,
                                                    const ca::str::Utf8StringRef& owner,
                                                    const ca::str::Utf8StringRef& name,
                                                    const ca::str::Utf8StringRef& desc);

}   // namespace mjbase::project::db_detail

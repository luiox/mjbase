#pragma once

#include <memory>

#include <sqlite3.h>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"

namespace mjbase::project::db_detail {

/// @brief 一个打开的分析库连接：SQLite 句柄 + 打开方式 + schema 版本。
///
/// 打开负责建库（新文件）、schema 识别与原地迁移、PRAGMA 调优；析构关闭
/// 句柄。分面经 `Facet::connection()` 拿到本对象。
class Connection
{
private:
    /// 构造通行证：类型私有，只有成员函数能构造连接（一律经 `open`）。
    struct Construction
    {
    };

public:
    explicit Connection(Construction) noexcept {}

    Connection(const Connection&)            = delete;
    Connection& operator=(const Connection&) = delete;

    ~Connection();

    /// @brief 打开或创建分析库。
    ///
    /// - `ReadWrite`：文件不存在时创建空库并写入 schema；
    /// - `ReadOnly`：文件必须已存在且是已保存的分析库，不创建、不写；
    /// - 已存在但 application_id / user_version / meta.kind 不匹配 → `Schema`；
    ///   非 SQLite 文件 → `Open`。
    static ca::Result<std::unique_ptr<Connection>, AnalysisDbError> open(
        const ca::str::Utf8StringRef& path, AnalysisDbOpenMode mode);

    sqlite3* handle() const noexcept { return handle_; }
    bool     isReadOnly() const noexcept { return mode_ == AnalysisDbOpenMode::ReadOnly; }
    ca::u32  schemaVersion() const noexcept { return schemaVersion_; }

    /// @brief WAL checkpoint（`TRUNCATE`）；只读连接为空操作。
    ca::Result<void, AnalysisDbError> save();

    /// @brief checkpoint 后关闭句柄；成功后 `handle()` 为空。
    ca::Result<void, AnalysisDbError> close();

private:
    sqlite3*           handle_        = nullptr;
    AnalysisDbOpenMode mode_          = AnalysisDbOpenMode::ReadWrite;
    ca::u32            schemaVersion_ = 0;
};

}   // namespace mjbase::project::db_detail

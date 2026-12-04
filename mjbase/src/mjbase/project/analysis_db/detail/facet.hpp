#pragma once

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"

#include "mjbase/project/analysis_db/common.hpp"

struct sqlite3;

namespace mjbase::project::db_detail {

class Connection;

/// @brief 分析数据库分面的公共基类。
///
/// 每个事实层是一个分面类（`RenameOverlay` / `MaskConfig` / ...）：自带 DTO、
/// DDL 与实现，经本基类拿到底层连接；`AnalysisDb` 把全部分面拼成一个具体类，
/// 调用面因此是平的 `db.renameClass(...)`。新增一个层 = 新增一对文件，再在
/// `AnalysisDb` 的基类列表与 `kSchemaGroups` 各登记一行，不触碰其他分面。
class Facet
{
public:
    Facet(const Facet&)            = delete;
    Facet& operator=(const Facet&) = delete;
    Facet(Facet&&) noexcept            = default;
    Facet& operator=(Facet&&) noexcept = default;

    /// @brief 连接是否打开（对象被移走后为 false）。
    bool isOpen() const noexcept;

    /// @brief 是否只读连接。
    bool isReadOnly() const noexcept;

    /// @brief 打开的连接返回 schema 版本，关闭后返回 0。
    ca::u32 schemaVersion() const noexcept;

    /// @brief 把 WAL 内容 checkpoint 回主文件（`TRUNCATE`）。只读连接为空操作。
    ///        有其他连接持读快照导致无法完成时返回 `Io`，数据仍已在 WAL 中。
    ca::Result<void, AnalysisDbError> save();

    /// @brief checkpoint 并关闭连接；幂等。关闭后 WAL/SHM 由 SQLite 清理。
    ca::Result<void, AnalysisDbError> close();

protected:
    Facet() = default;
    ~Facet() = default;

    /// @brief 底层连接；对象被移走后为空。
    virtual Connection* connection() const noexcept = 0;

    /// @brief SQLite 句柄。调用方须先过 `requireOpen()` 门。
    sqlite3* handle() const noexcept;

    /// @brief 读门：连接未打开 → `Invalid`。
    ca::Result<void, AnalysisDbError> requireOpen() const;

    /// @brief 写门：连接未打开 → `Invalid`；只读连接 → `ReadOnly`。
    ca::Result<void, AnalysisDbError> requireWritable() const;
};

}   // namespace mjbase::project::db_detail

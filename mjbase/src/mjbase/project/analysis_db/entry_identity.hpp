#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"

namespace mjbase::project {

/// @brief 条目身份层：输入容器与 jar 条目的稳定身份（id 单调分配、只增不删、墓碑保留）。

/// @brief 已登记的输入容器（查询输出）。
struct DbInputInfo
{
    ca::i64             inputId = 0;
    ca::str::Utf8String path;
    ca::i64             size = 0;    ///< 登记方给定的容器规模
    ca::str::Utf8String sha256;      ///< 容器内容锚（64 位小写 hex）
};

/// @brief 待登记的 jar 条目（`ingestEntries` 输入）。
struct DbEntryInput
{
    ca::str::Utf8String path;         ///< 条目路径（jar 内路径，非空）
    ca::str::Utf8String kind;         ///< 形态类别（class/manifest/resource/...，开放文本）
    ca::i64             size = 0;     ///< 条目字节数
    ca::str::Utf8String sha256;       ///< 内容锚：精确字节的 SHA-256，64 位小写 hex
    bool                regular = true; ///< 常规条目旗标；登记方通常取
                                        ///< entry_shape.hpp 的 isRegularEntryPath
                                        ///< （B1 最小口径的公共面，#121 B4 上提）
};

/// @brief 已登记的 jar 条目事实（查询输出；墓碑行同样返回）。
struct DbEntryInfo
{
    ca::i64             entryId = 0;
    ca::i64             inputId = 0;
    ca::str::Utf8String path;
    ca::str::Utf8String kind;
    ca::i64             size = 0;
    ca::str::Utf8String sha256;
    bool                regular    = true;
    bool                tombstoned = false; ///< 墓碑：曾登记、本次重导入未出现
};

/// @brief 一次条目批量登记（`ingestEntries`）的计数。
struct DbEntryIngestStats
{
    ca::usize total       = 0; ///< 本批条目数
    ca::usize created     = 0; ///< 新分配 entry_id 的条目数
    ca::usize reused      = 0; ///< 锚命中且本就活跃（仅刷新元数据）的条目数
    ca::usize resurrected = 0; ///< 锚命中墓碑行、原地复活的条目数（entry_id 不变）
    ca::usize tombstoned  = 0; ///< 本次标记为消失的既有活跃条目数
};

class EntryIdentity : public virtual db_detail::Facet
{
public:

    /// @brief 登记输入容器；身份键为 path。同 path 重登记复用 input_id 并
    ///        刷新 size/sha256，不同 path 分配新 id（id 单调、只增不删）。
    ///        `sha256` 必须是 64 位小写 hex，`size` 非负。
    ca::Result<ca::i64, AnalysisDbError> ensureInput(
        const ca::str::Utf8StringRef& path, const ca::str::Utf8StringRef& sha256, ca::i64 size);

    /// @brief 批量登记一个输入的 jar 条目身份（单事务，完整集合语义）。
    ///
    /// - 匹配锚 = (input_id, path, sha256)：锚命中复用 entry_id——活跃行仅
    ///   刷新 kind/size/regular 等元数据，墓碑行原地复活（id 不漂移）；锚未
    ///   命中新建 entry_id。行只增不删，永不物理删除。
    /// - 处理顺序先墓碑后匹配：本批未出现的该输入既有活跃条目先标记
    ///   `tombstoned=1`，再逐条匹配/新建——同 path 内容变化必然让旧行进
    ///   墓碑、新内容拿新 id。
    /// - `batchId` 首参挂靠批次（#143 批 3）：0 = 无批写入（不落作用域行，
    ///   条目归属悬空）；非 0 必须是未收尾的已注册批次（否则 `Invalid`，
    ///   不静默匿名写入），命中后落 (1, input_id) 作用域行。
    /// - 输入不存在、批内重复 path、path/kind 为空或含 NUL、sha256 非 64 位
    ///   小写 hex、size 为负 → `Invalid`，整批不写库。
    ca::Result<DbEntryIngestStats, AnalysisDbError> ingestEntries(
        ca::i64 batchId, ca::i64 inputId, std::vector<DbEntryInput> entries);

    /// @brief 全部已登记输入容器，按 path 升序。
    ca::Result<std::vector<DbInputInfo>, AnalysisDbError> listInputs() const;

    /// @brief 指定输入的全部条目（含墓碑行），按 path 升序。
    ///        输入不存在返回 `Invalid`；未登记条目返回空表。
    ca::Result<std::vector<DbEntryInfo>, AnalysisDbError> listEntries(ca::i64 inputId) const;

protected:
    EntryIdentity() = default;
};

}   // namespace mjbase::project

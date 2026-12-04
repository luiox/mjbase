#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"
#include "mjbase/project/analysis_db/detail/facet.hpp"
#include "mjbase/project/class_kind.hpp"
#include "mjbase/project/library_origin.hpp"

namespace mjbase::project {

/// @brief 普查投影：库上的只读 SELECT 投影（类/成员/容器三面），不反向定义存储。

/// @brief 类普查投影行（`censusClasses` 输出；#39 class_census 的库侧事实面）。
///
/// 除 `kind` 外全是库内编码事实；`kind` 是投影层派生（classifyClassKind，
/// access + super 现算，不存储）。行序 = internal_name 升序（SQL BINARY
/// 字节序，跨平台确定）。
struct DbClassCensusRow
{
    ca::str::Utf8String internalName;
    ca::i32             access = 0;
    ca::str::Utf8String superName;
    DbClassKind         kind = DbClassKind::Class; ///< 投影层派生形态
    LibraryOrigin       origin = LibraryOrigin::Unknown; ///< 投影层派生来源（前缀
                                                   ///< 分类，规则版本 kLibraryOriginRuleVersion）
    ca::i64             ifaceCount        = 0;     ///< classfile 声明序接口数
    ca::i64             methodCount       = 0;
    ca::i64             fieldCount        = 0;
    ca::i64             nativeMethodCount = 0;     ///< ACC_NATIVE 方法数
    ca::i64             entryId  = 0;              ///< 类条目身份
    ca::i64             byteSize = 0;              ///< 条目字节大小（条目 size 列）
    bool                entryRegular = true;       ///< 条目 regular 登记旗标（事实列；
                                                   ///< 登记方通常取 isRegularEntryPath）
};

/// @brief 成员普查投影行（`censusMembers` 输出；#148 member_census 的库侧
///        事实面）。
///
/// 除 `native` / `origin` 外全是库内编码事实：`native` 是投影层派生（方法
/// ACC_NATIVE 按位测试，字段恒 0）；`origin` 继承所属类分类（对 owner 内部
/// 名走 classifyLibraryOrigin，与 `censusClasses` 同源同果）。行序 = 复合键
/// BINARY 升序：owner 内部名 → kind（Field 在前，编码序）→ 名字 → 描述符。
struct DbMemberCensusRow
{
    ca::str::Utf8String ownerInternalName;
    DbMemberKind        kind       = DbMemberKind::Field;
    ca::str::Utf8String name;
    ca::str::Utf8String descriptor;
    ca::i32             access     = 0;
    bool                native     = false; ///< 方法 ACC_NATIVE 派生；字段恒 0
    ca::i64             entryId    = 0;     ///< 所属类关联条目（活跃/墓碑语义随类）
    LibraryOrigin       origin     = LibraryOrigin::Unknown; ///< 继承所属类
};

/// @brief 计数分布行（facet 稳定名 + 计数；census 汇总面通用行）。
struct DbCensusFacetCount
{
    ca::str::Utf8String facet;
    ca::i64             count = 0;
};

/// @brief 容器普查投影（`censusContainer` 输出；条目形态分布 + 分析事实计数）。
///
/// 条目面统计活跃行（墓碑行只计总数）；路径形态 facet 由 entry_shape 判定
/// 器在投影层现算（#121 B4 钩子：entries.kind 登记语义不变，细化切面走
/// 投影层）。类/成员/引用计数只统计关联本输入活跃条目的类。
struct DbContainerCensus
{
    ca::i64             inputId = 0;
    ca::str::Utf8String path;      ///< 输入容器身份（登记 path）
    ca::i64             size = 0;  ///< 登记的容器规模
    ca::str::Utf8String sha256;    ///< 容器内容锚

    ca::i64 entriesActive     = 0; ///< 活跃条目数
    ca::i64 entriesTombstoned = 0; ///< 墓碑条目数
    ca::i64 entriesRegular    = 0; ///< 活跃 ∧ regular 登记旗标（事实列）
    ca::i64 entriesIrregular  = 0; ///< 活跃 ∧ 非登记常规
    /// @brief entries.kind 存储值分布（facet 名升序；只含计数非零项）。
    std::vector<DbCensusFacetCount> entryKinds;
    /// @brief 路径形态 facet 分布（entry_shape 投影层现算，与登记旗标独立；
    ///        登记方取 isRegularEntryPath 时两者一致。声明序；只含非零项）。
    std::vector<DbCensusFacetCount> entryShapes;

    ca::i64 classes       = 0; ///< 关联本输入活跃条目的类数
    ca::i64 methods       = 0;
    ca::i64 fields        = 0;
    ca::i64 nativeMethods = 0; ///< ACC_NATIVE 方法数
    ca::i64 references    = 0; ///< 源类属本输入的引用行数
};

class CensusProjection : public virtual db_detail::Facet
{
public:

    /// @brief 类普查投影：一行一类（#39 class_census 事实面）。
    ///
    /// 纯 SELECT 投影：类事实 JOIN 所属条目（byte_size / 形态旗标）+ 接口
    /// 与成员计数聚合，`ORDER BY internal_name`（BINARY 字节序，确定性）。
    /// 只统计关联 @p inputId 活跃条目的类——条目墓碑表示类已不在当前容器
    /// 内容，未关联条目的类（entry_id 为空）不属于任何输入的普查面。
    /// 输入不存在、连接未打开 → `Invalid`；只读连接可用。
    ca::Result<std::vector<DbClassCensusRow>, AnalysisDbError> censusClasses(
        ca::i64 inputId) const;

    /// @brief 成员普查投影：一行一成员（#148 member_census 事实面；v1 范围
    ///        = 全部成员，字段与方法都出）。
    ///
    /// 纯 SELECT 投影：members JOIN 所属类 JOIN 所属条目，行序复合键 BINARY
    /// 升序（owner 内部名 → kind 编码序 → 名字 → 描述符，键序定死投影层）。
    /// 可见域与 `censusClasses` 同契约：只含关联 @p inputId 活跃条目的类下的
    /// 成员——条目墓碑表示类已不在当前容器内容，墓碑类连带其成员一起退出
    /// 普查面；未关联条目的类（entry_id 为空）不属于任何输入的普查面。
    /// 输入不存在、连接未打开 → `Invalid`；只读连接可用。
    ca::Result<std::vector<DbMemberCensusRow>, AnalysisDbError> censusMembers(
        ca::i64 inputId) const;

    /// @brief 容器普查投影：条目形态分布 + 类/成员/引用计数（汇总面）。
    ///
    /// 路径形态 facet 由 entry_shape 判定器现算（#121 B4 钩子：不改
    /// entries.kind 登记语义）；facet 分布只含计数非零项。输入不存在、
    /// 连接未打开 → `Invalid`；只读连接可用。
    ca::Result<DbContainerCensus, AnalysisDbError> censusContainer(ca::i64 inputId) const;

protected:
    CensusProjection() = default;
};

}   // namespace mjbase::project

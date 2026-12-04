#pragma once

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase::project {

/// @file
/// @brief 分析数据库公共类型：诊断、打开方式、schema 常量与跨分面的词表。
///
/// 名字口径：类名一律是 JVM 内部名（`/` 分段，如 `example/Main`），不带
/// `L…;` 描述符外壳，也不接受点分形式。库内身份键 `classes.internal_name`
/// 就是这个口径，全库一个约定；点分名是源码层的书写习惯，换算属于调用方的
/// 用户输入边界，库内不做双格式猜测。

/// @brief 当前 schema 版本（`PRAGMA user_version`）。不识别的版本拒绝打开。
///
/// 例外：紧邻上一版的旧库以 ReadWrite 打开时原地迁移——只重放新增分面的
/// DDL（纯新增表或索引），既有数据不动；更老的版本与 ReadOnly 旧库
/// fail-loud（库可重导入）。迁移步登记在 `db_detail::kSchemaMigrations`。
inline constexpr ca::u32 kAnalysisDbSchemaVersion = 13;

/// @brief SQLite 数据库头里的应用标识（ASCII "MJDB"）。
inline constexpr ca::u32 kAnalysisDbApplicationId = 0x4D4A4442u;

/// @brief `meta.kind` 自描述串，防止把别的 SQLite 库当分析库打开。
inline constexpr const char* kAnalysisDbKind = "mjbase-analysis-db";

/// @brief 打开方式。只读连接要求库已存在且已保存（WAL 已 checkpoint）。
enum class AnalysisDbOpenMode : ca::u8
{
    ReadWrite, ///< 读写；文件不存在时创建
    ReadOnly,  ///< 只读；不创建、不写、不触发分析
};

/// @brief 成员类别。字段与方法同名同描述符时仍是两个身份。
enum class DbMemberKind : ca::u8
{
    Field  = 0,
    Method = 1,
};

/// @brief 重命名规格的目标类别：class 定位到 class_id，member 定位到 member_id。
enum class RenameTargetKind : ca::u8
{
    Class  = 0,
    Member = 1,
};

/// @brief 分析数据库错误类别。
enum class AnalysisDbErrorKind : ca::u8
{
    Open,     ///< 路径不可开、文件不是 SQLite 库或库尚未初始化
    Schema,   ///< application_id / user_version / meta.kind 不匹配
    Invalid,  ///< 调用参数非法，或唯一约束冲突（如 token 重复）
    ReadOnly, ///< 只读连接上尝试写入
    Io,       ///< 文件系统或 checkpoint 失败
    Sqlite,   ///< 其他 SQL 执行失败
};

/// @brief 分析数据库诊断（消息自带上下文：SQL 阶段、约束名等）。
struct AnalysisDbError
{
    AnalysisDbErrorKind kind = AnalysisDbErrorKind::Sqlite;
    ca::str::Utf8String message;
};

/// @brief 文本搜索的匹配模式。
///
/// SQL 表达的三档。不敏感档经 `LOWER` 折叠，SQLite `LOWER` 只折 ASCII——
/// 与调用方扫描面的 ASCII 折叠口径一致。regex 无 SQLite 原生等价，由调用方
/// 取全量行后客户端过滤。
enum class DbTextMatchKind : ca::u8
{
    Contains, ///< 子串命中
    Prefix,   ///< 前缀命中
    Exact,    ///< 整串相等
};

/// @brief 直接引用的目标类别（与指令/class 头的编码事实一一对应）。
enum class DbReferenceKind : ca::u8
{
    Type   = 0, ///< new/checkcast/instanceof/LDC class/class 头声明
    Field  = 1, ///< get/put 家族
    Method = 2, ///< invoke 家族
};

}   // namespace mjbase::project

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

/// @brief 常量与资源事实面：常量池字符串、数值字面量、资源串的切片替换、整库重建与搜索。

/// @brief 常量池字符串条目类别（`cp_strings.kind`）。
enum class DbStringKind : ca::u8
{
    Utf8   = 0, ///< 裸 UTF8 条目（未被任何 CONSTANT_String 引用）
    String = 1, ///< CONSTANT_String 条目（字面量）
};

/// @brief 裸 UTF8 行的形状预分（生产方入库时按消费方同款形状规则算好，
///        SQL 侧不做形状判定）。
enum class DbUtf8Facet : ca::u8
{
    Name      = 0,
    Descriptor = 1,
    ClassRef  = 2,
};

/// @brief `searchStringsPaged` 的 string_kind 过滤（与消费方 MCP 面取值一一
///        对应；literal = String 条目，其余三值只作用于裸 UTF8 行）。
enum class DbStringKindFilter : ca::u8
{
    StringLiteral = 0,
    Utf8Name      = 1,
    Utf8Descriptor = 2,
    Utf8ClassRef  = 3,
};

/// @brief 入库的常量池字符串行（`replaceCpStringsFromClass` 输入）。
struct DbStringRecord
{
    DbStringKind        kind = DbStringKind::Utf8;
    DbUtf8Facet         facet = DbUtf8Facet::Name; ///< 裸 UTF8 行的形状预分；String 行忽略
    ca::str::Utf8String value;
};

/// @brief 常量池字符串搜索查询（`searchStringsPaged` 入参）。
///
/// 文本面与消费方工作副本扫描面逐字节对齐：仅对 `value` 单面匹配（引擎
/// strings 面只匹配 value 文本，owner 仅作作用域）。
struct DbStringSearchQuery
{
    ca::str::Utf8String needle;    ///< 匹配串；空 = 不做文本过滤（全量）
    DbTextMatchKind     match = DbTextMatchKind::Contains;
    bool                caseSensitive = false; ///< true = 字节敏感（GLOB/= 路径）
    ca::str::Utf8String owner;    ///< 非空 = 类 internal_name 字节精确等值作用域
    ca::str::Utf8String packagePrefix; ///< 非空 = 类 internal_name 字节前缀作用域
    std::optional<DbStringKindFilter> stringKind; ///< 非空 = 只取该类别
};

/// @brief 常量池字符串搜索行（查询输出）。
struct DbStringSearchRow
{
    ca::str::Utf8String internalName;
    ca::str::Utf8String entryPath; ///< 关联活跃条目 path（可见域保证有锚）
    DbStringKind        kind = DbStringKind::Utf8;
    DbUtf8Facet         facet = DbUtf8Facet::Name;
    ca::str::Utf8String value;
};

/// @brief 常量池字符串搜索页（查询输出）：窗口行 + 全量命中数。
struct DbStringSearchPage
{
    std::vector<DbStringSearchRow> rows;
    ca::u64                        total = 0; ///< 全量命中数（窗口外行不计入 rows）
};

/// @brief 一个条目的资源串切片（`replaceResources` 输入；schema v13）。
///
/// 资源串事实按条目锚定（非 class 条目内的可打印串 run；抽取口径由生产方
/// 定，库侧只存值文本）。同条目同值重复行折叠一行（UNIQUE 即消费方命中行
/// 去重口径，cp_strings 同款）；不携带 offset——搜索输出不消费字节位置，
/// 折叠口径一致。
struct DbResourceEntryInput
{
    ca::i64 entryId = 0; ///< 资源条目身份（须为已登记条目，墓碑态不限）
    std::vector<ca::str::Utf8String> values; ///< 该条目的资源串值（按抽取序）
};

/// @brief 资源串搜索查询（`searchResourceStringsPaged` 入参）。
///
/// 文本面与消费方 strings 并集半边逐字节对齐：仅对 `value` 单面匹配。
/// 资源行无 owner 语义（非 class 条目），无作用域参数。
struct DbResourceSearchQuery
{
    ca::str::Utf8String needle;    ///< 匹配串；空 = 不做文本过滤（全量）
    DbTextMatchKind     match = DbTextMatchKind::Contains;
    bool                caseSensitive = false; ///< true = 字节敏感（GLOB/= 路径）
};

/// @brief 资源串搜索行（查询输出）。
struct DbResourceSearchRow
{
    ca::str::Utf8String entryPath; ///< 资源条目 path（活跃条目，恒非空）
    ca::str::Utf8String value;
};

/// @brief 资源串搜索页（查询输出）：窗口行 + 全量命中数。
struct DbResourceSearchPage
{
    std::vector<DbResourceSearchRow> rows;
    ca::u64                          total = 0; ///< 全量命中数（窗口外行不计入 rows）
};

/// @brief 数值字面量类别（`number_literals.kind`）。
enum class DbNumberKind : ca::u8
{
    Int    = 0,
    Long   = 1,
    Float  = 2,
    Double = 3,
};

/// @brief 入库的数值字面量行（`replaceNumbersFrom*` 输入）。
///
/// @p valueText 是消费方格式化器的逐字节产物（显示与匹配面）；@p valueInt /
/// @p valueBits 是等值收窄键——整型值（int/long，及浮点行的整数值）带
/// @p valueInt，float/double 行额外带 IEEE 位型 @p valueBits，消费方查询时
/// 三键 OR 收窄后仍须客户端终审（数值等值语义 SQL 不可表达）。
struct DbNumberRecord
{
    ca::i64              insnIndex = -1; ///< 常量池行恒 -1；方法体行 = 指令序号
    ca::i32              opcode = -1;    ///< 常量池行恒 -1；方法体行 = opcode
    DbNumberKind         kind = DbNumberKind::Int;
    std::optional<ca::i64> valueInt;   ///< 整型值收窄键（可整表示时携带）
    std::optional<ca::i64> valueBits;  ///< IEEE 位型收窄键（float/double 行携带）
    ca::str::Utf8String   valueText;
};

/// @brief 单个方法的方法体数值字面量切片（`replaceConstantFaces` 输入）。
///
/// 身份由 @p memberId 携带（须为已登记方法且宿主为所在类的 classId），
/// 数值行形状同 `DbNumberRecord`。
struct DbMemberNumberSlices
{
    ca::i64                    memberId = 0;
    std::vector<DbNumberRecord> records;
};

/// @brief 单个类的常量事实面整库输入（`replaceConstantFaces` 输入）。
///
/// 三段对位三个逐切片入口：@p cpStrings 对 `replaceCpStringsFromClass`、
/// @p cpNumbers 对 `replaceCpNumbersFromClass`（member_id=0 哨兵行）、
/// @p memberNumbers 对逐方法 `replaceNumbersFromMember`。
struct DbClassConstantFaces
{
    ca::i64                            classId = 0;
    std::vector<DbStringRecord>         cpStrings;
    std::vector<DbNumberRecord>         cpNumbers;
    std::vector<DbMemberNumberSlices>   memberNumbers;
};

/// @brief 数值字面量候选查询（`searchNumbers` 入参）。
///
/// 值收窄 = `valueText` 字节等值 OR `valueInt` 等值 OR `valueBits` 等值
/// （三者都可选；返回集是消费方数值等值终审的候选超集，不在此复刻数值
/// 语义）。@p opcode >= 0 时只取方法体行（常量池行 opcode 为 NULL 自动
/// 出局，与消费方「opcode 门排除常量池来源」同口径）。
struct DbNumberQuery
{
    ca::str::Utf8String   needle;    ///< 值文本等值守卫（必填非空）
    std::optional<ca::i64> valueInt;  ///< 整型值收窄键；空 = 不参与
    std::optional<ca::i64> valueBits; ///< IEEE 位型收窄键；空 = 不参与
    ca::str::Utf8String   owner;    ///< 非空 = 类 internal_name 字节精确等值作用域
    ca::str::Utf8String   packagePrefix; ///< 非空 = 类 internal_name 字节前缀作用域
    ca::i32               opcode = -1;  ///< >= 0 = 只取该 opcode 的方法体行
};

/// @brief 数值字面量候选行（查询输出；memberName/Descriptor 为空 = 常量池行）。
struct DbNumberRow
{
    ca::str::Utf8String internalName;
    ca::str::Utf8String entryPath; ///< 关联活跃条目 path（可见域保证有锚）
    ca::str::Utf8String memberName;       ///< 常量池行为空串
    ca::str::Utf8String memberDescriptor; ///< 常量池行为空串
    ca::i64             insnIndex = -1;
    ca::i32             opcode = -1;
    DbNumberKind        kind = DbNumberKind::Int;
    ca::str::Utf8String valueText;
};

class ConstantFaces : public virtual db_detail::Facet
{
public:
    /// @brief 原子替换单个类的常量池字符串事实（单事务切片替换）。
    ///
    /// 删除 @p classId 名下全部 `cp_strings` 行后按输入序插入 @p records
    ///（同形重复行 `ON CONFLICT DO NOTHING` 折叠——与消费方命中行去重
    /// 同口径）；其他类的行逐行不动。@p classId 不存在或记录形状非法 →
    /// `Invalid`，旧切片保持不动；空输入 = 清空该类切片。类常量池随类字
    /// 节整体变化，无方法级切片。`batchId` 首参挂靠批次：0 = 无批写入；
    /// 非 0 落 (2, class_id) 作用域行——与 `ingestClasses` 同锚。
    ///
    /// @return 写入的行数（折叠后）。
    ca::Result<ca::usize, AnalysisDbError> replaceCpStringsFromClass(
        ca::i64 batchId, ca::i64 classId, std::vector<DbStringRecord> records);

    /// @brief 原子替换单个方法的方法体数值字面量事实（单事务切片替换）。
    ///
    /// 删除 @p memberId 名下全部方法体数值行（member_id 锚定）后按输入序
    /// 插入 @p records（同形折叠同上）；该类常量池数值行与其他方法逐行
    /// 不动。@p memberId 不存在或不是方法 → `Invalid`；空输入 = 清空切片
    ///（消失方法的清切片即空输入调用）。
    /// `batchId`：0 = 无批写入；非 0 落 (3, member_id) 作用域行。
    ///
    /// @return 写入的行数（折叠后）。
    ca::Result<ca::usize, AnalysisDbError> replaceNumbersFromMember(
        ca::i64 batchId, ca::i64 memberId, std::vector<DbNumberRecord> records);

    /// @brief 原子替换单个类的常量池数值事实（单事务切片替换）。
    ///
    /// 删除 @p classId 名下全部常量池数值行（member_id = 0 哨兵锚定）后
    /// 按输入序插入 @p records；方法体数值切片与其他类逐行不动。@p classId
    /// 不存在 → `Invalid`；空输入 = 清空切片。`batchId`：0 = 无批写入；
    /// 非 0 落 (2, class_id) 作用域行——与 `ingestClasses` 同锚。
    ///
    /// @return 写入的行数（折叠后）。
    ca::Result<ca::usize, AnalysisDbError> replaceCpNumbersFromClass(
        ca::i64 batchId, ca::i64 classId, std::vector<DbNumberRecord> records);

    /// @brief 原子替换整库常量事实面（单事务整库重建）。
    ///
    /// 一次事务内清空 `cp_strings` 与 `number_literals` 两表后按输入写入
    /// 全部类（cp strings / cp numbers / 逐方法体 numbers 三段对位三个
    /// 逐切片入口的 INSERT 形状，同形重复行 ON CONFLICT DO NOTHING 折叠、
    /// String 行 facet 归一 0）；任一身份校验失败整批回滚返错、旧表保持
    /// 不动。身份纪律同逐切片入口：每个 classId 必须已注册（否则
    /// `Invalid`），memberNumbers 的每个 memberId 必须存在且 kind=1 方法、
    /// 宿主类须等于所在切片组的 classId（否则 `Invalid`）。空输入 = 清空
    /// 两表。适合整库导入的批量重建（逐类/逐方法调用各开一事务，Windows
    /// 上每事务 fsync 的整库导入悬崖由此消除）；方法体/类头编辑后的增量
    /// 替换仍走三个逐切片入口。`batchId`：0 = 无批写入；非 0 必须是未收尾
    /// 的已注册批次（否则 `Invalid`），命中后按逐切片入口同款锚纪律落
    /// (2, class_id)（每类）与 (3, member_id)（每个出现的方法）作用域行
    /// ——不加新 scope 种类、零 schema 变更。
    ///
    /// @return 写入的总行数（strings + cp numbers + member numbers，按
    ///         输入记录数计，同逐切片入口口径）。
    ca::Result<ca::usize, AnalysisDbError> replaceConstantFaces(
        ca::i64 batchId, std::vector<DbClassConstantFaces> classes);

    /// @brief 原子替换一批常量事实切片（单事务多切片合批）。
    ///
    /// 三个逐切片入口（`replaceCpStringsFromClass` / `replaceCpNumbersFromClass`
    /// / `replaceNumbersFromMember`）的单事务合批：一次事务内逐组落定——每类组
    /// 清该类两个类级切片（`cp_strings` 按 class_id 全清 + `number_literals` 的
    /// member_id=0 哨兵切片）后写入 @p cpStrings / @p cpNumbers；每 memberNumbers
    /// 切片按 member_id != 0 定向删后写入该方法体行。INSERT 形状与逐切片入口
    /// 逐字节同款（String 行 facet 归一 0、同形重复行 ON CONFLICT DO NOTHING
    /// 折叠）。**逐切片替换，不是整库清空**：未列出的类与其他成员的行逐行不动
    /// （类级不整表清 `number_literals`——那会把未列出成员的方法体行抹掉）；
    /// 空输入类组 = 清空该类两切片（逐切片入口"空输入即清空"同款）；整体空
    /// 输入 = 无操作返回 0（清空两表是 `replaceConstantFaces` 的语义）。
    ///
    /// 分工：整库重建（full_import）→ `replaceConstantFaces`；交互式编辑一次
    /// 提交多个切片 → 本入口（逐切片调用每调用各开一事务，Windows 上每事务
    /// fsync 的可感知延迟由此合并为一次）；单片替换仍走三个逐切片入口。
    ///
    /// 身份校验在事务内（整库版同款，任一失败整批回滚、全部切片保持调用前
    /// 原状）：每个 classId 必须已注册（否则 `Invalid`），每个 memberId 必须
    /// 存在且 kind=1 方法、宿主类须等于所在切片组的 classId（否则 `Invalid`）。
    /// `batchId`：0 = 无批写入；非 0 必须是未收尾的已注册批次（否则
    /// `Invalid`），命中后按逐切片入口同款锚纪律落 (2, class_id)（每类组）与
    /// (3, member_id)（每个出现的切片）作用域行，INSERT OR IGNORE 幂等——
    /// 不加新 scope 种类、零 schema 变更。
    ///
    /// @return 写入的总行数（strings + cp numbers + member numbers，按输入
    ///         记录数计，同逐切片入口口径）。
    ca::Result<ca::usize, AnalysisDbError> replaceConstantFaceSlices(
        ca::i64 batchId, const std::vector<DbClassConstantFaces>& classes);

    /// @brief 原子替换整库资源串事实面（单事务整库重建；schema v13）。
    ///
    /// 一次事务内清空 `resources` 全表后按输入写入；身份校验在事务内——
    /// 每个 @p entryId 必须为已登记条目（否则 `Invalid` 整批回滚、旧表保持
    /// 不动）。同条目同值重复行 ON CONFLICT DO NOTHING 折叠（消费方命中行
    /// 去重同口径）；空输入 = 清空全表。资源变更 = 结构变更（条目增删 /
    /// 换字节），消费方以整库重建追平——无逐条目增量入口。
    /// `batchId`：0 = 无批写入；非 0 必须是未收尾的已注册批次（否则
    /// `Invalid`），命中后落 (1, input_id) 作用域锚（每条目归属 input 去重
    /// 后各一行）——复用 input 词表值、不加新 scope 种类、零 schema 变更
    /// （整库替换无逐条目写粒度，input 锚已携带本次运行的覆盖区间审计）。
    ///
    /// @return 写入的总行数（按输入记录数计，同 `replaceConstantFaces`
    ///         口径——折叠是库行效果，不改写返回值）。
    ca::Result<ca::usize, AnalysisDbError> replaceResources(
        ca::i64 batchId, std::vector<DbResourceEntryInput> entries);

    /// @brief 常量池字符串文本搜索（分页）。
    ///
    /// 可见域 = 活跃锚类的常量池字符串行（与类/成员搜索同一域）。文本面
    /// 单面：`value` contains/prefix/exact 三档——不敏感档 `LOWER` 折叠
    /// （只折 ASCII），敏感档 GLOB/= 字节语义，needle 元字符转义为字面；
    /// `owner` / `packagePrefix` / `stringKind` 与文本谓词 AND。行序
    /// (entry path, internal_name, 类别文本序 [String 先于 Utf8], value)
    /// BINARY 升序 = 消费方命中行全序；页结构与窗口契约同
    /// `searchClassesPaged`（limit/offset 负值 `Invalid`，页附全量 total）。
    ca::Result<DbStringSearchPage, AnalysisDbError> searchStringsPaged(
        const DbStringSearchQuery& query, ca::i64 limit, ca::i64 offset) const;

    /// @brief 资源串文本搜索（分页；schema v13）。
    ///
    /// 可见域 = 活跃条目（墓碑除外）的资源串行（`resources` 表）。文本面
    /// 单面：`value` contains/prefix/exact 三档——不敏感档 `LOWER` 折叠
    /// （只折 ASCII），敏感档 GLOB/= 字节语义，needle 元字符转义为字面。
    /// 资源行无 owner 语义，无作用域参数。行序 (entry path, value) BINARY
    /// 升序（确定序；同条目按 value 收尾）；页结构与窗口契约同
    /// `searchClassesPaged`（limit/offset 负值 `Invalid`，页附全量 total）。
    ca::Result<DbResourceSearchPage, AnalysisDbError> searchResourceStringsPaged(
        const DbResourceSearchQuery& query, ca::i64 limit, ca::i64 offset) const;

    /// @brief 数值字面量候选查询（全量行，无窗口）。
    ///
    /// 值收窄三键 OR（`valueText` 字节等值 / `valueInt` / `valueBits`），
    /// 作用域与 opcode 门同查询面契约；返回**候选超集**，数值等值语义
    /// （消费方 `stold` 等值）不可 SQL 表达，由消费方对 `valueText` 终审
    /// 后再排序分页。可见域同上；行序 (entry path, internal_name,
    /// member_id, insn_index, literal_id) 全确定。`needle` 为空 →
    /// `Invalid`（值等值守卫是本面的下限）。
    ca::Result<std::vector<DbNumberRow>, AnalysisDbError> searchNumbers(
        const DbNumberQuery& query) const;

protected:
    ConstantFaces() = default;
};

}   // namespace mjbase::project

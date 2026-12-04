#pragma once

#include <cstdio>
#include <optional>
#include <vector>

#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/util/json_slots.hpp"

namespace mjbase::project {

/// @file project_store.hpp
/// @brief 分析工程存取层（ProjectStore）底层原语：bundle 常量/目录骨架、
///        section 命名校验、store.json 严格解析与确定性写出、section 内容
///        原子读写与 hash/size 校验、store.json 读-改-写事务、恢复扫描与
///        孤儿 prune、单写者锁。
///
/// bundle 根下 `project.json`（实体事实源）与 `store.json`（引擎清单，本模块
/// 私有 schema）分治：实体字节永远只经 analysis_project.hpp 的 API 通行，旧版
/// 读者读 bundle 内实体照常工作。
///
/// 全文件共用的约束：
/// - 发布与提交都是 staged tmp + 单次换名：换名是唯一提交点；tmp/ 恒在
///   bundle 内，换名必须同卷才能原子；
/// - 清单整笔不可载（isManifestUnloadableKind）时拒绝换新清单；现存 section
///   文件按"只报告、永不自动 prune"的孤儿处理；
/// - 恢复扫描只读不改动；prune 只处理清单可载档的孤儿，执行前逐项重新
///   验证，证明不了安全就跳过；
/// - 单写者锁 store.lock 以句柄持有为生命线；持有者存活探测 fail-closed：
///   证明不了对方已死就不得动它的锁。

//-- bundle 常量----------------------------------------------------------------

/// @brief store.json kind 标记。与 project.json 的 "mjt-analysis-project"
///        互斥：把任一文件喂给对方的读者都拒载。
inline constexpr const char* kProjectStoreKind = "mjt-project-store";

/// @brief store.json 当前版本。不识别的版本整文件拒载；拒载的 bundle 按清单
///        不可载处理：现存 section 文件全部转孤儿，永不自动 prune。
inline constexpr ca::u32 kProjectStoreFileVersion = 1;

/// @brief 本引擎自述串（store.json 的 engine 字段；仅诊断用，读者不解释）。
inline constexpr const char* kProjectStoreEngine = "mbase-project-store/1";

/// @brief bundle 内文件/目录名。目录后缀 `.mjt-project` 是 CLI 层约定，引擎不
///        校验目录名。tmp/ 恒在 bundle 内：换名必须同卷才能原子。
inline constexpr const char* kProjectStoreEntityName      = "project.json";  ///< 实体事实源
inline constexpr const char* kProjectStoreManifestName    = "store.json";    ///< 引擎清单
inline constexpr const char* kProjectStoreLockName        = "store.lock";    ///< 单写者锁
inline constexpr const char* kProjectStoreSectionsDirName = "sections";      ///< section 内容文件
inline constexpr const char* kProjectStoreTmpDirName      = "tmp";           ///< 事务暂存区

/// @brief store.lock 的缺省 owner 自述串（acquireStoreLock 可传自定义串覆盖——
///        上层产品面用它写明开锁场景）。
inline constexpr const char* kProjectStoreLockOwnerDefault = "mjt project open";

//-- 错误模型-------------------------------------------------------------------

/// @brief ProjectStore 错误类别。
///
/// 类别与处置的对应关系：
/// - Open：store.json 缺失 / JSON 语法不可读 / root 非对象 / kind·版本不识别
///   / bundle 结构缺件——即"清单整体不可载"；
/// - Schema：manifest/section 元数据违约（含命名非法、未知条目字段、
///   duplicate-key、类型/形状错、depends 形状错）——同样整笔拒载：解析期
///   任一 Schema 错即整文件拒载、不留部分登记。因此与 Open **同权**计入
///   清单不可载判定（isManifestUnloadableKind）：现存 section 文件全部转
///   孤儿，只报告、永久保留、不自动删除；
/// - Section：section 内容损坏（size/hash 失配、文件缺失、行解析失败）；
/// - Io：文件系统失败（含换名重试耗尽；清单**读取**失败同样属 Io，且计入
///   清单不可载判定，见 isManifestUnloadableKind）；
/// - Lock：锁被持有。
enum class ProjectStoreErrorKind : ca::u8
{
    Open,    ///< 路径不存在/形态非法/kind·版本不识别/bundle 结构缺件
    Lock,    ///< 锁被活进程持有（消息含 owner pid 与 created_at），或锁内容不可
             ///< 解析、读不出时按活锁处理（fail-closed）
    Schema,  ///< manifest/section 元数据违约
    Section, ///< section 内容损坏：hash 失配/文件缺失/行解析失败
    Io,      ///< 文件系统失败
};

/// @brief 清单"整笔不可载"判定（降级触发面）：恢复扫描据此把现存文件降为
///        只报告的孤儿，manifest 事务据此拒绝提交。
///
/// 清单"整笔不可载" = Open ∪ 解析期 Schema 整笔拒载 ∪ Io 读取失败。
/// 把 Io 读取失败也计入，是因为两侧风险不对称：
/// - 把可载误判成不可载：后果只是收紧——现存文件按降级孤儿处理（只报告、
///   永不自动 prune）；清单事后恢复可载即一切如常，无数据损失；
/// - 把读不出当成可载：现存 section 文件会被定性为"本引擎半提交遗留"
///   （首次成功 flush 后可自动 prune）——而此刻清单字节根本没被读到，它
///   登记的可能正是本引擎不可重算乃至用户仅有的数据。宁可错判不可误
///   prune：与 PID 存活探测同一 fail-closed 句式——证明不了对方已死就不得
///   动它的锁；证明不了清单可载，就不得把 section 字节归入可自动删除的
///   那一类。
///
/// 适用面：本函数只对 store.json 的读取/解析结果判定（readStoreManifestFile /
/// parseStoreManifestText 返回的错误 kind）；其他场景的 Io（如提交期换名重试
/// 耗尽）不经过本判定，不因此获得降级语义。各消费点把错误 kind 原样上浮
/// 不吞并——合流的是处置政策，不改写错误类别（Open/Schema/Io 各自可辨）。
///
/// 判定为真时，任何写路径都不得换新清单：降级孤儿态下覆写 store.json 会把
/// 现存 section 文件重登记为"清单可载"场景的可 prune 孤儿。
inline bool isManifestUnloadableKind(ProjectStoreErrorKind kind)
{
    return kind == ProjectStoreErrorKind::Open || kind == ProjectStoreErrorKind::Schema ||
           kind == ProjectStoreErrorKind::Io;
}

/// @brief ProjectStore 诊断（形态对齐 AnalysisProjectError；错误消息自带
///        上下文：section 名、期望值 vs 实际值）。
struct ProjectStoreError
{
    ProjectStoreErrorKind kind = ProjectStoreErrorKind::Io;
    ca::str::Utf8String   message;
    ca::str::Utf8String   section;  ///< section 域错误时非空，否则空
};

/// ProjectStoreError 的构造面：`ProjectStoreDiag::make(kind, message)`。
using ProjectStoreDiag = util::BasicDiag<ProjectStoreError, ProjectStoreErrorKind>;

//-- section 清单条目模型-------------------------------------------------------

/// @brief section 内容格式。文件扩展名由 format 决定：
///        json → .json、jsonl → .jsonl、opaque → .bin。
enum class SectionFormat : ca::u8
{
    Json,   ///< 整文档型：单个 JSON 值，pretty 2 空格写出
    Jsonl,  ///< facts/事件型默认：每行一个 JSON 对象 + LF，末行必有换行
    Opaque, ///< 保留型：任意字节原样保存，引擎不解释内容
};

/// @brief section 对输入的依赖：{path, fingerprint} 从 project.json 的 inputs
///        拷贝而来。本模块只校验形状（两字段非空、path 不重复），不对照
///        project.json。
struct SectionDep
{
    ca::str::Utf8String path;         ///< 输入登记路径（非空）
    ca::str::Utf8String fingerprint;  ///< 生产时刻该 input 的登记指纹（非空）
};

/// @brief 台账引擎配置（store.json 顶层可选字段 ledger_config）。
///
/// 顶层可选键：旧读者忽略它，缺省 = 内置默认。结构内部宽松（未知键忽略、
/// 写出丢弃）——引擎私有调参，不值得为旧键拒载整个清单。值类型违约（bool
/// 字段放字符串等）仍按 Schema 拒载。
struct LedgerEngineConfig
{
    bool    autoCompact             = true;             ///< 自动压缩总开关
    ca::u64 compactMaxTransactions  = 256;              ///< 活动事务行数阈值
    ca::u64 compactMaxLedgerBytes   = 4 * 1024 * 1024;  ///< 台账行字节阈值
    ca::u64 compactMaxDistance      = 512;              ///< 距上次压缩的事务距离阈值
    ca::u64 minUndoDepth            = 64;               ///< 自动压缩承诺保留的 undo 深度
};

/// @brief store.json sections[] 条目。
///
/// 字段集严格：解析期未知字段即整文件拒载（引擎自产封闭记录，严格性当场
/// 抓住 writer bug）；新增条目字段必须升 store 主版本。
struct StoreSectionEntry
{
    ca::str::Utf8String name;              ///< 命名语法见 validateSectionName，bundle 内唯一
    SectionFormat       format = SectionFormat::Jsonl;
    ca::str::Utf8String formatTag;         ///< 清单原载 format 串（收容场景原样回写）
    bool                formatRetained = false;  ///< true = format 值本引擎不识别，按 opaque 收容
    ca::u32             sectionVersion = 1;      ///< 生产者私有版本，≥ 1（引擎只校验取值范围）
    ca::str::Utf8String contentHash;              ///< "sha256:" + 64 hex，对 section 文件精确字节
    ca::u64             byteSize = 0;             ///< 同一字节口径的长度
    bool                hasRecordCount = false;   ///< jsonl 必有；json/opaque 禁止；收容条目透传
    ca::u64             recordCount = 0;          ///< 仅 jsonl 语义有效
    std::optional<ca::str::Utf8String> profile;   ///< 对内容有影响的构建选项串（引擎不解释
                                                  ///< 语义）。空串归一化为不携带：解析期
                                                  ///< `"profile": ""` 视同未设置，写出期不携带该键
    std::vector<SectionDep> depends;              ///< 可空；写出按 path 字典序
    ca::str::Utf8String producedBy;               ///< 生产者自述串（非空）
    ca::str::Utf8String createdAt;                ///< ISO-8601 串（格式引擎不校验，非空）
    ca::str::Utf8String updatedAt;                ///< 同上
};

/// @brief store.json 清单。
///
/// 演进规则：顶层字段只增不删不改义，读者**忽略**未知顶层字段；重复键一律
/// 拒载。diagnostics 是解析期非致命发现的**报告通道**（未知 format 收容等），
/// 不属于清单内容、不参与写出。
struct StoreManifest
{
    ca::u32                        version = kProjectStoreFileVersion;
    ca::str::Utf8String            engine;      ///< 产出引擎自述串（仅诊断用）。空串归一化
                                                ///< 为不携带：解析期 `"engine": ""` 视同未设置，
                                                ///< 写出期不携带该键
    std::optional<LedgerEngineConfig> ledgerConfig;  ///< 台账引擎配置（顶层可选字段；
                                                ///< 未设置 = 内置默认）
    std::vector<StoreSectionEntry> sections;    ///< 解析期按原载顺序；写出按 name 字典序
    std::vector<ca::str::Utf8String> diagnostics;  ///< 解析期非致命发现（未知 format 收容等）
};

//-- section 命名校验-----------------------------------------------------------

/// @brief 校验 section 名（文件名的唯一来源）。
///
/// 语法 `^[a-z0-9][a-z0-9._-]{0,63}$` 且不以 '.' 结尾（Windows 尾点陷阱）；
/// 首个 '.' 之前的段不得为 Windows 保留设备名 {con, prn, aux, nul,
/// com1..com9, lpt1..lpt9}（大小写不敏感）。非法名返回 Schema 错
/// （section 域错误，error.section = 该名），**不静默改写**。
ca::Result<void, ProjectStoreError> validateSectionName(const ca::str::Utf8StringRef& name);

/// @brief format → 文件扩展名（含 '.'）：.json / .jsonl / .bin。
const char* sectionFileExtension(SectionFormat format);

/// @brief section 文件名：`<name>.<ext>`（sections/ 目录内一层）。
ca::str::Utf8String sectionFileName(const ca::str::Utf8StringRef& name, SectionFormat format);

//-- 路径判别与目录骨架---------------------------------------------------------

/// @brief 存储路径形态判别。
enum class StorePathKind : ca::u8
{
    Missing,   ///< 不存在
    Directory, ///< 目录（bundle 形态）
    BareFile,  ///< 普通文件（裸工程文件形态）
    Other,     ///< 存在但既非目录也非普通文件（符号链接等，拒绝）
};

/// @brief 判别路径形态（error_code 重载，不抛异常）。
StorePathKind classifyStorePath(const ca::str::Utf8StringRef& path);

/// @brief 新建 bundle 目录骨架（目录骨架本身不带锁：单写者锁由调用方另行经
///        acquireStoreLock 持有）。
///
/// 前置：目录不存在，或存在且为空（非空即 Open 错，消息含首个现存条目）。
/// 成功后布局：sections/、tmp/ 目录 + store.json（空清单，确定性字节）+
/// project.json（空实体，字节 = writeAnalysisProjectText 产出）。初始两文件
/// 走 plain 写：目录全新为空，没有旧内容可破坏；不用 atomic_write_text，以免
/// 其同目录临时文件残留于 bundle 根、游离在恢复扫描之外。
ca::Result<void, ProjectStoreError> createBundleSkeleton(const ca::str::Utf8StringRef& dir);

//-- store.json 严格解析与确定性写出--------------------------------------------

/// @brief 严格解析 store.json 文本。
///
/// 规则：
/// - kind 必须 "mjt-project-store"、version 必须识别——不识别整文件拒载
///   （Open kind，双向喂错文件都拒载）；
/// - 顶层未知字段**忽略**（加法演进）；条目未知字段**拒载**（Schema）；
///   重复键（任意层、含未知键重复）一律拒载；
/// - `format` 值不识别 → 该 section 按 opaque 收容保留：format=Opaque +
///   formatRetained，原载串存 formatTag 供原样回写（只保留不解释），
///   并记入 diagnostics，**不拒载**；
/// - `record_count`：jsonl 必有；json/opaque 禁止（出现即 Schema 拒载）；
///   收容条目（未知 format）允许出现并透传——收容的立场是"无法解释的字节
///   只保留不删除"，整文件拒载会让新版引擎的清单整笔不可载、现存 section
///   文件全部沦为只报告的孤儿；
/// - 解析不留部分登记：任一 Schema 错误即整文件拒载。
ca::Result<StoreManifest, ProjectStoreError> parseStoreManifestText(
    const ca::str::Utf8StringRef& text);

/// @brief 从 bundle 目录读取并解析 store.json（`<dir>/store.json`）。
/// 缺失/不可读 → Open/Io 错，消息含路径。
ca::Result<StoreManifest, ProjectStoreError> readStoreManifestFile(
    const ca::str::Utf8StringRef& bundleDir);

/// @brief 确定性写出 store.json 文本（pretty、2 空格缩进，键序固定为
///        version/kind/engine/ledger_config/sections；sections 按 name 字典序、
///        条目键序固定、depends 按 path 字典序；同状态任意操作序输出逐字节
///        一致）。ledger_config 仅在已设置时携带。
///
/// 写出前校验（Schema 错）：version 必须为当前版本、条目名合法且唯一、
/// content_hash 形状、record_count 与 format 的相容规则同解析、produced_by/
/// created_at/updated_at 非空。diagnostics 不写出。
ca::Result<ca::str::Utf8String, ProjectStoreError> writeStoreManifestText(
    const StoreManifest& manifest);

/// @brief 精确字节 SHA-256 → "sha256:" + 64 hex 小写（content_hash 统一口径；
///        台账引擎的条目/容器 digest 与清单校验共用此形）。
ca::str::Utf8String sectionContentHash(const ca::u8* data, ca::usize size);

/// @brief RFC 3339 UTC 时间戳（created_at/updated_at 等人读上下文的统一产出；
///        仅诊断用，语义不建在时间上）。
std::string rfc3339UtcNow();

//-- section 内容读写原语-------------------------------------------------------
//
// 本节是单 section 的可靠读写原语：原子写（staged tmp + 换名）与读取校验
// （先 size 后 hash → Damaged 判定材料）。store.json manifest 的事务提交
// 见下方 commitStoreManifestTransaction（复用本节原语、不重写）；恢复扫描
// （scanBundleRecovery，文末）在本组原语之上组装。

/// @brief section 原子写的双登记字段：对发布到 sections/ 的**精确字节**
///        （含末尾 LF）算出，供清单条目登记（commitStoreManifestTransaction
///        写入 store.json，verifySectionBytes 读回校验）。hash 与 size 双登记
///        使截断/追加都能检出。
struct SectionWriteResult
{
    ca::str::Utf8String contentHash; ///< "sha256:" + 64 hex（小写），精确字节 SHA-256
    ca::u64             byteSize = 0; ///< 同一字节口径的长度
};

/// @brief 单 section 原子写。
///
/// 字节**原样**写入 `tmp/txn-<pid>-<mono>/sections/<name>.<ext>`（staged，
/// 恒在 bundle 内：换名必须同卷才能原子）→ 单次换名到
/// `sections/<name>.<ext>`（唯一提交点；Windows 撞读者句柄时重试 3 次 ×
/// 50ms，耗尽 = Io）→ 清扫本次 txn。换名成功前旧字节完好、磁盘无残迹；
/// 换名成功后新字节整体可见（读者要么旧字节要么新字节）。
///
/// - 字节透传：不做任何编码/序列化变换——jsonl 的紧凑记录与末行 LF、json
///   的 pretty 2 空格由生产者在字节构造期保证；同字节重复写幂等（逐字节
///   覆盖）。
/// - 非法名在任何触盘动作之前拒绝（Schema，零残迹）。
/// - 成功返回双登记字段；manifest 登记归 commitStoreManifestTransaction
///   （本原语不触 store.json）。
/// - record_count 不在此计算：它是记录层语义（jsonl 行数），由调用方按记录
///   口径产出。
ca::Result<SectionWriteResult, ProjectStoreError> writeSectionBytes(
    const ca::str::Utf8StringRef& bundleDir, const ca::str::Utf8StringRef& name,
    SectionFormat format, const ca::u8* data, ca::usize size);

/// @brief section 文本字节便捷重载（json/jsonl 等文本内容的常规入口；
///        opaque 二进制请用指针重载——Utf8StringRef 构造会校验 UTF-8）。
ca::Result<SectionWriteResult, ProjectStoreError> writeSectionBytes(
    const ca::str::Utf8StringRef& bundleDir, const ca::str::Utf8StringRef& name,
    SectionFormat format, const ca::str::Utf8StringRef& bytes);

/// @brief section 内容校验原语（**先验 byte_size 再验 content_hash**；Damaged
///        判定材料；完整恢复扫描见文末 scanBundleRecovery）。
///
/// 预期值取自清单条目。文件缺失同样按损坏口径报 `Section` 错（删除墓碑
/// 中途/替换型半提交与真损坏同落"文件缺失/hash 失配 → Damaged"一条
/// 路径）。失配消息自带期望 vs 实际（hash 失配含期望/实际 hash 前缀）。
/// Ok = 精确字节与登记一致。
ca::Result<void, ProjectStoreError> verifySectionBytes(const ca::str::Utf8StringRef& bundleDir,
                                                       const StoreSectionEntry& entry);

/// @brief 读 section 精确字节：单次读入后校验（先 size 后 hash），通过即原样
///        返回；失配报 `Section` 错（消息同 verifySectionBytes）。不持久持句柄
///        （读者短句柄，避免挡住写者换名）。
ca::Result<ca::str::Utf8String, ProjectStoreError> readSectionBytes(
    const ca::str::Utf8StringRef& bundleDir, const StoreSectionEntry& entry);

//-- store.json manifest 事务---------------------------------------------------
//
// sections/ 的字节发布归 writeSectionBytes（不重写只复用）；本节把与之
// 一致的清单登记以事务语义提交：读-改-写、staged tmp + 单次换名 + 重试。
// 恢复扫描（scanBundleRecovery，见文末）只盘点、不代行任何动作：flush 后
// 孤儿 prune 由 pruneOrphanSections 执行；他人或此前中断遗留的 txn 目录只有
// 盘点上报，没有清扫动作。

/// @brief manifest 事务的变更集（读-改-写的"改"；commitStoreManifestTransaction
///        的输入）。
///
/// - upserts：写即替换——名字已登记则整体替换该条目，未登记则追加。
///   content_hash/byte_size 必须来自 writeSectionBytes 的 SectionWriteResult
///   （同字节发布在先）；提交前事务按"先 size 后 hash"对发布文件逐笔复核，
///   失配/缺失 = Damaged，当场拦截——清单是引擎自产封闭记录，writer bug 在
///   flush 当场抓住，不拖到日后的恢复扫描才暴露。
/// - formatRetained 条目（清单载有不识别 format 的收容段）**不可 upsert
///   覆写**（可整体删除但不可改写）——先显式 remove，再另行登记新段。
/// - removals：墓碑——提交时删 `sections/<name>.<ext>` 文件 + 删清单条目；
///   对当前清单不存在的名字报 Schema 错；与 upserts 同名相交 = Schema
///   （一笔事务内又删又写，语义矛盾）。
/// - created_at/updated_at 语义归生产者：upsert 是整体替换，替换时时间戳由
///   调用方给定（本事务不做继承）。
struct StoreManifestMutation
{
    std::vector<StoreSectionEntry>   upserts;  ///< 新增/替换条目（写即替换）
    std::vector<ca::str::Utf8String> removals; ///< 删除墓碑名
};

/// @brief store.json 读-改-写事务。
///
/// 序列（txn 目录命名、同卷约束、重试与自清扫同 writeSectionBytes）：
///
/// 1. **读**当前清单：isManifestUnloadableKind 为真（Open ∪ 解析期 Schema 整笔
///    拒载 ∪ Io 读取失败）即**拒绝事务**。降级孤儿态下绝不换新清单：若在该
///    状态覆写 store.json，现存 section 文件会被新清单重登记为"清单可载"场景
///    的可 prune 孤儿，绕开"清单不可载的孤儿永不自动 prune"。错误 kind 原样
///    上浮（合流的是处置政策，不吞并类别）。拒绝时 store.json 原字节不动、
///    零触盘。
/// 2. **校验面**（零触盘）：变更集自洽（upserts 内名字不重复、墓碑必须已
///    登记、收容段不可覆写）+ upsert 与发布字节逐笔复核（先 size 后 hash）。
/// 3. **删除墓碑文件**（先删文件后提清单）：中途崩溃落"文件已删、条目未提
///    → Damaged"路径（条目保留、可重写恢复），不会制造清单外可 prune 孤儿。
///    删除幂等（文件已缺 = 此前中断/损坏形态，视为已删——Damaged 段的显式
///    删除是合法的恢复路径）；删除失败 = Io，中止于清单提交之前（旧清单
///    完好）。
/// 4. **应用变更** → writeStoreManifestText 全量确定性写出（写出前校验失败
///    同样零触盘）。
/// 5. **提交**：staged `tmp/txn-<pid>-<mono>/store.json` → 单次换名到 bundle
///    根（唯一提交点；撞读者句柄重试 3 次 × 50ms，耗尽 = Io；重试 = 清扫本次
///    txn 后重跑全序列，同字节幂等，staged 残留不作为重试依据）→ 自清扫本次
///    txn（他人/此前中断的残留由 scanBundleRecovery 盘点上报，不代清）。
///    bundle 根不走 atomic_write_text：其同目录临时残留游离于恢复扫描之外。
///
/// 幂等：无变更时同状态重写逐字节一致；成功返回提交后的清单（含解析期
/// diagnostics，仅供诊断、不参与写出）。
ca::Result<StoreManifest, ProjectStoreError> commitStoreManifestTransaction(
    const ca::str::Utf8StringRef& bundleDir, const StoreManifestMutation& mutation);

//-- 恢复扫描-------------------------------------------------------------------
//
// 对 bundle 的 sections/ + store.json + tmp/ 做只读盘点，产出分类账：每份
// section 文件归入 Ok（清单已登记且校验通过）/ Damaged（清单已登记但
// size/hash 失配、文件缺失或读失败）/ Orphan（sections/ 现存、清单无）；孤儿
// 再按清单可载性分两档：清单可载场景的孤儿 = 本引擎半提交遗留（首次成功
// flush 后 prune）；清单不可载场景的孤儿 = 只报告、永久保留，没有任何自动
// prune 路径。
//
// 恢复动作语义：扫描只报告不改动——txn 残留的清扫不在本扫描内；flush 后
// prune 由 pruneOrphanSections（文末）执行；Damaged 段的恢复 = 同名重写
// （writeSectionBytes + 清单 upsert）。本扫描不代行任何一个。

/// @brief 孤儿处置政策（两档；恢复扫描只定政策，不执行动作）。
///
/// 行状态由报告结构本身承载：登记且校验通过 = okSections 行、登记而失配 =
/// damagedSections 行、清单不认 = orphans 行。
enum class OrphanPrunePolicy : ca::u8
{
    AfterFirstFlush, ///< 清单可载场景的孤儿：本引擎半提交遗留，首次成功
                     ///< flush 后 prune——全引擎的自动 prune 仅限此档
    Never,           ///< 清单不可载场景的孤儿：只报告、永久保留，没有任何
                     ///< 自动 prune 路径
};

/// @brief 清单载入态（恢复扫描的分流依据；口径 = isManifestUnloadableKind：
///        Open/Schema/Io 全落 Unloadable）。
enum class ManifestLoadState : ca::u8
{
    Loadable,   ///< store.json 载入成功（含收容诊断）；清单外文件属 AfterFirstFlush 档
    Unloadable, ///< store.json 缺失/拒载/读取失败：sections/ 现存
                ///< 文件全部转孤儿且 prunePolicy 恒 Never
};

/// @brief 孤儿行：sections/ 现存而清单不认的文件。
struct StoreOrphanRow
{
    ca::str::Utf8String fileName; ///< sections/ 下的文件名（含扩展名）
    OrphanPrunePolicy   prunePolicy = OrphanPrunePolicy::Never;
    ///< AfterFirstFlush 仅当 manifestState == Loadable；Unloadable 时恒 Never。
};

/// @brief 恢复扫描报告（分类账；纯只读产出，扫描零触盘）。
///
/// 行覆盖完备性：sections/ 下每份普通文件恰有一行——登记面（okSections ∪
/// damagedSections，行 = 清单条目）或孤儿面（orphans，行 = 文件名）；目录/
/// 符号链接等非普通文件不建行、记 diagnostics。各行均按字典序（Ok/Damaged
/// 按 section 名、孤儿/txn 按文件名）——同状态重扫逐字段一致。
struct StoreRecoveryReport
{
    ManifestLoadState manifestState = ManifestLoadState::Unloadable;
    ///< Unloadable 时 manifestError 原样携带（kind 不改写：Open/Schema/Io
    ///< 各自上浮；合流的是处置政策，不吞并错误类别）。
    ProjectStoreError manifestError; ///< Loadable 时为空构造

    std::vector<StoreSectionEntry> okSections;      ///< 校验通过（清单条目原样）
    std::vector<StoreSectionEntry> damagedSections; ///< 失配/缺失（条目保留）
    std::vector<ProjectStoreError> damagedReasons;
    ///< 与 damagedSections 一一对应（含期望 vs 实际）；登记文件的 Io 读失败
    ///< 同样归 Damaged 行（宁可错报不可漏报）。

    std::vector<StoreOrphanRow> orphans; ///< sections/ 清单外文件（文件名字典序）

    std::vector<ca::str::Utf8String> txnResidues;
    ///< tmp/ 下 `txn-*` 残留目录名（字典序；只盘点不清扫）。tmp/ 下非 txn-*
    ///< 条目记 diagnostics（布局之外，扫描不触碰）。

    std::vector<ca::str::Utf8String> diagnostics;
    ///< 恢复发现 + 解析期收容诊断汇流（人类可读，逐行自足）。这些发现只进
    ///< 报告、不令扫描失败。
};

/// @brief 恢复扫描：sections/ + store.json + tmp/ 全量盘点 → 分类账。
///
/// 只读：任何路径不写、不删、不改（含 tmp/ 残留与清单不可载场景的孤儿）；
/// 不触 store.lock（锁原语 = acquireStoreLock，扫描与锁互不越界）；
/// project.json 不在盘点面（实体字节只经 analysis_project.hpp 的 API 通行）。
/// 分类口径：
/// - **Loadable**：逐条目按"先 size 后 hash"对发布文件校验 → Ok/Damaged；
///   现存文件不匹配任何登记文件名 → Orphan（AfterFirstFlush）。收容条目
///   （format 值不识别）按 `<name>.` 词根匹配现存文件（Windows 大小写不
///   敏感，POSIX 保持敏感）——新引擎的未知扩展名文件永不因本引擎不识扩展
///   名而落入 prune 档；词根多匹配时首行受验、其余按 Never 孤儿上报。
/// - **Unloadable**（缺失/拒载/读取失败）：现存文件全部转孤儿且恒 Never；
///   不做条目重建（section_version/depends/produced_by 不可信重建，宁孤儿
///   不误报）。
/// - 失败面：仅 sections/（或 tmp/）目录不可枚举 = Io 整笔失败（分类账做
///   不出来才失败）；其余发现一律进报告不失败。
ca::Result<StoreRecoveryReport, ProjectStoreError> scanBundleRecovery(
    const ca::str::Utf8StringRef& bundleDir);

//-- flush 后孤儿 prune---------------------------------------------------------
//
// "首次成功 flush 后可自动 prune"的动作原语：输入 = 恢复扫描分类账
// （scanBundleRecovery 的产出），工作清单 = 其中 prunePolicy ==
// AfterFirstFlush 的孤儿行（全引擎自动 prune 仅限此档）。调用方在首次成功
// flush 之后调用。
//
// 现扫现验：工作清单是扫描时刻的快照，扫描到执行之间磁盘与清单都可能变化
// （清单恢复、他人登记、权限边界漂移），工作清单里可能出现登记文件。因此
// 执行时对每个候选路径重新验证当前状态，任何一环证明不了安全即跳过并诊断
// （诊断带路径与原因），不删除未经验证的文件：
//   1. 清单现读：store.json 此刻载入失败（isManifestUnloadableKind）→ 全部
//      跳过——清单读不出来，就没有任何可证明可删的东西；
//   2. 认领现验：候选此刻被当前清单认领（登记名 / 收容词根；Windows 大小写
//      不敏感，POSIX 保持敏感）→ 跳过（登记字节永不该自动删）；
//   3. 路径现验：已缺 = 幂等（"文件已缺视为已删"，诊断注明）；存在性检查
//      失败 = 跳过；非普通文件 = 跳过不触碰；可读验证失败（只读句柄探针
//      打不开）= 跳过；
//   4. 删除动作：remove 的 ec 上浮为跳过诊断，文件原样保留。
// Never 档零触碰：Never 行根本不进工作清单——不 stat、不诊断、不提及
// （清单不可载场景的孤儿恒不 prune）。锁互不越界：本原语唯一可删除的是
// sections/ 下的候选文件，store.lock 永不在工作清单。

/// @brief 单次孤儿 prune 的执行报告（pruned/skipped 均按文件名字典序）。
struct StorePruneReport
{
    std::vector<ca::str::Utf8String> pruned;
    ///< 已删除（含"已缺 = 幂等视为已删"形态，诊断逐笔注明）。

    std::vector<ca::str::Utf8String> skipped;
    ///< 跳过：现认领命中 / 存在性或可读验证失败 / 删除失败（路径 + 原因见
    ///< diagnostics）。Never 档不产生任何行。

    std::vector<ca::str::Utf8String> diagnostics;
    ///< 每笔跳过/幂等事实的人读行（路径 + 原因，逐条自足）；干净删除不产生
    ///< 诊断（事实面即 pruned 行）。
};

/// @brief flush 后孤儿 prune（动作语义见上方块注）。
///
/// 纯动作面：report 只读消费（本原语不改动输入报告）；全程零整体失败态——
/// 每个发现都在返回的报告内带路径与原因，不外抛不吞错。工作清单为空时零
/// 动作返回（连 sections/ 的存在性都不探测）。
StorePruneReport pruneOrphanSections(const ca::str::Utf8StringRef& bundleDir,
                                     const StoreRecoveryReport& report);

//-- 单写者锁-------------------------------------------------------------------
//
// store.lock 的获取/探测/接管/抢占（stealLock）。锁以**句柄持有**为生命线：
// 独占创建 → 写内容 → fflush → 句柄持有到 close；Windows 上该独占句柄同时
// 阻止他人删除锁文件——活持有者的锁删不掉、同路径独占创建必败，构成 PID
// 探测之外的硬防线。锁与恢复扫描、孤儿 prune 互不越界：锁路径唯一可删除的
// 文件是 store.lock 本身，恢复扫描/孤儿两档/txn 盘点一概不触。
//
// 上层打开态以 acquireStoreLock 为锁接管点：打开成功 = 持有 StoreLock，锁随
// 对象生存、close/析构释放；获取失败不留任何句柄。
//
// 已知边界：PID 复用是残余风险，由 stealLock 人工兜底；存活判定只看 PID，
// 不引入时间戳/启动时间启发式。

/// @brief 锁接管选项。
struct StoreLockOptions
{
    bool stealLock = false; ///< true = 跳过 PID 存活探测，直接删旧锁重试独占创建
                            ///< 恰好一次（人工决策出口：用户明知对端活着仍要
                            ///< 强开）；抢占事实记入锁诊断。
};

/// @brief store.lock 的持有句柄（move-only RAII；构造即已持锁，唯一合法
///        入口是 acquireStoreLock）。
///
/// 释放语义（析构 / release() 等价）：
/// - POSIX 删除前 fstat/stat inode 比对核验属主（名字已被并发 stealLock 抢
///   占者换成新 inode 时绝不删，与 Windows 内容比对对称），核验通过先删名
///   后关句柄（unlink 语义：名字消失后竞争者的独占创建落成新 inode，本句
///   柄 close 只释放旧 inode）；
/// - Windows 先关句柄再删文件（自身独占句柄在持期间阻止删除），删除前重读
///   锁内容与本人写入字节逐字节比对，不是本人的字节绝不删——防 close→remove
///   窗口内 stealLock 抢占者的新锁被误删。
/// 释放期异常一律转锁诊断（diagnostics()），不外抛（析构纪律）；锁路径任何
/// 获取期失败不吞错误、原样上浮（acquireStoreLock 的 Result）。
class StoreLock
{
public:
    ~StoreLock();
    StoreLock(StoreLock&& other) noexcept;
    StoreLock& operator=(StoreLock&& other) noexcept;
    StoreLock(const StoreLock&)            = delete;
    StoreLock& operator=(const StoreLock&) = delete;

    /// 是否仍持锁（move 出源后的源对象为 false；release 后为 false）。
    bool holdsLock() const noexcept { return handle_ != nullptr; }

    /// 锁文件路径（诊断用）。
    const ca::str::Utf8String& lockFilePath() const { return lockFilePath_; }

    /// 锁诊断（非致命事实的报告通道，形态同 StoreManifest::diagnostics；
    /// 人类可读、逐条自足）：死锁接管事实、stealLock 抢占事实与释放期异常。
    /// 纯获取（无接管）成功时为空。
    const std::vector<ca::str::Utf8String>& diagnostics() const { return diagnostics_; }

    /// 释放锁（幂等；析构等价调用）。POSIX inode 比对核验后先删名后关句柄；
    /// Windows 先关句柄、内容比对后删文件（类注）。
    void release();

private:
    friend ca::Result<StoreLock, ProjectStoreError> acquireStoreLock(
        const ca::str::Utf8StringRef& bundleDir, const StoreLockOptions& options,
        const char* owner);

    StoreLock() = default;

    std::FILE*                       handle_ = nullptr; ///< 持有期生命线
    ca::str::Utf8String              lockFilePath_;
    ca::str::Utf8String              writtenContent_; ///< 本人写入的精确字节（释放期比对）
    std::vector<ca::str::Utf8String> diagnostics_;
};

/// @brief 获取 bundle 的单写者锁。
///
/// 锁文件 `<bundle>/store.lock`，内容单行 JSON
/// `{"pid":<pid>,"created_at":"<RFC3339 UTC>","owner":"<owner>"}`。获取序：
/// 独占创建（CRT 打开模式 `"wbx"` 的 O_EXCL 语义）→ 写内容 → fflush →
/// 句柄持有到 close。
///
/// 失败路径：
/// - 已存在 → 读出 owner → PID 存活探测：**活** = `Lock` 错（消息含
///   pid/created_at/owner）；**死** = 接管：删旧锁文件后重试独占创建**恰好
///   一次**（不循环）——再失败 = 抢锁竞态输，返回 `Lock` 且消息**重读当前
///   锁文件**报新赢家；删旧失败 = `Io`（fail-closed，不做破坏性绕过）。
/// - 锁内容不可解析/读不出 = 按活锁 fail-closed：`Lock` 错注明 unparseable
///   并指路 stealLock；**禁止**把读不出 owner 的锁当作死锁自动接管（独占
///   创建成功与内容写完之间的崩溃窗会留下空/半截 lock 文件）。
/// - `options.stealLock = true` → 跳过探测（含不可解析/读不出的拒绝）直接
///   删旧锁重试一次，成功后的锁诊断**必须**记录抢占事实（旧 owner 全文，
///   读不出则注明）。
/// - 非 EEXIST 的创建失败 = `Io`（真实文件系统失败，不删任何东西）。
///
/// owner：锁的自述串（缺省 kProjectStoreLockOwnerDefault），仅诊断用。
/// 同进程二次获取同 bundle 同样被拒（自身 pid 探测为活）——单线程纪律下这
/// 就是重复 open 的正确失败面。
ca::Result<StoreLock, ProjectStoreError> acquireStoreLock(
    const ca::str::Utf8StringRef& bundleDir, const StoreLockOptions& options = {},
    const char* owner = kProjectStoreLockOwnerDefault);

/// @brief PID 存活探测（判定旧锁是否可接管；fail-closed）。
///
/// 返回 true = 活（或**证明不了死**）；false = 证明已死。Windows：
/// OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION) + GetExitCodeProcess，**仅**
/// ERROR_INVALID_PARAMETER 证明 pid 已死，其余失败（含 ACCESS_DENIED 保护
/// 进程）一律按活——证明不了死就不得动它的锁；pid ≤ 0 或超出 Windows pid
/// 空间（DWORD）判死（不可能是真 pid）。POSIX：kill(pid, 0)——ESRCH = 死，
/// 其余（含 EPERM 活但无权限、其他瞬时错误）一律活。PID 复用是残余风险，
/// 由 stealLock 人工兜底。
bool storeLockPidAlive(ca::i64 pid);

}   // namespace mjbase::project

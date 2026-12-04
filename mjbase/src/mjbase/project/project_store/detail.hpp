/// @file
/// @brief project_store 各实现文件共用的内部助手。
///        只在 project_store/ 的实现文件里包含。

#pragma once

#include <filesystem>
#include <string>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/utf8_text.hpp"

namespace mjbase::project::store_detail {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;

/// @brief 不归属任何 section 的错误。
constexpr auto makeError = &ProjectStoreDiag::make;

/// 系统错误文案的 UTF-8 安全化（错误消息构造**不得抛**——全库 Result 纪律）。
///
/// std::error_code::message() 的编码跟随系统 ANSI 代码页（中文 Windows =
/// GBK），直塞 Utf8String::from_data 会因严格 UTF-8 校验抛异常（换名撞句柄
/// 的 ec 文案在中文系统上就不是合法 UTF-8）。策略：纯 ASCII 原样；非 ASCII
/// 在 Windows 走 CP_ACP→UTF-8（CharsetConverter 内置表，无 iconv 依赖），
/// 转换失败/其他平台逐字节折叠为 '?'——诊断定位靠消息里的路径与重试计数，
/// 不依赖这段尾巴。
std::string utf8SafeSystemText(const std::string& raw);

/// section 域错误：error.section 非空。
ProjectStoreError makeSectionError(ProjectStoreErrorKind kind, const Utf8StringRef& section,
                                   const std::string& message);

/// 清单条目定位前缀："sections[2]: "。DOM 无行号；清单由工具写出、JSON 语法
/// 错误本身已带行号，schema 定位到条目序号即可。
std::string atEntry(ca::usize index);

/// content_hash 形状判定："sha256:" + 64 位十六进制。
bool isValidContentHash(const std::string& hash);

/// content_hash 形状不符时的 Schema 错误。
ProjectStoreError badContentHashError(const std::string& context, const std::string& hash);

/// @brief UTF-8 路径转 std::filesystem::path。
std::filesystem::path nativePath(const std::string& path);

/// 当前进程 pid（txn 目录名 `txn-<pid>-<mono>` 的组成部分，无 uuid 依赖）。
unsigned long currentPid();

/// hash 诊断前缀（失配消息含期望/实际 hash 前缀，不全量铺开）。
std::string hashPrefix(const Utf8StringRef& hash);

/// 公开 `sectionContentHash` 的短名引用（同口径）。
Utf8String sha256HexOf(const ca::u8* data, ca::usize size);

/// 提交换名：撞 Windows 读者句柄时重试 3 次 × 50ms 退避，耗尽 = Io。
/// `what` 供错误消息命名提交对象（section 文件 / store manifest），重试
/// 口径全引擎一处（section 写入与 manifest 事务共用本函数）。
ca::Result<void, ProjectStoreError> renameWithRetry(const std::string& from,
                                                    const std::string& to, const char* what);

/// 读入 + 校验公共主体：先验 byte_size 再验 content_hash；单次读入、不持久
/// 持句柄。显式文件名变体：常规路径按清单条目 format→ext 映射定文件名；
/// 恢复扫描对收容条目（format 值不识别）按词根匹配到的实际文件名校验——
/// 收容段的真实扩展名本引擎不识别，不能拿自身映射找文件。
ca::Result<Utf8String, ProjectStoreError> readVerifiedSectionAt(const std::string& bundleDir,
                                                                const StoreSectionEntry& entry,
                                                                const std::string& fileName);

/// 条目深拷贝（实体串 move-only，Utf8String 拷贝赋值已删除；事务以 const&
/// 接变更集、不消费调用方状态——flush 重试语义要求同一变更集可整笔重放）。
StoreSectionEntry cloneEntry(const StoreSectionEntry& entry);

}   // namespace mjbase::project::store_detail

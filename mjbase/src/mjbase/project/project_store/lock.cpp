/// @file
/// @brief 单写者锁：锁文件内容、持有者解析、平台锁语义与 StoreLock 生命周期。

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"
#include "libca/json/json_reader.hpp"
#include "libca/json/json_value.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

// 平台头最后：Windows SDK 的 WinBase.h 定义 CREATE_NEW 等宏，会撞 libca
// file_util.hpp 的 FileMode 常量名——所有用到这些名字的头必须先于本块。
#ifdef _WIN32
#include <share.h>   // _SH_DENYNO（锁文件共享模式，见 readLockBytes）
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace mjbase::project {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

/// owner 串的最小 JSON 转义（引号/反斜杠/控制字符）——owner 是调用方给定串，
/// 不得能破坏锁文件的单行 JSON 形状。
std::string jsonEscape(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (const char c : raw) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            }
            else {
                out += c;
            }
        }
    }
    return out;
}

std::string lockFilePathOf(const std::string& bundleDir)
{
    return ca::fs::PathUtil::join(bundleDir, kProjectStoreLockName);
}

/// 锁文件内容（单行 JSON：pid/created_at/owner；尾随 LF 供 POSIX 文本工具
/// 友好，读取方容忍）。
std::string buildLockContent(ca::i64 pid, const std::string& createdAt, const std::string& owner)
{
    return "{\"pid\":" + std::to_string(pid) + ",\"created_at\":\"" + jsonEscape(createdAt) +
           "\",\"owner\":\"" + jsonEscape(owner) + "\"}\n";
}

/// 读锁文件字节（失败 = 无值；调用方按各自路径裁决，不在此吞错）。
///
/// Windows 锁文件在持有期由写句柄打开（tryCreateLock 的 _SH_DENYNO）；libca
/// 的读路径用 CRT 默认共享模式打开，会撞已存在的写句柄（sharing violation，
/// EACCES）——二次获取读 owner 与释放前内容复核都会误判"读不出"。锁域读
/// 显式 _SH_DENYNO，与持有者的共享模式对称；POSIX 无此限制。
std::optional<std::string> readLockBytes(const std::string& path)
{
#ifdef _WIN32
    std::FILE* handle = ::_wfsopen(nativePath(path).c_str(), L"rb", _SH_DENYNO);
    if (handle == nullptr) return std::nullopt;
    std::string bytes;
    char        chunk[4096];
    for (std::size_t n = 0; (n = std::fread(chunk, 1, sizeof(chunk), handle)) > 0;) {
        bytes.append(chunk, n);
    }
    const bool failed = std::ferror(handle) != 0;
    std::fclose(handle);
    if (failed) return std::nullopt;
    return bytes;
#else
    auto content = ca::fs::FileUtil::read_all_bytes(path);
    if (content.is_err()) return std::nullopt;
    auto bytes = std::move(content).unwrap();
    return std::string(reinterpret_cast<const char*>(bytes.as_ptr()),
                       static_cast<std::size_t>(bytes.len()));
#endif
}

/// 锁 owner 记录（store.lock 的解析产物：pid/created_at/owner 三字段）。
struct LockOwnerRecord
{
    ca::i64     pid       = 0;
    std::string createdAt;
    std::string owner;
    bool        valid = false; ///< 三字段齐备且形状合法
};

/// 解析锁 owner（fail-closed 口径）：pid 必须是正整数、created_at/
/// owner 必须是非空字符串——任一不备即 invalid（"读不出 owner 的锁"禁止自动
/// 接管）。未知键忽略（演进宽容），重复键 invalid（同 ca::json 解析纪律）。
LockOwnerRecord parseLockOwner(const std::string& bytes)
{
    LockOwnerRecord record;
    auto document = ca::json::JsonReader::read(Utf8StringRef::from_string_view(
        std::string_view(bytes.data(), bytes.size())));
    if (document.is_err()) return record;
    auto        parsedDocument = std::move(document).unwrap();
    const auto& root           = parsedDocument.root();
    if (!root.is_object()) return record;

    const ca::json::JsonValue* pid       = nullptr;
    const ca::json::JsonValue* createdAt = nullptr;
    const ca::json::JsonValue* owner     = nullptr;
    for (const auto& [key, value] : root.as_object()) {
        const ca::json::JsonValue** slot = nullptr;
        if (key.equals(refOf("pid"))) {
            slot = &pid;
        }
        else if (key.equals(refOf("created_at"))) {
            slot = &createdAt;
        }
        else if (key.equals(refOf("owner"))) {
            slot = &owner;
        }
        else {
            continue;   // 未知键忽略：三字段合同仍按 fail-closed 把关
        }
        if (*slot != nullptr) return record;   // duplicate key → invalid
        *slot = &value;
    }
    if (pid == nullptr || createdAt == nullptr || owner == nullptr) return record;
    if (!pid->is_int() || pid->as_int() <= 0) return record;
    if (!createdAt->is_string() || createdAt->as_string().is_empty()) return record;
    if (!owner->is_string() || owner->as_string().is_empty()) return record;
    record.pid       = pid->as_int();
    record.createdAt = toStd(createdAt->as_string());
    record.owner     = toStd(owner->as_string());
    record.valid     = true;
    return record;
}

/// owner 三元组的人读形态（Lock 错消息与接管/抢占诊断共用一处措辞）。
std::string ownerSuffix(const LockOwnerRecord& record)
{
    return "pid=" + std::to_string(record.pid) + ", created_at='" + record.createdAt +
           "', owner='" + record.owner + "'";
}

/// 接管失败的消息重读当前锁文件报新赢家（竞态赢家此时已写入新内容，报告它
/// 而非旧值）。重读失败/不可解析时如实注明（仍属 fail-closed 面）。
std::string currentWinnerSuffix(const std::string& lockPath)
{
    auto bytes = readLockBytes(lockPath);
    if (!bytes.has_value()) {
        return "current lock owner could not be re-read (unreadable)";
    }
    const auto record = parseLockOwner(*bytes);
    if (!record.valid) {
        return "current lock owner re-read but unparseable (treated as live, fail-closed)";
    }
    return "current lock winner (re-read): " + ownerSuffix(record);
}

/// 不可解析锁的原文前缀（诊断定位用；控制字符/非 ASCII 折叠 '?'，限 48 字节）。
std::string rawPrefixForDiagnostic(const std::string& bytes)
{
    std::string prefix;
    prefix.reserve(std::min<std::size_t>(bytes.size(), 48));
    for (std::size_t i = 0; i < bytes.size() && i < 48; ++i) {
        const unsigned char c = static_cast<unsigned char>(bytes[i]);
        prefix.push_back(c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '?');
    }
    if (bytes.size() > 48) prefix += "...";
    return prefix;
}

#if !defined(_WIN32)
/// POSIX 侧属主核验（与 Windows 的内容逐字节比对对称）：句柄所指
/// inode（fstat）与路径现指 inode（stat）比对 st_dev/st_ino——一致 = 路径上
/// 仍是本人独占创建的那个文件；不一致 = 名字已被并发 stealLock 抢占者 unlink
/// 后换成新 inode，绝不删（防误伤抢占者，半截字节无从内容比对时这是唯一
/// 可用基准）；路径已消失（ENOENT 等）= 无可删之物。句柄侧 fstat 失败属
/// 未知态，按"不是我们的"保守不删（fail-closed 同向：错不删好过错删）。
enum class PosixLockOwnership
{
    Ours,      ///< 路径现指 inode 与本人句柄一致，可删
    Replaced,  ///< 名字已被换新 inode（或句柄态未知）——绝不删
    Gone,      ///< 路径已消失——无可删之物
};

PosixLockOwnership posixLockOwnershipAtPath(std::FILE* handle, const std::string& path)
{
    struct stat handleStat = {};
    struct stat pathStat   = {};
    if (::fstat(::fileno(handle), &handleStat) != 0) {
        return PosixLockOwnership::Replaced;
    }
    if (::stat(path.c_str(), &pathStat) != 0) {
        return PosixLockOwnership::Gone;
    }
    return (handleStat.st_dev == pathStat.st_dev && handleStat.st_ino == pathStat.st_ino)
               ? PosixLockOwnership::Ours
               : PosixLockOwnership::Replaced;
}

#endif
/// 独占创建的结果分类。
enum class LockCreateOutcome
{
    Acquired, ///< 独占创建 + 写内容 + fflush 成功（句柄交调用方持有）
    Exists,   ///< 已存在（O_EXCL 冲突）——失败路径入口
    Failed,   ///< 其余创建/写失败（真实文件系统失败）——Io 面
};

/// 独占创建 + 写内容 + fflush（获取序：独占创建 = O_EXCL 语义，纯 CRT 实现
/// ——POSIX `fopen("wbx")`、Windows `_wfsopen(L"wbx", _SH_DENYNO)`（fopen
/// 同一 mode 解析器，'x' → _O_EXCL；走宽路径保 UTF-8 目录名的正确性，与
/// nativePath/u8path 的全库路径纪律一致）。写失败不留半截锁——尽力删除后
/// 报 Failed。
LockCreateOutcome tryCreateLock(const std::string& path, const std::string& content,
                                std::FILE** outHandle)
{
    *outHandle = nullptr;
#ifdef _WIN32
    const std::wstring widePath = nativePath(path).wstring();
    std::FILE*         handle   = ::_wfsopen(widePath.c_str(), L"wbx", _SH_DENYNO);
#else
    std::FILE* handle = std::fopen(path.c_str(), "wbx");
#endif
    if (handle == nullptr) {
        return errno == EEXIST ? LockCreateOutcome::Exists : LockCreateOutcome::Failed;
    }
    const std::size_t written = std::fwrite(content.data(), 1, content.size(), handle);
    if (written != content.size() || std::fflush(handle) != 0) {
#ifdef _WIN32
        std::fclose(handle);
        std::error_code removeEc;
        std::filesystem::remove(nativePath(path), removeEc);   // 半截锁不留盘（尽力而为）
#else
        // 写失败清场同样做属主核验：半截字节无从内容比对，inode 比对是唯一
        // 基准——独占创建到清场之间名字已被并发抢占者换成新 inode 时绝不删
        // （此时本人旧 inode 已被抢占者 unlink，孤儿随 close 释放，路径上不
        // 留半截锁）；名字已消失同样无可清。
        const PosixLockOwnership ownership = posixLockOwnershipAtPath(handle, path);
        std::fclose(handle);
        if (ownership == PosixLockOwnership::Ours) {
            std::error_code removeEc;
            std::filesystem::remove(nativePath(path), removeEc);   // 半截锁不留盘（尽力而为）
        }
#endif
        return LockCreateOutcome::Failed;
    }
    *outHandle = handle;
    return LockCreateOutcome::Acquired;
}

/// Lock 域错误构造（错误 kind 固定为 Lock；文案对齐 IDA "database is locked by" 的定位体验）。
ProjectStoreError lockError(const std::string& message)
{
    return makeError(ProjectStoreErrorKind::Lock, message);
}

/// errno 的人读文案（自写最小映射：strerror 的 MSVC C4996/POSIX 变体双平台
/// 收口；文案恒 ASCII，未知码回落数字——诊断定位靠路径与上下文）。
std::string errnoText(int error)
{
    switch (error) {
    case EEXIST: return "file already exists";
    case EACCES: return "access denied";
    case ENOENT: return "no such file or directory";
    case EIO:    return "i/o error";
    case ENOSPC: return "no space left on device";
    default:     return "errno=" + std::to_string(error);
    }
}

}   // namespace

//-- 单写者锁（获取全路径 + PID fail-closed 过期判定）----------------------------
std::string rfc3339UtcNow()
{
    std::time_t now = std::time(nullptr);
    std::tm     utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

bool storeLockPidAlive(const ca::i64 pid)
{
#ifdef _WIN32
    if (pid <= 0 || pid > static_cast<ca::i64>(0xFFFFFFFFu)) return false;
    // 用最小特权查询权（PROCESS_QUERY_LIMITED_INFORMATION），保护/高完整性
    // 进程也能探；只有"未知 pid"证明进程已死，其余失败（ACCESS_DENIED 或
    // 瞬时错）必须报活——证明不了死就不得动它的锁。
    const HANDLE process =
        ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return ::GetLastError() != ERROR_INVALID_PARAMETER;
    }
    DWORD      exitCode = 0;
    const bool queried  = ::GetExitCodeProcess(process, &exitCode) != 0;
    ::CloseHandle(process);
    // STILL_ACTIVE = 运行中；查询失败同样证明不了死 → 报活。
    return !queried || exitCode == STILL_ACTIVE;
#else
    if (pid <= 0 || pid > static_cast<ca::i64>(std::numeric_limits<pid_t>::max())) return false;
    // ESRCH = 死；EPERM（活但无权限）与其他错误一律活（fail-closed）。
    return ::kill(static_cast<pid_t>(pid), 0) != -1 || errno != ESRCH;
#endif
}

StoreLock::~StoreLock()
{
    release();
}

StoreLock::StoreLock(StoreLock&& other) noexcept
    : handle_(other.handle_), lockFilePath_(std::move(other.lockFilePath_)),
      writtenContent_(std::move(other.writtenContent_)),
      diagnostics_(std::move(other.diagnostics_))
{
    other.handle_ = nullptr;
}

StoreLock& StoreLock::operator=(StoreLock&& other) noexcept
{
    if (this != &other) {
        release();
        handle_         = other.handle_;
        lockFilePath_   = std::move(other.lockFilePath_);
        writtenContent_ = std::move(other.writtenContent_);
        diagnostics_    = std::move(other.diagnostics_);
        other.handle_   = nullptr;
    }
    return *this;
}

void StoreLock::release()
{
    if (handle_ == nullptr) return;
    const std::string lockPath = toStd(lockFilePath_.ref());
#ifdef _WIN32
    // Windows：自身独占句柄（CRT fopen 无 FILE_SHARE_DELETE）在持期间阻止
    // 删除——必须先关句柄再删文件。close→remove 窗口内可能出现 stealLock
    // 抢占者的新锁：删除前重读并逐字节比对本人写入内容，不是本人的字节绝不删
    // （防误伤抢占者）；删不掉/已换人转诊断不外抛（析构纪律：释放面不抛）。
    std::fclose(handle_);
    handle_ = nullptr;
    auto    current = readLockBytes(lockPath);
    if (current.has_value() && *current == toStd(writtenContent_.ref())) {
        std::error_code ec;
        std::filesystem::remove(nativePath(lockPath), ec);
        if (ec) {
            diagnostics_.push_back(copyOf(
                "store.lock release: file remove failed after handle close ('" + lockPath +
                "'): " + utf8SafeSystemText(ec.message()) +
                "; lock file left in place (still ours by content)"));
        }
    }
    else if (current.has_value()) {
        diagnostics_.push_back(copyOf(
            "store.lock release: file content no longer ours (replaced after handle close); "
            "left untouched"));
    }
    else {
        diagnostics_.push_back(
            copyOf("store.lock release: file already gone at handle close ('" + lockPath + "')"));
    }
#else
    // POSIX：先删名后关句柄（unlink 语义——名字消失后竞争者的独占创建落成
    // 新 inode，本句柄 close 只释放旧 inode；教科书安全序）。删除前属主核验
    // （与 Windows 内容比对对称）：fstat 句柄 vs stat 路径比对 inode，名字
    // 已被并发 stealLock 抢占者换成新 inode 时绝不删（防误伤抢占者）；删除
    // 失败/不是本人/已消失一律转诊断（析构纪律：释放面不抛）。
    const PosixLockOwnership ownership = posixLockOwnershipAtPath(handle_, lockPath);
    if (ownership == PosixLockOwnership::Ours) {
        std::error_code ec;
        std::filesystem::remove(nativePath(lockPath), ec);
        if (ec) {
            diagnostics_.push_back(copyOf("store.lock release: file remove failed ('" + lockPath +
                                          "'): " + utf8SafeSystemText(ec.message())));
        }
    }
    else if (ownership == PosixLockOwnership::Replaced) {
        diagnostics_.push_back(copyOf(
            "store.lock release: file no longer ours (replaced by a concurrent preemptor); "
            "left untouched"));
    }
    else {
        diagnostics_.push_back(
            copyOf("store.lock release: file already gone at handle close ('" + lockPath + "')"));
    }
    std::fclose(handle_);
    handle_ = nullptr;
#endif
}

ca::Result<StoreLock, ProjectStoreError> acquireStoreLock(const Utf8StringRef& bundleDir,
                                                          const StoreLockOptions& options,
                                                          const char*             owner)
{
    const std::string dirArg   = toStd(bundleDir);
    const std::string lockPath = lockFilePathOf(dirArg);
    const std::string content =
        buildLockContent(static_cast<ca::i64>(currentPid()), rfc3339UtcNow(),
                         owner != nullptr ? owner : kProjectStoreLockOwnerDefault);

    //-- 获取：独占创建（O_EXCL）→ 写内容 → fflush（句柄此后持有到 close）------
    std::FILE*        handle = nullptr;
    const LockCreateOutcome first = tryCreateLock(lockPath, content, &handle);
    if (first == LockCreateOutcome::Acquired) {
        StoreLock lock;
        lock.handle_         = handle;
        lock.lockFilePath_   = copyOf(lockPath);
        lock.writtenContent_ = copyOf(content);
        return ca::Ok(std::move(lock));
    }
    if (first == LockCreateOutcome::Failed) {
        // 真实文件系统失败（非 O_EXCL 冲突）：不删任何东西，原样上浮。
        return ca::Err(makeError(
            ProjectStoreErrorKind::Io,
            "failed to create store.lock '" + lockPath + "': " + errnoText(errno)));
    }

    //-- 失败路径（已存在）：读 owner → fail-closed 裁决 → 接管/拒绝 -----------
    auto existingBytes = readLockBytes(lockPath);
    const LockOwnerRecord record =
        existingBytes.has_value() ? parseLockOwner(*existingBytes) : LockOwnerRecord{};
    if (!existingBytes.has_value() && !options.stealLock) {
        // 读不出 owner = 按"活锁" fail-closed：独占创建成功与内容写完之间的
        // 崩溃窗会留下空/半截 lock 文件，读不出就不得动它。stealLock 的人工
        // 决策出口与下方不可解析支同门放行——fail-closed 只禁自动接管，不禁
        // 人工抢占；此分支若吞掉 stealLock 出口，会形成"已用 stealLock 仍被
        // 指去 stealLock"的死循环指引。
        return ca::Err(lockError(
            "store.lock '" + lockPath +
            "' is present but unreadable (treated as a LIVE lock, fail-closed per R45/P5: "
            "a crash between exclusive-create and content-write leaves empty/half-written "
            "lock files; auto-takeover refused, message: unparseable); use "
            "OpenOptions::stealLock to preempt explicitly"));
    }
    if (!record.valid && !options.stealLock) {
        // 不可解析 = 按活锁 fail-closed：注明 unparseable + 指路 stealLock，
        // 禁止自动接管。
        return ca::Err(lockError(
            "store.lock '" + lockPath +
            "' is unparseable (treated as a LIVE lock, fail-closed per R45/P5; auto-takeover "
            "refused); use OpenOptions::stealLock to preempt explicitly; raw prefix: \"" +
            rawPrefixForDiagnostic(*existingBytes) + "\""));
    }
    if (!options.stealLock && storeLockPidAlive(record.pid)) {
        // 活 = Lock 错（消息含 pid/created_at/owner）。
        return ca::Err(lockError("bundle is locked by another process: '" + lockPath +
                                 "'; " + ownerSuffix(record) +
                                 " (single-writer lock, design section 7.1; takeover refused "
                                 "because the owner process is alive per the fail-closed PID "
                                 "probe, section 7.2)"));
    }

    //-- 接管（死锁接管 / stealLock 抢占）：删旧 → 重试独占创建恰好一次 ---------
    // 接管面（stealLock 可携带不可解析/读不出的旧锁）统一的旧 owner 措辞：
    // 可解析报全文；可读但不可解析注明原文前缀；读不出如实注明（绝不虚构
    // pid=0 之类的占位三元组）。
    const std::string previousOwnerText =
        record.valid
            ? ownerSuffix(record)
            : (existingBytes.has_value()
                   ? "unreadable/unparseable content (raw prefix: \"" +
                         rawPrefixForDiagnostic(*existingBytes) + "\")"
                   : "unreadable content (lock bytes could not be read)");
    std::error_code ec;
    std::filesystem::remove(nativePath(lockPath), ec);
    if (ec) {
        return ca::Err(makeError(
            ProjectStoreErrorKind::Io,
            "failed to remove store.lock '" + lockPath +
                "' of the " + (options.stealLock ? "current" : "proven-dead") + " owner (" +
                previousOwnerText + ") during takeover: " + utf8SafeSystemText(ec.message()) +
                " (fail-closed: no destructive bypass, no retry loop)"));
    }
    std::FILE*        retryHandle = nullptr;
    const LockCreateOutcome retry = tryCreateLock(lockPath, content, &retryHandle);
    if (retry == LockCreateOutcome::Acquired) {
        // 接管成功也必须留下事实记录：stealLock 诊断必须记录抢占事实；死锁
        // 接管同样记 owner 全文 + 判死依据。
        StoreLock lock;
        lock.handle_         = retryHandle;
        lock.lockFilePath_   = copyOf(lockPath);
        lock.writtenContent_ = copyOf(content);
        if (options.stealLock) {
            lock.diagnostics_.push_back(copyOf(
                "store.lock preempted via stealLock at '" + lockPath + "': previous owner " +
                previousOwnerText +
                "; skip-pid-probe preemption by user decision (design section 7.1)"));
        }
        else {
            lock.diagnostics_.push_back(copyOf(
                "store.lock taken over at '" + lockPath + "': previous owner " +
                previousOwnerText +
                " proven dead by the fail-closed PID probe (design section 7.2); old lock "
                "removed, exclusive re-create succeeded (exactly-once)"));
        }
        return ca::Ok(std::move(lock));
    }
    if (retry == LockCreateOutcome::Exists) {
        // 竞态输（再失败 = Lock，不循环）：消息重读当前锁文件报新赢家。
        return ca::Err(lockError(
            "lost the takeover race for store.lock '" + lockPath + "' after removing the " +
            (options.stealLock ? "previous" : "proven-dead") + " owner's lock (" +
            previousOwnerText + "); exactly-one retry per design section 7.1; " +
            currentWinnerSuffix(lockPath)));
    }
    return ca::Err(makeError(ProjectStoreErrorKind::Io,
                             "failed to re-create store.lock '" + lockPath +
                                 "' during takeover: " + errnoText(errno)));
}

}   // namespace mjbase::project

/// @file
/// @brief section 内容：哈希、原子写入、校验与读取。

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include "libca/core/bytes.hpp"
#include "libca/crypto/sha256.hpp"
#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

/// 常规入口：按清单条目 format→ext 映射定文件名；收容条目走
/// readVerifiedSectionAt 的显式文件名变体（恢复扫描词根匹配）。
ca::Result<Utf8String, ProjectStoreError> readVerifiedSection(const std::string& bundleDir,
                                                              const StoreSectionEntry& entry)
{
    return readVerifiedSectionAt(bundleDir, entry,
                                 sectionFileName(entry.name.ref(), entry.format).to_std_string());
}

}   // namespace

Utf8String sectionContentHash(const ca::u8* data, ca::usize size)
{
    ca::crypto::SHA256 digest;
    if (size > 0) digest.add(data, static_cast<std::size_t>(size));
    std::string hex = digest.get_hash();
    for (char& c : hex) {
        if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    }
    return copyOf("sha256:" + hex);
}

ca::Result<SectionWriteResult, ProjectStoreError> writeSectionBytes(
    const Utf8StringRef& bundleDir, const Utf8StringRef& name, SectionFormat format,
    const ca::u8* data, ca::usize size)
{
    // 触盘前先拒绝非法名：Schema 错不静默改写，磁盘上不留半步残迹。
    auto nameValidated = validateSectionName(name);
    if (nameValidated.is_err()) return ca::Err(std::move(nameValidated).unwrap_err());
    if (size > 0 && data == nullptr) {
        return ca::Err(makeSectionError(ProjectStoreErrorKind::Schema, name,
                                        "writeSectionBytes: null data with nonzero size"));
    }

    const std::string dirArg      = toStd(bundleDir);
    const std::string fileName    = sectionFileName(name, format).to_std_string();
    const std::string sectionsDir = ca::fs::PathUtil::join(dirArg, kProjectStoreSectionsDirName);
    const std::string targetPath  = ca::fs::PathUtil::join(sectionsDir, fileName);

    // staged：tmp/txn-<pid>-<mono>/，恒在 bundle 内：与目标同卷，换名才是原子的。
    const auto  mono   = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string txnDir = ca::fs::PathUtil::join(
        ca::fs::PathUtil::join(dirArg, kProjectStoreTmpDirName),
        "txn-" + std::to_string(currentPid()) + "-" + std::to_string(mono));
    std::error_code ec;
    if (std::filesystem::exists(nativePath(txnDir), ec) && !ec) {
        // pid+mono 跨 run 理论撞名：同名 txn 必为陈旧残留（steady 时钟单调、
        // 本进程不可能持有同刻活 txn），先清后建。
        ec.clear();
        std::filesystem::remove_all(nativePath(txnDir), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "failed to clear stale staging directory '" + txnDir +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
    }
    const std::string stagedSections =
        ca::fs::PathUtil::join(txnDir, kProjectStoreSectionsDirName);
    ec.clear();
    std::filesystem::create_directories(nativePath(stagedSections), ec);
    if (ec) {
        return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                 "failed to create staging directory '" + stagedSections +
                                     "': " + utf8SafeSystemText(ec.message())));
    }
    // 目标 sections/ 缺失则补齐（幂等；正常 bundle 已有）。
    ec.clear();
    std::filesystem::create_directories(nativePath(sectionsDir), ec);
    if (ec) {
        return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                 "failed to ensure sections directory '" + sectionsDir +
                                     "': " + utf8SafeSystemText(ec.message())));
    }

    // 写 staged 字节（精确透传，无编码/序列化变换）。
    const std::string stagedPath = ca::fs::PathUtil::join(stagedSections, fileName);
    auto written = ca::fs::FileUtil::write_bytes(stagedPath, ca::core::ByteSlice(data, size));
    if (written.is_err()) {
        auto       fsError = std::move(written).unwrap_err();
        const auto message = "failed to stage section bytes for '" + toStd(name) +
                             "': " + ca::fs::to_string(fsError);
        std::error_code cleanupEc;
        std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }

    // 提交换名 = 唯一提交点；失败清扫本次 txn（重试不依赖 staged 残留），
    // sections/ 无残迹、旧字节完好。
    auto renamed = renameWithRetry(stagedPath, targetPath, "section file");
    std::error_code cleanupEc;
    std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
    if (renamed.is_err()) return ca::Err(std::move(renamed).unwrap_err());

    // 双登记字段：对发布的精确字节算 hash + size（写路径逐字节透传，内存
    // 口径 == 落盘口径）。manifest 登记由调用方另行完成。
    SectionWriteResult result;
    result.byteSize    = static_cast<ca::u64>(size);
    result.contentHash = sha256HexOf(data, size);
    return ca::Ok(std::move(result));
}

ca::Result<SectionWriteResult, ProjectStoreError> writeSectionBytes(
    const Utf8StringRef& bundleDir, const Utf8StringRef& name, SectionFormat format,
    const Utf8StringRef& bytes)
{
    return writeSectionBytes(bundleDir, name, format,
                             reinterpret_cast<const ca::u8*>(bytes.data()),
                             bytes.byte_length());
}

ca::Result<void, ProjectStoreError> verifySectionBytes(const Utf8StringRef& bundleDir,
                                                       const StoreSectionEntry& entry)
{
    auto verified = readVerifiedSection(toStd(bundleDir), entry);
    if (verified.is_err()) return ca::Err(std::move(verified).unwrap_err());
    return ca::Ok();
}

ca::Result<Utf8String, ProjectStoreError> readSectionBytes(const Utf8StringRef& bundleDir,
                                                           const StoreSectionEntry& entry)
{
    return readVerifiedSection(toStd(bundleDir), entry);
}

}   // namespace mjbase::project

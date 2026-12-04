/// @file
/// @brief project_store 共用内部助手的实现。

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"
#include "libca/str/charset.hpp"

#include "mjbase/project/project_store/detail.hpp"

// 平台头最后（口径同 lock.cpp 的平台块）。
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace mjbase::project::store_detail {

std::string utf8SafeSystemText(const std::string& raw)
{
    bool asciiOnly = true;
    for (const char c : raw) {
        if (static_cast<unsigned char>(c) > 0x7F) {
            asciiOnly = false;
            break;
        }
    }
    if (asciiOnly) return raw;
#ifdef _WIN32
    auto converted = ca::str::CharsetConverter::local_to_utf8(raw);
    if (converted.is_ok()) return std::move(converted).unwrap();
#endif
    std::string folded;
    folded.reserve(raw.size());
    for (const char c : raw) {
        folded.push_back(static_cast<unsigned char>(c) > 0x7F ? '?' : c);
    }
    return folded;
}

ProjectStoreError makeSectionError(ProjectStoreErrorKind kind, const Utf8StringRef& section,
                                   const std::string& message)
{
    ProjectStoreError error;
    error.kind    = kind;
    error.message = copyOf(message);
    error.section = copyOf(section);
    return error;
}

std::string atEntry(ca::usize index)
{
    return std::string("sections[") + std::to_string(index) + std::string("]: ");
}

namespace {

/// 十六进制数字，大小写都算。
bool isHexDigit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

}   // namespace

bool isValidContentHash(const std::string& hash)
{
    if (hash.size() != 7 + 64) return false;
    if (hash.compare(0, 7, "sha256:") != 0) return false;
    for (std::size_t i = 7; i < hash.size(); ++i) {
        if (!isHexDigit(hash[i])) return false;
    }
    return true;
}

ProjectStoreError badContentHashError(const std::string& context, const std::string& hash)
{
    return makeError(ProjectStoreErrorKind::Schema,
                     context + "content_hash must be \"sha256:\" + 64 hex (got \"" + hash + "\")");
}

std::filesystem::path nativePath(const std::string& path)
{
    return std::filesystem::u8path(path);
}

unsigned long currentPid()
{
#ifdef _WIN32
    return static_cast<unsigned long>(::_getpid());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

std::string hashPrefix(const Utf8StringRef& hash)
{
    const std::string full = toStd(hash);
    return full.size() <= 7 + 16 ? full : full.substr(0, 7 + 16) + "...";
}

Utf8String sha256HexOf(const ca::u8* data, ca::usize size)
{
    return sectionContentHash(data, size);
}

ca::Result<void, ProjectStoreError> renameWithRetry(const std::string& from,
                                                    const std::string& to, const char* what)
{
    std::error_code ec;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        ec.clear();
        std::filesystem::rename(nativePath(from), nativePath(to), ec);
        if (!ec) return ca::Ok();
    }
    return ca::Err(makeError(ProjectStoreErrorKind::Io,
                             std::string("failed to publish ") + what + ": rename '" + from +
                                 "' -> '" + to + "' still failing after 3 attempts: " +
                                 utf8SafeSystemText(ec.message())));
}

ca::Result<Utf8String, ProjectStoreError> readVerifiedSectionAt(const std::string& bundleDir,
                                                                const StoreSectionEntry& entry,
                                                                const std::string& fileName)
{
    const std::string path = ca::fs::PathUtil::join(
        ca::fs::PathUtil::join(bundleDir, kProjectStoreSectionsDirName), fileName);
    if (!ca::fs::FileUtil::exists(path)) {
        // 文件缺失（墓碑删除中途/半提交遗留）与真损坏同落"→ Damaged"一条
        // 路径，判定口径不区分二者。
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Section, entry.name.ref(),
            "section content missing: '" + path + "' (registered byte_size " +
                std::to_string(entry.byteSize) + ", content_hash " +
                hashPrefix(entry.contentHash.ref()) +
                "; treat as Damaged, rewrite the section to recover)"));
    }
    auto content = ca::fs::FileUtil::read_all_bytes(path);
    if (content.is_err()) {
        auto       fsError = std::move(content).unwrap_err();
        const auto message =
            "failed to read section file '" + path + "': " + ca::fs::to_string(fsError);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }
    auto bytes = std::move(content).unwrap();
    if (bytes.len() != entry.byteSize) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Section, entry.name.ref(),
            "section byte_size mismatch for '" + toStd(entry.name.ref()) + "': expected " +
                std::to_string(entry.byteSize) + ", got " + std::to_string(bytes.len()) +
                " (registered content_hash " + hashPrefix(entry.contentHash.ref()) + ")"));
    }
    const Utf8String actual = sha256HexOf(bytes.as_ptr(), bytes.len());
    if (!actual.ref().equals(entry.contentHash.ref())) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Section, entry.name.ref(),
            "section content_hash mismatch for '" + toStd(entry.name.ref()) + "': expected " +
                hashPrefix(entry.contentHash.ref()) + ", actual " + hashPrefix(actual.ref())));
    }
    // 返回类型 Utf8String 在此仅作字节容器使用：opaque section 是"任意字节
    // 原样"，故走 unchecked 构造、不做 UTF-8 校验（字节正确性刚由
    // content_hash 证明，格式合法性归各格式读路径）。
    Utf8String out = Utf8String::from_data_unchecked(bytes.as_ptr(), bytes.len());
    return ca::Ok(std::move(out));
}

StoreSectionEntry cloneEntry(const StoreSectionEntry& entry)
{
    StoreSectionEntry copy;
    copy.name           = entry.name.clone();
    copy.format         = entry.format;
    copy.formatTag      = entry.formatTag.clone();
    copy.formatRetained = entry.formatRetained;
    copy.sectionVersion = entry.sectionVersion;
    copy.contentHash    = entry.contentHash.clone();
    copy.byteSize       = entry.byteSize;
    copy.hasRecordCount = entry.hasRecordCount;
    copy.recordCount    = entry.recordCount;
    if (entry.profile.has_value()) copy.profile = entry.profile->clone();
    copy.depends.reserve(entry.depends.size());
    for (const auto& depend : entry.depends) {
        SectionDep depCopy;
        depCopy.path        = depend.path.clone();
        depCopy.fingerprint = depend.fingerprint.clone();
        copy.depends.push_back(std::move(depCopy));
    }
    copy.producedBy = entry.producedBy.clone();
    copy.createdAt  = entry.createdAt.clone();
    copy.updatedAt  = entry.updatedAt.clone();
    return copy;
}

}   // namespace mjbase::project::store_detail

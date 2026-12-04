/// @file
/// @brief bundle 布局：section 名校验、section 文件命名、路径分类与骨架创建。

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>

#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/project/analysis_project.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

//-- 命名校验字节规则--------------------------------------------------------
bool isLowerAlnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool isNameChar(char c)
{
    return isLowerAlnum(c) || c == '.' || c == '_' || c == '-';
}

bool isReservedDeviceName(const std::string& segment)
{
    // 已限小写字符集，仍显式大小写不敏感匹配（防未来放宽字符集）。
    std::string lower;
    lower.reserve(segment.size());
    for (const char c : segment) {
        lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    }
    static const char* kReserved[] = {"con",   "prn",  "aux",  "nul",  "com1", "com2", "com3",
                                      "com4",  "com5", "com6", "com7", "com8", "com9", "lpt1",
                                      "lpt2",  "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8",
                                      "lpt9"};
    for (const char* name : kReserved) {
        if (lower == name) return true;
    }
    return false;
}

/// 在全新为空的目录内落一个初始文件（plain 写；见 createBundleSkeleton 注）。
ca::Result<void, ProjectStoreError> writeInitialFile(const std::string& path,
                                                     const std::string& content,
                                                     const char* what)
{
    auto written = ca::fs::FileUtil::write_text(path, content);
    if (written.is_err()) {
        auto       fsError = std::move(written).unwrap_err();
        const auto message = std::string("failed to write initial ") + what + " '" + path +
                             "': " + ca::fs::to_string(fsError);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }
    return ca::Ok();
}

}   // namespace

//-- section 命名校验----------------------------------------------------------
ca::Result<void, ProjectStoreError> validateSectionName(const Utf8StringRef& name)
{
    const auto*       data = reinterpret_cast<const char*>(name.data());
    const std::size_t size = name.byte_length();

    if (size == 0) {
        return ca::Err(makeSectionError(ProjectStoreErrorKind::Schema, name,
                                        "section name must be non-empty"));
    }
    if (size > 64) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, name,
            "section name must be at most 64 characters (got " + std::to_string(size) + ")"));
    }
    if (!isLowerAlnum(data[0])) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, name,
            "section name must match ^[a-z0-9][a-z0-9._-]{0,63}$ (bad first character)"));
    }
    for (std::size_t i = 1; i < size; ++i) {
        if (!isNameChar(data[i])) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, name,
                "section name must match ^[a-z0-9][a-z0-9._-]{0,63}$ (bad character at index " +
                    std::to_string(i) + ")"));
        }
    }
    if (data[size - 1] == '.') {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, name,
            "section name must not end with '.' (Windows trailing dot trap)"));
    }

    // 首个 '.' 之前的段不在 Windows 保留设备名集内。
    const std::size_t firstDot = name.index_of('.');
    const std::string firstSegment =
        firstDot == static_cast<std::size_t>(-1) ? std::string(data, size)
                                                 : std::string(data, firstDot);
    if (isReservedDeviceName(firstSegment)) {
        return ca::Err(makeSectionError(
            ProjectStoreErrorKind::Schema, name,
            "section name first segment '" + firstSegment +
                "' is a reserved Windows device name"));
    }
    return ca::Ok();
}

const char* sectionFileExtension(SectionFormat format)
{
    switch (format) {
    case SectionFormat::Json: return ".json";
    case SectionFormat::Jsonl: return ".jsonl";
    case SectionFormat::Opaque: return ".bin";
    }
    return ".bin";
}

Utf8String sectionFileName(const Utf8StringRef& name, SectionFormat format)
{
    std::string file = toStd(name);
    file += sectionFileExtension(format);
    return copyOf(file);
}

//-- 路径判别与目录骨架----------------------------------------------------------
StorePathKind classifyStorePath(const Utf8StringRef& path)
{
    std::error_code ec;
    const auto      target = nativePath(toStd(path));
    if (!std::filesystem::exists(target, ec) || ec) return StorePathKind::Missing;
    if (std::filesystem::is_directory(target, ec) && !ec) return StorePathKind::Directory;
    if (std::filesystem::is_regular_file(target, ec) && !ec) return StorePathKind::BareFile;
    return StorePathKind::Other;
}

ca::Result<void, ProjectStoreError> createBundleSkeleton(const Utf8StringRef& dir)
{
    const std::string dirArg = toStd(dir);
    const auto        kind   = classifyStorePath(dir);
    if (kind == StorePathKind::BareFile) {
        return ca::Err(makeError(
            ProjectStoreErrorKind::Open,
            "cannot create bundle: '" + dirArg +
                "' is a bare project file; bundles are directories (see upgradeFromFile, C2)"));
    }
    if (kind == StorePathKind::Other) {
        return ca::Err(makeError(ProjectStoreErrorKind::Open,
                                 "cannot create bundle: '" + dirArg +
                                     "' exists and is neither a directory nor a regular file"));
    }

    std::error_code ec;
    if (kind == StorePathKind::Directory) {
        // 目录已存在则必须为空。
        auto it = std::filesystem::directory_iterator(nativePath(dirArg), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "cannot inspect bundle directory '" + dirArg +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
        if (it != std::filesystem::directory_iterator()) {
            const std::string firstEntry = it->path().filename().u8string();
            return ca::Err(makeError(
                ProjectStoreErrorKind::Open,
                "cannot create bundle: directory '" + dirArg +
                    "' exists and is not empty (first entry: '" + firstEntry + "')"));
        }
    }
    else {
        std::filesystem::create_directories(nativePath(dirArg), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "failed to create bundle directory '" + dirArg +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
    }

    // 子目录骨架：sections/ + tmp/（tmp 恒在 bundle 内：与目标同卷，换名才是原子的）。
    for (const char* sub : {kProjectStoreSectionsDirName, kProjectStoreTmpDirName}) {
        std::filesystem::create_directories(nativePath(ca::fs::PathUtil::join(dirArg, sub)), ec);
        if (ec) {
            return ca::Err(makeError(
                ProjectStoreErrorKind::Io,
                std::string("failed to create bundle subdirectory '") + sub + "' under '" +
                    dirArg + "': " + utf8SafeSystemText(ec.message())));
        }
    }

    // 初始清单：空白清单走确定性写出（version 取默认值），骨架 store.json 字节可复现。
    StoreManifest initial;
    initial.engine    = copyOf(kProjectStoreEngine);
    auto manifestText = writeStoreManifestText(initial);
    if (manifestText.is_err()) return ca::Err(std::move(manifestText).unwrap_err());
    auto wroteManifest =
        writeInitialFile(ca::fs::PathUtil::join(dirArg, kProjectStoreManifestName),
                         std::move(manifestText).unwrap().to_std_string(), "store.json");
    if (wroteManifest.is_err()) return ca::Err(std::move(wroteManifest).unwrap_err());

    // 初始实体：空工程，字节 = writeAnalysisProjectText 产出。
    auto entityText = writeAnalysisProjectText(AnalysisProject::createEmpty());
    if (entityText.is_err()) {
        auto            entityError = std::move(entityText).unwrap_err();
        const auto      message =
            "failed to serialize initial project.json: " + entityError.message.to_std_string();
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }
    auto wroteEntity =
        writeInitialFile(ca::fs::PathUtil::join(dirArg, kProjectStoreEntityName),
                         std::move(entityText).unwrap().to_std_string(), "project.json");
    if (wroteEntity.is_err()) return ca::Err(std::move(wroteEntity).unwrap_err());
    return ca::Ok();
}

}   // namespace mjbase::project

/// @file
/// @brief bundle 恢复扫描与孤儿 section 清理。

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "libca/fs/path_util.hpp"

#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

//-- 恢复扫描（全量盘点分类账；只读——扫描零触盘）-------------------------------
/// 目录盘点：普通文件名 + 非普通条目名（各自字典序）。目录缺失 = 存在标志
/// 假 + 空集（骨架期合法形态，不算失败）；枚举失败 = Io（分类账做不出来）。
struct DirectoryListing
{
    bool                     exists = false;
    std::vector<std::string> files;  ///< 普通文件名（字典序）
    std::vector<std::string> others; ///< 非普通条目（目录/符号链接等，字典序）
};

ca::Result<DirectoryListing, ProjectStoreError> listDirectoryEntries(const std::string& dirPath)
{
    DirectoryListing listing;
    std::error_code  ec;
    if (!std::filesystem::exists(nativePath(dirPath), ec)) {
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "recovery scan: cannot inspect directory '" + dirPath +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
        return ca::Ok(std::move(listing));   // 缺失 = 空盘点（报告补诊断，不失败）
    }
    listing.exists = true;
    for (auto it = std::filesystem::directory_iterator(nativePath(dirPath), ec);
         it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "recovery scan: failed to enumerate directory '" + dirPath +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
        std::error_code kindEc;
        const bool      regular = it->is_regular_file(kindEc) && !kindEc;
        const std::string name  = it->path().filename().u8string();
        if (regular) {
            listing.files.push_back(name);
        }
        else {
            listing.others.push_back(name);
        }
    }
    std::sort(listing.files.begin(), listing.files.end());
    std::sort(listing.others.begin(), listing.others.end());
    return ca::Ok(std::move(listing));
}

/// 引擎自产前缀的字面前缀比较（tmp/ 的 txn-* 盘点用；词根/登记名认领的
/// 大小写语义见 stemPrefixMatches/claimFileNameEquals——按平台分叉）。
bool hasPrefix(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

/// ASCII 大小写折叠（平台分叉的实现基元）。词根与登记名都出自 section 名字
/// 语法（ASCII 小写集），文件名一侧可能携带人工引入的任意大小写；UTF-8
/// 的 ≥0x80 字节不受 ASCII 折叠影响，逐字节比较对多字节序列仍成立。
char asciiFoldChar(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

/// 收容词根匹配（按平台分叉）：Windows 侧大小写不敏感（对齐
/// Win32/`\\?\` 路径的大小写不敏感语义——人工大小写变体文件不得绕过收容
/// 认领，也不得因大小写形态被误判清单外孤儿），POSIX 保持敏感（大小写敏感
/// 文件系统语义不变：变体名是不同文件，照常进孤儿面）。
bool stemPrefixMatches(const std::string& fileName, const std::string& stemPrefix)
{
    if (fileName.size() < stemPrefix.size()) return false;
#ifdef _WIN32
    for (std::size_t i = 0; i < stemPrefix.size(); ++i) {
        if (asciiFoldChar(fileName[i]) != asciiFoldChar(stemPrefix[i])) return false;
    }
    return true;
#else
    return fileName.compare(0, stemPrefix.size(), stemPrefix) == 0;
#endif
}

/// 登记文件名与现存文件名的认领比对（prune 现扫现验的认领面）：
/// Windows 大小写不敏感——认领处 exists() 本就按 Win32 语义大小写不敏感地
/// 解析，认领判定若只做精确串比较，已登记字节会以变体名误挂 prune 档；
/// POSIX 精确相等（变体名在大小写敏感文件系统上是不同文件）。
bool claimFileNameEquals(const std::string& candidate, const std::string& registeredName)
{
    if (candidate.size() != registeredName.size()) return false;
#ifdef _WIN32
    for (std::size_t i = 0; i < registeredName.size(); ++i) {
        if (asciiFoldChar(candidate[i]) != asciiFoldChar(registeredName[i])) return false;
    }
    return true;
#else
    return candidate == registeredName;
#endif
}

//-- flush 后孤儿 prune（现扫现验；动作语义见 hpp 块注）--------------------------
/// 当前清单的认领面（现扫现验第 2 环的比对材料）：非收容条目的登记文件名
/// 集 + 收容条目的 `<name>.` 词根集，比对大小写语义按平台分叉。
struct FreshClaimSet
{
    std::vector<std::string> registeredNames; ///< 非收容条目的 `<name>.<ext>`
    std::vector<std::string> retainedStems;   ///< 收容条目的 `<name>.`

    bool claimed(const std::string& candidate) const
    {
        for (const auto& name : registeredNames) {
            if (claimFileNameEquals(candidate, name)) return true;
        }
        for (const auto& stem : retainedStems) {
            if (stemPrefixMatches(candidate, stem)) return true;
        }
        return false;
    }
};

FreshClaimSet freshClaimSetOf(const StoreManifest& manifest)
{
    FreshClaimSet claims;
    claims.registeredNames.reserve(manifest.sections.size());
    for (const auto& entry : manifest.sections) {
        if (entry.formatRetained) {
            claims.retainedStems.push_back(toStd(entry.name.ref()) + ".");
        }
        else {
            claims.registeredNames.push_back(
                sectionFileName(entry.name.ref(), entry.format).to_std_string());
        }
    }
    return claims;
}

/// 可读探针（现扫现验的"可读"半边）：只读句柄打开成功即证明当前权限边界下
/// 可读（不做全量读——孤儿字节可能任意大）；打开失败 = 病态权限边界的现症，
/// 带病不删。std::ifstream 的 path 重载在 Windows 走宽字符（UTF-8 路径安全）。
bool pathReadable(const std::string& path)
{
    std::ifstream probe(nativePath(path), std::ios::in | std::ios::binary);
    return probe.is_open();
}

}   // namespace

ca::Result<StoreRecoveryReport, ProjectStoreError> scanBundleRecovery(
    const Utf8StringRef& bundleDir)
{
    const std::string dirArg        = toStd(bundleDir);
    const std::string sectionsDir   = ca::fs::PathUtil::join(dirArg, kProjectStoreSectionsDirName);
    const std::string tmpDir        = ca::fs::PathUtil::join(dirArg, kProjectStoreTmpDirName);

    StoreRecoveryReport report;

    //-- 1. 清单载入（Loadable / Unloadable 分流）---------------------------------
    //
    // 读取/解析任何失败（Open/Schema/Io）同落 Unloadable——触发面即
    // readStoreManifestFile 的全部失败类别，Loadable ⇔ 载入成功。kind 原样
    // 保留供诊断；政策面（孤儿恒 Never）按状态分流，不按 kind 二次细分。
    StoreManifest manifest;   ///< Loadable 时持有载入结果（登记面分类的唯一依据）
    auto manifestLoaded = readStoreManifestFile(bundleDir);
    if (manifestLoaded.is_err()) {
        report.manifestError = std::move(manifestLoaded).unwrap_err();
        report.manifestState = ManifestLoadState::Unloadable;
        report.diagnostics.push_back(
            copyOf("recovery scan: store manifest unloadable (degraded-orphan state per design "
                   "section 8.2-2; section files are report-only, never auto-pruned): " +
                   report.manifestError.message.to_std_string()));
    }
    else {
        manifest = std::move(manifestLoaded).unwrap();
        for (const auto& diagnostic : manifest.diagnostics) {
            report.diagnostics.push_back(diagnostic.clone());
        }
        report.manifestState = ManifestLoadState::Loadable;
    }

    //-- 2. sections/ 盘点 -------------------------------------------------------
    auto sectionsListed = listDirectoryEntries(sectionsDir);
    if (sectionsListed.is_err()) return ca::Err(std::move(sectionsListed).unwrap_err());
    auto sectionsListing = std::move(sectionsListed).unwrap();
    if (!sectionsListing.exists) {
        report.diagnostics.push_back(copyOf(
            "recovery scan: sections/ directory missing under '" + dirArg +
            "' (bundle structure incomplete); nothing to inventory there"));
    }
    for (const auto& other : sectionsListing.others) {
        // 非普通文件不建行不触碰（盘点对象只有 section 文件）。
        report.diagnostics.push_back(
            copyOf("recovery scan: non-regular entry '" + other +
                   "' under sections/ (not a section file); left untouched"));
    }

    //-- 3. 登记面逐条目分类（Loadable 才有登记面）------------------------------
    std::vector<const StoreSectionEntry*> entries;
    if (report.manifestState == ManifestLoadState::Loadable) {
        // 载入成功才有条目可分类；Unloadable 不做条目重建（宁孤儿不错报）。
        entries.reserve(manifest.sections.size());
        for (const auto& entry : manifest.sections) entries.push_back(&entry);
    }
    std::sort(entries.begin(), entries.end(),
              [](const StoreSectionEntry* a, const StoreSectionEntry* b) {
                  return toStd(a->name.ref()) < toStd(b->name.ref());
              });

    // 已被登记面认领的文件（孤儿判定 = 现存全集 − 认领集）。登记文件即使判
    // Damaged 也属认领面——它不是"清单外文件"，绝不能混进 prune 档。
    std::set<std::string> claimedFiles;
    for (const StoreSectionEntry* entry : entries) {
        if (!entry->formatRetained) {
            const std::string fileName =
                sectionFileName(entry->name.ref(), entry->format).to_std_string();
            // 认领处 exists 的 ec 不得忽略——检查失败（病态权限边界）= 不能
            // 证明"清单外"，按认领收编（fail-closed：宁可错认不可误 prune——
            // 误收编的代价至多一行 Damaged 报告，误落 AfterFirstFlush 档的
            // 代价是登记字节可被自动删除）。诊断注明现症。
            std::error_code existsEc;
            const bool claimed = std::filesystem::exists(
                nativePath(ca::fs::PathUtil::join(sectionsDir, fileName)), existsEc);
            if (claimed || existsEc) {
                claimedFiles.insert(fileName);
            }
            if (existsEc) {
                report.diagnostics.push_back(copyOf(
                    "recovery scan: existence check failed for registered file '" + fileName +
                    "' under sections/ (" + utf8SafeSystemText(existsEc.message()) +
                    "); conservatively claimed (never prunable while unverifiable)"));
            }
            auto verified = readVerifiedSectionAt(dirArg, *entry, fileName);
            if (verified.is_err()) {
                report.damagedSections.push_back(cloneEntry(*entry));
                report.damagedReasons.push_back(std::move(verified).unwrap_err());
            }
            else {
                report.okSections.push_back(cloneEntry(*entry));
            }
            continue;
        }

        // 收容条目：真实扩展名本引擎不识别，按 `<name>.` 词根匹配现存文件
        // ——词根命中的文件永不落入 prune 档（宁可错认不可误删）。
        // 匹配大小写语义按平台分叉（stemPrefixMatches——Windows 不敏感对齐
        // Win32 路径语义，人工大小写变体文件照常被认领；POSIX 保持敏感，
        // 变体名是不同文件照常进孤儿面）。
        const std::string stemPrefix = toStd(entry->name.ref()) + ".";
        std::vector<const std::string*> candidates;
        for (const auto& file : sectionsListing.files) {
            if (stemPrefixMatches(file, stemPrefix)) candidates.push_back(&file);
        }
        if (candidates.empty()) {
            report.damagedSections.push_back(cloneEntry(*entry));
            report.damagedReasons.push_back(makeSectionError(
                ProjectStoreErrorKind::Section, entry->name.ref(),
                "retained section has no matching file under sections/ (expected stem '" +
                    stemPrefix + "*'; registered byte_size " + std::to_string(entry->byteSize) +
                    ", content_hash " + hashPrefix(entry->contentHash.ref()) +
                    "; treat as Damaged)"));
            continue;
        }
        claimedFiles.insert(*candidates.front());
        auto verified = readVerifiedSectionAt(dirArg, *entry, *candidates.front());
        if (verified.is_err()) {
            report.damagedSections.push_back(cloneEntry(*entry));
            report.damagedReasons.push_back(std::move(verified).unwrap_err());
        }
        else {
            report.okSections.push_back(cloneEntry(*entry));
        }
        for (std::size_t i = 1; i < candidates.size(); ++i) {
            // 词根多匹配：首文件受验，其余按 Never 孤儿上报（可能是真收容字节
            // 的变体扩展名，引擎无法辨别 → 永不 prune）。已在此处置，同步认领，
            // 不再进入步骤 4 的一般孤儿面（否则会被二次计数并误挂 prune 档）。
            claimedFiles.insert(*candidates[i]);
            StoreOrphanRow extra;
            extra.fileName    = copyOf(*candidates[i]);
            extra.prunePolicy = OrphanPrunePolicy::Never;
            report.orphans.push_back(std::move(extra));
            report.diagnostics.push_back(
                copyOf("recovery scan: extra file '" + *candidates[i] +
                       "' matches retained section stem '" + stemPrefix +
                       "*'; report-only, never auto-pruned (cannot tell retained bytes apart)"));
        }
    }

    //-- 4. 孤儿面（两档 prune 政策；文件名字典序 = sectionsListing.files 序）-----
    const OrphanPrunePolicy loadablePolicy =
        report.manifestState == ManifestLoadState::Loadable ? OrphanPrunePolicy::AfterFirstFlush
                                                            : OrphanPrunePolicy::Never;
    for (const auto& file : sectionsListing.files) {
        if (claimedFiles.count(file) > 0) continue;
        StoreOrphanRow row;
        row.fileName    = copyOf(file);
        row.prunePolicy = loadablePolicy;
        report.orphans.push_back(std::move(row));
        report.diagnostics.push_back(copyOf(
            std::string("recovery scan: orphan section file '") + file +
            "' under sections/: " +
            (loadablePolicy == OrphanPrunePolicy::AfterFirstFlush
                 ? std::string("prunable after first successful flush (design section 8.2-4)")
                 : std::string("never auto-pruned (unloadable manifest, design section 8.2-2; "
                               "P1 red line)"))));
    }
    // 步骤 3 的收容词根额外匹配行先于本循环入列——按文件名整列定序，保住
    // "同状态重扫逐字段一致"（报告头注）。
    std::sort(report.orphans.begin(), report.orphans.end(),
              [](const StoreOrphanRow& a, const StoreOrphanRow& b) {
                  return toStd(a.fileName.ref()) < toStd(b.fileName.ref());
              });

    //-- 5. Damaged 诊断行（条目保留、状态上屏；恢复 = 同名重写）----------------
    for (std::size_t i = 0; i < report.damagedSections.size(); ++i) {
        const auto& entry  = report.damagedSections[i];
        const auto& reason = report.damagedReasons[i];
        report.diagnostics.push_back(copyOf("recovery scan: damaged section '" +
                                            toStd(entry.name.ref()) + "': " +
                                            reason.message.to_std_string()));
    }

    //-- 6. tmp/ 盘点（只盘点不清扫）--------------------------------------------
    auto tmpListed = listDirectoryEntries(tmpDir);
    if (tmpListed.is_err()) return ca::Err(std::move(tmpListed).unwrap_err());
    auto tmpListing = std::move(tmpListed).unwrap();
    std::vector<std::string> tmpNames = tmpListing.files;
    tmpNames.insert(tmpNames.end(), tmpListing.others.begin(), tmpListing.others.end());
    std::sort(tmpNames.begin(), tmpNames.end());
    for (const auto& name : tmpNames) {
        if (hasPrefix(name, "txn-")) {
            report.txnResidues.push_back(copyOf(name));
        }
        else {
            // 设计布局之外（tmp/ 只该有 txn-* 暂存）：只报告，扫描不触碰。
            report.diagnostics.push_back(copyOf(
                "recovery scan: unexpected entry '" + name + "' under tmp/ (layout defines "
                "only txn-* staging); left untouched"));
        }
    }

    return ca::Ok(std::move(report));
}

StorePruneReport pruneOrphanSections(const Utf8StringRef& bundleDir,
                                     const StoreRecoveryReport& report)
{
    StorePruneReport outcome;
    const std::string dirArg      = toStd(bundleDir);
    const std::string sectionsDir = ca::fs::PathUtil::join(dirArg, kProjectStoreSectionsDirName);

    //-- 工作清单：仅 AfterFirstFlush 档（Never 档零触碰：不进清单、不 stat、
    //    不诊断；清单为空时零动作返回，连 sections/ 的存在性都不探测）--------
    std::vector<const StoreOrphanRow*> work;
    for (const auto& row : report.orphans) {
        if (row.prunePolicy == OrphanPrunePolicy::AfterFirstFlush) work.push_back(&row);
    }
    std::sort(work.begin(), work.end(),
              [](const StoreOrphanRow* a, const StoreOrphanRow* b) {
                  return toStd(a->fileName.ref()) < toStd(b->fileName.ref());
              });
    if (work.empty()) return outcome;

    //-- 现验前置：sections/ 此刻可盘点（缺失/检查失败 = 无"已 prune 过"的可靠
    //    基态，全部跳过，不谎报幂等已删）-------------------------------------
    std::error_code sectionsEc;
    if (!std::filesystem::exists(nativePath(sectionsDir), sectionsEc)) {
        const std::string reason =
            sectionsEc ? utf8SafeSystemText(sectionsEc.message()) : "directory missing";
        for (const StoreOrphanRow* row : work) {
            const std::string path =
                ca::fs::PathUtil::join(sectionsDir, toStd(row->fileName.ref()));
            outcome.skipped.push_back(copyOf(row->fileName.ref()));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path + "': sections/ unverifiable at prune time (" +
                reason + "); never prune on unverified state"));
        }
        return outcome;
    }

    //-- 现验第 1 环：清单此刻可读（读不出 = 零可删；fail-closed：证明不了
    //    清单可载，就不得动任何 section 字节）----------------------------------
    auto manifestNow = readStoreManifestFile(bundleDir);
    if (manifestNow.is_err()) {
        const std::string reason = std::move(manifestNow).unwrap_err().message.to_std_string();
        for (const StoreOrphanRow* row : work) {
            const std::string path =
                ca::fs::PathUtil::join(sectionsDir, toStd(row->fileName.ref()));
            outcome.skipped.push_back(copyOf(row->fileName.ref()));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path + "': manifest unreadable at prune time (" +
                reason + "); nothing prunable while the manifest cannot be read (P1 red line)"));
        }
        return outcome;
    }
    const FreshClaimSet claims = freshClaimSetOf(std::move(manifestNow).unwrap());

    for (const StoreOrphanRow* row : work) {
        const std::string fileName = toStd(row->fileName.ref());
        const std::string path     = ca::fs::PathUtil::join(sectionsDir, fileName);

        //-- 现验第 2 环：此刻仍不被当前清单认领（扫描到执行之间清单可能已变化；
        //    登记字节永不该自动删；认领面含收容词根，大小写语义按平台分叉）---
        if (claims.claimed(fileName)) {
            outcome.skipped.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path +
                "': claimed by the current manifest now (registered bytes are never "
                "auto-pruned; the manifest may have changed since the scan)"));
            continue;
        }

        //-- 现验第 3 环：此刻存在、为普通文件、可读--------------------------------
        // 探测必须走 status() 而非 exists()：两大家族标准库的 exists(p, ec)
        // 都把 ENOTDIR（路径穿普通文件）折叠成 not_found 并清 ec——病态路径
        // 形态会被谎报成"幂等已删"，"绝不带病删"即被违背。status() 面保留
        // errno，且两家族对 not-found 族都置 ec，故"干净已缺"与"病态探测"
        // 按 errc 值分类：no_such_file_or_directory（ENOENT / Win32 的
        // FILE_NOT_FOUND 与 PATH_NOT_FOUND 同映射此值）= 幂等已缺；
        // 其余 ec（ENOTDIR、EACCES 等）= 带病跳过。平台差异（有测试钉住）：
        // POSIX 病态形态带病跳过，Win32 归一形态幂等已缺。
        std::error_code probeEc;
        const std::filesystem::file_status probeStatus =
            std::filesystem::status(nativePath(path), probeEc);

        //-- 3a. 干净已缺 = 幂等（not-found 族 errc；Win32 的 FILE/PATH_NOT_FOUND
        //      与 POSIX ENOENT 同映射 no_such_file_or_directory）--------------
        if (probeEc == std::errc::no_such_file_or_directory
            || (!probeEc && probeStatus.type() == std::filesystem::file_type::not_found)) {
            // 已缺 = 此前中断/已被处置的幂等形态："文件已缺视为已删"；诊断
            // 逐笔注明，不与真实删除混报。
            outcome.pruned.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: '" + path +
                "' already absent; counted as pruned (idempotent, prior-interruption form)"));
            continue;
        }

        //-- 3b. 带病探测（ENOTDIR / EACCES 等）= 绝不带病删 ------------------
        if (probeEc) {
            outcome.skipped.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path + "': existence check failed (" +
                utf8SafeSystemText(probeEc.message()) + "); never prune on unverified state"));
            continue;
        }

        //-- 3c. 非普通文件（目录等）= 永不触碰 -------------------------------
        if (probeStatus.type() != std::filesystem::file_type::regular) {
            outcome.skipped.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path +
                "': not a regular file at prune time; non-regular entries are never "
                "touched (design section 8.2)"));
            continue;
        }
        if (!pathReadable(path)) {
            outcome.skipped.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path +
                "': not readable at prune time (pathological permission boundary symptom); "
                "never prune a file that cannot be read"));
            continue;
        }

        //-- 动作：删除（remove 的 ec 上浮为跳过诊断，绝不带病删）---------------
        std::error_code removeEc;
        std::filesystem::remove(nativePath(path), removeEc);
        if (removeEc) {
            outcome.skipped.push_back(copyOf(fileName));
            outcome.diagnostics.push_back(copyOf(
                "orphan prune: skipped '" + path + "': remove failed (" +
                utf8SafeSystemText(removeEc.message()) + "); file left in place"));
            continue;
        }
        outcome.pruned.push_back(copyOf(fileName));
    }
    return outcome;
}

}   // namespace mjbase::project

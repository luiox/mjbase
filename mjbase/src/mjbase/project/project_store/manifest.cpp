/// @file
/// @brief store.json 清单事务：变更集校验、墓碑段文件删除、全量重写出与单次换名提交。

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <utility>

#include "libca/core/bytes.hpp"
#include "libca/fs/fs_error.hpp"
#include "libca/fs/file_util.hpp"
#include "libca/fs/path_util.hpp"
#include "libca/str/utf8_string.hpp"
#include "mjbase/project/project_store.hpp"
#include "mjbase/project/project_store/detail.hpp"

namespace mjbase::project {

using ca::str::Utf8StringRef;
using namespace mjbase::project::store_detail;

namespace {

//-- store.json manifest 事务----------------------------------------------------
/// manifest 提交：全量确定性字节落 txn staged → 单次换名（唯一提交点）→
/// 自清扫。三段式与 writeSectionBytes 同口径（txn 目录命名 txn-<pid>-<mono>、
/// tmp 恒在 bundle 内（与目标同卷）、撞读者句柄重试 3×50ms 耗尽 = Io、只清
/// 自己的 txn——盘上残留的清点归 scanBundleRecovery，它只盘点不代清）。
ca::Result<void, ProjectStoreError> stageAndCommitManifest(const std::string& bundleDir,
                                                           const std::string& manifestText)
{
    const auto  mono   = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string txnDir = ca::fs::PathUtil::join(
        ca::fs::PathUtil::join(bundleDir, kProjectStoreTmpDirName),
        "txn-" + std::to_string(currentPid()) + "-" + std::to_string(mono));
    std::error_code ec;
    if (std::filesystem::exists(nativePath(txnDir), ec) && !ec) {
        // pid+mono 跨 run 理论撞名：同名 txn 必为陈旧残留，先清后建。
        ec.clear();
        std::filesystem::remove_all(nativePath(txnDir), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "failed to clear stale staging directory '" + txnDir +
                                         "': " + utf8SafeSystemText(ec.message())));
        }
    }
    ec.clear();
    std::filesystem::create_directories(nativePath(txnDir), ec);
    if (ec) {
        return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                 "failed to create staging directory '" + txnDir +
                                     "': " + utf8SafeSystemText(ec.message())));
    }

    // 写 staged：store.json 重写出（全量、确定性）→ staged/store.json。
    const std::string stagedPath = ca::fs::PathUtil::join(txnDir, kProjectStoreManifestName);
    auto written = ca::fs::FileUtil::write_bytes(
        stagedPath, ca::core::ByteSlice(reinterpret_cast<const ca::u8*>(manifestText.data()),
                                        manifestText.size()));
    if (written.is_err()) {
        auto       fsError = std::move(written).unwrap_err();
        const auto message = "failed to stage manifest bytes: " + ca::fs::to_string(fsError);
        std::error_code cleanupEc;
        std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
        return ca::Err(makeError(ProjectStoreErrorKind::Io, message));
    }

    // 单次换名 staged/store.json → <bundle>/store.json = 提交点。
    // 不走 bundle 根的 atomic_write_text：其同目录临时残留游离于恢复扫描
    // 之外。失败清扫本次 txn——旧 store.json 完好，重试不依赖 staged 残留
    // （重跑全序列时 staged 按同字节重新写出，幂等）。
    const std::string targetPath = ca::fs::PathUtil::join(bundleDir, kProjectStoreManifestName);
    auto renamed = renameWithRetry(stagedPath, targetPath, "store manifest");
    std::error_code cleanupEc;
    std::filesystem::remove_all(nativePath(txnDir), cleanupEc);
    if (renamed.is_err()) return ca::Err(std::move(renamed).unwrap_err());
    return ca::Ok();
}

}   // namespace

ca::Result<StoreManifest, ProjectStoreError> commitStoreManifestTransaction(
    const Utf8StringRef& bundleDir, const StoreManifestMutation& mutation)
{
    const std::string dirArg = toStd(bundleDir);

    //-- 1. 读当前清单（前置：清单是唯一真清单，事务从可载状态出发）-------------
    //
    // isManifestUnloadableKind 判定"清单整笔不可载"（Open ∪ 解析期 Schema
    // 整笔拒载 ∪ Io 读取失败——证明不了清单可载，就不得把现存 section 文件
    // 定性为"可载场景半提交遗留"；宁可错判不可误 prune，理由见
    // isManifestUnloadableKind 注释）。unloadable → 降级孤儿态，拒绝事务：
    // 若在该状态覆写 store.json，现存 section 文件会被新清单重登记为"清单
    // 可载"场景的孤儿（首次 flush 成功后可自动 prune），"unloadable-manifest
    // 孤儿永不自动 prune"的约束即被绕过。错误 kind 原样上浮不吞并：合流的
    // 是处置政策，不改错误类别。
    auto current = readStoreManifestFile(bundleDir);
    if (current.is_err()) {
        auto        error = std::move(current).unwrap_err();
        const bool  unloadable = isManifestUnloadableKind(error.kind);
        const char* route =
            unloadable
                ? "manifest is unloadable (degraded-orphan state: open, parse-time schema "
                  "and io read failures all count; a false unloadable verdict is preferred "
                  "over a wrong prune)"
                : "manifest error outside the unloadable surface (unexpected kind; fail-closed "
                  "refusal)";
        ca::str::Utf8StringBuilder builder;
        builder.append(copyOf("store manifest transaction refused: "))
               .append(route)
               .append("; store.json left untouched, unloadable-manifest orphans are never "
                       "auto-pruned; original error: ")
               .append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    StoreManifest manifest = std::move(current).unwrap();

    //-- 2. 校验面（零触盘）：变更集自洽 ----------------------------------------
    std::set<std::string> upsertNames;
    for (const auto& entry : mutation.upserts) {
        const std::string name = toStd(entry.name.ref());
        // 一次 flush 周期内每名至多一个 writer。
        if (!upsertNames.insert(name).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                "manifest transaction: duplicate upsert for section '" + name +
                    "' (at most one writer per name per flush)"));
        }
        // 只保留纪律：收容段（清单载有不识别 format）字节不可解释，不可
        // 改写——先显式 remove，再另行登记新段。
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&entry](const StoreSectionEntry& registered) {
                                         return registered.name.equals(entry.name.ref());
                                     });
        if (existing != manifest.sections.end() && existing->formatRetained) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, entry.name.ref(),
                "manifest transaction: section '" + name +
                    "' is retained verbatim (unrecognized manifest format); it cannot be "
                    "rewritten in place - remove it explicitly first, then register anew"));
        }
    }
    std::set<std::string> removalNames;
    for (const auto& tombstone : mutation.removals) {
        if (upsertNames.count(toStd(tombstone.ref())) > 0) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: section '" + toStd(tombstone.ref()) +
                    "' appears in both upserts and removals (contradictory mutation)"));
        }
        // 重复墓碑名 = 变更集自身含混（第二次删除无从谈起），前置拒绝。
        if (!removalNames.insert(toStd(tombstone.ref())).second) {
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: duplicate removal for section '" +
                    toStd(tombstone.ref()) + "'"));
        }
        const bool registered =
            std::any_of(manifest.sections.begin(), manifest.sections.end(),
                        [&tombstone](const StoreSectionEntry& entry) {
                            return entry.name.equals(tombstone.ref());
                        });
        if (!registered) {
            // 对不存在名报 Schema 错。
            return ca::Err(makeSectionError(
                ProjectStoreErrorKind::Schema, tombstone.ref(),
                "manifest transaction: cannot remove unregistered section '" +
                    toStd(tombstone.ref()) + "' (unknown-name tombstone is a Schema error)"));
        }
    }

    //-- 3. upsert 与发布字节逐笔复核（先 size 后 hash；Damaged 判定路径）---------
    //
    // 挂接纪律：登记条目的 content_hash/byte_size 来自 writeSectionBytes 的
    // SectionWriteResult；此处对 sections/ 发布文件复核，失配/缺失 = Damaged
    // 判定当场拦截——清单是引擎自产封闭记录，writer bug / 发布中断在 flush
    // 当场抓住，不落成明日 Damaged。
    for (const auto& entry : mutation.upserts) {
        auto verified = verifySectionBytes(bundleDir, entry);
        if (verified.is_err()) {
            auto sectionError = std::move(verified).unwrap_err();
            ca::str::Utf8StringBuilder builder;
            builder.append(copyOf("manifest transaction: upsert registration does not match the "
                                  "published section bytes; "))
                   .append(sectionError.message.ref());
            sectionError.message = builder.build_or_empty();
            return ca::Err(std::move(sectionError));
        }
    }

    //-- 4. 删除墓碑文件（先删文件后提清单：中途崩溃则该段落 Damaged）-------------
    for (const auto& tombstone : mutation.removals) {
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&tombstone](const StoreSectionEntry& entry) {
                                         return entry.name.equals(tombstone.ref());
                                     });
        // 删除幂等：文件已缺（此前中断/损坏形态）视为已删，条目照常摘除
        // （Damaged 段的显式删除是设计认可的恢复路径）；失败 = Io，中止于
        // 清单提交之前（旧清单完好）。
        const std::string sectionFile = ca::fs::PathUtil::join(
            ca::fs::PathUtil::join(dirArg, kProjectStoreSectionsDirName),
            sectionFileName(existing->name.ref(), existing->format).to_std_string());
        std::error_code ec;
        std::filesystem::remove(nativePath(sectionFile), ec);
        if (ec) {
            return ca::Err(makeError(ProjectStoreErrorKind::Io,
                                     "manifest transaction: failed to remove section file '" +
                                         sectionFile + "': " + utf8SafeSystemText(ec.message())));
        }
        manifest.sections.erase(existing);
    }

    //-- 5. 应用变更（写即替换）：同名整体替换，未登记追加 -----------------------
    for (const auto& entry : mutation.upserts) {
        auto existing = std::find_if(manifest.sections.begin(), manifest.sections.end(),
                                     [&entry](const StoreSectionEntry& registered) {
                                         return registered.name.equals(entry.name.ref());
                                     });
        if (existing != manifest.sections.end()) {
            *existing = cloneEntry(entry);
        }
        else {
            manifest.sections.push_back(cloneEntry(entry));
        }
    }

    //-- 6. 全量确定性写出 → staged → 单次换名（提交点）→ 自清扫 -------------------
    auto text = writeStoreManifestText(manifest);
    if (text.is_err()) {
        auto error = std::move(text).unwrap_err();
        ca::str::Utf8StringBuilder builder;
        builder.append(copyOf("manifest transaction: ")).append(error.message.ref());
        error.message = builder.build_or_empty();
        return ca::Err(std::move(error));
    }
    auto committed = stageAndCommitManifest(dirArg, std::move(text).unwrap().to_std_string());
    if (committed.is_err()) return ca::Err(std::move(committed).unwrap_err());
    return ca::Ok(std::move(manifest));
}
}   // namespace mjbase::project

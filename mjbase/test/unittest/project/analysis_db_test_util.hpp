/// @file
/// @brief 分析库分面单测的共用件：临时库路径、开库、错误类别提取、记录拼装、
///        搜索语料，以及裸连接上的查询计划断言助手。
///
/// 测试文件一律 `using namespace mjbase::project::db_test;`，所以这里出现的
/// 名字不要在各测试文件的匿名 namespace 里再定义一份。
#pragma once

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <filesystem>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db.hpp"
#include "test_helper.hpp"

namespace mjbase::project::db_test {

using ca::str::Utf8String;
using ca::str::Utf8StringRef;

// -- 开库与错误提取 ----------------------------------------------------------

inline Utf8StringRef S(const char* value)
{
    return Utf8StringRef::from_cstr(value);
}

inline Utf8StringRef refOf(const std::string& value)
{
    return Utf8StringRef::from_data(reinterpret_cast<const ca::u8*>(value.data()), value.size());
}

/// @brief 独占的临时库路径（连同 WAL/SHM 伴随文件一并清场）。
inline std::filesystem::path freshDbPath(const std::string& name)
{
    const auto path = test::getTempOutPath("analysis_db_" + name + ".mjdb");
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::remove_all(path.string() + "-wal", ec);
    std::filesystem::remove_all(path.string() + "-shm", ec);
    std::filesystem::create_directories(path.parent_path(), ec);
    return path;
}

/// @brief 开库；失败直接判用例失败并返回已 move 的空句柄。
inline AnalysisDb openOrDie(const std::filesystem::path& path,
                            AnalysisDbOpenMode          mode = AnalysisDbOpenMode::ReadWrite)
{
    auto result = AnalysisDb::open(refOf(path.string()), mode);
    EXPECT_TRUE(result.is_ok()) << path.string();
    return std::move(result).unwrap();
}

/// @brief 取错误类别；结果不是错误即判用例失败。
template <typename T>
AnalysisDbErrorKind takeErrorKind(ca::Result<T, AnalysisDbError>&& result)
{
    EXPECT_TRUE(result.is_err());
    if (result.is_err()) return std::move(result).unwrap_err().kind;
    return AnalysisDbErrorKind::Sqlite;
}

// -- 覆盖记录 ----------------------------------------------------------------

inline DbRenameRecord classRecord(const char* owner, const char* shadow, const char* token = "")
{
    DbRenameRecord record;
    record.target = RenameTargetKind::Class;
    record.owner  = Utf8String::from_cstr(owner);
    record.shadow = Utf8String::from_cstr(shadow);
    record.token  = Utf8String::from_cstr(token);
    return record;
}

inline DbRenameRecord memberRecord(DbMemberKind kind, const char* owner, const char* name,
                                   const char* desc, const char* shadow, const char* token = "")
{
    DbRenameRecord record;
    record.target     = RenameTargetKind::Member;
    record.memberKind = kind;
    record.owner      = Utf8String::from_cstr(owner);
    record.name       = Utf8String::from_cstr(name);
    record.desc       = Utf8String::from_cstr(desc);
    record.shadow     = Utf8String::from_cstr(shadow);
    record.token      = Utf8String::from_cstr(token);
    return record;
}

// -- 类事实输入 --------------------------------------------------------------

/// @brief 一个方法成员输入（`access` 缺省为 public）。
inline DbMemberInput methodInput(const char* name, const char* desc, ca::i32 access = 0x0001)
{
    DbMemberInput member;
    member.kind       = DbMemberKind::Method;
    member.name       = Utf8String::from_cstr(name);
    member.descriptor = Utf8String::from_cstr(desc);
    member.access     = access;
    return member;
}

/// @brief 一个字段成员输入（`access` 缺省为 public）。
inline DbMemberInput fieldInput(const char* name, const char* desc, ca::i32 access = 0x0001)
{
    DbMemberInput member;
    member.kind       = DbMemberKind::Field;
    member.name       = Utf8String::from_cstr(name);
    member.descriptor = Utf8String::from_cstr(desc);
    member.access     = access;
    return member;
}

/// @brief 一个类的入库输入：内部名、父类（空 = 无）；成员用 `withMethod` /
///        `withField` 追加（输入类型是 move-only 的，不能走初始化列表）。
inline DbClassInput classInput(const char* name, const char* superName)
{
    DbClassInput input;
    input.internalName = Utf8String::from_cstr(name);
    input.superName    = Utf8String::from_cstr(superName);
    return input;
}

/// @brief 给类输入追加一个方法。
inline DbClassInput& withMethod(DbClassInput& input, const char* name, const char* descriptor)
{
    input.members.push_back(methodInput(name, descriptor));
    return input;
}

/// @brief 给类输入追加一个字段。
inline DbClassInput& withField(DbClassInput& input, const char* name, const char* descriptor)
{
    input.members.push_back(fieldInput(name, descriptor));
    return input;
}

/// @brief 给类输入追加一个接口。
inline void addInterface(DbClassInput& input, const char* interfaceName)
{
    input.interfaces.push_back(Utf8String::from_cstr(interfaceName));
}

inline void ingestOrDie(AnalysisDb& db, std::vector<DbClassInput> classes)
{
    auto result = db.ingestClasses(0, std::move(classes));
    ASSERT_TRUE(result.is_ok());
}

// -- 条目身份 ----------------------------------------------------------------

/// @brief 64 位小写十六进制测试锚：单字符重复填充。
inline std::string shaOf(char seed)
{
    return std::string(64, seed);
}

inline DbEntryInput entryInput(const std::string& path, const char* kind, const std::string& sha,
                               ca::i64 size = 16, bool regular = true)
{
    DbEntryInput input;
    input.path =
        Utf8String::from_data(reinterpret_cast<const ca::u8*>(path.data()), path.size());
    input.kind   = Utf8String::from_cstr(kind);
    input.size   = size;
    input.sha256 =
        Utf8String::from_data(reinterpret_cast<const ca::u8*>(sha.data()), sha.size());
    input.regular = regular;
    return input;
}

// -- 引用事实 ----------------------------------------------------------------

/// @brief 类头引用（super / interfaces）：Type 种类，指令序号 -1。
inline DbReferenceRecord headerRef(const char* sourceClass, const char* targetClass)
{
    DbReferenceRecord record;
    record.kind             = DbReferenceKind::Type;
    record.insnIndex        = -1;
    record.sourceClass      = Utf8String::from_cstr(sourceClass);
    record.targetClass      = Utf8String::from_cstr(targetClass);
    return record;
}

/// @brief 方法体内某条指令的引用。
inline DbReferenceRecord refAt(const char* sourceClass, const char* sourceMethod,
                               const char* sourceDescriptor, ca::i64 insnIndex,
                               DbReferenceKind kind, const char* targetClass,
                               const char* targetName    = "",
                               const char* targetDescriptor = "")
{
    DbReferenceRecord record;
    record.kind             = kind;
    record.insnIndex        = insnIndex;
    record.sourceClass      = Utf8String::from_cstr(sourceClass);
    record.sourceMethod     = Utf8String::from_cstr(sourceMethod);
    record.sourceDescriptor = Utf8String::from_cstr(sourceDescriptor);
    record.targetClass      = Utf8String::from_cstr(targetClass);
    record.targetName       = Utf8String::from_cstr(targetName);
    record.targetDescriptor = Utf8String::from_cstr(targetDescriptor);
    return record;
}

/// @brief 方法体内第 0 条指令的引用。
inline DbReferenceRecord methodRef(const char* sourceClass, const char* sourceMethod,
                                   const char* sourceDescriptor, DbReferenceKind kind,
                                   const char* targetClass, const char* targetName    = "",
                                   const char* targetDescriptor = "")
{
    return refAt(sourceClass, sourceMethod, sourceDescriptor, 0, kind, targetClass, targetName,
                 targetDescriptor);
}

inline void replaceRefsOrDie(AnalysisDb& db, std::vector<DbReferenceRecord> references)
{
    auto result = db.replaceReferences(0, std::move(references));
    ASSERT_TRUE(result.is_ok());
}

// -- 搜索语料 ----------------------------------------------------------------

inline DbEntryInput searchEntry(const std::string& path, char shaSeed)
{
    DbEntryInput entry;
    entry.path =
        Utf8String::from_data(reinterpret_cast<const ca::u8*>(path.data()), path.size());
    entry.kind    = Utf8String::from_cstr("class");
    entry.size    = 64;
    const std::string sha(64, shaSeed);
    entry.sha256  = Utf8String::from_data(reinterpret_cast<const ca::u8*>(sha.data()), sha.size());
    entry.regular = true;
    return entry;
}

inline DbClassInput searchClass(const char* name, ca::i64 entryId)
{
    DbClassInput input;
    input.internalName = Utf8String::from_cstr(name);
    input.superName    = Utf8String::from_cstr("java/lang/Object");
    input.access       = 0x0021;
    input.version      = 52;
    input.entryId      = entryId;
    return input;
}

/// @brief 活跃条目 path → entry_id（类关联用）。
inline std::map<std::string, ca::i64> searchLiveEntryIds(AnalysisDb& db, ca::i64 inputId)
{
    std::map<std::string, ca::i64> ids;
    auto listed = db.listEntries(inputId);
    EXPECT_TRUE(listed.is_ok());
    for (const DbEntryInfo& row : std::move(listed).unwrap()) {
        if (!row.tombstoned) ids[row.path.to_std_string()] = row.entryId;
    }
    return ids;
}

inline std::vector<std::string> searchRowNames(const DbClassSearchPage& page)
{
    std::vector<std::string> names;
    names.reserve(page.rows.size());
    for (const DbClassSearchRow& row : page.rows) {
        names.push_back(row.internalName.to_std_string());
    }
    return names;
}

inline DbClassSearchQuery searchQuery(const char* needle, DbTextMatchKind match, bool caseSensitive)
{
    DbClassSearchQuery query;
    query.needle       = Utf8String::from_cstr(needle);
    query.match        = match;
    query.caseSensitive = caseSensitive;
    return query;
}

// -- 裸连接上的查询计划断言 ---------------------------------------------------

/// @brief 裸 sqlite3 只读连接（AnalysisDb 已 save + close 后使用）。
inline sqlite3* openRawReadOnly(const std::filesystem::path& path)
{
    sqlite3* handle = nullptr;
    EXPECT_EQ(SQLITE_OK, sqlite3_open_v2(path.string().c_str(), &handle,
                                         SQLITE_OPEN_READONLY, nullptr));
    return handle;
}

/// @brief 裸连接上的标量查询；SQL 由测试内给定，失败即致命。
inline ca::i64 rawScalar(sqlite3* db, const char* sql)
{
    sqlite3_stmt* statement = nullptr;
    EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(db, sql, -1, &statement, nullptr));
    EXPECT_EQ(SQLITE_ROW, sqlite3_step(statement));
    const ca::i64 value = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    return value;
}

/// @brief EXPLAIN QUERY PLAN 的 detail 列（列 3）逐行收集。
inline std::vector<std::string> rawQueryPlanDetails(sqlite3* db, const std::string& sql)
{
    sqlite3_stmt* statement = nullptr;
    EXPECT_EQ(SQLITE_OK, sqlite3_prepare_v2(db, ("EXPLAIN QUERY PLAN " + sql).c_str(), -1,
                                            &statement, nullptr));
    std::vector<std::string> details;
    while (sqlite3_step(statement) == SQLITE_ROW) {
        const auto* text = sqlite3_column_text(statement, 3);
        details.emplace_back(text != nullptr ? reinterpret_cast<const char*>(text) : "");
    }
    sqlite3_finalize(statement);
    return details;
}

/// @brief 计划里存在走指定索引的 SEARCH 行（索引下探证据；老版 SQLite 的
///        "SEARCH TABLE refs AS r USING INDEX x" 与新版 "SEARCH r USING INDEX x"
///        两种 detail 文案都命中）。
inline bool hasSearchOnIndex(const std::vector<std::string>& details, const char* indexName)
{
    for (const auto& detail : details) {
        if (detail.find("SEARCH") != std::string::npos &&
            detail.find(indexName) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// @brief refs（别名 r）被裸 SCAN（无 USING 的全表扫）即回归。
///
/// 文本分支允许 "SCAN r USING PARTIAL INDEX refs_target_text"（部分索引全扫），
/// 裸表扫才是漏建索引的信号。
inline bool hasBareRefsScan(const std::vector<std::string>& details)
{
    for (const auto& detail : details) {
        const bool refsScan = detail.rfind("SCAN", 0) == 0 &&
                              (detail.find("refs") != std::string::npos ||
                               detail.rfind("SCAN r", 0) == 0);
        if (refsScan && detail.find("USING") == std::string::npos) {
            return true;
        }
    }
    return false;
}

}   // namespace mjbase::project::db_test

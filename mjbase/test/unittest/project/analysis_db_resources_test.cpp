/// @file
/// @brief 资源串事实面：整库替换、文本搜索、旧库原地迁移与查询计划。
#include <gtest/gtest.h>

#include <sqlite3.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db.hpp"
#include "test_helper.hpp"
#include "analysis_db_test_util.hpp"

using namespace mjbase::project;
using ca::str::Utf8String;
using ca::str::Utf8StringRef;
using namespace mjbase::project::db_test;

namespace {

DbResourceSearchQuery resourceQuery(const char* needle, DbTextMatchKind match,
                                    bool caseSensitive)
{
    DbResourceSearchQuery query;
    query.needle        = Utf8String::from_cstr(needle);
    query.match         = match;
    query.caseSensitive = caseSensitive;
    return query;
}

///命中行压成 `entryPath|value` 键（行序即 (entry path, value) 全序）。
std::vector<std::string> resourceKeys(const DbResourceSearchPage& page)
{
    std::vector<std::string> keys;
    keys.reserve(page.rows.size());
    for (const DbResourceSearchRow& row : page.rows) {
        keys.push_back(row.entryPath.to_std_string() + "|" + row.value.to_std_string());
    }
    return keys;
}

DbEntryInput resourceEntry(const std::string& path, const std::string& kind, char shaSeed)
{
    DbEntryInput entry;
    entry.path =
        Utf8String::from_data(reinterpret_cast<const ca::u8*>(path.data()), path.size());
    entry.kind   = Utf8String::from_data(reinterpret_cast<const ca::u8*>(kind.data()),
                                         kind.size());
    entry.size   = 64;
    const std::string sha(64, shaSeed);
    entry.sha256 = Utf8String::from_data(reinterpret_cast<const ca::u8*>(sha.data()),
                                         sha.size());
    entry.regular = true;
    return entry;
}

DbResourceEntryInput resourceInput(ca::i64 entryId, std::vector<const char*> values)
{
    DbResourceEntryInput input;
    input.entryId = entryId;
    for (const char* value : values) input.values.push_back(Utf8String::from_cstr(value));
    return input;
}

}   // namespace

///v12 旧库开 ReadWrite 原地迁移到 v13（纯新增资源面一表）：存量事实零损失、
///新面空库可查可写；ReadOnly 旧库与 v11 旧库 fail-loud（迁移窗随 n-1 政策
///前移——v12 落地时按同款政策删除 v10→v11 步）。
TEST(MjAnalysisDbTest, MigratesResourcesFromV12InPlace)
{
    const auto fabricate = [](const std::filesystem::path& path, int version) {
        {
            auto db = openOrDie(path);
            auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
            ASSERT_TRUE(inputId.is_ok());
            const ca::i64 jar = inputId.unwrap();
            std::vector<DbEntryInput> entries;
            entries.push_back(searchEntry("demo/Mig.class", 'd'));
            ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
            const auto live = searchLiveEntryIds(db, jar);
            std::vector<DbClassInput> classes;
            classes.push_back(searchClass("demo/Mig", live.at("demo/Mig.class")));
            ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());
            ASSERT_TRUE(db.save().is_ok());
        }

        // 裸读写连接把库压回旧版：资源面表整体摘除 + user_version 落指定版。
        sqlite3* rw = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open_v2(path.string().c_str(), &rw,
                                             SQLITE_OPEN_READWRITE, nullptr));
        const auto execRaw = [rw](const char* sql) {
            char*     message = nullptr;
            const int rc      = sqlite3_exec(rw, sql, nullptr, nullptr, &message);
            sqlite3_free(message);
            return rc;
        };
        ASSERT_EQ(SQLITE_OK, execRaw("DROP TABLE resources"));
        const std::string versionSql = "PRAGMA user_version=" + std::to_string(version);
        ASSERT_EQ(SQLITE_OK, execRaw(versionSql.c_str()));
        sqlite3_close(rw);
    };

    // ReadWrite 重开：原地纯新增迁移，版本落 v13。
    {
        const auto path = freshDbPath("resources_v12_migrate");
        fabricate(path, 12);

        auto db = openOrDie(path);
        EXPECT_EQ(kAnalysisDbSchemaVersion, db.schemaVersion());
        EXPECT_EQ(13U, kAnalysisDbSchemaVersion);

        // 存量事实零损失：类照常可查；新面空库可查（表已重建）。
        auto classPage = db.searchClassesPaged(
            searchQuery("Mig", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(classPage.is_ok());
        EXPECT_EQ(1U, std::move(classPage).unwrap().total);
        DbResourceSearchQuery resources;
        auto resourcesPage = db.searchResourceStringsPaged(resources, 100, 0);
        ASSERT_TRUE(resourcesPage.is_ok());
        EXPECT_EQ(0U, std::move(resourcesPage).unwrap().total);

        // 迁移后新面照常可写（写路径走新表无残留态；input 稳定身份复取）。
        auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
        ASSERT_TRUE(inputId.is_ok());
        const auto live = searchLiveEntryIds(db, inputId.unwrap());
        std::vector<DbResourceEntryInput> inputs;
        DbResourceEntryInput              resourceInput;
        resourceInput.entryId = live.at("demo/Mig.class");
        resourceInput.values.push_back(Utf8String::from_cstr("mig resource"));
        inputs.push_back(std::move(resourceInput));
        ASSERT_TRUE(db.replaceResources(0, std::move(inputs)).is_ok());
        auto after = db.searchResourceStringsPaged(
            resourceQuery("mig", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(after.is_ok());
        EXPECT_EQ(1U, std::move(after).unwrap().total);
    }

    // ReadOnly 旧库：不迁移，Schema fail-loud。
    {
        const auto path = freshDbPath("resources_v12_readonly");
        fabricate(path, 12);
        auto result = AnalysisDb::open(refOf(path.string()), AnalysisDbOpenMode::ReadOnly);
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(AnalysisDbErrorKind::Schema, std::move(result).unwrap_err().kind);
    }

    // v11 旧库（隔代）：n-1 政策之外，fail-loud。
    {
        const auto path = freshDbPath("resources_v11_fail");
        fabricate(path, 11);
        auto result = AnalysisDb::open(refOf(path.string()), AnalysisDbOpenMode::ReadWrite);
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(AnalysisDbErrorKind::Schema, std::move(result).unwrap_err().kind);
    }
}

/// @brief number_literals 的计划回归：三条部分索引只对能静态蕴含其谓词的
///        WHERE 启用。参数化等值 member_id=?1 蕴含不了 != 0——
///        replaceNumbersFromMember 的切片 DELETE 没有字面量谓词时退化为
///        全表扫（消费方整库导入 4 万次逐成员替换实测约 47 分钟）；收窄键
///        部分索引（IS NOT NULL 谓词）参数化等值可蕴含，无需字面量。
///        EXPLAIN 计划在 prepare 期定型，?1 不绑即生产计划；DELETE 语句
///        镜像 replaceNumbersFromMember。
TEST(MjAnalysisDbTest, NumberLiteralQueryPlansProbePartialIndex)
{
    const auto path = freshDbPath("number_literal_plans");
    {
        auto db = openOrDie(path);
        ASSERT_TRUE(db.save().is_ok());
        ASSERT_TRUE(db.close().is_ok());
    }

    sqlite3* raw = openRawReadOnly(path);
    ASSERT_NE(nullptr, raw);

    const auto bareNumberLiteralsScan = [](const std::vector<std::string>& details) {
        for (const auto& detail : details) {
            if (detail.rfind("SCAN", 0) == 0 &&
                (detail.find("number_literals") != std::string::npos ||
                 detail.rfind("SCAN n", 0) == 0) &&
                detail.find("USING") == std::string::npos) {
                return true;
            }
        }
        return false;
    };

    // 切片 DELETE（镜像 replaceNumbersFromMember）：字面量 member_id != 0
    // 谓词换 number_literals_member 部分索引下探；该谓词看似恒真实不可删。
    {
        auto details = rawQueryPlanDetails(
            raw, "DELETE FROM number_literals WHERE member_id=?1 AND member_id != 0");
        EXPECT_TRUE(hasSearchOnIndex(details, "number_literals_member"));
        EXPECT_FALSE(bareNumberLiteralsScan(details));
    }
    // 反例钉死陷阱：去掉字面量谓词的语句形状（参数化等值单独出现）就是
    // 裸扫——生产语句不得漂回此形态。
    {
        auto details = rawQueryPlanDetails(
            raw, "DELETE FROM number_literals WHERE member_id=?1");
        EXPECT_FALSE(hasSearchOnIndex(details, "number_literals_member"));
        EXPECT_TRUE(bareNumberLiteralsScan(details));
    }

    // 收窄键单探（searchNumbers 的 OR 分支项）：IS NOT NULL 谓词可由参数化
    // 等值蕴含，两键各自下探，无需字面量谓词。
    {
        auto details = rawQueryPlanDetails(
            raw, "SELECT literal_id FROM number_literals WHERE value_int=?1");
        EXPECT_TRUE(hasSearchOnIndex(details, "number_literals_value_int"));
        EXPECT_FALSE(bareNumberLiteralsScan(details));
    }
    {
        auto details = rawQueryPlanDetails(
            raw, "SELECT literal_id FROM number_literals WHERE value_bits=?1");
        EXPECT_TRUE(hasSearchOnIndex(details, "number_literals_value_bits"));
        EXPECT_FALSE(bareNumberLiteralsScan(details));
    }

    sqlite3_close(raw);
}


///整库单事务替换：同条目同值折叠、空输入清空、未登记条目整批回滚旧表保持、
///批次锚复用 input 作用域（(1, input_id) 去重各一行）、批身份校验。
TEST(MjAnalysisDbTest, ReplaceResourcesRebuildsAtomically)
{
    const auto path = freshDbPath("resources_replace");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(resourceEntry("data/notice.txt", "resource", 'a'));
    entries.push_back(resourceEntry("data/other.bin", "resource", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);
    const ca::i64 notice = live.at("data/notice.txt");
    const ca::i64 other  = live.at("data/other.bin");

    //整库替换 + 同条目同值折叠（重复行 UNIQUE DO NOTHING）。
    {
        std::vector<DbResourceEntryInput> inputs;
        inputs.push_back(resourceInput(notice, {"Hello", "Hello", "World"}));
        inputs.push_back(resourceInput(other, {"alpha"}));
        auto replaced = db.replaceResources(0, std::move(inputs));
        ASSERT_TRUE(replaced.is_ok());
        EXPECT_EQ(4U, std::move(replaced).unwrap());   // 按输入记录数计

        auto page = db.searchResourceStringsPaged(
            resourceQuery("", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|Hello",
                                            "data/notice.txt|World",
                                            "data/other.bin|alpha"}),
                  resourceKeys(result));
    }

    //重跑整库替换：旧行全部让位（整库语义，非逐条目合并）。
    {
        std::vector<DbResourceEntryInput> inputs;
        inputs.push_back(resourceInput(notice, {"fresh"}));
        ASSERT_TRUE(db.replaceResources(0, std::move(inputs)).is_ok());
        auto page = db.searchResourceStringsPaged(
            resourceQuery("", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ(std::vector<std::string>{"data/notice.txt|fresh"}, resourceKeys(result));
    }

    //空输入 = 清空全表。
    {
        ASSERT_TRUE(db.replaceResources(0, {}).is_ok());
        auto page = db.searchResourceStringsPaged(
            resourceQuery("", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }

    //未登记条目：Invalid 整批回滚，旧表保持调用前原状。
    {
        std::vector<DbResourceEntryInput> inputs;
        inputs.push_back(resourceInput(notice, {"kept"}));
        inputs.push_back(resourceInput(999999, {"ghost"}));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceResources(0, std::move(inputs))));
        auto page = db.searchResourceStringsPaged(
            resourceQuery("kept", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }

    //批次锚：input 作用域去重各一行；批身份校验（未收尾批次才可写）。
    {
        DbProducerInput producerInput;
        producerInput.key   = Utf8String::from_cstr("test.resources");
        producerInput.name  = Utf8String::from_cstr("resources test");
        auto registered     = db.registerProducer(producerInput);
        ASSERT_TRUE(registered.is_ok());
        auto batch = db.openBatch(registered.unwrap(), DbBatchKind::FullImport,
                                  S("lib/app.jar"));
        ASSERT_TRUE(batch.is_ok());
        const ca::i64 batchId = batch.unwrap();

        std::vector<DbResourceEntryInput> inputs;
        inputs.push_back(resourceInput(notice, {"batched"}));
        inputs.push_back(resourceInput(other, {"batched2"}));
        ASSERT_TRUE(db.replaceResources(batchId, std::move(inputs)).is_ok());

        auto batches = db.listBatches(std::nullopt);
        ASSERT_TRUE(batches.is_ok());
        bool foundBatch = false;
        for (const DbBatchInfo& info : std::move(batches).unwrap()) {
            if (info.batchId != batchId) continue;
            foundBatch = true;
            EXPECT_EQ(1, info.scopeCount);   // 同 input 两条目去重 → 单锚行
        }
        EXPECT_TRUE(foundBatch);

        //已收尾批次拒写（validateOpenBatchForWrite 同款门）。
        ASSERT_TRUE(db.closeBatch(batchId, DbBatchCounts{}).is_ok());
        std::vector<DbResourceEntryInput> again;
        again.push_back(resourceInput(notice, {"late"}));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceResources(batchId, std::move(again))));
    }

    //负批 id：Invalid。
    {
        std::vector<DbResourceEntryInput> inputs;
        inputs.push_back(resourceInput(notice, {"x"}));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceResources(-1, std::move(inputs))));
    }
}

///文本面三档 × 折叠/字节敏感、LIKE/GLOB 元字符转义、墓碑条目不可见、
///(entry path, value) 全序、窗口拼接与负值。
TEST(MjAnalysisDbTest, SearchResourceStringsMatchValueAndPage)
{
    const auto path = freshDbPath("search_resources_match");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(resourceEntry("data/notice.txt", "resource", 'a'));
    entries.push_back(resourceEntry("data/other.bin", "resource", 'b'));
    entries.push_back(resourceEntry("data/gone.txt", "resource", 'c'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto firstLive = searchLiveEntryIds(db, jar);
    const ca::i64 goneEntry = firstLive.at("data/gone.txt");

    //重导入去掉 gone.txt（墓碑）。
    std::vector<DbEntryInput> reduced;
    reduced.push_back(resourceEntry("data/notice.txt", "resource", 'a'));
    reduced.push_back(resourceEntry("data/other.bin", "resource", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(reduced)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbResourceEntryInput> inputs;
    inputs.push_back(resourceInput(live.at("data/notice.txt"),
                                   {"Hello World", "hello there", "WILDCARD*star",
                                    "under_score"}));
    inputs.push_back(resourceInput(live.at("data/other.bin"), {"hello darkness"}));
    inputs.push_back(resourceInput(goneEntry, {"ghost string"}));   // 墓碑条目：不可见
    ASSERT_TRUE(db.replaceResources(0, std::move(inputs)).is_ok());

    //contains 不敏感：LOWER 折叠全量命中（墓碑行不可见）。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("HELLO", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|Hello World",
                                            "data/notice.txt|hello there",
                                            "data/other.bin|hello darkness"}),
                  resourceKeys(result));
    }
    //contains 字节敏感：大写 needle 不折叠。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("HELLO", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //prefix / exact 两档（折叠路径）。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("hello w", DbTextMatchKind::Prefix, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|Hello World"}),
                  resourceKeys(std::move(page).unwrap()));
    }
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("HELLO WORLD", DbTextMatchKind::Exact, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|Hello World"}),
                  resourceKeys(std::move(page).unwrap()));
    }
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("hello darkness", DbTextMatchKind::Exact, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ((std::vector<std::string>{"data/other.bin|hello darkness"}),
                  resourceKeys(std::move(page).unwrap()));
    }
    //敏感档 GLOB 元字符转义：needle 内 * 字面命中。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("D*star", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|WILDCARD*star"}),
                  resourceKeys(std::move(page).unwrap()));
    }
    //不敏感档 LIKE 元字符转义：_ 字面命中（LOWER 折叠后 _ 仍需转义）。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("R_SC", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|under_score"}),
                  resourceKeys(std::move(page).unwrap()));
    }
    //needle 为空：全量（资源行无作用域参数，空串 = 不做文本过滤）。
    {
        auto page = db.searchResourceStringsPaged(
            resourceQuery("", DbTextMatchKind::Contains, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(5U, std::move(page).unwrap().total);
    }
    //窗口拼接：各页按 offset 升序拼接 = 全量，不重不漏；total 跨页一致。
    {
        std::vector<std::string> stitched;
        for (const ca::i64 offset : {ca::i64{0}, ca::i64{2}, ca::i64{4}}) {
            auto page = db.searchResourceStringsPaged(
                resourceQuery("", DbTextMatchKind::Contains, true), 2, offset);
            ASSERT_TRUE(page.is_ok());
            const auto result = std::move(page).unwrap();
            EXPECT_EQ(5U, result.total);
            for (auto& row : result.rows) {
                stitched.push_back(row.entryPath.to_std_string() + "|" +
                                   row.value.to_std_string());
            }
        }
        EXPECT_EQ((std::vector<std::string>{"data/notice.txt|Hello World",
                                            "data/notice.txt|WILDCARD*star",
                                            "data/notice.txt|hello there",
                                            "data/notice.txt|under_score",
                                            "data/other.bin|hello darkness"}),
                  stitched);
    }
    //负窗口：Invalid。
    {
        DbResourceSearchQuery query;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchResourceStringsPaged(query, -1, 0)));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchResourceStringsPaged(query, 10, -1)));
    }
}

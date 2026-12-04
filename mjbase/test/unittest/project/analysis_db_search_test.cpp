/// @file
/// @brief 文本搜索：类搜索与成员搜索的匹配档、作用域、行序与分页窗口。
#include <gtest/gtest.h>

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

//-- 类文本搜索（searchClassesPaged）------------------------------------------

///文本面三档 × 折叠/字节敏感、path 双面命中、作用域 AND、LIKE/GLOB 转义。
TEST(MjAnalysisDbTest, SearchClassesMatchesTextScopesAndWildcards)
{
    const auto path = freshDbPath("search_classes_match");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(searchEntry("demo/Widget.class", 'a'));
    entries.push_back(searchEntry("demo/Boxed.class", 'b'));
    entries.push_back(searchEntry("demo/p_ct.class", 'c'));
    entries.push_back(searchEntry("demo/axb.class", 'd'));
    entries.push_back(searchEntry("demo/a%b.class", 'e'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    classes.push_back(searchClass("demo/Widget", live.at("demo/Widget.class")));
    classes.push_back(searchClass("demo/Boxed", live.at("demo/Boxed.class")));
    classes.push_back(searchClass("demo/PctMatch", live.at("demo/p_ct.class")));
    classes.push_back(searchClass("demo/Axb", live.at("demo/axb.class")));
    classes.push_back(searchClass("demo/AB", live.at("demo/a%b.class")));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    //contains 不敏感：折叠命中（needle 大写/混合同面）。
    {
        auto page = db.searchClassesPaged(searchQuery("WID", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Widget", result.rows[0].internalName.to_std_string());
        EXPECT_EQ("demo/Widget.class", result.rows[0].entryPath.to_std_string());
    }
    //contains 字节敏感：大小写不折叠，大写 needle 落空。
    {
        auto page = db.searchClassesPaged(searchQuery("WID", DbTextMatchKind::Contains, true),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //path 双面：needle 只在条目 path 出现（internal_name 不含 ".class"）。
    {
        auto page = db.searchClassesPaged(
            searchQuery("widget.class", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Widget", result.rows[0].internalName.to_std_string());
    }
    //prefix 不敏感：demo/ 前缀命中全部 demo 类，行序按 (path, name)——path
    //首段 'B'/'W'（大写）字节序先于小写 'a'/'p'，'%'(0x25) 先于 'x'。
    {
        auto page = db.searchClassesPaged(searchQuery("DEMO/", DbTextMatchKind::Prefix, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(5U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Boxed", "demo/Widget", "demo/AB",
                                            "demo/Axb", "demo/PctMatch"}),
                  searchRowNames(result));
    }
    //exact 不敏感 vs 字节敏感。
    {
        auto folded = db.searchClassesPaged(
            searchQuery("demo/boxed", DbTextMatchKind::Exact, false), 100, 0);
        ASSERT_TRUE(folded.is_ok());
        EXPECT_EQ(1U, std::move(folded).unwrap().total);
        auto byteWise = db.searchClassesPaged(
            searchQuery("demo/Boxed", DbTextMatchKind::Exact, true), 100, 0);
        ASSERT_TRUE(byteWise.is_ok());
        EXPECT_EQ(1U, std::move(byteWise).unwrap().total);
        auto wrongCase = db.searchClassesPaged(
            searchQuery("demo/boxed", DbTextMatchKind::Exact, true), 100, 0);
        ASSERT_TRUE(wrongCase.is_ok());
        EXPECT_EQ(0U, std::move(wrongCase).unwrap().total);
    }
    //LIKE 转义：'_' 不吞任意单字符（p_ct 不命中 axb 的 path 面）。
    {
        auto page = db.searchClassesPaged(searchQuery("p_ct", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/PctMatch", result.rows[0].internalName.to_std_string());
    }
    //LIKE 转义：'%' 不当通配（a%b 不命中 axb）。
    {
        auto page = db.searchClassesPaged(searchQuery("a%b", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/AB", result.rows[0].internalName.to_std_string());
    }
    //LIKE 转义：'_' 不当单字符通配（a_b 无字面命中；未转义会吸进 axb）。
    {
        auto page = db.searchClassesPaged(searchQuery("a_b", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //作用域 owner：字节精确（AND 于文本面）。
    {
        DbClassSearchQuery query = searchQuery("id", DbTextMatchKind::Contains, false);
        query.owner = Utf8String::from_cstr("demo/Widget");
        auto page = db.searchClassesPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Widget", result.rows[0].internalName.to_std_string());
    }
    {
        DbClassSearchQuery query = searchQuery("id", DbTextMatchKind::Contains, false);
        query.owner = Utf8String::from_cstr("demo/widget");   // 大小写不折叠（字节语义）
        auto page = db.searchClassesPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //作用域 packagePrefix：字节前缀（无 '/' 边界，与工作副本扫描面同语义）。
    {
        DbClassSearchQuery query = searchQuery("class", DbTextMatchKind::Contains, false);
        query.packagePrefix = Utf8String::from_cstr("demo/B");
        auto page = db.searchClassesPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Boxed", result.rows[0].internalName.to_std_string());
    }
    //GLOB 元字符进 needle（'[' 字面化不裂查询）。
    {
        auto page = db.searchClassesPaged(searchQuery("a[", DbTextMatchKind::Contains, true),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
}

///可见域（活跃锚跨输入并集、墓碑/无锚出）、空 needle 全量、窗口语义。
TEST(MjAnalysisDbTest, SearchClassesPagesLiveAnchoredClassesDeterministically)
{
    const auto path = freshDbPath("search_classes_page");
    auto       db   = openOrDie(path);
    auto first = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(first.is_ok());
    const ca::i64 jar = first.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(searchEntry("demo/Widget.class", 'a'));
    entries.push_back(searchEntry("demo/Gone.class", 'b'));
    entries.push_back(searchEntry("dup/Same.class", 'c'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto firstLive = searchLiveEntryIds(db, jar);
    const ca::i64 goneEntry = firstLive.at("demo/Gone.class");

    //墓碑：同输入重导，缺 demo/Gone.class → 该条目入墓碑（类行不删）。
    std::vector<DbEntryInput> reduced;
    reduced.push_back(searchEntry("demo/Widget.class", 'a'));
    reduced.push_back(searchEntry("dup/Same.class", 'c'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(reduced)).is_ok());
    auto live = searchLiveEntryIds(db, jar);

    //第二输入同 path 条目：跨输入并集，同 path 双行按 internal_name 定序。
    auto second = db.ensureInput(S("lib/dup.jar"), refOf(std::string(64, '1')), 128);
    ASSERT_TRUE(second.is_ok());
    const ca::i64 dupJar = second.unwrap();
    std::vector<DbEntryInput> dupEntries;
    dupEntries.push_back(searchEntry("dup/Same.class", 'f'));
    ASSERT_TRUE(db.ingestEntries(0, dupJar, std::move(dupEntries)).is_ok());
    const auto dupLive = searchLiveEntryIds(db, dupJar);

    std::vector<DbClassInput> classes;
    classes.push_back(searchClass("demo/Widget", live.at("demo/Widget.class")));
    classes.push_back(searchClass("demo/Gone", goneEntry));   // 墓碑锚：不在可见域
    classes.push_back(searchClass("demo/NoAnchor", 0));       // 无锚类：不在可见域
    classes.push_back(searchClass("dup/Alpha", live.at("dup/Same.class")));
    classes.push_back(searchClass("dup/Beta", dupLive.at("dup/Same.class")));
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    //空 needle 全量：(path, internal_name) BINARY 确定序（"demo/…" 的
    //'e' < "dup/…" 的 'u'）；墓碑锚/无锚类不在面内（悬垂锚经 FK 约束
    //不可达）。
    {
        DbClassSearchQuery query;
        auto page = db.searchClassesPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Widget", "dup/Alpha", "dup/Beta"}),
                  searchRowNames(result));
        EXPECT_EQ("demo/Widget.class", result.rows[0].entryPath.to_std_string());
        EXPECT_EQ("dup/Same.class", result.rows[1].entryPath.to_std_string());
        EXPECT_EQ("dup/Same.class", result.rows[2].entryPath.to_std_string());
    }
    //窗口：offset 跳行、limit 截尾；total 恒全量。
    {
        DbClassSearchQuery query;
        auto page = db.searchClassesPaged(query, 1, 1);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"dup/Alpha"}), searchRowNames(result));
    }
    {
        DbClassSearchQuery query;
        auto page = db.searchClassesPaged(query, 0, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_TRUE(result.rows.empty());
    }
    {
        DbClassSearchQuery query;
        auto page = db.searchClassesPaged(query, 100, 9999);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_TRUE(result.rows.empty());
    }
    //负窗口：Invalid。
    {
        DbClassSearchQuery query;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchClassesPaged(query, -1, 0)));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchClassesPaged(query, 10, -1)));
    }
}

//-- 成员文本搜索（searchMembersPaged）----------------------------------------

namespace {

DbMemberSearchQuery memberQuery(const char* needle, DbTextMatchKind match, bool caseSensitive)
{
    DbMemberSearchQuery query;
    query.needle        = Utf8String::from_cstr(needle);
    query.match         = match;
    query.caseSensitive = caseSensitive;
    return query;
}

///命中行压成 `owner|name|descriptor|kind` 键，便于整序断言。
std::vector<std::string> memberKeys(const DbMemberSearchPage& page)
{
    std::vector<std::string> keys;
    keys.reserve(page.rows.size());
    for (const DbMemberSearchRow& row : page.rows) {
        keys.push_back(row.internalName.to_std_string() + "|" + row.name.to_std_string() +
                       "|" + row.descriptor.to_std_string() + "|" +
                       (row.kind == DbMemberKind::Field ? "field" : "method"));
    }
    return keys;
}

}   // namespace

///五文本面（类内部名/name/descriptor/signature/复合串）× 匹配档 × 折叠/字节
///敏感、kind 过滤、owner/packagePrefix 作用域 AND、墓碑/无锚类不可见、
///(path, internal_name, name, descriptor, kind) BINARY 确定行序。
TEST(MjAnalysisDbTest, SearchMembersMatchesTextFacesScopesAndKindFilter)
{
    const auto path = freshDbPath("search_members_match");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(searchEntry("demo/Alpha.class", 'a'));
    entries.push_back(searchEntry("demo/Beta.class", 'b'));
    entries.push_back(searchEntry("demo/Gone.class", 'c'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto firstLive = searchLiveEntryIds(db, jar);
    const ca::i64 goneEntry = firstLive.at("demo/Gone.class");

    //墓碑：同输入重导缺 demo/Gone.class → 该条目入墓碑（类行不删）。
    std::vector<DbEntryInput> reduced;
    reduced.push_back(searchEntry("demo/Alpha.class", 'a'));
    reduced.push_back(searchEntry("demo/Beta.class", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(reduced)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    {
        DbClassInput alpha = searchClass("demo/Alpha", live.at("demo/Alpha.class"));
        alpha.members.push_back(fieldInput("count", "I"));
        alpha.members.push_back(methodInput("run", "()V"));
        DbMemberInput generic = methodInput("generic", "(Ljava/util/List;)V");
        generic.signature = Utf8String::from_cstr("(Ljava/util/List<Ljava/lang/String;>;)V");
        alpha.members.push_back(std::move(generic));
        classes.push_back(std::move(alpha));
    }
    {
        DbClassInput beta = searchClass("demo/Beta", live.at("demo/Beta.class"));
        beta.members.push_back(methodInput("run", "()I"));
        beta.members.push_back(fieldInput("run", "I"));
        beta.members.push_back(methodInput("Widget", "()V"));
        classes.push_back(std::move(beta));
    }
    {
        DbClassInput gone = searchClass("demo/Gone", goneEntry);   //墓碑锚：不可见
        gone.members.push_back(methodInput("ghost", "()V"));
        classes.push_back(std::move(gone));
    }
    {
        DbClassInput noAnchor = searchClass("demo/NoAnchor", 0);   //无锚类：不可见
        noAnchor.members.push_back(methodInput("phantom", "()V"));
        classes.push_back(std::move(noAnchor));
    }
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    //contains 不敏感：needle 折叠命中 name 面（Alpha.run 方法、Beta.run 方法
    //+ 同名字段）；Beta 同名行按 descriptor 定序——"()I" 的 '('(0x28) 字节序
    //先于字段的 "I"(0x49)。
    {
        auto page = db.searchMembersPaged(memberQuery("RUN", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|run|()V|method",
                                            "demo/Beta|run|()I|method",
                                            "demo/Beta|run|I|field"}),
                  memberKeys(result));
    }
    //contains 字节敏感：大写 needle 不折叠，落空。
    {
        auto page = db.searchMembersPaged(memberQuery("RUN", DbTextMatchKind::Contains, true),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //signature 面：泛型签名原文只在 signature 列出现，行原样带回。
    {
        auto page = db.searchMembersPaged(
            memberQuery("List<Ljava/lang/String;>", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Alpha|generic|(Ljava/util/List;)V|method", memberKeys(result)[0]);
        EXPECT_EQ("(Ljava/util/List<Ljava/lang/String;>;)V",
                  result.rows[0].signature.to_std_string());
    }
    //复合串面：跨 owner 与 name 的单空格拼接（"demo/Alpha run ()V "）。
    {
        auto page = db.searchMembersPaged(memberQuery("alpha run", DbTextMatchKind::Contains,
                                                      false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|run|()V|method"}), memberKeys(result));
    }
    //复合串字节parity：signature 为空的行复合串尾留一个空格——exact 折叠等值
    //对无尾空格 needle 落空，带尾空格命中（与扫描面拼接字节序一致）。
    {
        auto bare = db.searchMembersPaged(memberQuery("demo/beta run i", DbTextMatchKind::Exact,
                                                      false),
                                          100, 0);
        ASSERT_TRUE(bare.is_ok());
        EXPECT_EQ(0U, std::move(bare).unwrap().total);
        auto spaced = db.searchMembersPaged(memberQuery("demo/beta run i ", DbTextMatchKind::Exact,
                                                        false),
                                            100, 0);
        ASSERT_TRUE(spaced.is_ok());
        const auto result = std::move(spaced).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Beta|run|I|field"}), memberKeys(result));
    }
    //exact 折叠 vs 字节敏感。
    {
        auto folded = db.searchMembersPaged(memberQuery("widget", DbTextMatchKind::Exact, false),
                                            100, 0);
        ASSERT_TRUE(folded.is_ok());
        EXPECT_EQ(1U, std::move(folded).unwrap().total);
        auto sensitive = db.searchMembersPaged(memberQuery("widget", DbTextMatchKind::Exact, true),
                                               100, 0);
        ASSERT_TRUE(sensitive.is_ok());
        EXPECT_EQ(0U, std::move(sensitive).unwrap().total);
        auto exactCase = db.searchMembersPaged(memberQuery("Widget", DbTextMatchKind::Exact, true),
                                               100, 0);
        ASSERT_TRUE(exactCase.is_ok());
        const auto result = std::move(exactCase).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Beta|Widget|()V|method"}), memberKeys(result));
    }
    //kind 过滤与文本谓词 AND。
    {
        DbMemberSearchQuery query = memberQuery("run", DbTextMatchKind::Contains, false);
        query.memberKind = DbMemberKind::Method;
        auto page = db.searchMembersPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(2U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|run|()V|method",
                                            "demo/Beta|run|()I|method"}),
                  memberKeys(result));
    }
    {
        DbMemberSearchQuery query = memberQuery("run", DbTextMatchKind::Contains, false);
        query.memberKind = DbMemberKind::Field;
        auto page = db.searchMembersPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Beta|run|I|field"}), memberKeys(result));
    }
    //owner / packagePrefix 作用域（与文本谓词 AND）。
    {
        DbMemberSearchQuery query = memberQuery("run", DbTextMatchKind::Contains, false);
        query.owner = Utf8String::from_cstr("demo/Alpha");
        auto page = db.searchMembersPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|run|()V|method"}), memberKeys(result));
    }
    {
        DbMemberSearchQuery query = memberQuery("run", DbTextMatchKind::Contains, false);
        query.packagePrefix = Utf8String::from_cstr("other/");
        auto page = db.searchMembersPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    //可见域：墓碑锚类与无锚类的成员不在面内。
    {
        auto ghost = db.searchMembersPaged(memberQuery("ghost", DbTextMatchKind::Contains, false),
                                           100, 0);
        ASSERT_TRUE(ghost.is_ok());
        EXPECT_EQ(0U, std::move(ghost).unwrap().total);
        auto phantom = db.searchMembersPaged(
            memberQuery("phantom", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(phantom.is_ok());
        EXPECT_EQ(0U, std::move(phantom).unwrap().total);
    }
    //空 needle 全量：(path, internal_name, name, descriptor, kind) BINARY 确定
    //序；Beta 内 'W'(0x57) 字节序先于小写 'r'(0x72)，同名 method/field 由
    //descriptor 分定。
    {
        DbMemberSearchQuery query;
        auto page = db.searchMembersPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(6U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|count|I|field",
                                            "demo/Alpha|generic|(Ljava/util/List;)V|method",
                                            "demo/Alpha|run|()V|method",
                                            "demo/Beta|Widget|()V|method",
                                            "demo/Beta|run|()I|method",
                                            "demo/Beta|run|I|field"}),
                  memberKeys(result));
    }
    //窗口：offset 跳行、limit 截尾；total 恒全量。
    {
        DbMemberSearchQuery query;
        auto page = db.searchMembersPaged(query, 2, 3);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(6U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Beta|Widget|()V|method",
                                            "demo/Beta|run|()I|method"}),
                  memberKeys(result));
    }
    //负窗口：Invalid。
    {
        DbMemberSearchQuery query;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchMembersPaged(query, -1, 0)));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchMembersPaged(query, 10, -1)));
    }
}

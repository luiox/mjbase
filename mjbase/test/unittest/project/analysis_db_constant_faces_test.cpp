/// @file
/// @brief 常量事实面：常量池字符串与数值字面量的切片替换、整库替换、合批替换与搜索。
#include <gtest/gtest.h>

#include <optional>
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

DbStringRecord stringRecord(DbStringKind kind, DbUtf8Facet facet, const char* value)
{
    DbStringRecord record;
    record.kind   = kind;
    record.facet  = facet;
    record.value  = Utf8String::from_cstr(value);
    return record;
}

DbStringSearchQuery stringQuery(const char* needle, DbTextMatchKind match, bool caseSensitive)
{
    DbStringSearchQuery query;
    query.needle        = Utf8String::from_cstr(needle);
    query.match         = match;
    query.caseSensitive = caseSensitive;
    return query;
}

///命中行压成 `owner|kind|value` 键（kind 按消费方文本序：string 先于 utf8）。
std::vector<std::string> stringKeys(const DbStringSearchPage& page)
{
    std::vector<std::string> keys;
    keys.reserve(page.rows.size());
    for (const DbStringSearchRow& row : page.rows) {
        keys.push_back(row.internalName.to_std_string() + "|" +
                       (row.kind == DbStringKind::String ? "string" : "utf8") + "|" +
                       row.value.to_std_string());
    }
    return keys;
}

DbNumberRecord numberRecord(ca::i64 insn, ca::i32 opcode, DbNumberKind kind,
                            std::optional<ca::i64> valueInt, std::optional<ca::i64> valueBits,
                            const char* text)
{
    DbNumberRecord record;
    record.insnIndex = insn;
    record.opcode    = opcode;
    record.kind      = kind;
    record.valueInt  = valueInt;
    record.valueBits = valueBits;
    record.valueText = Utf8String::from_cstr(text);
    return record;
}

}   // namespace

///单文本面（value）× 三档 × 折叠/字节敏感、stringKind 过滤、作用域 AND、
///同类同值 UNIQUE 折叠、墓碑/无锚类不可见、类别文本序 + 窗口/负值。
TEST(MjAnalysisDbTest, SearchStringsMatchValueKindScopesAndFold)
{
    const auto path = freshDbPath("search_strings_match");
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

    std::vector<DbEntryInput> reduced;
    reduced.push_back(searchEntry("demo/Alpha.class", 'a'));
    reduced.push_back(searchEntry("demo/Beta.class", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(reduced)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    classes.push_back(searchClass("demo/Alpha", live.at("demo/Alpha.class")));
    classes.push_back(searchClass("demo/Beta", live.at("demo/Beta.class")));
    classes.push_back(searchClass("demo/Gone", goneEntry));   // 墓碑锚：不可见
    classes.push_back(searchClass("demo/NoAnchor", 0));       // 无锚类：不可见
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    const auto classIdOf = [&db](const char* name) -> ca::i64 {
        const auto internal = Utf8String::from_cstr(name);
        auto       found    = db.findClass(internal.ref());
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbClassInfo{}).classId;
    };
    const ca::i64 alpha    = classIdOf("demo/Alpha");
    const ca::i64 beta     = classIdOf("demo/Beta");
    const ca::i64 gone     = classIdOf("demo/Gone");
    const ca::i64 noAnchor = classIdOf("demo/NoAnchor");
    ASSERT_GT(alpha, 0);
    ASSERT_GT(beta, 0);

    {
        std::vector<DbStringRecord> records;
        records.push_back(stringRecord(DbStringKind::String, DbUtf8Facet::Name,
                                       "hello world"));
        records.push_back(stringRecord(DbStringKind::String, DbUtf8Facet::Name, "Hello"));
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Descriptor, "I"));
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::ClassRef,
                                       "demo/Alpha"));
        // 同类同值重复行：ON CONFLICT DO NOTHING 折叠（与引擎命中行去重同口径）。
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "counter"));
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "counter"));
        auto replaced = db.replaceCpStringsFromClass(0, alpha, std::move(records));
        ASSERT_TRUE(replaced.is_ok());
    }
    {
        std::vector<DbStringRecord> records;
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "Widget"));
        records.push_back(stringRecord(DbStringKind::String, DbUtf8Facet::Name, "greeting"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, beta, std::move(records)).is_ok());
    }
    {
        std::vector<DbStringRecord> records;
        records.push_back(stringRecord(DbStringKind::String, DbUtf8Facet::Name,
                                       "ghost-string"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, gone, std::move(records)).is_ok());
        records.clear();
        records.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name,
                                       "phantom-name"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, noAnchor, std::move(records)).is_ok());
    }
    // 未登记类：Invalid，不写库。
    {
        std::vector<DbStringRecord> records;
        records.push_back(stringRecord(DbStringKind::String, DbUtf8Facet::Name, "x"));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceCpStringsFromClass(0, 999999, std::move(records))));
    }

    // contains 不敏感：value 单面折叠命中。
    {
        auto page = db.searchStringsPaged(stringQuery("WORLD", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Alpha", result.rows[0].internalName.to_std_string());
        EXPECT_EQ("demo/Alpha.class", result.rows[0].entryPath.to_std_string());
        EXPECT_EQ(DbStringKind::String, result.rows[0].kind);
        EXPECT_EQ("hello world", result.rows[0].value.to_std_string());
    }
    // contains 字节敏感：大写 needle 不折叠，落空。
    {
        auto page = db.searchStringsPaged(stringQuery("WORLD", DbTextMatchKind::Contains, true),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    // prefix / exact 两档（折叠路径）。
    {
        auto prefixed = db.searchStringsPaged(
            stringQuery("DEMO/", DbTextMatchKind::Prefix, false), 100, 0);
        ASSERT_TRUE(prefixed.is_ok());
        const auto result = std::move(prefixed).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|utf8|demo/Alpha"}), stringKeys(result));
    }
    {
        auto exact = db.searchStringsPaged(stringQuery("widget", DbTextMatchKind::Exact, false),
                                           100, 0);
        ASSERT_TRUE(exact.is_ok());
        const auto result = std::move(exact).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ(DbUtf8Facet::Name, result.rows[0].facet);
    }
    // stringKind 过滤：literal 只取 String 行；三档 utf8 形状只作用于裸 utf8 行。
    {
        DbStringSearchQuery query = stringQuery("e", DbTextMatchKind::Contains, false);
        query.stringKind = DbStringKindFilter::StringLiteral;
        auto page        = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(3U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|string|Hello",
                                            "demo/Alpha|string|hello world",
                                            "demo/Beta|string|greeting"}),
                  stringKeys(result));
    }
    {
        DbStringSearchQuery query = stringQuery("ounter", DbTextMatchKind::Contains, false);
        query.stringKind = DbStringKindFilter::Utf8Name;
        auto page        = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|utf8|counter"}), stringKeys(result));
    }
    {
        DbStringSearchQuery query = stringQuery("I", DbTextMatchKind::Exact, true);
        query.stringKind = DbStringKindFilter::Utf8Descriptor;
        auto page        = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(1U, std::move(page).unwrap().total);
    }
    {
        DbStringSearchQuery query = stringQuery("Alpha", DbTextMatchKind::Contains, false);
        query.stringKind = DbStringKindFilter::Utf8ClassRef;
        auto page        = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(1U, std::move(page).unwrap().total);
    }
    // 作用域 AND。
    {
        DbStringSearchQuery query = stringQuery("llo", DbTextMatchKind::Contains, false);
        query.owner = Utf8String::from_cstr("demo/Alpha");
        auto page   = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(2U, result.total);
    }
    {
        DbStringSearchQuery query = stringQuery("llo", DbTextMatchKind::Contains, false);
        query.packagePrefix = Utf8String::from_cstr("other/");
        auto page           = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    // 可见域：墓碑锚类与无锚类的行不在面内。
    {
        auto ghost = db.searchStringsPaged(stringQuery("ghost", DbTextMatchKind::Contains, false),
                                           100, 0);
        ASSERT_TRUE(ghost.is_ok());
        EXPECT_EQ(0U, std::move(ghost).unwrap().total);
        auto phantom = db.searchStringsPaged(
            stringQuery("phantom", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(phantom.is_ok());
        EXPECT_EQ(0U, std::move(phantom).unwrap().total);
    }
    // 空 needle 全量：重复行已折叠——7 行；类别文本序（string 先于 utf8）+
    // value BINARY（"Hello" 的 'H' 先于 "hello world" 的 'h'；utf8 段
    // "I" < "counter" < "demo/Alpha"）。
    {
        DbStringSearchQuery query;
        auto page = db.searchStringsPaged(query, 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(7U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|string|Hello",
                                            "demo/Alpha|string|hello world",
                                            "demo/Alpha|utf8|I",
                                            "demo/Alpha|utf8|counter",
                                            "demo/Alpha|utf8|demo/Alpha",
                                            "demo/Beta|string|greeting",
                                            "demo/Beta|utf8|Widget"}),
                  stringKeys(result));
    }
    // 窗口：offset 跳行、limit 截尾；total 恒全量。
    {
        DbStringSearchQuery query;
        auto page = db.searchStringsPaged(query, 2, 3);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(7U, result.total);
        EXPECT_EQ((std::vector<std::string>{"demo/Alpha|utf8|counter",
                                            "demo/Alpha|utf8|demo/Alpha"}),
                  stringKeys(result));
    }
    // 负窗口：Invalid。
    {
        DbStringSearchQuery query;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchStringsPaged(query, -1, 0)));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.searchStringsPaged(query, 10, -1)));
    }
}

///数值候选三键 OR 收窄、opcode 门排除常量池行、作用域/可见域、切片替换
///（换锚重写 / 空清 / 跨类隔离 / 未登记与字段成员 Invalid / 同形折叠）。
TEST(MjAnalysisDbTest, ReplacesAndSearchesNumberLiterals)
{
    const auto path = freshDbPath("search_numbers_match");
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

    std::vector<DbEntryInput> reduced;
    reduced.push_back(searchEntry("demo/Alpha.class", 'a'));
    reduced.push_back(searchEntry("demo/Beta.class", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(reduced)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    {
        DbClassInput alpha = searchClass("demo/Alpha", live.at("demo/Alpha.class"));
        alpha.members.push_back(methodInput("run", "()V"));
        classes.push_back(std::move(alpha));
    }
    {
        DbClassInput beta = searchClass("demo/Beta", live.at("demo/Beta.class"));
        beta.members.push_back(methodInput("go", "()V"));
        beta.members.push_back(fieldInput("count", "I"));   // 字段：数值切片拒收
        classes.push_back(std::move(beta));
    }
    classes.push_back(searchClass("demo/Gone", goneEntry));   // 墓碑锚：不可见
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    const auto classIdOf = [&db](const char* name) -> ca::i64 {
        const auto internal = Utf8String::from_cstr(name);
        auto       found    = db.findClass(internal.ref());
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbClassInfo{}).classId;
    };
    const auto methodIdOf = [&db](const char* owner, const char* name) -> ca::i64 {
        const auto ownerText = Utf8String::from_cstr(owner);
        const auto nameText  = Utf8String::from_cstr(name);
        auto       found     = db.findMember(DbMemberKind::Method, ownerText.ref(),
                                             nameText.ref(), refOf(std::string("()V")));
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbMemberInfo{}).memberId;
    };
    const ca::i64 alpha    = classIdOf("demo/Alpha");
    const ca::i64 beta     = classIdOf("demo/Beta");
    const ca::i64 gone     = classIdOf("demo/Gone");
    const ca::i64 alphaRun = methodIdOf("demo/Alpha", "run");
    const ca::i64 betaGo   = methodIdOf("demo/Beta", "go");
    ASSERT_GT(alphaRun, 0);
    ASSERT_GT(betaGo, 0);

    // float 1.0f 位型 0x3F800000；0.5f 位型 0x3F000000；double 0.5 位型
    // 0x3FE0000000000000——float/double 同值不同位型，收窄键可分。
    const ca::i64 floatOneBits   = 0x3F800000;
    const ca::i64 floatHalfBits  = 0x3F000000;
    const ca::i64 doubleHalfBits = static_cast<ca::i64>(0x3FE0000000000000ULL);

    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(1, 18, DbNumberKind::Float, 1, floatOneBits, "1"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, alphaRun, std::move(records)).is_ok());
    }
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(0, 16, DbNumberKind::Int, 1, std::nullopt, "1"));
        records.push_back(numberRecord(3, 132, DbNumberKind::Int, 5, std::nullopt, "5"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, betaGo, std::move(records)).is_ok());
    }
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(-1, -1, DbNumberKind::Int, 42, std::nullopt, "42"));
        records.push_back(numberRecord(-1, -1, DbNumberKind::Double, std::nullopt,
                                       doubleHalfBits, "0.5"));
        ASSERT_TRUE(db.replaceCpNumbersFromClass(0, beta, std::move(records)).is_ok());
    }
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(-1, -1, DbNumberKind::Float, std::nullopt,
                                       floatHalfBits, "0.5"));
        ASSERT_TRUE(db.replaceCpNumbersFromClass(0, alpha, std::move(records)).is_ok());
    }
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(-1, -1, DbNumberKind::Int, 999, std::nullopt, "999"));
        ASSERT_TRUE(db.replaceCpNumbersFromClass(0, gone, std::move(records)).is_ok());
    }
    // 未登记成员 / 字段成员 / 未登记类：Invalid，不写库。
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(0, 16, DbNumberKind::Int, 1, std::nullopt, "1"));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceNumbersFromMember(0, 999999, std::move(records))));
    }
    {
        const auto ownerText = Utf8String::from_cstr("demo/Beta");
        const auto nameText  = Utf8String::from_cstr("count");
        auto       field     = db.findMember(DbMemberKind::Field, ownerText.ref(),
                                             nameText.ref(), refOf(std::string("I")));
        ASSERT_TRUE(field.is_ok());
        const ca::i64 fieldId = std::move(field).unwrap().value_or(DbMemberInfo{}).memberId;
        ASSERT_GT(fieldId, 0);
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(0, 16, DbNumberKind::Int, 1, std::nullopt, "1"));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceNumbersFromMember(0, fieldId, std::move(records))));
    }
    {
        std::vector<DbNumberRecord> records;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceCpNumbersFromClass(0, 999999, std::move(records))));
    }

    // valueInt 收窄：int 1 与 float 1.0f（值文本 "1"、valueInt 1）双命中——
    // needle 文本 "1.0" 不等于任何行文本，等值全靠收窄键（候选超集语义）。
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("1.0");
        query.valueInt = 1;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(2U, rows.size());
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
        EXPECT_EQ("run", rows[0].memberName.to_std_string());
        EXPECT_EQ("()V", rows[0].memberDescriptor.to_std_string());
        EXPECT_EQ(1, rows[0].insnIndex);
        EXPECT_EQ(18, rows[0].opcode);
        EXPECT_EQ(DbNumberKind::Float, rows[0].kind);
        EXPECT_EQ("demo/Beta", rows[1].internalName.to_std_string());
        EXPECT_EQ(0, rows[1].insnIndex);
        EXPECT_EQ(DbNumberKind::Int, rows[1].kind);
    }
    // valueBits 收窄：float 与 double 同值 0.5 位型可分——needle 取文本臂
    // 落空的 "0.50"（stold 等值、字节不等），命中全靠位型键（超集语义）。
    {
        DbNumberQuery query;
        query.needle    = Utf8String::from_cstr("0.50");
        query.valueBits = doubleHalfBits;
        auto searched   = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Beta", rows[0].internalName.to_std_string());
        EXPECT_EQ(DbNumberKind::Double, rows[0].kind);
        // 常量池行：成员名列空、insn -1、opcode -1（NULL 判型回哨兵）。
        EXPECT_TRUE(rows[0].memberName.is_empty());
        EXPECT_EQ(-1, rows[0].insnIndex);
        EXPECT_EQ(-1, rows[0].opcode);
    }
    {
        DbNumberQuery query;
        query.needle    = Utf8String::from_cstr("0.50");
        query.valueBits = floatHalfBits;
        auto searched   = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ(DbNumberKind::Float, rows[0].kind);
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
    }
    // 仅文本等值（无收窄键）：两条 0.5 都命中（value_text 精确等值）。
    {
        DbNumberQuery query;
        query.needle  = Utf8String::from_cstr("0.5");
        auto searched = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        EXPECT_EQ(2U, std::move(searched).unwrap().size());
    }
    // opcode 门：常量池行（opcode NULL）与其他 opcode 的行出局。
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("1");
        query.valueInt = 1;
        query.opcode   = 18;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
        EXPECT_EQ(18, rows[0].opcode);
    }
    // 作用域 / 可见域（墓碑类的常量池数值不可见）。
    {
        DbNumberQuery query;
        query.needle  = Utf8String::from_cstr("42");
        query.owner   = Utf8String::from_cstr("demo/Beta");
        auto searched = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        EXPECT_EQ(1U, std::move(searched).unwrap().size());
    }
    {
        DbNumberQuery query;
        query.needle       = Utf8String::from_cstr("42");
        query.packagePrefix = Utf8String::from_cstr("other/");
        auto searched      = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        EXPECT_EQ(0U, std::move(searched).unwrap().size());
    }
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("999");
        query.valueInt = 999;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        EXPECT_EQ(0U, std::move(searched).unwrap().size());
    }
    // 空 needle：Invalid（值等值守卫是本面下限）。
    {
        DbNumberQuery query;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.searchNumbers(query)));
    }

    // 切片替换：换锚重写（旧行消失）、同形折叠、空输入清空、类常量池/方法体
    // 互不触碰、跨类隔离。
    {
        std::vector<DbNumberRecord> records;
        records.push_back(numberRecord(9, 16, DbNumberKind::Int, 77, std::nullopt, "77"));
        // 同形重复：折叠为一行。
        records.push_back(numberRecord(9, 16, DbNumberKind::Int, 77, std::nullopt, "77"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, betaGo, std::move(records)).is_ok());

        DbNumberQuery stale;
        stale.needle   = Utf8String::from_cstr("5");
        stale.valueInt = 5;
        auto goneRows  = db.searchNumbers(stale);
        ASSERT_TRUE(goneRows.is_ok());
        EXPECT_EQ(0U, std::move(goneRows).unwrap().size());

        DbNumberQuery fresh;
        fresh.needle   = Utf8String::from_cstr("77");
        fresh.valueInt = 77;
        auto found     = db.searchNumbers(fresh);
        ASSERT_TRUE(found.is_ok());
        EXPECT_EQ(1U, std::move(found).unwrap().size());
    }
    {
        // 方法体清空不影响本类常量池行。
        std::vector<DbNumberRecord> records;
        ASSERT_TRUE(db.replaceNumbersFromMember(0, betaGo, std::move(records)).is_ok());
        DbNumberQuery member;
        member.needle   = Utf8String::from_cstr("77");
        member.valueInt = 77;
        auto emptied    = db.searchNumbers(member);
        ASSERT_TRUE(emptied.is_ok());
        EXPECT_EQ(0U, std::move(emptied).unwrap().size());
        DbNumberQuery cp;
        cp.needle   = Utf8String::from_cstr("42");
        cp.valueInt = 42;
        auto kept   = db.searchNumbers(cp);
        ASSERT_TRUE(kept.is_ok());
        EXPECT_EQ(1U, std::move(kept).unwrap().size());
    }
    {
        // 类常量池清空不影响其他类的方法体行。
        std::vector<DbNumberRecord> records;
        ASSERT_TRUE(db.replaceCpNumbersFromClass(0, beta, std::move(records)).is_ok());
        DbNumberQuery cp;
        cp.needle   = Utf8String::from_cstr("42");
        cp.valueInt = 42;
        auto gone   = db.searchNumbers(cp);
        ASSERT_TRUE(gone.is_ok());
        EXPECT_EQ(0U, std::move(gone).unwrap().size());
        DbNumberQuery other;
        other.needle   = Utf8String::from_cstr("1");
        other.valueInt = 1;
        auto kept      = db.searchNumbers(other);
        ASSERT_TRUE(kept.is_ok());
        EXPECT_EQ(1U, std::move(kept).unwrap().size());
    }
}

namespace {

///单类常量面整库输入（replaceConstantFaces 测试拼装用）。
DbClassConstantFaces classFaces(ca::i64 classId)
{
    DbClassConstantFaces faces;
    faces.classId = classId;
    return faces;
}

}   // namespace

///常量面整库单事务入口（replaceConstantFaces）：多类混合整库替换正确性、
///同类同值 String 不同 facet 折叠、任一身份校验失败整批回滚、空输入清空
///两表、batchId 锚行 (2,class)/(3,member) 与 batchId=0 无锚、ReadOnly/未开库。
TEST(MjAnalysisDbTest, ReplaceConstantFacesRebuildsAtomically)
{
    const auto path = freshDbPath("replace_constant_faces");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(searchEntry("demo/Alpha.class", 'a'));
    entries.push_back(searchEntry("demo/Beta.class", 'b'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    {
        DbClassInput alpha = searchClass("demo/Alpha", live.at("demo/Alpha.class"));
        alpha.members.push_back(methodInput("run", "()V"));
        classes.push_back(std::move(alpha));
    }
    {
        DbClassInput beta = searchClass("demo/Beta", live.at("demo/Beta.class"));
        beta.members.push_back(methodInput("go", "()V"));
        beta.members.push_back(fieldInput("count", "I"));   // 字段：memberNumbers 拒收
        classes.push_back(std::move(beta));
    }
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    const auto classIdOf = [&db](const char* name) -> ca::i64 {
        const auto internal = Utf8String::from_cstr(name);
        auto       found    = db.findClass(internal.ref());
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbClassInfo{}).classId;
    };
    const auto methodIdOf = [&db](const char* owner, const char* name) -> ca::i64 {
        const auto ownerText = Utf8String::from_cstr(owner);
        const auto nameText  = Utf8String::from_cstr(name);
        auto       found     = db.findMember(DbMemberKind::Method, ownerText.ref(),
                                             nameText.ref(), refOf(std::string("()V")));
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbMemberInfo{}).memberId;
    };
    const ca::i64 alpha    = classIdOf("demo/Alpha");
    const ca::i64 beta     = classIdOf("demo/Beta");
    const ca::i64 alphaRun = methodIdOf("demo/Alpha", "run");
    const ca::i64 betaGo   = methodIdOf("demo/Beta", "go");
    ASSERT_GT(alpha, 0);
    ASSERT_GT(beta, 0);
    ASSERT_GT(alphaRun, 0);
    ASSERT_GT(betaGo, 0);
    const ca::i64 betaCountField = [&] {
        const auto ownerText = Utf8String::from_cstr("demo/Beta");
        const auto nameText  = Utf8String::from_cstr("count");
        auto       field     = db.findMember(DbMemberKind::Field, ownerText.ref(),
                                             nameText.ref(), refOf(std::string("I")));
        EXPECT_TRUE(field.is_ok());
        return std::move(field).unwrap().value_or(DbMemberInfo{}).memberId;
    }();
    ASSERT_GT(betaCountField, 0);

    // 先经逐切片入口落一份旧事实——后续整库替换必须把它整体换掉。
    {
        std::vector<DbStringRecord> stale;
        stale.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "stale-name"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, alpha, std::move(stale)).is_ok());
        std::vector<DbNumberRecord> staleNumbers;
        staleNumbers.push_back(
            numberRecord(0, 16, DbNumberKind::Int, 111, std::nullopt, "111"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, alphaRun, std::move(staleNumbers)).is_ok());
    }

    // 多类混合整库替换：cp strings（String/裸 utf8 facet）+ cp numbers +
    // member numbers；批次锚挂 batch。
    DbProducerInput producer;
    producer.key            = Utf8String::from_cstr("mjt.test");
    producer.name           = Utf8String::from_cstr("mjt test producer");
    producer.toolFingerprint = Utf8String::from_cstr("mjt/1.0");
    auto producerRegistered = db.registerProducer(producer);
    ASSERT_TRUE(producerRegistered.is_ok());
    const ca::i64 producerId = producerRegistered.unwrap();
    auto batchOpened = db.openBatch(producerId, DbBatchKind::FullImport, S("const faces"));
    ASSERT_TRUE(batchOpened.is_ok());
    const ca::i64 batchId = batchOpened.unwrap();

    ca::usize replacedCount = 0;
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        // 折叠语义：同类同值 String 行不同 facet 输入 → 单行（String 行
        // facet 归一 0，等值行不因 facet 裂行）。
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Name, "hello world"));
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Descriptor, "hello world"));
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::Utf8, DbUtf8Facet::ClassRef, "demo/Alpha"));
        {
            DbMemberNumberSlices runSlice;
            runSlice.memberId = alphaRun;
            runSlice.records.push_back(
                numberRecord(2, 18, DbNumberKind::Float, 1, 0x3F800000, "1"));
            alphaFaces.memberNumbers.push_back(std::move(runSlice));
        }
        faces.push_back(std::move(alphaFaces));

        DbClassConstantFaces betaFaces = classFaces(beta);
        betaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "Widget"));
        betaFaces.cpNumbers.push_back(
            numberRecord(-1, -1, DbNumberKind::Int, 42, std::nullopt, "42"));
        {
            DbMemberNumberSlices goSlice;
            goSlice.memberId = betaGo;
            goSlice.records.push_back(
                numberRecord(0, 16, DbNumberKind::Int, 5, std::nullopt, "5"));
            goSlice.records.push_back(
                numberRecord(0, 16, DbNumberKind::Int, 5, std::nullopt, "5"));   // 同形折叠
            betaFaces.memberNumbers.push_back(std::move(goSlice));
        }
        faces.push_back(std::move(betaFaces));

        auto replaced = db.replaceConstantFaces(batchId, std::move(faces));
        ASSERT_TRUE(replaced.is_ok());
        replacedCount = replaced.unwrap();
    }
    // 总行数按输入记录数计（同逐切片入口口径）：3 strings + 1 cp number +
    // 4 member numbers（alpha 1 + beta 2 含同形重复）= 8（折叠不计减）。
    EXPECT_EQ(8U, replacedCount);

    // 读回验证：旧事实整体消失（整库替换语义）。
    {
        auto page = db.searchStringsPaged(stringQuery("stale", DbTextMatchKind::Contains, false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    // String 折叠：同类同值不同 facet 输入 → 单行。
    {
        auto page = db.searchStringsPaged(stringQuery("hello world", DbTextMatchKind::Exact,
                                                      false),
                                          100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Alpha", result.rows[0].internalName.to_std_string());
        EXPECT_EQ(DbStringKind::String, result.rows[0].kind);
    }
    // 裸 utf8 facet 行入库。
    {
        auto page = db.searchStringsPaged(
            stringQuery("demo/Alpha", DbTextMatchKind::Exact, true), 100, 0);
        ASSERT_TRUE(page.is_ok());
        const auto result = std::move(page).unwrap();
        EXPECT_EQ(1U, result.total);
        EXPECT_EQ(DbStringKind::Utf8, result.rows[0].kind);
    }
    // 数值面：方法体行 + 常量池行各就各位。
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("1");
        query.valueInt = 1;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
        EXPECT_EQ("run", rows[0].memberName.to_std_string());
        EXPECT_EQ(2, rows[0].insnIndex);
        EXPECT_EQ(18, rows[0].opcode);
    }
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("42");
        query.valueInt = 42;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Beta", rows[0].internalName.to_std_string());
        EXPECT_TRUE(rows[0].memberName.is_empty());   // 常量池行
        EXPECT_EQ(-1, rows[0].insnIndex);
    }
    // 同形折叠：一条方法体行。
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("5");
        query.valueInt = 5;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        EXPECT_EQ(1U, std::move(searched).unwrap().size());
    }

    // batchId 锚行：每类 (2, class_id)、每个出现的方法 (3, member_id)。
    {
        auto scopes = db.batchScopes(batchId);
        ASSERT_TRUE(scopes.is_ok());
        std::vector<std::string> keys;
        for (const DbBatchScope& scope : std::move(scopes).unwrap()) {
            keys.push_back(std::to_string(static_cast<int>(scope.kind)) + ":" +
                           std::to_string(scope.scopeId));
        }
        // (kind, scope_id) 升序：class 锚先于 member 锚；两个类 + 两个方法。
        EXPECT_EQ((std::vector<std::string>{"2:" + std::to_string(alpha),
                                            "2:" + std::to_string(beta),
                                            "3:" + std::to_string(alphaRun),
                                            "3:" + std::to_string(betaGo)}),
                  keys);
    }

    // 身份校验失败 → 整批回滚：第 2 类的 memberId 非法（字段成员），先前
    // DELETE/INSERT 全部不见，两表保持替换后的原状。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Name, "rollback-probe"));
        faces.push_back(std::move(alphaFaces));
        DbClassConstantFaces betaFaces = classFaces(beta);
        DbMemberNumberSlices badSlice;
        badSlice.memberId = betaCountField;   // 字段：不是方法
        badSlice.records.push_back(
            numberRecord(0, 16, DbNumberKind::Int, 9, std::nullopt, "9"));
        betaFaces.memberNumbers.push_back(std::move(badSlice));
        faces.push_back(std::move(betaFaces));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaces(batchId, std::move(faces))));
    }
    {
        auto page = db.searchStringsPaged(
            stringQuery("rollback-probe", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(page.is_ok());
        EXPECT_EQ(0U, std::move(page).unwrap().total);
    }
    // 未登记类：Invalid，不写库。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces ghost = classFaces(999999);
        ghost.cpStrings.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "x"));
        faces.push_back(std::move(ghost));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaces(0, std::move(faces))));
    }
    // 宿主类不符：Beta 的方法挂在 Alpha 切片组 → Invalid。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        DbMemberNumberSlices wrongHost;
        wrongHost.memberId = betaGo;   // 宿主是 Beta
        wrongHost.records.push_back(
            numberRecord(0, 16, DbNumberKind::Int, 3, std::nullopt, "3"));
        alphaFaces.memberNumbers.push_back(std::move(wrongHost));
        faces.push_back(std::move(alphaFaces));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaces(0, std::move(faces))));
    }

    // 空输入：清空两表，返回 0；batchId=0 不落锚（新开批次验证无新锚行）。
    {
        auto emptied = db.replaceConstantFaces(0, std::vector<DbClassConstantFaces>{});
        ASSERT_TRUE(emptied.is_ok());
        EXPECT_EQ(0U, emptied.unwrap());
    }
    {
        DbStringSearchQuery anyString;
        auto strings = db.searchStringsPaged(anyString, 100, 0);
        ASSERT_TRUE(strings.is_ok());
        EXPECT_EQ(0U, std::move(strings).unwrap().total);
        DbNumberQuery anyNumber;
        anyNumber.needle = Utf8String::from_cstr("42");
        auto numbers     = db.searchNumbers(anyNumber);
        ASSERT_TRUE(numbers.is_ok());
        EXPECT_EQ(0U, std::move(numbers).unwrap().size());
    }
    {
        auto scopes = db.batchScopes(batchId);
        ASSERT_TRUE(scopes.is_ok());
        EXPECT_EQ(4U, std::move(scopes).unwrap().size());   // batchId=0 未新增锚
    }

    ASSERT_TRUE(db.closeBatch(batchId, DbBatchCounts{}).is_ok());
    ASSERT_TRUE(db.save().is_ok());
    ASSERT_TRUE(db.close().is_ok());

    // ReadOnly：拒写。close 后未开库：拒一切。
    {
        auto readOnly = openOrDie(path, AnalysisDbOpenMode::ReadOnly);
        std::vector<DbClassConstantFaces> faces;
        EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
                  takeErrorKind(readOnly.replaceConstantFaces(0, std::move(faces))));
        ASSERT_TRUE(readOnly.close().is_ok());
        std::vector<DbClassConstantFaces> unopened;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(readOnly.replaceConstantFaces(0, std::move(unopened))));
    }
}

///edit 侧批量切片（replaceConstantFaceSlices）：多类多成员混合替换读回、
///部分成员列表不触碰未列出成员的行（核心语义）、空类组清空该类两个类级
///切片而成员行不动、整体空输入无操作、身份校验失败整批回滚、锚行落位 /
///batchId=0 无锚、ReadOnly/未开库拒。
TEST(MjAnalysisDbTest, ReplaceConstantFaceSlicesReplacesBatchAtomically)
{
    const auto path = freshDbPath("replace_constant_face_slices");
    auto       db   = openOrDie(path);
    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(std::string(64, '0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    const ca::i64 jar = inputId.unwrap();

    std::vector<DbEntryInput> entries;
    entries.push_back(searchEntry("demo/Alpha.class", 'a'));
    entries.push_back(searchEntry("demo/Beta.class", 'b'));
    entries.push_back(searchEntry("demo/Gamma.class", 'c'));
    ASSERT_TRUE(db.ingestEntries(0, jar, std::move(entries)).is_ok());
    const auto live = searchLiveEntryIds(db, jar);

    std::vector<DbClassInput> classes;
    {
        DbClassInput alpha = searchClass("demo/Alpha", live.at("demo/Alpha.class"));
        alpha.members.push_back(methodInput("run", "()V"));
        alpha.members.push_back(methodInput("jump", "()V"));
        classes.push_back(std::move(alpha));
    }
    {
        DbClassInput beta = searchClass("demo/Beta", live.at("demo/Beta.class"));
        beta.members.push_back(methodInput("go", "()V"));
        beta.members.push_back(fieldInput("count", "I"));   // 字段：memberNumbers 拒收
        classes.push_back(std::move(beta));
    }
    {
        DbClassInput gamma = searchClass("demo/Gamma", live.at("demo/Gamma.class"));
        gamma.members.push_back(methodInput("idle", "()V"));
        classes.push_back(std::move(gamma));
    }
    ASSERT_TRUE(db.ingestClasses(0, std::move(classes)).is_ok());

    const auto classIdOf = [&db](const char* name) -> ca::i64 {
        const auto internal = Utf8String::from_cstr(name);
        auto       found    = db.findClass(internal.ref());
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbClassInfo{}).classId;
    };
    const auto memberIdOf = [&db](const char* owner, const char* name,
                                  const char* desc) -> ca::i64 {
        const auto ownerText = Utf8String::from_cstr(owner);
        const auto nameText  = Utf8String::from_cstr(name);
        auto       found     = db.findMember(DbMemberKind::Method, ownerText.ref(),
                                             nameText.ref(), refOf(std::string(desc)));
        EXPECT_TRUE(found.is_ok());
        return std::move(found).unwrap().value_or(DbMemberInfo{}).memberId;
    };
    const ca::i64 alpha     = classIdOf("demo/Alpha");
    const ca::i64 beta      = classIdOf("demo/Beta");
    const ca::i64 gamma     = classIdOf("demo/Gamma");
    const ca::i64 alphaRun  = memberIdOf("demo/Alpha", "run", "()V");
    const ca::i64 alphaJump = memberIdOf("demo/Alpha", "jump", "()V");
    const ca::i64 betaGo    = memberIdOf("demo/Beta", "go", "()V");
    const ca::i64 gammaIdle = memberIdOf("demo/Gamma", "idle", "()V");
    ASSERT_GT(alpha, 0);
    ASSERT_GT(beta, 0);
    ASSERT_GT(gamma, 0);
    ASSERT_GT(alphaRun, 0);
    ASSERT_GT(alphaJump, 0);
    ASSERT_GT(betaGo, 0);
    ASSERT_GT(gammaIdle, 0);
    const ca::i64 betaCountField = [&] {
        const auto ownerText = Utf8String::from_cstr("demo/Beta");
        const auto nameText  = Utf8String::from_cstr("count");
        auto       field     = db.findMember(DbMemberKind::Field, ownerText.ref(),
                                             nameText.ref(), refOf(std::string("I")));
        EXPECT_TRUE(field.is_ok());
        return std::move(field).unwrap().value_or(DbMemberInfo{}).memberId;
    }();
    ASSERT_GT(betaCountField, 0);

    // 先经逐切片入口落一份旧事实——后续合批替换按切片纪律逐片换掉。
    {
        std::vector<DbStringRecord> alphaStrings;
        alphaStrings.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name,
                                            "stale-alpha"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, alpha, std::move(alphaStrings)).is_ok());
        std::vector<DbNumberRecord> alphaCpNumbers;
        alphaCpNumbers.push_back(
            numberRecord(-1, -1, DbNumberKind::Int, 111, std::nullopt, "111"));
        ASSERT_TRUE(
            db.replaceCpNumbersFromClass(0, alpha, std::move(alphaCpNumbers)).is_ok());
        std::vector<DbNumberRecord> runNumbers;
        runNumbers.push_back(numberRecord(0, 16, DbNumberKind::Int, 111, std::nullopt, "111"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, alphaRun, std::move(runNumbers)).is_ok());
        std::vector<DbNumberRecord> jumpNumbers;
        jumpNumbers.push_back(numberRecord(1, 16, DbNumberKind::Int, 222, std::nullopt, "222"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, alphaJump, std::move(jumpNumbers)).is_ok());

        std::vector<DbStringRecord> betaStrings;
        betaStrings.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name,
                                           "stale-beta"));
        ASSERT_TRUE(db.replaceCpStringsFromClass(0, beta, std::move(betaStrings)).is_ok());
        std::vector<DbNumberRecord> betaCpNumbers;
        betaCpNumbers.push_back(
            numberRecord(-1, -1, DbNumberKind::Int, 77, std::nullopt, "77"));
        ASSERT_TRUE(db.replaceCpNumbersFromClass(0, beta, std::move(betaCpNumbers)).is_ok());
        std::vector<DbNumberRecord> goNumbers;
        goNumbers.push_back(numberRecord(2, 16, DbNumberKind::Int, 888, std::nullopt, "888"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, betaGo, std::move(goNumbers)).is_ok());

        std::vector<DbNumberRecord> idleNumbers;
        idleNumbers.push_back(numberRecord(0, 16, DbNumberKind::Int, 555, std::nullopt, "555"));
        ASSERT_TRUE(db.replaceNumbersFromMember(0, gammaIdle, std::move(idleNumbers)).is_ok());
    }

    DbProducerInput producer;
    producer.key             = Utf8String::from_cstr("mjt.test");
    producer.name            = Utf8String::from_cstr("mjt test producer");
    producer.toolFingerprint = Utf8String::from_cstr("mjt/1.0");
    auto producerRegistered  = db.registerProducer(producer);
    ASSERT_TRUE(producerRegistered.is_ok());
    const ca::i64 producerId = producerRegistered.unwrap();
    auto batchOpened = db.openBatch(producerId, DbBatchKind::FullImport, S("face slices"));
    ASSERT_TRUE(batchOpened.is_ok());
    const ca::i64 batchId = batchOpened.unwrap();

    const auto numberHitCount = [&db](const char* needle,
                                      std::optional<ca::i64> valueInt,
                                      std::optional<ca::i64> valueBits = std::nullopt) {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr(needle);
        query.valueInt = valueInt;
        query.valueBits = valueBits;
        auto searched  = db.searchNumbers(query);
        EXPECT_TRUE(searched.is_ok());
        return std::move(searched).unwrap().size();
    };

    // 多类多成员混合合批：Alpha 三面全换 + Beta 整组空（清两个类级切片）+
    // Gamma 只带方法切片。
    ca::usize replacedCount = 0;
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        // 折叠语义：同类同值 String 行不同 facet 输入 → 单行（String 行
        // facet 归一 0）；方法体同形重复行 → 单行。
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Name, "hello world"));
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Descriptor, "hello world"));
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::Utf8, DbUtf8Facet::ClassRef, "demo/Alpha"));
        alphaFaces.cpNumbers.push_back(
            numberRecord(-1, -1, DbNumberKind::Int, 42, std::nullopt, "42"));
        {
            DbMemberNumberSlices runSlice;
            runSlice.memberId = alphaRun;
            runSlice.records.push_back(
                numberRecord(0, 16, DbNumberKind::Int, 5, std::nullopt, "5"));
            runSlice.records.push_back(
                numberRecord(0, 16, DbNumberKind::Int, 5, std::nullopt, "5"));   // 同形折叠
            runSlice.records.push_back(
                numberRecord(2, 18, DbNumberKind::Float, 1, 0x3F800000, "1"));
            alphaFaces.memberNumbers.push_back(std::move(runSlice));
        }
        // alphaJump 刻意不列——部分成员列表不得触碰未列出成员的行。
        faces.push_back(std::move(alphaFaces));

        DbClassConstantFaces betaFaces = classFaces(beta);   // 整组空输入
        faces.push_back(std::move(betaFaces));

        DbClassConstantFaces gammaFaces = classFaces(gamma);   // 只带方法切片
        {
            DbMemberNumberSlices idleSlice;
            idleSlice.memberId = gammaIdle;
            idleSlice.records.push_back(
                numberRecord(0, 16, DbNumberKind::Int, 444, std::nullopt, "444"));
            gammaFaces.memberNumbers.push_back(std::move(idleSlice));
        }
        faces.push_back(std::move(gammaFaces));

        auto replaced = db.replaceConstantFaceSlices(batchId, faces);
        ASSERT_TRUE(replaced.is_ok());
        replacedCount = replaced.unwrap();
    }
    // 总行数按输入记录数计（同逐切片入口口径）：3 strings + 1 cp number +
    // 4 member numbers（run 3 含同形重复 + idle 1）= 8（折叠不计减）。
    EXPECT_EQ(8U, replacedCount);

    // 读回：Alpha 的 cp strings 换新（String 折叠 + 裸 utf8 facet），旧值消失。
    {
        auto stale = db.searchStringsPaged(stringQuery("stale", DbTextMatchKind::Contains,
                                                       false),
                                           100, 0);
        ASSERT_TRUE(stale.is_ok());
        EXPECT_EQ(0U, std::move(stale).unwrap().total);   // 两个类的旧串都消失
        auto hello = db.searchStringsPaged(stringQuery("hello world", DbTextMatchKind::Exact,
                                                       false),
                                           100, 0);
        ASSERT_TRUE(hello.is_ok());
        const auto result = std::move(hello).unwrap();
        EXPECT_EQ(1U, result.total);
        ASSERT_EQ(1U, result.rows.size());
        EXPECT_EQ("demo/Alpha", result.rows[0].internalName.to_std_string());
        EXPECT_EQ(DbStringKind::String, result.rows[0].kind);
        auto utf8 = db.searchStringsPaged(
            stringQuery("demo/Alpha", DbTextMatchKind::Exact, true), 100, 0);
        ASSERT_TRUE(utf8.is_ok());
        EXPECT_EQ(DbStringKind::Utf8, std::move(utf8).unwrap().rows[0].kind);
    }
    // 读回：数值面各就各位。
    EXPECT_EQ(0U, numberHitCount("111", 111));   // Alpha cp + run 的旧值全换掉
    EXPECT_EQ(0U, numberHitCount("77", 77));     // Beta 整组空 → cp numbers 清空
    EXPECT_EQ(0U, numberHitCount("555", 555));   // idle 切片替换
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("42");
        query.valueInt = 42;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
        EXPECT_TRUE(rows[0].memberName.is_empty());   // 常量池行
        EXPECT_EQ(-1, rows[0].insnIndex);
    }
    {
        DbNumberQuery query;
        query.needle   = Utf8String::from_cstr("5");
        query.valueInt = 5;
        auto searched  = db.searchNumbers(query);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());   // 同形折叠单行
        EXPECT_EQ("run", rows[0].memberName.to_std_string());
        EXPECT_EQ(0, rows[0].insnIndex);
        EXPECT_EQ(16, rows[0].opcode);
    }
    EXPECT_EQ(1U, numberHitCount("1", std::nullopt, 0x3F800000));   // float 位型收窄
    // 核心语义：部分成员列表不触碰未列出成员的行——jump 与 go 的方法体行
    // 原样保留（类级 DELETE number_literals 会把它们抹掉）。
    {
        DbNumberQuery jump;
        jump.needle   = Utf8String::from_cstr("222");
        jump.valueInt = 222;
        auto searched = db.searchNumbers(jump);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Alpha", rows[0].internalName.to_std_string());
        EXPECT_EQ("jump", rows[0].memberName.to_std_string());
        EXPECT_EQ(1, rows[0].insnIndex);
    }
    {
        DbNumberQuery go;
        go.needle   = Utf8String::from_cstr("888");
        go.valueInt = 888;
        auto searched = db.searchNumbers(go);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Beta", rows[0].internalName.to_std_string());
        EXPECT_EQ("go", rows[0].memberName.to_std_string());
        EXPECT_EQ(2, rows[0].insnIndex);
    }
    {
        DbNumberQuery idle;
        idle.needle   = Utf8String::from_cstr("444");
        idle.valueInt = 444;
        auto searched = db.searchNumbers(idle);
        ASSERT_TRUE(searched.is_ok());
        const auto rows = std::move(searched).unwrap();
        ASSERT_EQ(1U, rows.size());
        EXPECT_EQ("demo/Gamma", rows[0].internalName.to_std_string());
        EXPECT_EQ("idle", rows[0].memberName.to_std_string());
    }

    // batchId 锚行：每类组 (2, class_id)——整组空的 Beta 也落锚——每个出现的
    // 切片 (3, member_id)；未列出的 jump/go 无锚。
    {
        auto scopes = db.batchScopes(batchId);
        ASSERT_TRUE(scopes.is_ok());
        std::vector<std::string> keys;
        for (const DbBatchScope& scope : std::move(scopes).unwrap()) {
            keys.push_back(std::to_string(static_cast<int>(scope.kind)) + ":" +
                           std::to_string(scope.scopeId));
        }
        EXPECT_EQ((std::vector<std::string>{"2:" + std::to_string(alpha),
                                            "2:" + std::to_string(beta),
                                            "2:" + std::to_string(gamma),
                                            "3:" + std::to_string(alphaRun),
                                            "3:" + std::to_string(gammaIdle)}),
                  keys);
    }

    // 身份校验失败 → 整批回滚：第 2 组的 memberId 非法（字段成员），第 1 组
    // 的替换（含其 DELETE）全部不见，两表保持调用前原状。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        alphaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::String, DbUtf8Facet::Name, "rollback-probe"));
        faces.push_back(std::move(alphaFaces));
        DbClassConstantFaces betaFaces = classFaces(beta);
        DbMemberNumberSlices badSlice;
        badSlice.memberId = betaCountField;   // 字段：不是方法
        badSlice.records.push_back(
            numberRecord(0, 16, DbNumberKind::Int, 9, std::nullopt, "9"));
        betaFaces.memberNumbers.push_back(std::move(badSlice));
        faces.push_back(std::move(betaFaces));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaceSlices(batchId, faces)));
        auto probe = db.searchStringsPaged(
            stringQuery("rollback-probe", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(probe.is_ok());
        EXPECT_EQ(0U, std::move(probe).unwrap().total);
        auto hello = db.searchStringsPaged(stringQuery("hello world", DbTextMatchKind::Exact,
                                                       false),
                                           100, 0);
        ASSERT_TRUE(hello.is_ok());
        EXPECT_EQ(1U, std::move(hello).unwrap().total);   // 先前的 DELETE 不见
        EXPECT_EQ(1U, numberHitCount("888", 888));
    }
    // 未登记类：Invalid，不写库。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces ghost = classFaces(999999);
        ghost.cpStrings.push_back(stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "x"));
        faces.push_back(std::move(ghost));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaceSlices(0, std::move(faces))));
    }
    // 宿主类不符：Beta 的方法挂在 Alpha 切片组 → Invalid。
    {
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces alphaFaces = classFaces(alpha);
        DbMemberNumberSlices wrongHost;
        wrongHost.memberId = betaGo;   // 宿主是 Beta
        wrongHost.records.push_back(
            numberRecord(0, 16, DbNumberKind::Int, 3, std::nullopt, "3"));
        alphaFaces.memberNumbers.push_back(std::move(wrongHost));
        faces.push_back(std::move(alphaFaces));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.replaceConstantFaceSlices(0, std::move(faces))));
    }

    // 整体空输入：无操作返回 0（不是清空两表——那是整库版语义），两表原样。
    {
        auto emptied = db.replaceConstantFaceSlices(0, std::vector<DbClassConstantFaces>{});
        ASSERT_TRUE(emptied.is_ok());
        EXPECT_EQ(0U, emptied.unwrap());
    }
    {
        auto hello = db.searchStringsPaged(stringQuery("hello world", DbTextMatchKind::Exact,
                                                       false),
                                           100, 0);
        ASSERT_TRUE(hello.is_ok());
        EXPECT_EQ(1U, std::move(hello).unwrap().total);
        EXPECT_EQ(1U, numberHitCount("42", 42));
        EXPECT_EQ(1U, numberHitCount("222", 222));
        EXPECT_EQ(1U, numberHitCount("888", 888));
        EXPECT_EQ(1U, numberHitCount("444", 444));
    }

    // batchId=0：写入照常、不落锚（新开批次验证零锚行）。
    {
        auto secondBatch = db.openBatch(producerId, DbBatchKind::FullImport, S("no anchor"));
        ASSERT_TRUE(secondBatch.is_ok());
        const ca::i64 batch2 = secondBatch.unwrap();
        std::vector<DbClassConstantFaces> faces;
        DbClassConstantFaces gammaFaces = classFaces(gamma);
        gammaFaces.cpStrings.push_back(
            stringRecord(DbStringKind::Utf8, DbUtf8Facet::Name, "no-anchor-probe"));
        faces.push_back(std::move(gammaFaces));
        auto written = db.replaceConstantFaceSlices(0, faces);
        ASSERT_TRUE(written.is_ok());
        EXPECT_EQ(1U, written.unwrap());
        auto probe = db.searchStringsPaged(
            stringQuery("no-anchor-probe", DbTextMatchKind::Contains, false), 100, 0);
        ASSERT_TRUE(probe.is_ok());
        EXPECT_EQ(1U, std::move(probe).unwrap().total);
        auto scopes = db.batchScopes(batch2);
        ASSERT_TRUE(scopes.is_ok());
        EXPECT_EQ(0U, std::move(scopes).unwrap().size());   // batchId=0 未落锚
        ASSERT_TRUE(db.closeBatch(batch2, DbBatchCounts{}).is_ok());
    }
    // 失败探针与 batchId=0 调用都未给批次加锚。
    {
        auto scopes = db.batchScopes(batchId);
        ASSERT_TRUE(scopes.is_ok());
        EXPECT_EQ(5U, std::move(scopes).unwrap().size());
    }

    ASSERT_TRUE(db.closeBatch(batchId, DbBatchCounts{}).is_ok());
    ASSERT_TRUE(db.save().is_ok());
    ASSERT_TRUE(db.close().is_ok());

    // ReadOnly：拒写。close 后未开库：拒一切。
    {
        auto readOnly = openOrDie(path, AnalysisDbOpenMode::ReadOnly);
        std::vector<DbClassConstantFaces> faces;
        faces.push_back(classFaces(alpha));
        EXPECT_EQ(AnalysisDbErrorKind::ReadOnly,
                  takeErrorKind(readOnly.replaceConstantFaceSlices(0, faces)));
        ASSERT_TRUE(readOnly.close().is_ok());
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(readOnly.replaceConstantFaceSlices(0, faces)));
    }
}

/// @file
/// @brief 类相关性分析单测：种子三种写法、四类关系、id / 文本两分支、传递继承
///        （含接口闭包）、候选范围、种子类自身排除、证据查询、非法输入，以及
///        六种探针的索引命中与大规模语料下的耗时。
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db.hpp"
#include "analysis_db_test_util.hpp"

namespace {

using namespace mjbase::project;
using namespace mjbase::project::db_test;

DbRelevanceQuery queryOf(std::vector<const char*> seeds)
{
    DbRelevanceQuery query;
    for (const char* seed : seeds) query.seeds.push_back(Utf8String::from_cstr(seed));
    return query;
}

/// @brief 相关类的名字表（按结果行序）。
std::vector<std::string> namesOf(std::vector<DbRelevanceRow>&& rows)
{
    std::vector<std::string> names;
    for (const auto& row : rows) names.push_back(row.internalName.to_std_string());
    return names;
}

const DbRelevanceRow* findRow(const std::vector<DbRelevanceRow>& rows, const char* name)
{
    const auto found =
        std::find_if(rows.begin(), rows.end(), [&](const DbRelevanceRow& row) {
            return row.internalName.to_std_string() == name;
        });
    return found == rows.end() ? nullptr : &*found;
}

/// @brief 语料：
///        - `java/net/ServerSocket`：已登记的种子类（带方法与字段），驱动 id 分支；
///        - `com/app/NetTask`：把 `java/net/URL` 用作类型并调其构造（文本分支）；
///        - `com/app/SocketWrapper` → `java/net/Socket`（未登记的父类）；
///        - `com/app/SecureSocket` → `com/app/SocketWrapper`（传递继承）；
///        - `com/app/Server`：调用已登记种子类的方法；
///        - `com/app/ServerKeeper`：读写已登记种子类的字段；
///        - `com/app/Reflective`：`Class.forName` 两个重载 + `Class.newInstance`；
///        - `com/app/Loader`（接口）→ `java/io/Serializable`，
///          `com/app/LoaderImpl` → `com/app/Loader`（接口闭包）；
///        - `com/app/Plain`：只调用自己的类；
///        - `org/other/Pinger`：另一个包里的网络使用者（验证候选范围）。
void writeCorpus(AnalysisDb& db)
{
    std::vector<DbClassInput> classes;
    classes.push_back(classInput("java/net/ServerSocket", "java/lang/Object"));
    withMethod(classes.back(), "bind", "(Ljava/net/SocketAddress;I)V");
    withField(classes.back(), "isClosed", "Z");
    classes.push_back(classInput("com/app/NetTask", "java/lang/Object"));
    withMethod(classes.back(), "fetch", "(Ljava/net/URL;)Ljava/lang/String;");
    withMethod(classes.back(), "run", "()V");
    classes.push_back(classInput("com/app/SocketWrapper", "java/net/Socket"));
    withMethod(classes.back(), "peer", "()Ljava/lang/String;");
    classes.push_back(classInput("com/app/SecureSocket", "com/app/SocketWrapper"));
    withMethod(classes.back(), "handshake", "()V");
    classes.push_back(classInput("com/app/Server", "java/lang/Object"));
    withMethod(classes.back(), "start", "()V");
    classes.push_back(classInput("com/app/ServerKeeper", "java/lang/Object"));
    withMethod(classes.back(), "ping", "()V");
    withField(classes.back(), "sock", "Ljava/net/ServerSocket;");
    classes.push_back(classInput("com/app/Reflective", "java/lang/Object"));
    withMethod(classes.back(), "make", "()V");
    classes.push_back(classInput("com/app/Loader", "java/lang/Object"));
    addInterface(classes.back(), "java/io/Serializable");
    classes.push_back(classInput("com/app/LoaderImpl", "java/lang/Object"));
    withMethod(classes.back(), "load", "()V");
    addInterface(classes.back(), "com/app/Loader");
    classes.push_back(classInput("com/app/Plain", "java/lang/Object"));
    withMethod(classes.back(), "work", "()V");
    classes.push_back(classInput("org/other/Pinger", "java/lang/Object"));
    withMethod(classes.back(), "ping", "()V");
    ingestOrDie(db, std::move(classes));

    std::vector<DbReferenceRecord> refs;
    // 类头：super / interfaces
    refs.push_back(headerRef("com/app/SocketWrapper", "java/net/Socket"));
    refs.push_back(headerRef("com/app/SecureSocket", "com/app/SocketWrapper"));
    refs.push_back(headerRef("com/app/Loader", "java/io/Serializable"));
    refs.push_back(headerRef("com/app/LoaderImpl", "com/app/Loader"));
    refs.push_back(headerRef("java/net/ServerSocket", "java/lang/Object"));
    // NetTask.fetch / NetTask.run
    refs.push_back(refAt("com/app/NetTask", "fetch", "(Ljava/net/URL;)Ljava/lang/String;", 0,
                         DbReferenceKind::Type, "java/net/URL"));
    refs.push_back(refAt("com/app/NetTask", "run", "()V", 0, DbReferenceKind::Type,
                         "java/net/URL"));
    refs.push_back(refAt("com/app/NetTask", "run", "()V", 1, DbReferenceKind::Method,
                         "java/net/URL", "<init>", "(Ljava/lang/String;)V"));
    // Server.start：目标已登记，走 id 分支
    refs.push_back(refAt("com/app/Server", "start", "()V", 0, DbReferenceKind::Type,
                         "java/net/ServerSocket"));
    refs.push_back(refAt("com/app/Server", "start", "()V", 1, DbReferenceKind::Method,
                         "java/net/ServerSocket", "bind", "(Ljava/net/SocketAddress;I)V"));
    // ServerKeeper.ping：自己的字段不算命中，种子类的字段算
    refs.push_back(refAt("com/app/ServerKeeper", "ping", "()V", 0, DbReferenceKind::Field,
                         "com/app/ServerKeeper", "sock", "Ljava/net/ServerSocket;"));
    refs.push_back(refAt("com/app/ServerKeeper", "ping", "()V", 1, DbReferenceKind::Field,
                         "java/net/ServerSocket", "isClosed", "Z"));
    // Reflective.make
    refs.push_back(refAt("com/app/Reflective", "make", "()V", 0, DbReferenceKind::Method,
                         "java/lang/Class", "forName", "(Ljava/lang/String;)Ljava/lang/Class;"));
    refs.push_back(refAt("com/app/Reflective", "make", "()V", 1, DbReferenceKind::Method,
                         "java/lang/Class", "forName",
                         "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;"));
    refs.push_back(refAt("com/app/Reflective", "make", "()V", 2, DbReferenceKind::Method,
                         "java/lang/Class", "newInstance", "()Ljava/lang/Object;"));
    // Pinger.ping
    refs.push_back(refAt("org/other/Pinger", "ping", "()V", 0, DbReferenceKind::Method,
                         "java/net/URL", "getContent", "()Ljava/lang/Object;"));
    // Plain.work：只碰自己的类
    refs.push_back(refAt("com/app/Plain", "work", "()V", 0, DbReferenceKind::Method,
                         "com/app/NetTask", "run", "()V"));
    replaceRefsOrDie(db, std::move(refs));
}

TEST(MjAnalysisDbRelevanceTest, PackagePrefixSeedCountsEveryRelationOnBothBranches)
{
    auto db = openOrDie(freshDbPath("relevance_network"));
    writeCorpus(db);

    auto found = db.findTopicClasses(DbRelevanceTopic::Network);
    ASSERT_TRUE(found.is_ok());
    auto rows = std::move(found).unwrap();

    // 种子类自身（java/net/ServerSocket）不在结果里；按命中总数降序、同数按名升序。
    EXPECT_EQ((std::vector<std::string>{"com/app/NetTask", "com/app/Server",
                                        "com/app/SocketWrapper", "com/app/SecureSocket",
                                        "com/app/ServerKeeper", "org/other/Pinger"}),
              namesOf(std::move(rows)));
}

TEST(MjAnalysisDbRelevanceTest, RowCountersTellCallFieldTypeAndInheritApart)
{
    auto db = openOrDie(freshDbPath("relevance_counters"));
    writeCorpus(db);

    auto found = db.findTopicClasses(DbRelevanceTopic::Network);
    ASSERT_TRUE(found.is_ok());
    const auto rows = std::move(found).unwrap();

    // 文本分支：类型 ×2（fetch 的参数类型 + run 的 new）+ 调用 ×1（构造）。
    const auto* task = findRow(rows, "com/app/NetTask");
    ASSERT_NE(nullptr, task);
    EXPECT_EQ(0u, task->inherits);
    EXPECT_EQ(1u, task->methodRefs);
    EXPECT_EQ(0u, task->fieldRefs);
    EXPECT_EQ(2u, task->typeRefs);
    EXPECT_EQ(2u, task->distinctTargets);
    EXPECT_EQ(2u, task->memberCount);
    EXPECT_EQ(3u, task->total());

    // id 分支：已登记种子类的方法调用与类型使用。
    const auto* server = findRow(rows, "com/app/Server");
    ASSERT_NE(nullptr, server);
    EXPECT_EQ(1u, server->methodRefs);
    EXPECT_EQ(1u, server->typeRefs);
    EXPECT_EQ(2u, server->distinctTargets);

    // id 分支字段：自己的字段不算。
    const auto* keeper = findRow(rows, "com/app/ServerKeeper");
    ASSERT_NE(nullptr, keeper);
    EXPECT_EQ(1u, keeper->fieldRefs);
    EXPECT_EQ(0u, keeper->methodRefs);
    EXPECT_EQ(0u, keeper->typeRefs);

    // 继承：直接子类的类头引用同时计入类型；祖先与类头目标是同一个。
    const auto* wrapper = findRow(rows, "com/app/SocketWrapper");
    ASSERT_NE(nullptr, wrapper);
    EXPECT_EQ(1u, wrapper->inherits);
    EXPECT_EQ(1u, wrapper->typeRefs);
    EXPECT_EQ(1u, wrapper->distinctTargets);
    EXPECT_EQ(1u, wrapper->memberCount);

    // 传递继承：隔了一层仍命中，且只有继承这一条证据。
    const auto* secure = findRow(rows, "com/app/SecureSocket");
    ASSERT_NE(nullptr, secure);
    EXPECT_EQ(1u, secure->inherits);
    EXPECT_EQ(0u, secure->typeRefs);
    EXPECT_EQ(0u, secure->memberCount);
}

TEST(MjAnalysisDbRelevanceTest, RelationFlagsNarrowTheResult)
{
    auto db = openOrDie(freshDbPath("relevance_flags"));
    writeCorpus(db);

    {
        auto query  = queryOf({"java/net/"});
        query.call  = false;
        query.field = false;
        query.type  = false;
        auto found  = db.findRelatedClasses(query);
        ASSERT_TRUE(found.is_ok());
        EXPECT_EQ((std::vector<std::string>{"com/app/SecureSocket", "com/app/SocketWrapper"}),
                  namesOf(std::move(found).unwrap()));
    }
    {
        auto query   = queryOf({"java/net/"});
        query.inherit = false;
        query.field   = false;
        query.type    = false;
        auto found    = db.findRelatedClasses(query);
        ASSERT_TRUE(found.is_ok());
        EXPECT_EQ((std::vector<std::string>{"com/app/NetTask", "com/app/Server",
                                            "org/other/Pinger"}),
                  namesOf(std::move(found).unwrap()));
    }
    {
        auto query   = queryOf({"java/net/"});
        query.inherit = false;
        query.call    = false;
        query.field   = false;
        auto found    = db.findRelatedClasses(query);
        ASSERT_TRUE(found.is_ok());
        EXPECT_EQ((std::vector<std::string>{"com/app/NetTask", "com/app/Server",
                                            "com/app/SocketWrapper"}),
                  namesOf(std::move(found).unwrap()));
    }
    {
        auto query   = queryOf({"java/net/"});
        query.inherit = false;
        query.call    = false;
        query.type    = false;
        auto found    = db.findRelatedClasses(query);
        ASSERT_TRUE(found.is_ok());
        EXPECT_EQ((std::vector<std::string>{"com/app/ServerKeeper"}),
                  namesOf(std::move(found).unwrap()));
    }
}

TEST(MjAnalysisDbRelevanceTest, MemberSeedMatchesEveryOverload)
{
    auto db = openOrDie(freshDbPath("relevance_member_seed"));
    writeCorpus(db);

    auto query  = queryOf({"java/lang/Class#forName"});
    query.inherit = false;
    query.type    = false;
    auto found    = db.findRelatedClasses(query);
    ASSERT_TRUE(found.is_ok());
    const auto rows = std::move(found).unwrap();
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ("com/app/Reflective", rows[0].internalName.to_std_string());
    // 两个重载都命中；newInstance 不是种子。
    EXPECT_EQ(2u, rows[0].methodRefs);
    EXPECT_EQ(2u, rows[0].distinctTargets);
    EXPECT_EQ(1u, rows[0].memberCount);

    // 成员种子没有「类型」关系：只开 type 时什么都找不到。
    auto typeOnly = queryOf({"java/lang/Class#forName"});
    typeOnly.inherit = false;
    typeOnly.call    = false;
    typeOnly.field   = false;
    auto none        = db.findRelatedClasses(typeOnly);
    ASSERT_TRUE(none.is_ok());
    EXPECT_TRUE(std::move(none).unwrap().empty());
}

TEST(MjAnalysisDbRelevanceTest, ExactClassSeedAndScopeNarrowCandidates)
{
    auto db = openOrDie(freshDbPath("relevance_scope"));
    writeCorpus(db);

    // 精确类种子只看这一个类：ServerSocket 的使用者，不含 URL 与 Socket 的。
    auto found = db.findRelatedClasses(queryOf({"java/net/ServerSocket"}));
    ASSERT_TRUE(found.is_ok());
    EXPECT_EQ((std::vector<std::string>{"com/app/Server", "com/app/ServerKeeper"}),
              namesOf(std::move(found).unwrap()));

    // 候选范围是包前缀：只看 com/app/ 下的类，别的包里的使用者被挡在外面。
    auto scoped = db.findTopicClasses(DbRelevanceTopic::Network, S("com/app/"));
    ASSERT_TRUE(scoped.is_ok());
    EXPECT_EQ((std::vector<std::string>{"com/app/NetTask", "com/app/Server",
                                        "com/app/SocketWrapper", "com/app/SecureSocket",
                                        "com/app/ServerKeeper"}),
              namesOf(std::move(scoped).unwrap()));
    auto otherPackage = db.findTopicClasses(DbRelevanceTopic::Network, S("org/other/"));
    ASSERT_TRUE(otherPackage.is_ok());
    EXPECT_EQ((std::vector<std::string>{"org/other/Pinger"}),
              namesOf(std::move(otherPackage).unwrap()));

    // 范围落在没有相关类的包：空结果，不是错误。
    auto elsewhere = db.findTopicClasses(DbRelevanceTopic::Network, S("net/other/"));
    ASSERT_TRUE(elsewhere.is_ok());
    EXPECT_TRUE(std::move(elsewhere).unwrap().empty());
}

TEST(MjAnalysisDbRelevanceTest, InheritanceFollowsInterfacesTransitively)
{
    auto db = openOrDie(freshDbPath("relevance_serialization"));
    writeCorpus(db);

    // 实现类隔着一层自有接口命中 java/io/Serializable；接口自身不算种子类。
    auto found = db.findTopicClasses(DbRelevanceTopic::Serialization);
    ASSERT_TRUE(found.is_ok());
    EXPECT_EQ((std::vector<std::string>{"com/app/Loader", "com/app/LoaderImpl"}),
              namesOf(std::move(found).unwrap()));

    // 反向用法：谁继承 / 实现了我的接口。
    auto implementors = db.findRelatedClasses(queryOf({"com/app/Loader"}));
    ASSERT_TRUE(implementors.is_ok());
    const auto rows = std::move(implementors).unwrap();
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ("com/app/LoaderImpl", rows[0].internalName.to_std_string());
    EXPECT_EQ(1u, rows[0].inherits);
    EXPECT_EQ(1u, rows[0].typeRefs);
}

TEST(MjAnalysisDbRelevanceTest, CustomSeedFindsCallers)
{
    auto db = openOrDie(freshDbPath("relevance_callers"));
    writeCorpus(db);

    auto found = db.findRelatedClasses(queryOf({"com/app/NetTask"}));
    ASSERT_TRUE(found.is_ok());
    const auto rows = std::move(found).unwrap();
    ASSERT_EQ(1u, rows.size());
    EXPECT_EQ("com/app/Plain", rows[0].internalName.to_std_string());
    EXPECT_EQ(1u, rows[0].methodRefs);
    EXPECT_EQ(0u, rows[0].inherits);
}

TEST(MjAnalysisDbRelevanceTest, EvidenceExplainsWhyAClassIsRelevant)
{
    auto db = openOrDie(freshDbPath("relevance_evidence"));
    writeCorpus(db);
    const auto query = relevanceQueryForTopic(DbRelevanceTopic::Network);

    // 引用证据按 (方法, 指令序号) 排序，目标文本已重建。
    {
        auto evidence = db.relevanceEvidence(query, S("com/app/NetTask"));
        ASSERT_TRUE(evidence.is_ok());
        const auto explained = std::move(evidence).unwrap();
        EXPECT_TRUE(explained.ancestors.empty());
        ASSERT_EQ(3u, explained.references.size());
        EXPECT_EQ("fetch", explained.references[0].sourceMethod.to_std_string());
        EXPECT_EQ(DbReferenceKind::Type, explained.references[0].kind);
        EXPECT_EQ("run", explained.references[1].sourceMethod.to_std_string());
        EXPECT_EQ(0, explained.references[1].insnIndex);
        EXPECT_EQ("run", explained.references[2].sourceMethod.to_std_string());
        EXPECT_EQ(1, explained.references[2].insnIndex);
        EXPECT_EQ(DbReferenceKind::Method, explained.references[2].kind);
        EXPECT_EQ("java/net/URL", explained.references[2].targetClass.to_std_string());
        EXPECT_EQ("<init>", explained.references[2].targetName.to_std_string());
    }
    // 继承证据：命中的祖先，近 → 远。
    {
        auto evidence = db.relevanceEvidence(query, S("com/app/SecureSocket"));
        ASSERT_TRUE(evidence.is_ok());
        const auto explained = std::move(evidence).unwrap();
        ASSERT_EQ(1u, explained.ancestors.size());
        EXPECT_EQ("java/net/Socket", explained.ancestors[0].to_std_string());
        EXPECT_TRUE(explained.references.empty());
    }
    // id 分支的引用：目标成员名从身份层重建。
    {
        auto evidence = db.relevanceEvidence(query, S("com/app/ServerKeeper"));
        ASSERT_TRUE(evidence.is_ok());
        const auto explained = std::move(evidence).unwrap();
        ASSERT_EQ(1u, explained.references.size());
        EXPECT_EQ(DbReferenceKind::Field, explained.references[0].kind);
        EXPECT_EQ("java/net/ServerSocket", explained.references[0].targetClass.to_std_string());
        EXPECT_EQ("isClosed", explained.references[0].targetName.to_std_string());
    }
    // 无关的类：两条空表，不是错误。
    {
        auto evidence = db.relevanceEvidence(query, S("com/app/Reflective"));
        ASSERT_TRUE(evidence.is_ok());
        const auto explained = std::move(evidence).unwrap();
        EXPECT_TRUE(explained.ancestors.empty());
        EXPECT_TRUE(explained.references.empty());
    }
    // 未登记的类与点分写法：Invalid。
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.relevanceEvidence(query, S("com/app/Missing"))));
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.relevanceEvidence(query, S("com.app.NetTask"))));
}

TEST(MjAnalysisDbRelevanceTest, InvalidQueriesAreRejected)
{
    auto db = openOrDie(freshDbPath("relevance_invalid"));
    writeCorpus(db);

    EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.findRelatedClasses(queryOf({}))));
    {
        auto query        = queryOf({"java/net/"});
        query.inherit     = false;
        query.call        = false;
        query.field       = false;
        query.type        = false;
        EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.findRelatedClasses(query)));
    }
    // 种子写法：点分类名、点分 owner、空 owner、空成员名、多余 #、空串。
    for (const char* seed :
         {"java.net/", "java.lang.Class#forName", "#forName", "java/lang/Class#", "a#b#c", ""}) {
        EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.findRelatedClasses(queryOf({seed}))))
            << "seed: " << seed;
    }
    // 候选范围：点分包名、不以 / 结尾。
    {
        auto query            = queryOf({"java/net/"});
        query.packagePrefix   = Utf8String::from_cstr("com.app/");
        EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.findRelatedClasses(query)));
        query.packagePrefix   = Utf8String::from_cstr("com/app");
        EXPECT_EQ(AnalysisDbErrorKind::Invalid, takeErrorKind(db.findRelatedClasses(query)));
        EXPECT_EQ(AnalysisDbErrorKind::Invalid,
                  takeErrorKind(db.findTopicClasses(DbRelevanceTopic::Network, S("com/app"))));
    }
    // 未知主题值。
    EXPECT_EQ(AnalysisDbErrorKind::Invalid,
              takeErrorKind(db.findTopicClasses(static_cast<DbRelevanceTopic>(200))));
}

TEST(MjAnalysisDbRelevanceTest, EveryTopicYieldsARunnableQuery)
{
    auto db = openOrDie(freshDbPath("relevance_topics"));
    const std::vector<DbRelevanceTopic> topics{
        DbRelevanceTopic::Network,      DbRelevanceTopic::Reflection,
        DbRelevanceTopic::ClassLoading, DbRelevanceTopic::Serialization,
        DbRelevanceTopic::Crypto,       DbRelevanceTopic::ProcessExec,
        DbRelevanceTopic::Jni,          DbRelevanceTopic::WebView,
    };
    for (const auto topic : topics) {
        const auto query = relevanceQueryForTopic(topic);
        EXPECT_FALSE(query.seeds.empty());
        EXPECT_TRUE(query.inherit && query.call && query.field && query.type);
        EXPECT_TRUE(query.packagePrefix.is_empty());
        auto found = db.findRelatedClasses(query);
        EXPECT_TRUE(found.is_ok());
        EXPECT_TRUE(std::move(found).unwrap().empty());
    }
    EXPECT_TRUE(relevanceQueryForTopic(static_cast<DbRelevanceTopic>(200)).seeds.empty());
}

TEST(MjAnalysisDbRelevanceTest, RowsCarryTheEntryPath)
{
    auto db = openOrDie(freshDbPath("relevance_entry_path"));
    writeCorpus(db);

    auto inputId = db.ensureInput(S("lib/app.jar"), refOf(shaOf('0')), 4096);
    ASSERT_TRUE(inputId.is_ok());
    std::vector<DbEntryInput> entries;
    entries.push_back(entryInput("com/app/NetTask.class", "class", shaOf('a')));
    ASSERT_TRUE(db.ingestEntries(0, inputId.unwrap(), std::move(entries)).is_ok());
    auto listed = db.listEntries(inputId.unwrap());
    ASSERT_TRUE(listed.is_ok());
    const auto entryRows = std::move(listed).unwrap();
    ASSERT_EQ(1u, entryRows.size());

    std::vector<DbClassInput> relinked;
    relinked.push_back(classInput("com/app/NetTask", "java/lang/Object"));
    relinked.back().entryId = entryRows[0].entryId;
    ingestOrDie(db, std::move(relinked));

    auto found = db.findRelatedClasses(queryOf({"java/net/URL"}));
    ASSERT_TRUE(found.is_ok());
    const auto rows = std::move(found).unwrap();
    const auto* task = findRow(rows, "com/app/NetTask");
    ASSERT_NE(nullptr, task);
    EXPECT_EQ("com/app/NetTask.class", task->entryPath.to_std_string());
}

// -- 索引与规模 --------------------------------------------------------------

/// @brief 探针的 select/join 形状（镜像 `class_relevance.cpp` 的
///        `kProbeSelectSql`）。
namespace shape {
constexpr const char* kSelect =
    "SELECT r.ref_id, sc.internal_name, COALESCE(sm.name, ''), COALESCE(sm.descriptor, ''), "
    "       r.insn_index, COALESCE(tc.internal_name, r.target_class), "
    "       COALESCE(tm.name, r.target_name), COALESCE(tm.descriptor, r.target_desc) "
    "FROM refs r "
    "JOIN classes sc ON sc.class_id=r.source_class_id "
    "LEFT JOIN members sm ON sm.member_id=r.source_member_id "
    "LEFT JOIN classes tc ON tc.class_id=r.target_class_id "
    "LEFT JOIN members tm ON tm.member_id=r.target_member_id "
    "WHERE r.ref_kind=?1 AND ";
}   // namespace shape

TEST(MjAnalysisDbRelevanceTest, ProbesProbeIndexesWithoutFullScans)
{
    const auto path = freshDbPath("relevance_plans");
    {
        auto db = openOrDie(path);
        writeCorpus(db);
        ASSERT_TRUE(db.save().is_ok());
        ASSERT_TRUE(db.close().is_ok());
    }
    sqlite3* raw = openRawReadOnly(path);
    ASSERT_NE(nullptr, raw);

    struct ProbeShape
    {
        const char* where;
        const char* indexName;
    };
    const ProbeShape shapes[] = {
        {"r.target_class_id IS NULL AND r.target_class=?2", "refs_target_text"},
        {"r.target_class_id IS NULL AND r.target_class>=?2 AND r.target_class<?3",
         "refs_target_text"},
        {"r.target_class_id IS NULL AND r.target_class=?2 AND r.target_name=?3",
         "refs_target_text"},
        {"r.target_class_id IS NOT NULL AND r.target_class_id IN "
         "(SELECT class_id FROM classes WHERE internal_name=?2)",
         "refs_target_id"},
        {"r.target_class_id IS NOT NULL AND r.target_class_id IN "
         "(SELECT class_id FROM classes WHERE internal_name>=?2 AND internal_name<?3)",
         "refs_target_id"},
        {"r.target_class_id IS NOT NULL AND "
         "r.target_class_id IN (SELECT class_id FROM classes WHERE internal_name=?2) AND "
         "r.target_member_id IN (SELECT m.member_id FROM members m JOIN classes c "
         "ON c.class_id=m.class_id WHERE c.internal_name=?2 AND m.name=?3)",
         "refs_target_id"},
    };
    for (const auto& shape : shapes) {
        auto details = rawQueryPlanDetails(raw, std::string(shape::kSelect) + shape.where);
        EXPECT_TRUE(hasSearchOnIndex(details, shape.indexName))
            << shape.where << "\n"
            << details.size() << " plan rows";
        EXPECT_FALSE(hasBareRefsScan(details)) << shape.where;
    }
    sqlite3_close(raw);
}

TEST(MjAnalysisDbRelevanceTest, TopicQueryStaysFastOnLargeCorpus)
{
    auto db = openOrDie(freshDbPath("relevance_perf"));

    // 2000 个类 × 30 条引用；每 10 个类里有 1 个调到 java/net/URL。
    constexpr ca::i64 kClassCount  = 2000;
    constexpr ca::i64 kRefsPerClass = 30;
    {
        std::vector<DbClassInput> classes;
        for (ca::i64 i = 0; i < kClassCount; ++i) {
            const auto name = "bench/c" + std::to_string(i) + "/Worker";
            classes.push_back(classInput(name.c_str(), "java/lang/Object"));
            withMethod(classes.back(), "run", "()V");
        }
        ingestOrDie(db, std::move(classes));
    }
    {
        std::vector<DbReferenceRecord> refs;
        for (ca::i64 i = 0; i < kClassCount; ++i) {
            const auto source = "bench/c" + std::to_string(i) + "/Worker";
            for (ca::i64 k = 0; k < kRefsPerClass; ++k) {
                const auto target = "bench/other/Dep" + std::to_string(k);
                refs.push_back(refAt(source.c_str(), "run", "()V", k, DbReferenceKind::Method,
                                     target.c_str(), "call", "()V"));
            }
            if (i % 10 == 0) {
                refs.push_back(refAt(source.c_str(), "run", "()V", kRefsPerClass,
                                     DbReferenceKind::Method, "java/net/URL", "openConnection",
                                     "()Ljava/net/URLConnection;"));
            }
        }
        replaceRefsOrDie(db, std::move(refs));
    }

    const auto start = std::chrono::steady_clock::now();
    auto found = db.findTopicClasses(DbRelevanceTopic::Network);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              start)
            .count();
    ASSERT_TRUE(found.is_ok());
    const auto rows = std::move(found).unwrap();
    EXPECT_EQ(200u, rows.size());
    for (const auto& row : rows) {
        EXPECT_EQ(1u, row.methodRefs);
        EXPECT_EQ(0u, row.typeRefs);
        EXPECT_EQ(0u, row.inherits);
    }
    // 软上界：探针全部走索引，规模只影响命中行数，不该退化成全表扫。
    constexpr ca::i64 kSoftBoundMs = 2000;
    std::printf("perf relevance network topic: %.1f ms (soft bound %.0f ms)\n",
                static_cast<double>(elapsed), static_cast<double>(kSoftBoundMs));
    EXPECT_LT(elapsed, kSoftBoundMs) << "network topic on " << kClassCount << " classes took "
                                     << elapsed << " ms (soft bound " << kSoftBoundMs << " ms)";
}

}   // namespace

#include "mjbase/project/analysis_db/class_facts.hpp"

#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "mjbase/project/analysis_db/detail/sqlite.hpp"
#include "mjbase/project/analysis_db/detail/write_scope.hpp"
#include "mjbase/project/analysis_db/detail/schema.hpp"

namespace mjbase::project {

using namespace db_detail;

namespace {
ca::Result<void, AnalysisDbError> validateMemberInput(const DbMemberInput& member)
{
    if (auto result = validateMemberKind(member.kind); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(member.name.ref(), "member name"); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = validateRequiredText(member.descriptor.ref(), "member descriptor");
        result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> validateClassInput(const DbClassInput& input)
{
    if (auto result = validateRequiredText(input.internalName.ref(), "class internal name");
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (hasNul(input.superName.ref())) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "super class name must not contain NUL"));
    }

    std::set<std::string> interfaces;
    for (const auto& name : input.interfaces) {
        if (auto result = validateRequiredText(name.ref(), "interface name"); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (!interfaces.insert(name.to_std_string()).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "duplicate interface in class " +
                                         input.internalName.to_std_string()));
        }
    }

    std::set<std::tuple<int, std::string, std::string>> members;
    for (const auto& member : input.members) {
        if (auto result = validateMemberInput(member); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto key = std::make_tuple(static_cast<int>(member.kind), member.name.to_std_string(),
                                   member.descriptor.to_std_string());
        if (!members.insert(std::move(key)).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "duplicate member in class " +
                                         input.internalName.to_std_string()));
        }
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> validateClassInputs(const std::vector<DbClassInput>& inputs)
{
    std::set<std::string> names;
    for (const auto& input : inputs) {
        if (auto result = validateClassInput(input); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (!names.insert(input.internalName.to_std_string()).second) {
            return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                     "duplicate class in batch: " +
                                         input.internalName.to_std_string()));
        }
    }
    return ca::Ok();
}

/// @brief 批量写入已校验的类输入；调用方负责事务边界。
///
/// @p classIdsOut 按输入序回收每个类的 class_id（作用域锚写入用；调用方
/// 传 batchId != 0 时必读）。
ca::Result<void, AnalysisDbError> applyClassBatch(sqlite3*                         db,
                                                  const std::vector<DbClassInput>& classes,
                                                  std::vector<ca::i64>&            classIdsOut)
{
    classIdsOut.clear();
    classIdsOut.reserve(classes.size());
    // entry_id 语义：>0 设置链接（FK 校验失败整批回滚），0 = 未指定——
    // 已登记类保持既有链接，新登记类存 NULL。
    auto upsertClass = prepare(
        db,
        "INSERT INTO classes(internal_name, super_name, access, version, entry_id) "
        "VALUES(?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(internal_name) DO UPDATE SET "
        "super_name=excluded.super_name, access=excluded.access, version=excluded.version, "
        "entry_id=CASE WHEN ?5 IS NULL THEN entry_id ELSE excluded.entry_id END");
    if (upsertClass.is_err()) return errorOf(std::move(upsertClass));
    auto upsertClassStatement = std::move(upsertClass).unwrap();

    auto selectClass = prepare(db, "SELECT class_id FROM classes WHERE internal_name=?1");
    if (selectClass.is_err()) return errorOf(std::move(selectClass));
    auto selectClassStatement = std::move(selectClass).unwrap();

    auto deleteInterfaces = prepare(db, "DELETE FROM interfaces WHERE class_id=?1");
    if (deleteInterfaces.is_err()) return errorOf(std::move(deleteInterfaces));
    auto deleteInterfacesStatement = std::move(deleteInterfaces).unwrap();

    auto insertInterface = prepare(
        db, "INSERT INTO interfaces(class_id, position, interface_name) VALUES(?1, ?2, ?3)");
    if (insertInterface.is_err()) return errorOf(std::move(insertInterface));
    auto insertInterfaceStatement = std::move(insertInterface).unwrap();

    auto upsertMember = prepare(
        db,
        "INSERT INTO members(class_id, kind, name, descriptor, access, signature) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6) "
        "ON CONFLICT(class_id, kind, name, descriptor) DO UPDATE SET "
        "access=excluded.access, signature=excluded.signature");
    if (upsertMember.is_err()) return errorOf(std::move(upsertMember));
    auto upsertMemberStatement = std::move(upsertMember).unwrap();

    for (const DbClassInput& input : classes) {
        if (auto result = bindText(db, upsertClassStatement.raw, 1, input.internalName.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindText(db, upsertClassStatement.raw, 2, input.superName.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, upsertClassStatement.raw, 3, input.access); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (auto result = bindInt(db, upsertClassStatement.raw, 4, input.version); result.is_err()) {
            return errorOf(std::move(result));
        }
        if (input.entryId > 0) {
            if (auto result = bindInt(db, upsertClassStatement.raw, 5, input.entryId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
        else if (auto result = bindNull(db, upsertClassStatement.raw, 5); result.is_err()) {
            return errorOf(std::move(result));
        }
        auto done = step(db, upsertClassStatement.raw);
        resetStatement(upsertClassStatement);
        if (done.is_err()) return errorOf(std::move(done));

        if (auto result = bindText(db, selectClassStatement.raw, 1, input.internalName.ref());
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(db, selectClassStatement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            resetStatement(selectClassStatement);
            return ca::Err(makeError(AnalysisDbErrorKind::Sqlite,
                                     "class identity vanished after upsert: " +
                                         input.internalName.to_std_string()));
        }
        const ca::i64 classId = sqlite3_column_int64(selectClassStatement.raw, 0);
        resetStatement(selectClassStatement);
        classIdsOut.push_back(classId);

        if (auto result = bindInt(db, deleteInterfacesStatement.raw, 1, classId);
            result.is_err()) {
            return errorOf(std::move(result));
        }
        done = step(db, deleteInterfacesStatement.raw);
        resetStatement(deleteInterfacesStatement);
        if (done.is_err()) return errorOf(std::move(done));

        for (ca::usize position = 0; position < input.interfaces.size(); ++position) {
            if (auto result = bindInt(db, insertInterfaceStatement.raw, 1, classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(db, insertInterfaceStatement.raw, 2,
                                      static_cast<ca::i64>(position));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result =
                    bindText(db, insertInterfaceStatement.raw, 3, input.interfaces[position].ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            done = step(db, insertInterfaceStatement.raw);
            resetStatement(insertInterfaceStatement);
            if (done.is_err()) return errorOf(std::move(done));
        }

        for (const DbMemberInput& member : input.members) {
            if (auto result = bindInt(db, upsertMemberStatement.raw, 1, classId); result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(db, upsertMemberStatement.raw, 2,
                                      static_cast<ca::i64>(member.kind));
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, upsertMemberStatement.raw, 3, member.name.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, upsertMemberStatement.raw, 4, member.descriptor.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindInt(db, upsertMemberStatement.raw, 5, member.access);
                result.is_err()) {
                return errorOf(std::move(result));
            }
            if (auto result = bindText(db, upsertMemberStatement.raw, 6, member.signature.ref());
                result.is_err()) {
                return errorOf(std::move(result));
            }
            done = step(db, upsertMemberStatement.raw);
            resetStatement(upsertMemberStatement);
            if (done.is_err()) return errorOf(std::move(done));
        }
    }
    return ca::Ok();
}

DbClassInfo readClassRow(sqlite3_stmt* statement)
{
    DbClassInfo info;
    info.classId      = sqlite3_column_int64(statement, 0);
    info.internalName = utf8Column(statement, 1);
    info.superName    = utf8Column(statement, 2);
    info.access       = sqlite3_column_int(statement, 3);
    info.version      = sqlite3_column_int(statement, 4);
    info.entryId      = sqlite3_column_int64(statement, 5);
    return info;
}

DbMemberInfo readMemberRow(sqlite3_stmt* statement)
{
    DbMemberInfo info;
    info.memberId   = sqlite3_column_int64(statement, 0);
    info.kind       = static_cast<DbMemberKind>(sqlite3_column_int(statement, 1));
    info.name       = utf8Column(statement, 2);
    info.descriptor = utf8Column(statement, 3);
    info.access     = sqlite3_column_int(statement, 4);
    return info;
}

/// @brief 全部后代闭包 SQL（allSubclasses / allSubclassesPaged 共用）；
///        分页变体在末尾追加 LIMIT/OFFSET 窗口。
constexpr const char* kAllSubclassesSql =
    "WITH RECURSIVE subs(name) AS ("
    "  SELECT internal_name FROM classes WHERE super_name=?1"
    "  UNION"
    "  SELECT c.internal_name FROM classes c JOIN subs s ON c.super_name=s.name"
    ") SELECT name FROM subs ORDER BY name";

/// @brief 接口实现类闭包 SQL（implementors / implementorsPaged 共用）；
///        分页变体在末尾追加 LIMIT/OFFSET 窗口。
constexpr const char* kImplementorsSql =
    "WITH RECURSIVE ifaces(name) AS ("
    "  SELECT ?1"
    "  UNION"
    "  SELECT i.interface_name FROM interfaces i "
    "  JOIN classes c ON c.class_id=i.class_id "
    "  JOIN ifaces f ON c.internal_name=f.name"
    "), impls(name) AS ("
    "  SELECT c.internal_name FROM classes c "
    "  JOIN interfaces i ON i.class_id=c.class_id "
    "  JOIN ifaces f ON i.interface_name=f.name"
    "  UNION"
    "  SELECT c.internal_name FROM classes c JOIN impls p ON c.super_name=p.name"
    ") SELECT name FROM impls ORDER BY name";

}   // namespace

ca::Result<ca::usize, AnalysisDbError> ClassFacts::ingestClasses(
    ca::i64 batchId, std::vector<DbClassInput> classes)
{
    if (auto gate = requireWritable(); gate.is_err()) return errorOf(std::move(gate));
    if (batchId < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "batch id must not be negative"));
    }
    if (auto result = validateClassInputs(classes); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto transaction = Transaction::begin(handle());
    if (transaction.is_err()) return errorOf(std::move(transaction));
    auto txn = std::move(transaction).unwrap();

    if (batchId != 0) {
        if (auto result = validateOpenBatchForWrite(handle(), batchId); result.is_err()) {
            return errorOf(std::move(result));
        }
    }

    std::vector<ca::i64> classIds;
    if (auto result = applyClassBatch(handle(), classes, classIds); result.is_err()) {
        return errorOf(std::move(result));
    }

    if (batchId != 0) {
        // 逐类作用域行（#143 3.6）：full_import 的 classOwnership 可答必需项。
        // 成员登记的归属并入其所在类（成员不落独立作用域行）。
        auto scopeInsert = prepare(handle(), kScopeRowInsertSql);
        if (scopeInsert.is_err()) return errorOf(std::move(scopeInsert));
        auto scopeStatement = std::move(scopeInsert).unwrap();
        for (const ca::i64 classId : classIds) {
            if (auto result = writeScopeRow(handle(), scopeStatement.raw, batchId,
                                            DbBatchScopeKind::Class, classId);
                result.is_err()) {
                return errorOf(std::move(result));
            }
        }
    }

    if (auto result = txn.commit(); result.is_err()) {
        return errorOf(std::move(result));
    }
    return ca::Ok(classes.size());
}

ca::Result<std::optional<DbClassInfo>, AnalysisDbError> ClassFacts::findClass(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT class_id, internal_name, super_name, access, version, entry_id "
        "FROM classes WHERE internal_name=?1");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    auto hasRow = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(std::optional<DbClassInfo>());

    DbClassInfo info = readClassRow(statement.raw);
    resetStatement(statement);

    auto interfaces = prepare(
        handle(),
        "SELECT interface_name FROM interfaces WHERE class_id=?1 ORDER BY position");
    if (interfaces.is_err()) return errorOf(std::move(interfaces));
    auto interfaceStatement = std::move(interfaces).unwrap();
    if (auto result = bindInt(handle(), interfaceStatement.raw, 1, info.classId);
        result.is_err()) {
        return errorOf(std::move(result));
    }
    for (;;) {
        auto row = step(handle(), interfaceStatement.raw);
        if (row.is_err()) return errorOf(std::move(row));
        if (!row.unwrap()) break;
        info.interfaces.push_back(utf8Column(interfaceStatement.raw, 0));
    }
    return ca::Ok(std::optional<DbClassInfo>(std::move(info)));
}

ca::Result<std::vector<DbClassInfo>, AnalysisDbError> ClassFacts::listClasses() const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT c.class_id, c.internal_name, c.super_name, c.access, c.version, c.entry_id, "
        "       i.interface_name "
        "FROM classes c LEFT JOIN interfaces i ON i.class_id=c.class_id "
        "ORDER BY c.internal_name, i.position");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<DbClassInfo> classes;
    ca::i64                  lastId = 0;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;

        const ca::i64 classId = sqlite3_column_int64(statement.raw, 0);
        if (classes.empty() || classId != lastId) {
            classes.push_back(readClassRow(statement.raw));
            lastId = classId;
        }
        if (sqlite3_column_type(statement.raw, 6) != SQLITE_NULL) {
            classes.back().interfaces.push_back(utf8Column(statement.raw, 6));
        }
    }
    return ca::Ok(std::move(classes));
}

ca::Result<std::vector<DbMemberInfo>, AnalysisDbError> ClassFacts::listMembers(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT m.member_id, m.kind, m.name, m.descriptor, m.access "
        "FROM members m JOIN classes c ON c.class_id=m.class_id "
        "WHERE c.internal_name=?1 "
        "ORDER BY m.kind, m.name, m.descriptor");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<DbMemberInfo> members;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        members.push_back(readMemberRow(statement.raw));
    }
    return ca::Ok(std::move(members));
}

ca::Result<std::optional<DbMemberInfo>, AnalysisDbError> ClassFacts::findMember(
    DbMemberKind kind, const ca::str::Utf8StringRef& owner,
    const ca::str::Utf8StringRef& name, const ca::str::Utf8StringRef& desc) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT m.member_id, m.kind, m.name, m.descriptor, m.access "
        "FROM members m JOIN classes c ON c.class_id=m.class_id "
        "WHERE c.internal_name=?1 AND m.kind=?2 AND m.name=?3 AND m.descriptor=?4");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, static_cast<ca::i64>(kind));
        result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(handle(), statement.raw, 3, name); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindText(handle(), statement.raw, 4, desc); result.is_err()) {
        return errorOf(std::move(result));
    }

    auto hasRow = step(handle(), statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) return ca::Ok(std::optional<DbMemberInfo>());
    return ca::Ok(std::optional<DbMemberInfo>(readMemberRow(statement.raw)));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::superChain(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared =
        prepare(handle(), "SELECT super_name FROM classes WHERE internal_name=?1");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    std::vector<ca::str::Utf8String> chain;
    std::set<std::string>            seen;
    std::string                      current = owner.to_std_string();
    bool                             first   = true;
    while (!current.empty() && seen.insert(current).second) {
        if (auto result =
                bindText(handle(), statement.raw, 1,
                         ca::str::Utf8StringRef::from_string_view(current));
            result.is_err()) {
            return errorOf(std::move(result));
        }
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) {
            resetStatement(statement);
            if (first) return ca::Ok(std::vector<ca::str::Utf8String>());
            // 未登记的父类名来自 classfile 声明，计入链尾后停止（同 ClassHierarchy）。
            chain.push_back(ca::str::Utf8String::from_data_unchecked(
                reinterpret_cast<const ca::u8*>(current.data()), current.size()));
            break;
        }
        chain.push_back(ca::str::Utf8String::from_data_unchecked(
            reinterpret_cast<const ca::u8*>(current.data()), current.size()));
        current = textColumn(statement.raw, 0);
        resetStatement(statement);
        first = false;
    }
    return ca::Ok(std::move(chain));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::directSubclasses(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(
        handle(),
        "SELECT internal_name FROM classes WHERE super_name=?1 ORDER BY internal_name");
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<ca::str::Utf8String> names;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        names.push_back(utf8Column(statement.raw, 0));
    }
    return ca::Ok(std::move(names));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::allSubclasses(
    const ca::str::Utf8StringRef& owner) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(handle(), kAllSubclassesSql);
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<ca::str::Utf8String> names;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        names.push_back(utf8Column(statement.raw, 0));
    }
    return ca::Ok(std::move(names));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::allSubclassesPaged(
    const ca::str::Utf8StringRef& owner, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    // 窗口在递归 CTE 全量展开、ORDER BY 之后截取（SQLite LIMIT/OFFSET 语义）：
    // 分页只省行对象构造与返回内存，遍历与排序成本不随窗口缩小。
    const std::string sql = std::string(kAllSubclassesSql) + " LIMIT ?2 OFFSET ?3";
    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, owner); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, limit); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 3, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<ca::str::Utf8String> names;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        names.push_back(utf8Column(statement.raw, 0));
    }
    return ca::Ok(std::move(names));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::implementors(
    const ca::str::Utf8StringRef& interfaceName) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));

    auto prepared = prepare(handle(), kImplementorsSql);
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, interfaceName); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<ca::str::Utf8String> names;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        names.push_back(utf8Column(statement.raw, 0));
    }
    return ca::Ok(std::move(names));
}

ca::Result<std::vector<ca::str::Utf8String>, AnalysisDbError> ClassFacts::implementorsPaged(
    const ca::str::Utf8StringRef& interfaceName, ca::i64 limit, ca::i64 offset) const
{
    if (auto gate = requireOpen(); gate.is_err()) return errorOf(std::move(gate));
    if (auto result = validatePageWindow(limit, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    // 窗口在闭包展开、ORDER BY 之后截取（同 allSubclassesPaged）。
    const std::string sql = std::string(kImplementorsSql) + " LIMIT ?2 OFFSET ?3";
    auto prepared = prepare(handle(), sql.c_str());
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();
    if (auto result = bindText(handle(), statement.raw, 1, interfaceName); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 2, limit); result.is_err()) {
        return errorOf(std::move(result));
    }
    if (auto result = bindInt(handle(), statement.raw, 3, offset); result.is_err()) {
        return errorOf(std::move(result));
    }

    std::vector<ca::str::Utf8String> names;
    for (;;) {
        auto hasRow = step(handle(), statement.raw);
        if (hasRow.is_err()) return errorOf(std::move(hasRow));
        if (!hasRow.unwrap()) break;
        names.push_back(utf8Column(statement.raw, 0));
    }
    return ca::Ok(std::move(names));
}

}   // namespace mjbase::project

namespace mjbase::project::db_detail {

const char* const kClassFactsSql[] = {
    "CREATE TABLE IF NOT EXISTS classes("
    "  class_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  internal_name TEXT NOT NULL UNIQUE,"
    "  super_name TEXT NOT NULL DEFAULT '',"
    "  access INTEGER NOT NULL DEFAULT 0,"
    "  version INTEGER NOT NULL DEFAULT 0,"
    "  entry_id INTEGER REFERENCES entries(entry_id) ON DELETE SET NULL"
    ")",
    "CREATE TABLE IF NOT EXISTS interfaces("
    "  class_id INTEGER NOT NULL REFERENCES classes(class_id) ON DELETE CASCADE,"
    "  position INTEGER NOT NULL,"
    "  interface_name TEXT NOT NULL,"
    "  PRIMARY KEY(class_id, position)"
    ") WITHOUT ROWID",
    "CREATE INDEX IF NOT EXISTS interfaces_name ON interfaces(interface_name)",
    "CREATE TABLE IF NOT EXISTS members("
    "  member_id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  class_id INTEGER NOT NULL REFERENCES classes(class_id) ON DELETE CASCADE,"
    "  kind INTEGER NOT NULL CHECK(kind IN (0,1)),"
    "  name TEXT NOT NULL,"
    "  descriptor TEXT NOT NULL,"
    "  access INTEGER NOT NULL DEFAULT 0,"
    "  signature TEXT NOT NULL DEFAULT '',"
    "  UNIQUE(class_id, kind, name, descriptor)"
    ")",
};

extern const DdlGroup kClassFactsDdl{kClassFactsSql};

}   // namespace mjbase::project::db_detail

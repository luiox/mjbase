#include "mjbase/project/analysis_db/detail/sqlite.hpp"

#include <cstddef>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>
#include <sqlite3.h>

namespace mjbase::project::db_detail {

AnalysisDbError makeError(AnalysisDbErrorKind kind, std::string message)
{
    AnalysisDbError error;
    error.kind    = kind;
    error.message = ca::str::Utf8String::from_data_unchecked(
        reinterpret_cast<const ca::u8*>(message.data()), message.size());
    return error;
}

AnalysisDbErrorKind kindOf(int sqliteCode)
{
    switch (sqliteCode & 0xff) {
    case SQLITE_CONSTRAINT: return AnalysisDbErrorKind::Invalid;
    case SQLITE_READONLY: return AnalysisDbErrorKind::ReadOnly;
    case SQLITE_CANTOPEN:
    case SQLITE_NOTADB: return AnalysisDbErrorKind::Open;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_IOERR: return AnalysisDbErrorKind::Io;
    default: return AnalysisDbErrorKind::Sqlite;
    }
}

AnalysisDbError sqliteFailure(sqlite3* db, const std::string& context)
{
    return makeError(kindOf(sqlite3_extended_errcode(db)),
                     context + ": " + sqlite3_errmsg(db));
}

ca::Result<void, AnalysisDbError> exec(sqlite3* db, const char* sql)
{
    char*     message = nullptr;
    const int rc      = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (rc != SQLITE_OK) {
        std::string detail = message != nullptr ? message : sqlite3_errmsg(db);
        sqlite3_free(message);
        return ca::Err(makeError(kindOf(rc), "exec failed: " + detail));
    }
    return ca::Ok();
}

ca::Result<Statement, AnalysisDbError> prepare(sqlite3* db, const char* sql)
{
    sqlite3_stmt* raw = nullptr;
    const int     rc  = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    if (rc != SQLITE_OK) {
        if (raw != nullptr) sqlite3_finalize(raw);
        return ca::Err(sqliteFailure(db, "prepare failed"));
    }
    return ca::Ok(Statement(raw));
}

ca::Result<bool, AnalysisDbError> step(sqlite3* db, sqlite3_stmt* statement)
{
    const int rc = sqlite3_step(statement);
    if (rc == SQLITE_ROW) return ca::Ok(true);
    if (rc == SQLITE_DONE) return ca::Ok(false);
    return ca::Err(sqliteFailure(db, "step failed"));
}

ca::Result<void, AnalysisDbError> bindText(sqlite3* db, sqlite3_stmt* statement, int index,
                                           const ca::str::Utf8StringRef& value)
{
    const int rc = sqlite3_bind_text(statement, index,
                                     reinterpret_cast<const char*>(value.data()),
                                     static_cast<int>(value.byte_length()), SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) return ca::Err(sqliteFailure(db, "bind text failed"));
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> bindOptionalText(sqlite3* db, sqlite3_stmt* statement,
                                                   int index,
                                                   const ca::str::Utf8StringRef& value)
{
    if (value.is_empty()) {
        if (sqlite3_bind_null(statement, index) != SQLITE_OK) {
            return ca::Err(sqliteFailure(db, "bind null failed"));
        }
        return ca::Ok();
    }
    return bindText(db, statement, index, value);
}

ca::Result<void, AnalysisDbError> bindNull(sqlite3* db, sqlite3_stmt* statement, int index)
{
    if (sqlite3_bind_null(statement, index) != SQLITE_OK) {
        return ca::Err(sqliteFailure(db, "bind null failed"));
    }
    return ca::Ok();
}

/// @brief 绑定零长度文本（''，非 NULL）——id 行清空的 target_name/target_desc。
ca::Result<void, AnalysisDbError> bindEmptyText(sqlite3* db, sqlite3_stmt* statement, int index)
{
    static const char kEmptyText[] = "";
    if (sqlite3_bind_text(statement, index, kEmptyText, 0, SQLITE_TRANSIENT) != SQLITE_OK) {
        return ca::Err(sqliteFailure(db, "bind text failed"));
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> bindInt(sqlite3* db, sqlite3_stmt* statement, int index,
                                          ca::i64 value)
{
    if (sqlite3_bind_int64(statement, index, value) != SQLITE_OK) {
        return ca::Err(sqliteFailure(db, "bind integer failed"));
    }
    return ca::Ok();
}

/// @brief 绑定定长 BLOB（方法版本指纹 32 字节；SQLITE_TRANSIENT 让 SQLite
///        在 step 前自持拷贝）。
ca::Result<void, AnalysisDbError> bindBlob(sqlite3* db, sqlite3_stmt* statement, int index,
                                           const ca::u8* data, int size)
{
    if (sqlite3_bind_blob(statement, index, data, size, SQLITE_TRANSIENT) != SQLITE_OK) {
        return ca::Err(sqliteFailure(db, "bind blob failed"));
    }
    return ca::Ok();
}

ca::Result<ca::i64, AnalysisDbError> queryScalarInt(sqlite3* db, const char* sql)
{
    auto prepared = prepare(db, sql);
    if (prepared.is_err()) return errorOf(std::move(prepared));
    auto statement = std::move(prepared).unwrap();

    auto hasRow = step(db, statement.raw);
    if (hasRow.is_err()) return errorOf(std::move(hasRow));
    if (!hasRow.unwrap()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Schema,
                                 std::string("query returned no row: ") + sql));
    }
    return ca::Ok(static_cast<ca::i64>(sqlite3_column_int64(statement.raw, 0)));
}

std::string textColumn(sqlite3_stmt* statement, int index)
{
    const auto* text = sqlite3_column_text(statement, index);
    if (text == nullptr) return std::string();
    return std::string(reinterpret_cast<const char*>(text),
                       static_cast<std::size_t>(sqlite3_column_bytes(statement, index)));
}

ca::str::Utf8String utf8Column(sqlite3_stmt* statement, int index)
{
    const auto* text  = sqlite3_column_text(statement, index);
    const int   bytes = sqlite3_column_bytes(statement, index);
    if (text == nullptr || bytes <= 0) return ca::str::Utf8String();
    return ca::str::Utf8String::from_data_unchecked(reinterpret_cast<const ca::u8*>(text),
                                                    static_cast<ca::usize>(bytes));
}

bool hasNul(const ca::str::Utf8StringRef& value)
{
    return value.byte_length() != 0 && std::memchr(value.data(), 0, value.byte_length()) != nullptr;
}

ca::Result<void, AnalysisDbError> validateRequiredText(const ca::str::Utf8StringRef& value,
                                                       const char*                   field)
{
    if (value.is_empty()) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 std::string(field) + " must not be empty"));
    }
    if (hasNul(value)) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 std::string(field) + " must not contain NUL"));
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> validateInternalName(const ca::str::Utf8StringRef& value,
                                                       const char*                   field)
{
    if (auto result = validateRequiredText(value, field); result.is_err()) {
        return result;
    }
    for (ca::usize i = 0; i < value.byte_length(); ++i) {
        const ca::u8 c = value.data()[i];
        if (c == '.' || c == ';' || c == '[') {
            return ca::Err(makeError(
                AnalysisDbErrorKind::Invalid,
                std::string(field) + " must be a slash-separated internal name: " +
                    value.to_std_string()));
        }
    }
    return ca::Ok();
}

ca::Result<void, AnalysisDbError> validateMemberKind(DbMemberKind kind)
{
    if (kind != DbMemberKind::Field && kind != DbMemberKind::Method) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid, "member kind is invalid"));
    }
    return ca::Ok();
}

/// @brief 校验分页窗口参数：limit 与 offset 均须非负。
///
/// 0 页与超过命中行数的 offset 都是合法窗口（返回空页）；负值是调用方
/// 契约错误，统一 `Invalid` 拒绝。
ca::Result<void, AnalysisDbError> validatePageWindow(ca::i64 limit, ca::i64 offset)
{
    if (limit < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "page limit must not be negative"));
    }
    if (offset < 0) {
        return ca::Err(makeError(AnalysisDbErrorKind::Invalid,
                                 "page offset must not be negative"));
    }
    return ca::Ok();
}

std::string nowIso8601()
{
    const std::time_t now = std::time(nullptr);
    std::tm           utc {};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buffer[32] = {};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buffer);
}

void resetStatement(Statement& statement)
{
    sqlite3_reset(statement.raw);
    sqlite3_clear_bindings(statement.raw);
}

}   // namespace mjbase::project::db_detail

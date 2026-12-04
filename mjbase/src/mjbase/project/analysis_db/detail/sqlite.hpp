#pragma once

#include <sqlite3.h>

#include <string>
#include <utility>

#include "libca/core/datatype.hpp"
#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

#include "mjbase/project/analysis_db/common.hpp"

namespace mjbase::project::db_detail {

/// @brief SQLite 薄封装：错误映射、语句与事务 RAII、绑定与列读取、通用入参校验。
///
/// sqlite3 C API 只出现在 detail 头与各分面的 .cpp；公开面不暴露句柄与 SQL。

/// @brief 预编译语句的 RAII 句柄（可移动、不可拷贝）。
struct Statement
{
    sqlite3_stmt* raw = nullptr;

    Statement() = default;
    explicit Statement(sqlite3_stmt* statement) : raw(statement) {}
    ~Statement()
    {
        if (raw != nullptr) sqlite3_finalize(raw);
    }
    Statement(Statement&& other) noexcept : raw(other.raw) { other.raw = nullptr; }
    Statement& operator=(Statement&& other) noexcept
    {
        if (this != &other) {
            if (raw != nullptr) sqlite3_finalize(raw);
            raw       = other.raw;
            other.raw = nullptr;
        }
        return *this;
    }
    Statement(const Statement&)            = delete;
    Statement& operator=(const Statement&) = delete;
};

/// @brief 把 `Result` 的错误一侧原样转交给另一个 `Result` 类型。
template <typename T>
ca::core::types::Err<AnalysisDbError> errorOf(ca::Result<T, AnalysisDbError>&& result)
{
    return ca::Err(std::move(result).unwrap_err());
}

// -- 错误映射 ----------------------------------------------------------------

/// @brief 组装一条诊断。
AnalysisDbError makeError(AnalysisDbErrorKind kind, std::string message);

/// @brief SQLite 扩展错误码 → 错误类别。
AnalysisDbErrorKind kindOf(int sqliteCode);

/// @brief 以连接上的 `sqlite3_errmsg` 为细节组装诊断。
AnalysisDbError sqliteFailure(sqlite3* db, const std::string& context);

// -- 执行 --------------------------------------------------------------------

/// @brief 执行无参 SQL（DDL / PRAGMA / 事务控制）。
ca::Result<void, AnalysisDbError> exec(sqlite3* db, const char* sql);

/// @brief 预编译一条 SQL。
ca::Result<Statement, AnalysisDbError> prepare(sqlite3* db, const char* sql);

/// @brief 推进一步；返回是否还有行。
ca::Result<bool, AnalysisDbError> step(sqlite3* db, sqlite3_stmt* statement);

/// @brief 语句复用：step 至 DONE 后重新绑定前必须 reset。
void resetStatement(Statement& statement);

/// @brief 执行一条恰返回单行单列整数的 SQL（PRAGMA / COUNT 等）。
ca::Result<ca::i64, AnalysisDbError> queryScalarInt(sqlite3* db, const char* sql);

/// @brief 写事务 RAII：构造即 `BEGIN IMMEDIATE`，析构时未提交则 `ROLLBACK`。
class Transaction
{
public:
    static ca::Result<Transaction, AnalysisDbError> begin(sqlite3* db)
    {
        auto result = exec(db, "BEGIN IMMEDIATE");
        if (result.is_err()) return errorOf(std::move(result));
        return ca::Ok(Transaction(db));
    }

    Transaction(Transaction&& other) noexcept : db_(other.db_), active_(other.active_)
    {
        other.active_ = false;
    }
    Transaction& operator=(Transaction&&) = delete;
    Transaction(const Transaction&)      = delete;
    Transaction& operator=(const Transaction&) = delete;

    ~Transaction()
    {
        if (active_ && db_ != nullptr) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }

    ca::Result<void, AnalysisDbError> commit()
    {
        auto result = exec(db_, "COMMIT");
        if (result.is_ok()) active_ = false;
        return result;
    }

private:
    explicit Transaction(sqlite3* db) : db_(db), active_(true) {}

    sqlite3* db_     = nullptr;
    bool     active_ = false;
};

// -- 绑定 --------------------------------------------------------------------

ca::Result<void, AnalysisDbError> bindText(sqlite3* db, sqlite3_stmt* statement, int index,
                                           const ca::str::Utf8StringRef& value);

/// @brief 空串绑 NULL（可空列），非空绑文本。
ca::Result<void, AnalysisDbError> bindOptionalText(sqlite3* db, sqlite3_stmt* statement,
                                                   int index,
                                                   const ca::str::Utf8StringRef& value);

ca::Result<void, AnalysisDbError> bindNull(sqlite3* db, sqlite3_stmt* statement, int index);

/// @brief 绑零长度文本（`''`，非 NULL）。
ca::Result<void, AnalysisDbError> bindEmptyText(sqlite3* db, sqlite3_stmt* statement,
                                                int index);

ca::Result<void, AnalysisDbError> bindInt(sqlite3* db, sqlite3_stmt* statement, int index,
                                          ca::i64 value);

/// @brief 绑定长 BLOB（`SQLITE_TRANSIENT`：SQLite 在 step 前自持拷贝）。
ca::Result<void, AnalysisDbError> bindBlob(sqlite3* db, sqlite3_stmt* statement, int index,
                                           const ca::u8* data, int size);

// -- 列读取 ------------------------------------------------------------------

/// @brief 文本列 → `std::string`（SQL 字面量比对用）；NULL 读作空串。
std::string textColumn(sqlite3_stmt* statement, int index);

/// @brief 文本列 → `Utf8String`（按字节透传，不做 UTF-8 解码）；NULL 读作空串。
ca::str::Utf8String utf8Column(sqlite3_stmt* statement, int index);

// -- 入参校验与杂项 ----------------------------------------------------------

/// @brief 文本是否含 NUL 字节。
bool hasNul(const ca::str::Utf8StringRef& value);

/// @brief 必填文本：非空且不含 NUL，否则 `Invalid`（@p field 进诊断）。
ca::Result<void, AnalysisDbError> validateRequiredText(const ca::str::Utf8StringRef& value,
                                                       const char*                   field);

/// @brief 类名口径校验：必填文本，且不含 `.` `;` `[`。
///
/// 类名一律是 JVM 内部名（`/` 分段）。点分写法（`example.Main`）与描述符外壳
/// （`Lexample/Main;`、`[L...;`）都不是内部名——当身份键登记会落下一个永远
/// 匹配不上真实身份的幽灵行，所以入口处 `Invalid` 拒绝（@p field 进诊断）。
ca::Result<void, AnalysisDbError> validateInternalName(const ca::str::Utf8StringRef& value,
                                                       const char*                   field);

/// @brief 成员类别在词表内，否则 `Invalid`。
ca::Result<void, AnalysisDbError> validateMemberKind(DbMemberKind kind);

/// @brief 校验分页窗口参数：limit 与 offset 均须非负。
///
/// 0 页与超过命中行数的 offset 都是合法窗口（返回空页）；负值是调用方契约
/// 错误，统一 `Invalid` 拒绝。
ca::Result<void, AnalysisDbError> validatePageWindow(ca::i64 limit, ca::i64 offset);

/// @brief 当前时刻的 ISO-8601 UTC 文本（时间戳列的统一口径）。
std::string nowIso8601();

}   // namespace mjbase::project::db_detail

/// @file
/// @brief JSON 槽位读取的通用校验：同一套规则与错误消息，按诊断类型参数化。

#pragma once

#include <string>
#include <string_view>

#include "libca/core/result.hpp"
#include "libca/json/json_value.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase::util {

/// @brief `{ Kind kind; Utf8String message; }` 形态诊断类型的构造面。
///
/// 文件格式类诊断（分析工程、store 清单、sidecar、建议文件）都是这个形态，
/// 各模块手写的构造函数只差类型名。消息是外部边界文本：调用方用 std::string
/// 拼好传入，这里按 UTF-8 严格校验后拷进诊断（非法字节与原先一样抛出）。
///
/// @tparam ErrorT  诊断类型
/// @tparam KindT   诊断的 `kind` 字段的枚举类型
template <class ErrorT, class KindT>
struct BasicDiag
{
    using Error = ErrorT;
    using Kind  = KindT;

    /// 槽位校验失败（缺字段、类型不符、取值越界）一律记为 Schema 档。
    static constexpr Kind kSchema = Kind::Schema;

    /// 构造一条诊断。
    static Error make(Kind kind, std::string_view message)
    {
        Error error;
        error.kind    = kind;
        error.message = ca::str::Utf8String::from_data(
            reinterpret_cast<const ca::u8*>(message.data()), message.size());
        return error;
    }
};

/// @brief JSON 槽位读取器：先查缺失与类型，再把槽位交给调用方取值。
///
/// 槽位是调用方遍历对象成员时记下的指针，未出现的成员为 nullptr。校验失败
/// 的诊断种类是 `Diag::kSchema`，消息以 `context` 开头，定位到出错的条目。
///
/// @tparam Diag  提供 `Error`、`make` 与 `kSchema` 的构造面，见 BasicDiag
template <class Diag>
class JsonSlotReader
{
public:
    using Error = typename Diag::Error;

    /// 必填非空字符串槽；通过后返回原槽位指针，调用方再取 `as_string()`。
    ca::Result<const ca::json::JsonValue*, Error> requiredString(const ca::json::JsonValue* slot,
                                                                 std::string_view context,
                                                                 const char*       field) const
    {
        if (slot == nullptr) {
            return ca::Err(Diag::make(Diag::kSchema, std::string(context) + "missing " + field));
        }
        if (!slot->is_string() || slot->as_string().is_empty()) {
            return ca::Err(Diag::make(Diag::kSchema,
                                      std::string(context) + field + " must be a non-empty string"));
        }
        return ca::Ok(slot);
    }

    /// 可选字符串槽：未出现或空串都按缺省处理，返回 nullptr。
    ca::Result<const ca::json::JsonValue*, Error> optionalString(const ca::json::JsonValue* slot,
                                                                 std::string_view context,
                                                                 const char*       field) const
    {
        if (slot == nullptr) return ca::Ok(static_cast<const ca::json::JsonValue*>(nullptr));
        if (!slot->is_string()) {
            return ca::Err(Diag::make(
                Diag::kSchema,
                std::string(context) + "field '" + field + "' must be a string"));
        }
        if (slot->as_string().is_empty()) {
            return ca::Ok(static_cast<const ca::json::JsonValue*>(nullptr));
        }
        return ca::Ok(slot);
    }

    /// 必填整数槽，附带取值规则；`rule` 是违反时拼进消息的规则文本。
    template <class Pred>
    ca::Result<ca::i64, Error> requiredInt(const ca::json::JsonValue* slot, std::string_view context,
                                           const char* field, Pred valid, const char* rule) const
    {
        if (slot == nullptr) {
            return ca::Err(Diag::make(Diag::kSchema, std::string(context) + "missing " + field));
        }
        if (!slot->is_int()) {
            return ca::Err(Diag::make(Diag::kSchema,
                                      std::string(context) + field + " must be an integer"));
        }
        const ca::i64 value = slot->as_int();
        if (!valid(value)) {
            return ca::Err(Diag::make(Diag::kSchema,
                                      std::string(context) + field + " " + rule + " (got " +
                                          std::to_string(value) + ")"));
        }
        return ca::Ok(value);
    }
};

}   // namespace mjbase::util

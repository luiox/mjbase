/// @file        name_rules.hpp
/// @brief       成员名合法性规则（renamer 模块内部共用）。
///
/// provider 与引擎共用的纯函数：Java 保留名判定、可直书源码判定、
/// 非法名兜底净化。引擎的新名校验与证据 provider 的候选预检同源，
/// 避免两处口径漂移。
#pragma once

#include <string>
#include <string_view>

namespace mjbase::renamer {

/// @brief JVM 保留方法名（`<init>`/`<clinit>`，豁免不改也不可作为新名）。
bool isReservedMethodName(std::string_view name) noexcept;

/// @brief Java 字面量（true/false/null，同样不可作标识符；不在关键字表内）。
bool isJavaLiteralName(std::string_view name) noexcept;

/// @brief 成员名可作为 Java 源码标识符直书：合法标识符且不命中关键字表。
bool isLegalMemberName(std::string_view name);

/// @brief 非法名兜底净化（确定性，无随机源）：
///        关键字/字面量尾加 '_'（do → do_、true → true_）；其余逐字符把
///        非法字符映 '_'，数字起始再前缀 '_'（2 → _2、a;b → a_b）。
///        净化结果保证不是关键字/字面量（关键字路径恒带 '_' 尾；字符替换
///        不改变长度与位置，关键字本身不含非法字符，不会进入替换路径）。
std::string sanitizeMemberName(std::string_view name);

}   // namespace mjbase::renamer

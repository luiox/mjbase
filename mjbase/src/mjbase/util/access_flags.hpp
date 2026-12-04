/// @file
/// @brief JVM 访问标志位。同一位在不同位置含义不同时两个名字都给，按位置选用
///        （JVMS §4.1、§4.5、§4.6、§4.7.7）。

#pragma once

#include "libca/core/datatype.hpp"

namespace mjbase::util {

inline constexpr ca::u16 kAccPublic       = 0x0001;   ///< 类、字段、方法
inline constexpr ca::u16 kAccPrivate      = 0x0002;   ///< 字段、方法
inline constexpr ca::u16 kAccProtected    = 0x0004;   ///< 字段、方法
inline constexpr ca::u16 kAccStatic       = 0x0008;   ///< 字段、方法
inline constexpr ca::u16 kAccFinal        = 0x0010;   ///< 类、字段、方法
inline constexpr ca::u16 kAccSuper        = 0x0020;   ///< 类
inline constexpr ca::u16 kAccSynchronized = 0x0020;   ///< 方法
inline constexpr ca::u16 kAccVolatile     = 0x0040;   ///< 字段
inline constexpr ca::u16 kAccBridge       = 0x0040;   ///< 方法
inline constexpr ca::u16 kAccTransient    = 0x0080;   ///< 字段
inline constexpr ca::u16 kAccVarargs      = 0x0080;   ///< 方法
inline constexpr ca::u16 kAccNative       = 0x0100;   ///< 方法
inline constexpr ca::u16 kAccInterface    = 0x0200;   ///< 类
inline constexpr ca::u16 kAccAbstract     = 0x0400;   ///< 类、方法
inline constexpr ca::u16 kAccStrict       = 0x0800;   ///< 方法
inline constexpr ca::u16 kAccSynthetic    = 0x1000;   ///< 类、字段、方法
inline constexpr ca::u16 kAccAnnotation   = 0x2000;   ///< 类
inline constexpr ca::u16 kAccEnum         = 0x4000;   ///< 类、字段
inline constexpr ca::u16 kAccModule       = 0x8000;   ///< 类

}   // namespace mjbase::util

/// @file java.hpp
/// @brief Best-effort Java source recovery from a JVM classfile.
#pragma once

#include <vector>

#include "libca/core/result.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase::decompile {

enum class DecompileError : ca::u8 { InvalidClass };

struct JavaSource
{
    ca::str::Utf8String source;
    /// Blocks emitted as Jasm, including a whole-method fallback for undecodable code.
    ca::usize failedBlocks = 0;
};

/// Recover Java statements in bytecode order. Branches use an explicit dispatcher.
/// An unsupported block retains its disassembly and other blocks are still translated.
ca::core::Result<JavaSource, DecompileError> decompile(const std::vector<ca::u8>& classBytes);

}   // namespace mjbase::decompile

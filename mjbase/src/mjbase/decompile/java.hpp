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
    /// Count of failed regions. Undecodable methods count as one region.
    ca::usize failedBlocks = 0;
};

/// Recover typed Java expressions and structured control flow where possible.
/// Unstructured edges use a PC dispatcher. An unsupported block retains its libjhasm
/// disassembly, or its original Code bytes if the printer cannot represent it.
ca::core::Result<JavaSource, DecompileError> decompile(const std::vector<ca::u8>& classBytes);

}   // namespace mjbase::decompile

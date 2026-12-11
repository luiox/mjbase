#pragma once

#include <optional>
#include <string>
#include <vector>

#include "jbc/ir/code_editor.hpp"
#include "source_control.hpp"

namespace mjbase::decompile::detail {

struct SourceMethod
{
    std::string constructorCall;   ///< Explicit Java chaining statement before local declarations.
    std::vector<std::string> declarations;
    std::vector<SourceBlock> blocks;
    std::vector<ca::usize> failedBlocks;
};

/// Recover typed locals and stack expressions with verifier frames at block boundaries.
/// A handler receives its one exceptional entry value under the name `$caught`.
std::optional<SourceMethod> translateSource(
    jbc::ir::ClassSession& session, ca::usize methodIndex, const jbc::ir::CodeUnit& code,
    const std::vector<jbc::ir::CodeEditor::Block>& blocks, ca::usize skippedPrefix,
    const std::vector<std::string>& parameterNames);

}   // namespace mjbase::decompile::detail

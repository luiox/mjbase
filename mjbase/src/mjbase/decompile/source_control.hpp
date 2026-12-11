#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libca/core/datatype.hpp"

namespace mjbase::decompile::detail {

/// Normal successors are original bytecode PCs. A switch uses target for default,
/// a branch uses target for true and fallthrough for false. A terminal block
/// includes its return or throw in statements.
struct SourceBlock
{
    enum class Exit { Terminal, Jump, Branch, Switch };

    ca::u32 pc{};
    std::vector<std::string> statements;
    Exit exit = Exit::Terminal;
    std::string condition;
    ca::u32 target{};
    ca::u32 fallthrough{};
    std::vector<std::pair<ca::i32, ca::u32>> cases;
};

/// Exception-table interval [start, end), with an internal class name (empty for catch-all).
struct SourceHandler
{
    ca::u32 start;
    ca::u32 end;
    ca::u32 target;
    std::string_view type;
};

/// Render exact single-entry regions of a normal-edge CFG. The first block is
/// the entry. Leaves out untouched if the graph cannot be structured in full.
bool renderStructured(const std::vector<SourceBlock>& blocks, std::string& out,
                      std::string_view indent);

/// Render the same typed statements with explicit PC transfers for an irreducible CFG.
bool renderDispatched(const std::vector<SourceBlock>& blocks, std::string& out,
                      std::string_view indent, const std::vector<SourceHandler>& handlers = {});

}   // namespace mjbase::decompile::detail

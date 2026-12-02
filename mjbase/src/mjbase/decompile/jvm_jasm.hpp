#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "jbc/ir/units.hpp"
#include "libca/str/utf8_string.hpp"

namespace mjbase::decompile::detail {

/// Keeps one canonical disassembly per method and retains operands if the printer fails.
class JasmFallback
{
public:
    JasmFallback(const std::vector<ca::u8>& classBytes, jbc::ir::ClassSession& session,
                 ca::usize methodIndex);

    /// insns identifies a contiguous block whose first instruction has startOrdinal.
    std::string block(const jbc::ir::CodeDom& dom, const std::vector<jbc::ir::InsnId>& insns,
                      ca::usize startOrdinal);
    std::string wholeMethod();

private:
    struct LineSpan { ca::usize begin; ca::usize end; };

    void loadCanonical();

    const std::vector<ca::u8>& classBytes_;
    jbc::ir::ClassSession& session_;
    ca::usize methodIndex_;
    bool attempted_ = false;
    ca::str::Utf8String canonical_;
    std::vector<LineSpan> lines_;
};

/// Add a Java-safe comment containing the failed block's disassembly.
void appendFailedBlock(std::string& out, std::string_view indent, std::string_view jasm);

}   // namespace mjbase::decompile::detail

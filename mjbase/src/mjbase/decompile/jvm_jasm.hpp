#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "jbc/ir/units.hpp"
#include "libca/str/utf16_string.hpp"

namespace mjbase::decompile::detail {

/// Lazily indexes one libjhasm method disassembly. Unprintable Code retains its original bytes.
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
    void load();

    const std::vector<ca::u8>& classBytes_;
    jbc::ir::ClassSession& session_;
    ca::usize methodIndex_;
    bool attempted_ = false;
    bool truncatedHeader_ = false;
    jbc::core::ByteView raw_;
    ca::str::Utf16String methodJasm_;
    std::vector<ca::usize> offsets_;
    ca::str::Utf8String diagnostic_ = ca::str::Utf8String::from_cstr("instruction spans unavailable");
};

/// Add a Java-safe comment containing the failed block's disassembly.
void appendFailedBlock(std::string& out, std::string_view indent, std::string_view jasm);

}   // namespace mjbase::decompile::detail

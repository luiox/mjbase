#include "jvm_jasm.hpp"

#include <algorithm>
#include <exception>
#include <optional>

#include "jhasm/parser/tokenizer.hpp"
#include "jhasm/printer/jvm_printer.hpp"

namespace mjbase::decompile::detail {
namespace {

using jbc::core::ByteView;
using jhasm::parser::Token;
using jhasm::parser::TokenType;
using ca::str::Utf16StringRef;

bool tokenIs(const Token& token, TokenType type, std::u16string_view spelling)
{
    if (token.type() != type || token.content().length() != spelling.size()) return false;
    for (ca::usize i = 0; i < spelling.size(); ++i)
        if (token.content().char_at(i).unit() != spelling[i]) return false;
    return true;
}

ca::usize lineStart(Utf16StringRef source, const Token& token)
{
    ca::usize offset = static_cast<ca::usize>(token.range().start());
    while (offset && (source.char_at(offset - 1).unit() == ' ' ||
                      source.char_at(offset - 1).unit() == '\t'))
        --offset;
    return offset;
}

// libjhasm exposes a method printer, but no instruction printer. Index its output by
// its own tokens. Switch operands can contain nested braces, and quoted constants can
// contain every delimiter and opcode spelling. Only operators change the nesting depth.
std::vector<ca::usize> instructionOffsets(Utf16StringRef source)
{
    const auto lexed = jhasm::parser::Tokenizer{}.tokenize({}, source);
    if (!lexed.is_ok()) return {};
    const auto& tokens = *lexed.get();
    bool method = false;
    ca::usize depth = 0;
    ca::usize i = 0;
    for (; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (depth == 0 && tokenIs(token, TokenType::Identifier, u".method")) method = true;
        if (method && depth == 1 && i + 2 < tokens.size() &&
            tokenIs(token, TokenType::Identifier, u"code") &&
            tokenIs(tokens[i + 1], TokenType::Operator, u":") &&
            tokenIs(tokens[i + 2], TokenType::Operator, u"{")) {
            i += 3;
            break;
        }
        if (tokenIs(token, TokenType::Operator, u"{")) ++depth;
        if (tokenIs(token, TokenType::Operator, u"}") && depth) --depth;
    }

    std::vector<ca::usize> offsets;
    std::optional<ca::usize> sinceLastInstruction;
    ca::i32 previousLine = -1;
    depth = 0;
    for (; i < tokens.size(); ++i) {
        const auto& token = tokens[i];
        if (token.range().start() < 0 ||
            static_cast<ca::usize>(token.range().start()) >= source.length()) return {};
        const bool close = tokenIs(token, TokenType::Operator, u"}");
        if (depth == 0 && close) {
            offsets.push_back(lineStart(source, token));
            return offsets;
        }
        const auto line = token.location().line();
        if (depth == 0 && line != previousLine && token.type() == TokenType::Identifier) {
            if (!sinceLastInstruction) sinceLastInstruction = lineStart(source, token);
            const bool label = i + 1 < tokens.size() &&
                               tokenIs(tokens[i + 1], TokenType::Operator, u":");
            if (!label && !tokenIs(token, TokenType::Identifier, u"line")) {
                offsets.push_back(*sinceLastInstruction);
                sinceLastInstruction.reset();
            }
        }
        previousLine = line;
        if (tokenIs(token, TokenType::Operator, u"{")) ++depth;
        if (close) --depth;
    }
    return {};
}

ByteView originalCode(jbc::core::ClassFile& file, const jbc::core::MemberInfo& method,
                      bool& truncatedHeader)
{
    for (const auto& attr : method.attrs) {
        if (!file.cp.utf8Equals(attr.nameCp, "Code")) continue;
        const auto contents = file.source().spanOrEmpty(attr.data);
        jbc::core::Cursor cursor(contents);
        if (contents.size() < 8) {
            truncatedHeader = true;
            return contents;
        }
        if (cursor.skip(4).is_err()) return {};
        const auto length = cursor.u32();
        if (length.is_err()) return {};
        return contents.subOrEmpty(cursor.pos(),
                                   std::min<ca::usize>(length.unwrap(), cursor.remaining()));
    }
    return {};
}

std::string unprintedBytes(ByteView code, ca::usize begin, ca::usize end,
                           std::string_view diagnostic, bool truncatedHeader)
{
    std::string out = "libjhasm: ";
    out += diagnostic;
    if (begin >= end || end > code.size()) return out;
    out += truncatedHeader ? "\ntruncated Code attribute [" : "\noriginal Code bytes [";
    out += std::to_string(begin) + ", " + std::to_string(end) + "):";
    constexpr std::string_view hex = "0123456789abcdef";
    for (ca::usize i = begin; i < end; ++i) {
        out += (i - begin) % 16 == 0 ? '\n' : ' ';
        out += hex[code[i] >> 4];
        out += hex[code[i] & 15];
    }
    return out;
}

}   // namespace

JasmFallback::JasmFallback(const std::vector<ca::u8>& classBytes, jbc::ir::ClassSession& session,
                           ca::usize methodIndex)
    : classBytes_(classBytes), session_(session), methodIndex_(methodIndex)
{
}

void JasmFallback::load()
{
    if (attempted_) return;
    attempted_ = true;
    const auto& methods = session_.unit().methods;
    if (methodIndex_ >= methods.size()) return;
    auto& file = session_.backing();
    const auto index = methods[methodIndex_].backingIndex;
    if (index >= file.methods.size()) return;
    const auto& method = file.methods[index];
    raw_ = originalCode(file, method, truncatedHeader_);
    const auto name = file.nameOf(method);
    const auto desc = file.descOf(method);
    for (ca::usize i = 0; i < index; ++i) {
        if (file.nameOf(file.methods[i]) == name && file.descOf(file.methods[i]) == desc) {
            diagnostic_ = ca::str::Utf8String::from_cstr("ambiguous duplicate method declaration");
            return;
        }
    }

    try {
        using ca::str::Utf8StringRef;
        auto result = jhasm::printer::JvmPrinter{}.printMethod(
            classBytes_, Utf8StringRef::from_string_view(name), Utf8StringRef::from_string_view(desc));
        if (result.is_ok()) {
            methodJasm_ = std::move(*result.get());
            offsets_ = instructionOffsets(methodJasm_.ref());
        } else if (!result.errors().empty()) {
            diagnostic_ = result.errors().front().message().to_utf8_string();
        }
    } catch (const std::exception& error) {
        diagnostic_ = ca::str::Utf8String::from_cstr(error.what());
    }
}

std::string JasmFallback::block(const jbc::ir::CodeDom& dom, const std::vector<jbc::ir::InsnId>& insns,
                                ca::usize startOrdinal)
{
    load();
    const auto& order = dom.order();
    if (insns.empty() || startOrdinal > order.size() || insns.size() > order.size() - startOrdinal ||
        !std::equal(insns.begin(), insns.end(), order.begin() + startOrdinal))
        return "instruction range unavailable";
    const auto after = startOrdinal + insns.size();
    if (offsets_.size() == order.size() + 1) {
        const auto blockJasm = methodJasm_.ref().slice(offsets_[startOrdinal], offsets_[after]);
        return blockJasm.to_utf8_string().to_std_string();
    }

    const auto* first = dom.peek(insns.front());
    const auto* next = after < order.size() ? dom.peek(order[after]) : nullptr;
    return unprintedBytes(raw_, first ? first->srcPc : raw_.size(), next ? next->srcPc : raw_.size(),
                          std::string_view(diagnostic_), truncatedHeader_);
}

std::string JasmFallback::wholeMethod()
{
    load();
    if (!methodJasm_.empty()) return methodJasm_.to_utf8_string().to_std_string();
    return unprintedBytes(raw_, 0, raw_.size(), std::string_view(diagnostic_), truncatedHeader_);
}

void appendFailedBlock(std::string& out, std::string_view indent, std::string_view jasm)
{
    out += indent;
    out += "/* FAILED:";
    if (jasm.empty()) {
        out += " bytecode unavailable */\n";
        return;
    }
    out += '\n';
    out += indent;
    ca::usize slashes = 0;
    for (ca::usize i = 0; i < jasm.size(); ++i) {
        const char ch = jasm[i];
        if (ch == '\r' && i + 1 < jasm.size() && jasm[i + 1] == '\n') continue;
        if (ch == 'u' && slashes % 2 != 0) out += '\\';
        out += ch;
        slashes = ch == '\\' ? slashes + 1 : 0;
        if (ch == '*' && i + 1 < jasm.size() && jasm[i + 1] == '/') out += ' ';
        if (ch == '\n' && i + 1 < jasm.size()) out += indent;
    }
    if (jasm.back() != '\n') out += '\n';
    out += indent;
    out += "*/\n";
}

}   // namespace mjbase::decompile::detail

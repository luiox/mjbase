#include "jvm_jasm.hpp"

#include <algorithm>
#include <utility>

#include "jbc/core/insn_codec.hpp"
#include "mjbase/jasm/jvm_jasm_service.hpp"

namespace mjbase::decompile::detail {
namespace {

using jbc::core::ByteView;
using jbc::core::Op;
using jbc::core::Shape;
using jbc::ir::CodeDom;
using jbc::ir::InsnId;
using jbc::ir::LabelId;

std::string label(ca::i64 pc)
{
    return "L" + std::to_string(pc);
}

std::string label(const CodeDom& dom, LabelId id)
{
    auto target = dom.resolveLabel(id);
    if (target.is_err()) return "<invalid label>";
    const auto value = target.unwrap();
    if (value.isEnd()) return "Lend";
    const auto* insn = dom.peek(value.insn);
    return insn ? label(insn->srcPc) : "<invalid label>";
}

void appendOperand(std::string& out, ca::i32 operand)
{
    out += " " + std::to_string(operand);
}

template<class Instruction>
void appendMnemonic(std::string& out, ca::u32 pc, const Instruction& insn)
{
    out += label(pc) + ": ";
    if (insn.wide) out += "wide ";
    const char* spelling = jbc::core::mnemonicOf(insn.op);
    if (spelling == nullptr) {
        out += "opcode " + std::to_string(static_cast<ca::u8>(insn.op));
        return;
    }
    for (char ch : std::string_view(spelling))
        out += ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    switch (jbc::core::shapeOf(insn.op)) {
    case Shape::Iinc1:
        appendOperand(out, insn.a);
        appendOperand(out, insn.b);
        break;
    case Shape::Imm1:
    case Shape::Imm2:
    case Shape::Local1:
    case Shape::Atype1:
        appendOperand(out, insn.a);
        break;
    case Shape::CP1:
    case Shape::CP2:
    case Shape::CP2Zero2:
        out += " #" + std::to_string(insn.cp);
        break;
    case Shape::CP2Count:
    case Shape::CP2Dims:
        out += " #" + std::to_string(insn.cp);
        appendOperand(out, insn.a);
        break;
    default:
        break;
    }
}

void appendSwitchTarget(std::string& out, ca::i64 key, std::string_view target)
{
    out += " " + std::to_string(key) + ": ";
    out += target;
    out += ',';
}

void appendDomInstruction(std::string& out, const CodeDom& dom, InsnId id)
{
    const auto* insn = dom.peek(id);
    if (!insn) {
        out += "<unavailable instruction>\n";
        return;
    }
    appendMnemonic(out, insn->srcPc, *insn);
    switch (jbc::core::shapeOf(insn->op)) {
    case Shape::Branch2:
    case Shape::Branch4:
        out += " " + label(dom, insn->target);
        break;
    case Shape::TableSwitch:
    case Shape::LookupSwitch: {
        const bool table = insn->op == Op::TABLESWITCH;
        const auto count = table ? insn->targets.size()
                                 : std::min(insn->keys.size(), insn->targets.size());
        out += " {";
        for (ca::usize i = 0; i < count; ++i) {
            const ca::i64 key = table ? static_cast<ca::i64>(insn->a) + static_cast<ca::i64>(i)
                                      : insn->keys[i];
            appendSwitchTarget(out, key, label(dom, insn->targets[i]));
        }
        out += " default: " + label(dom, insn->target) + " }";
        break;
    }
    default:
        break;
    }
    out += '\n';
}

std::string rawHex(ByteView bytes, std::string_view reason)
{
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out(reason);
    for (ca::usize i = 0; i < bytes.size(); ++i) {
        if (i % 16 == 0) out += label(static_cast<ca::i64>(i)) + ":";
        out += ' ';
        out += hex[bytes[i] >> 4];
        out += hex[bytes[i] & 15];
        if (i % 16 == 15) out += '\n';
    }
    return out;
}

std::string rawDisassembly(ByteView bytes)
{
    auto decoded = jbc::core::decodeInsns(bytes);
    std::string out;
    if (decoded.is_ok()) {
        const auto instructions = std::move(decoded).unwrap();
        for (const auto& insn : instructions) {
            appendMnemonic(out, insn.pc, insn);
            const auto target = [&](ca::i32 offset) {
                return label(static_cast<ca::i64>(insn.pc) + offset);
            };
            switch (jbc::core::shapeOf(insn.op)) {
            case Shape::Branch2:
            case Shape::Branch4:
                out += " " + target(insn.t);
                break;
            case Shape::TableSwitch:
                out += " {";
                for (ca::usize i = 0; i < insn.offs.size(); ++i)
                    appendSwitchTarget(out, static_cast<ca::i64>(insn.a) + static_cast<ca::i64>(i),
                                       target(insn.offs[i]));
                out += " default: " + target(insn.t) + " }";
                break;
            case Shape::LookupSwitch:
                out += " {";
                for (const auto& entry : insn.cases)
                    appendSwitchTarget(out, entry.key, target(entry.off));
                out += " default: " + target(insn.t) + " }";
                break;
            default:
                break;
            }
            out += '\n';
        }
        return out;
    }

    return rawHex(bytes, "<undecodable bytecode>\n");
}

struct RawCode
{
    ByteView bytes;
    bool truncated = false;
};

RawCode rawCode(jbc::core::ClassFile& file, const jbc::core::MemberInfo& method)
{
    for (const auto& attr : method.attrs) {
        if (!file.cp.utf8Equals(attr.nameCp, "Code")) continue;
        const auto bytes = file.source().spanOrEmpty(attr.data);
        jbc::core::Cursor cursor(bytes);
        if (cursor.skip(4).is_err()) return {bytes, true};
        const auto length = cursor.u32();
        if (length.is_err()) return {bytes, true};
        const auto available = std::min<ca::usize>(length.unwrap(), cursor.remaining());
        return {bytes.subOrEmpty(cursor.pos(), available), length.unwrap() > available};
    }
    return {};
}

}   // namespace

JasmFallback::JasmFallback(const std::vector<ca::u8>& classBytes, jbc::ir::ClassSession& session,
                           ca::usize methodIndex)
    : classBytes_(classBytes), session_(session), methodIndex_(methodIndex)
{
}

void JasmFallback::loadCanonical()
{
    if (attempted_) return;
    attempted_ = true;
    const auto& methods = session_.unit().methods;
    if (methodIndex_ >= methods.size()) return;
    auto& file = session_.backing();
    const auto index = methods[methodIndex_].backingIndex;
    if (index >= file.methods.size()) return;
    const auto& method = file.methods[index];
    const auto name = file.nameOf(method);
    const auto descriptor = file.descOf(method);
    for (ca::usize i = 0; i < index; ++i) {
        const auto& prior = file.methods[i];
        if (file.nameOf(prior) == name && file.descOf(prior) == descriptor) return;
    }

    try {
        using ca::str::Utf8StringRef;
        auto result = jasm::JvmJasmService{}.disassembleMethod(
            classBytes_, Utf8StringRef::from_string_view(name),
            Utf8StringRef::from_string_view(descriptor));
        if (!result.isOk()) return;
        canonical_ = result.value->source.to_utf8_string();
    }
    catch (...) {
        return;
    }

    /// The libjhasm printer emits one instruction per line, including switch operands.
    /// Labels and line-number directives are kept with the following instruction.
    const std::string_view source(canonical_);
    bool inCode = false;
    ca::usize instructionBegin = 0;
    for (ca::usize begin = 0; begin < source.size();) {
        const auto newline = source.find('\n', begin);
        const auto end = newline == std::string_view::npos ? source.size() : newline + 1;
        auto line = source.substr(begin, (newline == std::string_view::npos ? end : newline) - begin);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!inCode) {
            if (line == "        code: {") {
                inCode = true;
                instructionBegin = end;
            }
        }
        else {
            if (line == "        }") return;
            constexpr std::string_view instructionIndent = "            ";
            if (line.substr(0, instructionIndent.size()) == instructionIndent &&
                line.size() > instructionIndent.size() &&
                line.substr(instructionIndent.size(), 5) != "line ") {
                lines_.push_back({instructionBegin, end});
                instructionBegin = end;
            }
        }
        begin = end;
    }
    lines_.clear();
}

std::string JasmFallback::block(const CodeDom& dom, const std::vector<InsnId>& insns,
                                ca::usize startOrdinal)
{
    loadCanonical();
    const auto& order = dom.order();
    if (!insns.empty() && lines_.size() == order.size() &&
        startOrdinal <= order.size() && insns.size() <= order.size() - startOrdinal &&
        std::equal(insns.begin(), insns.end(), order.begin() + startOrdinal)) {
        const auto begin = lines_[startOrdinal].begin;
        const auto end = lines_[startOrdinal + insns.size() - 1].end;
        return std::string(std::string_view(canonical_).substr(begin, end - begin));
    }

    std::string out;
    for (const auto id : insns) appendDomInstruction(out, dom, id);
    return out;
}

std::string JasmFallback::wholeMethod()
{
    loadCanonical();
    if (canonical_.byte_length() != 0) return std::string(std::string_view(canonical_));
    const auto& methods = session_.unit().methods;
    if (methodIndex_ >= methods.size()) return {};
    const auto& method = methods[methodIndex_];
    if (method.code) {
        const auto& dom = method.code->dom;
        std::string out;
        for (const auto id : dom.order()) appendDomInstruction(out, dom, id);
        return out;
    }
    auto& file = session_.backing();
    if (method.backingIndex >= file.methods.size()) return {};
    const auto raw = rawCode(file, file.methods[method.backingIndex]);
    if (raw.truncated) return rawHex(raw.bytes, "<truncated Code attribute>\n");
    return rawDisassembly(raw.bytes);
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

#include "java.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include "mjbase/analysis/lvt_display_policy.hpp"

#include "jbc/ir/code_editor.hpp"

#include "jvm_internal.hpp"
#include "jvm_jasm.hpp"
#include "jvm_nested_names.hpp"
#include "jvm_source_expression.hpp"
#include "source_control.hpp"

namespace mjbase::decompile {
namespace {

using detail::javaClass;
using detail::javaIdentifier;
using detail::javaType;
using detail::javaValue;
using detail::typeDescriptor;
using jbc::core::Op;
using jbc::ir::ClassSession;
using jbc::ir::CodeDom;
using jbc::ir::CodeEditor;
using jbc::ir::CodeUnit;
using jbc::ir::Insn;
using jbc::ir::LabelId;

constexpr ca::u32 kPublic = 0x0001;
constexpr ca::u32 kPrivate = 0x0002;
constexpr ca::u32 kProtected = 0x0004;
constexpr ca::u32 kStatic = 0x0008;
constexpr ca::u32 kFinal = 0x0010;
constexpr ca::u32 kSynchronized = 0x0020;
constexpr ca::u32 kVolatile = 0x0040;
constexpr ca::u32 kTransient = 0x0080;
constexpr ca::u32 kNative = 0x0100;
constexpr ca::u32 kInterface = 0x0200;
constexpr ca::u32 kAbstract = 0x0400;
constexpr ca::u32 kModule = 0x8000;
constexpr std::string_view kMemberIndent = "    ";
constexpr std::string_view kBodyIndent = "        ";
constexpr std::string_view kBlockIndent = "                        ";

void line(std::string& out, std::string_view indent, std::string_view text)
{
    out.append(indent);
    out.append(text);
    out += '\n';
}

void access(std::string& out, ca::u32 flags)
{
    if (flags & kPublic) out += "public ";
    else if (flags & kProtected) out += "protected ";
    else if (flags & kPrivate) out += "private ";
}

bool wide(std::string_view descriptor)
{
    return descriptor == "J" || descriptor == "D";
}

/// MethodParameters takes precedence over entry-live local variable records.
std::vector<std::string> parameterNames(ClassSession& session, const jbc::ir::MethodUnit& method,
                                        const jbc::type::MethodDesc& signature,
                                        const std::unordered_set<std::string_view>& qualifiers)
{
    auto& file = session.backing();
    std::vector<std::string_view> declared(signature.params.size());
    std::vector<std::string> names;
    if (!declared.empty() && method.backingIndex < file.methods.size()) {
        auto& member = file.methods[method.backingIndex];
        jbc::core::CodeAttr* code = nullptr;
        for (auto& attribute : member.attrs) {
            const auto name = file.utf8(attribute.nameCp);
            if (name != "MethodParameters" && name != "Code") continue;
            auto body = file.decodeAttr(attribute);
            if (body.is_err()) continue;
            if (name == "Code") {
                if (body.unwrap()->kind() == jbc::core::AttrKind::Code)
                    code = static_cast<jbc::core::CodeAttr*>(body.unwrap());
            } else {
                auto* table = ca::core::tag_cast::dyn_cast<jbc::core::MethodParametersAttr>(body.unwrap());
                if (table && table->rows.size() == declared.size())
                    for (ca::usize i = 0; i < declared.size(); ++i)
                        declared[i] = file.utf8(table->rows[i].nameCp);
            }
        }
        if (code) {
            std::vector<ca::usize> slots;
            ca::usize slot = (method.access & kStatic) ? 0 : 1;
            for (const auto& type : signature.params) {
                slots.push_back(slot);
                slot += jbc::type::slotWidth(type);
            }
            for (auto& attribute : code->attrs) {
                if (!file.cp.utf8Equals(attribute.nameCp, "LocalVariableTable")) continue;
                auto body = file.decodeAttr(attribute);
                if (body.is_err()) continue;
                auto* table = ca::core::tag_cast::dyn_cast<jbc::core::LocalVariableTableAttr>(body.unwrap());
                if (!table) continue;
                for (const auto& row : table->rows) {
                    if (row.startPc != 0 || !row.length) continue;
                    const auto found = std::lower_bound(slots.begin(), slots.end(), row.slot);
                    if (found == slots.end() || *found != row.slot) continue;
                    const auto i = static_cast<ca::usize>(found - slots.begin());
                    if (declared[i].empty() && file.utf8(row.descCp) == typeDescriptor(signature.params[i]))
                        declared[i] = file.utf8(row.nameCp);
                }
            }
        }
    }
    std::unordered_set<std::string_view> used;
    for (auto name : declared) {
        // JVM names can shadow the generated locals or a package in a qualified static call.
        if (analysis::lvtNameTrustworthy(name) && name.front() != '$' && javaIdentifier(name) == name
            && !qualifiers.count(name) && used.insert(name).second) names.emplace_back(name);
        else names.push_back("$p" + std::to_string(names.size()));
    }
    return names;
}

std::optional<ca::u32> labelPc(const CodeDom& dom, LabelId label, bool allowEnd = false)
{
    const auto target = dom.resolveLabel(label);
    if (target.is_err()) return std::nullopt;
    if (target.unwrap().isEnd()) {
        if (allowEnd) return jbc::ir::kNoPc;
        return std::nullopt;
    }
    if (const auto* instruction = dom.peek(target.unwrap().insn)) return instruction->srcPc;
    return std::nullopt;
}

void jump(std::string& out, ca::u32 pc)
{
    line(out, kBlockIndent, "$pc = " + std::to_string(pc) + ";");
    line(out, kBlockIndent, "continue $dispatch;");
}

bool emitConditional(std::string& out, const CodeDom& dom, const Insn& insn,
                     std::optional<ca::u32> next)
{
    const auto target = labelPc(dom, insn.target);
    if (!target || !next) return false;
    const auto op = insn.op;
    const char* comparison = nullptr;
    std::string left;
    std::string right;
    constexpr const char* comparisons[] = {"==", "!=", "<", ">=", ">", "<="};
    if (op >= Op::IFEQ && op <= Op::IFLE) {
        comparison = comparisons[static_cast<ca::u8>(op) - static_cast<ca::u8>(Op::IFEQ)];
        left = javaValue("$stack[--$sp]", "I");
        right = "0";
    } else if (op >= Op::IF_ICMPEQ && op <= Op::IF_ICMPLE) {
        comparison = comparisons[static_cast<ca::u8>(op) - static_cast<ca::u8>(Op::IF_ICMPEQ)];
        line(out, kBlockIndent, "$sp -= 2;");
        left = javaValue("$stack[$sp]", "I");
        right = javaValue("$stack[$sp + 1]", "I");
    } else if (op == Op::IF_ACMPEQ || op == Op::IF_ACMPNE) {
        comparison = op == Op::IF_ACMPEQ ? "==" : "!=";
        line(out, kBlockIndent, "$sp -= 2;");
        left = "$stack[$sp]";
        right = "$stack[$sp + 1]";
    } else {
        comparison = op == Op::IFNULL ? "==" : "!=";
        left = "$stack[--$sp]";
        right = "null";
    }
    line(out, kBlockIndent, "if (" + left + " " + comparison + " " + right
          + ") $pc = " + std::to_string(*target) + ";");
    line(out, kBlockIndent, "else $pc = " + std::to_string(*next) + ";");
    line(out, kBlockIndent, "continue $dispatch;");
    return true;
}

bool emitSwitch(std::string& out, const CodeDom& dom, const Insn& insn)
{
    const auto defaultPc = labelPc(dom, insn.target);
    if (!defaultPc) return false;
    const bool table = insn.op == Op::TABLESWITCH;
    if (!table && insn.keys.size() != insn.targets.size()) return false;
    line(out, kBlockIndent, "switch (" + javaValue("$stack[--$sp]", "I") + ") {");
    for (ca::usize i = 0; i < insn.targets.size(); ++i) {
        const auto target = labelPc(dom, insn.targets[i]);
        if (!target) return false;
        const ca::i64 key = table ? static_cast<ca::i64>(insn.a) + static_cast<ca::i64>(i)
                                  : insn.keys[i];
        line(out, kBlockIndent, "    case " + std::to_string(key)
              + ": $pc = " + std::to_string(*target) + "; break;");
    }
    line(out, kBlockIndent, "    default: $pc = " + std::to_string(*defaultPc) + ";");
    line(out, kBlockIndent, "}");
    line(out, kBlockIndent, "continue $dispatch;");
    return true;
}

bool conditional(Op op)
{
    return (op >= Op::IFEQ && op <= Op::IF_ACMPNE) || op == Op::IFNULL || op == Op::IFNONNULL;
}

bool emitReturn(std::string& out, Op op, std::string_view returnType, bool initializer)
{
    if (op == Op::RETURN) {
        if (returnType != "V") return false;
        line(out, kBlockIndent, initializer ? "break $dispatch;" : "return;");
        return true;
    }
    const char type = returnType.empty() ? '\0' : returnType.front();
    switch (op) {
    case Op::IRETURN:
        if (returnType.size() != 1 || std::string_view("IZBCS").find(type) == std::string_view::npos)
            return false;
        break;
    case Op::LRETURN: if (type != 'J') return false; break;
    case Op::FRETURN: if (type != 'F') return false; break;
    case Op::DRETURN: if (type != 'D') return false; break;
    case Op::ARETURN: if (type != '[' && type != 'L') return false; break;
    default: return false;
    }
    if (wide(returnType)) line(out, kBlockIndent, "$sp -= 2;");
    const auto value = javaValue(wide(returnType) ? "$stack[$sp]" : "$stack[--$sp]", returnType);
    line(out, kBlockIndent, "return " + value + ";");
    return true;
}

/// Control transfers consume exactly their JVM stack operands and leave the rest in place.
bool emitTransfer(std::string& out, const CodeDom& dom, const Insn& insn,
                  std::optional<ca::u32> next, std::string_view returnType, bool initializer)
{
    if (conditional(insn.op)) return emitConditional(out, dom, insn, next);
    if (insn.op == Op::TABLESWITCH || insn.op == Op::LOOKUPSWITCH)
        return emitSwitch(out, dom, insn);
    if (insn.op >= Op::IRETURN && insn.op <= Op::RETURN)
        return emitReturn(out, insn.op, returnType, initializer);
    if (insn.op == Op::ATHROW) {
        line(out, kBlockIndent, "throw $mj$raise((java.lang.Throwable)$stack[--$sp]);");
        return true;
    }
    if (insn.op == Op::GOTO || insn.op == Op::GOTO_W) {
        if (const auto target = labelPc(dom, insn.target)) {
            jump(out, *target);
            return true;
        }
        return false;
    }
    if (!next) return false;
    jump(out, *next);
    return true;
}

bool isTransfer(Op op)
{
    return conditional(op) || op == Op::GOTO || op == Op::GOTO_W ||
        op == Op::TABLESWITCH || op == Op::LOOKUPSWITCH ||
        (op >= Op::IRETURN && op <= Op::RETURN) || op == Op::ATHROW;
}

using Handler = detail::SourceHandler;

std::optional<std::vector<Handler>> exceptionHandlers(ClassSession& session, const CodeUnit& code)
{
    std::vector<Handler> handlers;
    for (const auto& entry : code.exc) {
        auto start = labelPc(code.dom, entry.start);
        auto end = labelPc(code.dom, entry.end, true);
        auto target = labelPc(code.dom, entry.handler);
        auto type = entry.catchCp ? session.backing().className(entry.catchCp) : std::string_view();
        if (!start || !end || !target || *start >= *end || (entry.catchCp && type.empty()))
            return std::nullopt;
        handlers.push_back({*start, *end, *target, type});
    }
    return handlers;
}

std::vector<CodeEditor::Block> protectedBlocks(CodeUnit& code, const std::vector<Handler>& handlers)
{
    auto blocks = CodeEditor(code).blocks();
    if (handlers.empty()) return blocks;

    std::unordered_set<ca::u32> boundaries;
    for (const auto& handler : handlers) {
        boundaries.insert(handler.start);
        boundaries.insert(handler.end);
    }
    std::vector<CodeEditor::Block> split;
    for (auto& block : blocks) {
        auto start = block.insns.begin();
        for (auto insn = std::next(start); insn != block.insns.end(); ++insn) {
            if (!boundaries.count(code.dom.peek(*insn)->srcPc)) continue;
            split.push_back({*start, {start, insn}});
            start = insn;
        }
        if (start == block.insns.begin()) split.push_back(std::move(block));
        else split.push_back({*start, {start, block.insns.end()}});
    }
    return split;
}

void emitHandlers(std::string& out, const std::vector<Handler>& handlers)
{
    for (const auto& handler : handlers) {
        auto condition = "$pc >= " + std::to_string(handler.start);
        if (handler.end != jbc::ir::kNoPc) condition += " && $pc < " + std::to_string(handler.end);
        if (!handler.type.empty())
            condition += " && (java.lang.Object)$exception instanceof " + javaClass(handler.type);
        line(out, "                ", "if (" + condition + ") {");
        line(out, "                    ", "$stack[0] = $exception;");
        line(out, "                    ", "$sp = 1;");
        line(out, "                    ", "$pc = " + std::to_string(handler.target) + ";");
        line(out, "                    ", "continue $dispatch;");
        line(out, "                ", "}");
    }
    line(out, "                ", "throw $mj$raise($exception);");
}

/// Java constructor chaining must appear before JVM slot setup. Recover the common
/// bytecode prefix that passes original parameters directly to this or super.
ca::usize emitConstructorPrefix(std::string& out, ClassSession& session, const CodeDom& dom,
                               const CodeEditor::Block& block,
                               const jbc::type::MethodDesc& declaration,
                               const std::vector<std::string>& names)
{
    if (block.insns.empty()) return 0;
    const auto* receiver = dom.peek(block.insns.front());
    if (!receiver || (receiver->op != Op::ALOAD_0 &&
                      !(receiver->op == Op::ALOAD && receiver->a == 0))) return 0;

    struct Parameter { ca::usize position; std::string descriptor; };
    std::vector<Parameter> parameters;
    ca::usize position = 1;
    for (const auto& type : declaration.params) {
        auto descriptor = typeDescriptor(type);
        parameters.push_back({position, descriptor});
        position += wide(descriptor) ? 2 : 1;
    }

    std::vector<ca::usize> loads;
    for (ca::usize i = 1; i < block.insns.size(); ++i) {
        const auto* insn = dom.peek(block.insns[i]);
        if (!insn) return 0;
        if (insn->op == Op::INVOKESPECIAL) {
            ClassSession::MemberSem target;
            if (!session.memberOf(*insn, target) || target.name != "<init>") return 0;
            const auto& unit = session.unit();
            const bool self = target.owner == unit.symbols().str(unit.thisClass);
            if (!self && target.owner != unit.symbols().str(unit.superClass)) return 0;
            auto parsed = jbc::type::parseMethodDescriptor(target.desc);
            if (parsed.is_err()) return 0;
            const auto signature = std::move(parsed).unwrap();
            if (!signature.ret_void || signature.params.size() != loads.size()) return 0;
            std::string call = self ? "this(" : "super(";
            for (ca::usize arg = 0; arg < loads.size(); ++arg) {
                const auto found = std::find_if(parameters.begin(), parameters.end(),
                    [&](const Parameter& parameter) { return parameter.position == loads[arg]; });
                if (found == parameters.end()) return 0;
                const auto expected = typeDescriptor(signature.params[arg]);
                if (found->descriptor != expected) return 0;
                if (arg) call += ", ";
                call += names[found - parameters.begin()];
            }
            line(out, kBodyIndent, call + ");");
            return i + 1;
        }
        const auto op = insn->op;
        if (op >= Op::ILOAD && op <= Op::ALOAD && insn->a >= 0)
            loads.push_back(static_cast<ca::usize>(insn->a));
        else if (op >= Op::ILOAD_0 && op <= Op::ALOAD_3)
            loads.push_back((static_cast<ca::u8>(op) - static_cast<ca::u8>(Op::ILOAD_0)) % 4);
        else
            return 0;
    }
    return 0;
}

void emitSlots(std::string& out, const CodeUnit& code, const jbc::type::MethodDesc& descriptor,
               bool receiver, ca::u32 entry, const std::vector<std::string>& names)
{
    line(out, kBodyIndent, "java.lang.Object[] $locals = new java.lang.Object["
          + std::to_string(code.maxLocals) + "];");
    line(out, kBodyIndent, "java.lang.Object[] $stack = new java.lang.Object["
          + std::to_string(code.maxStack) + "];");
    line(out, kBodyIndent, "int $sp = 0;");
    line(out, kBodyIndent, "int $pc = " + std::to_string(entry) + ";");
    ca::usize slot = 0;
    if (receiver) {
        line(out, kBodyIndent, "$locals[0] = this;");
        ++slot;
    }
    for (ca::usize i = 0; i < descriptor.params.size(); ++i) {
        const auto type = typeDescriptor(descriptor.params[i]);
        line(out, kBodyIndent, "$locals[" + std::to_string(slot) + "] = "
            + detail::slotValue(names[i], type) + ";");
        slot += wide(type) ? 2 : 1;
    }
}

bool emitBlock(std::string& text, ClassSession& session, const CodeUnit& code,
               const CodeEditor::Block& block, std::optional<ca::u32> next, ca::usize skipped,
               std::string_view returnType, bool initializer)
{
    for (ca::usize i = skipped; i < block.insns.size(); ++i) {
        const auto* insn = code.dom.peek(block.insns[i]);
        if (!insn) return false;
        if (isTransfer(insn->op)) {
            return i + 1 == block.insns.size() &&
                emitTransfer(text, code.dom, *insn, next, returnType, initializer);
        }
        if (insn->op == Op::NEW) {
            const auto count = detail::emitNewObject(session, code.dom, block.insns, i, text,
                                                    kBlockIndent, code.maxLocals);
            if (count == 0) return false;
            i += count - 1;
            continue;
        }
        const auto& unit = session.unit();
        if (!detail::emitOperation(session, *insn, text, kBlockIndent, code.maxLocals,
                                   unit.symbols().str(unit.thisClass))) return false;
    }
    if (!next) return false;
    jump(text, *next);
    return true;
}

void emitWholeFailure(std::string& out, detail::JasmFallback& fallback, bool initializer,
                      ca::usize& failed)
{
    ++failed;
    detail::appendFailedBlock(out, kBodyIndent, fallback.wholeMethod());
    if (initializer)
        line(out, kBodyIndent, "if (true) throw new java.lang.UnsupportedOperationException(\"JVM initializer\");");
    else
        line(out, kBodyIndent, "throw new java.lang.UnsupportedOperationException(\"JVM method\");");
}

/// Recover the javac layout with one terminal catch handler. The prefix and
/// protected range only fall through at their original boundaries. In particular
/// a value computed before end_pc is saved *inside* the try when returned after it.
bool emitProtectedSource(std::string& out, const std::vector<detail::SourceBlock>& blocks,
                         const Handler& handler, bool& usesRaise)
{
    using Block = detail::SourceBlock;
    const auto indexOf = [&](ca::u32 pc) {
        return static_cast<ca::usize>(std::lower_bound(blocks.begin(), blocks.end(), pc,
            [](const Block& block, ca::u32 value) { return block.pc < value; }) - blocks.begin());
    };
    const auto start = indexOf(handler.start);
    const auto end = indexOf(handler.end);
    const auto target = indexOf(handler.target);
    if (start >= end || end > target || target >= blocks.size() ||
        blocks[start].pc != handler.start || blocks[end].pc != handler.end ||
        blocks[target].pc != handler.target) return false;

    auto linear = [&](ca::usize first, ca::usize limit, std::string_view indent) {
        for (ca::usize i = first; i < limit; ++i) {
            const auto& block = blocks[i];
            const bool terminal = block.exit == Block::Exit::Terminal;
            if (terminal ? i + 1 != limit :
                (block.exit != Block::Exit::Jump || i + 1 >= blocks.size() ||
                 block.target != blocks[i + 1].pc)) return false;
            for (const auto& statement : block.statements) line(out, indent, statement);
        }
        return true;
    };

    if ((start && blocks[start - 1].exit == Block::Exit::Terminal) ||
        (end < target && blocks[end - 1].exit == Block::Exit::Terminal) ||
        blocks[target - 1].exit != Block::Exit::Terminal) return false;

    if (!linear(0, start, kBodyIndent)) return false;
    line(out, kBodyIndent, "try {");
    if (!linear(start, end, "            ")) return false;

    // A classfile may catch a checked exception from code whose Java declarations
    // do not mention it. A Throwable catch with a filter remains valid Java.
    const bool unfiltered = handler.type.empty() || handler.type == "java/lang/Throwable";
    const bool runtime = handler.type == "java/lang/RuntimeException" ||
                         handler.type == "java/lang/ArithmeticException" ||
                         handler.type == "java/lang/NullPointerException" ||
                         handler.type == "java/lang/IllegalArgumentException" ||
                         handler.type == "java/lang/IndexOutOfBoundsException" ||
                         handler.type == "java/lang/Error";
    const auto catchType = runtime ? javaClass(handler.type) : std::string("java.lang.Throwable");
    line(out, kBodyIndent, "} catch (" + catchType + " $caught) {");
    if (!runtime && !unfiltered) {
        line(out, "            ", "if (!($caught instanceof " + javaClass(handler.type) +
             ")) throw $mj$raise($caught);");
        usesRaise = true;
    }
    std::vector<Block> catchBody(blocks.begin() + target, blocks.end());
    if (!detail::renderStructured(catchBody, out, "            ")) return false;
    line(out, kBodyIndent, "}");
    return linear(end, target, kBodyIndent);
}

/// Returns whether the emitted source needs the unchecked rethrow helper.
/// A missing result selects block recovery for this method.
std::optional<bool> emitSourceBody(std::string& out, ClassSession& session, ca::usize methodIndex,
                                   const CodeUnit& code, const std::vector<CodeEditor::Block>& blocks,
                                   const std::vector<Handler>& handlers, ca::usize prefix,
                                   const std::vector<std::string>& names, bool initializer,
                                   detail::JasmFallback& fallback, ca::usize& failed,
                                   std::string_view returnType)
{
    if (initializer && !handlers.empty()) return std::nullopt;
    auto method = detail::translateSource(session, methodIndex, code, blocks, prefix, names);
    if (!method || method->blocks.empty()) return std::nullopt;
    if (!method->failedBlocks.empty()) {
        // Throwing a synthetic failure inside an original protected range would
        // let the bytecode's handler intercept it. The dispatcher exits first.
        if (initializer) return std::nullopt;
        ca::usize ordinal = 0;
        auto missing = method->failedBlocks.begin();
        for (ca::usize i = 0; i < blocks.size() && missing != method->failedBlocks.end(); ++i) {
            if (i == *missing) {
                // A valid block can exceed the typed lifter's capabilities while
                // the slot-based path can still translate it. Preserve that code.
                std::optional<ca::u32> next;
                if (i + 1 < blocks.size()) next = method->blocks[i + 1].pc;
                std::string probe;
                if (emitBlock(probe, session, code, blocks[i], next, i == 0 ? prefix : 0,
                              returnType, false)) return std::nullopt;
                std::string comment;
                detail::appendFailedBlock(comment, {}, fallback.block(code.dom, blocks[i].insns, ordinal));
                if (!comment.empty() && comment.back() == '\n') comment.pop_back();
                const auto exit = handlers.empty()
                    ? "throw new java.lang.UnsupportedOperationException(\"JVM block " +
                      std::to_string(method->blocks[i].pc) + "\");"
                    : std::string("break $dispatch;");
                method->blocks[i].statements = {std::move(comment), exit};
                ++missing;
            }
            ordinal += blocks[i].insns.size();
        }
    }
    if (initializer) {
        // In Java an initializer has implicit completion and cannot return.
        if (method->blocks.size() != 1 || method->blocks[0].statements.empty() ||
            method->blocks[0].statements.back() != "return;") return std::nullopt;
        method->blocks[0].statements.pop_back();
    }

    std::string source;
    bool usesRaise = false;
    if (!handlers.empty()) {
        if (!method->failedBlocks.empty() || handlers.size() != 1 ||
            !emitProtectedSource(source, method->blocks, handlers.front(), usesRaise)) {
            source.clear();
            if (!detail::renderDispatched(method->blocks, source, kBodyIndent, handlers))
                return std::nullopt;
            if (!method->failedBlocks.empty())
                line(source, kBodyIndent, "throw new java.lang.UnsupportedOperationException(\"JVM block \" + $pc);");
            usesRaise = true;
        }
    } else if (!detail::renderStructured(method->blocks, source, kBodyIndent) &&
               !detail::renderDispatched(method->blocks, source, kBodyIndent)) {
        return std::nullopt;
    }
    if (!method->constructorCall.empty()) line(out, kBodyIndent, method->constructorCall);
    for (const auto& declaration : method->declarations) line(out, kBodyIndent, declaration);
    out += source;
    failed += method->failedBlocks.size();
    return usesRaise || source.find("$mj$raise(") != std::string::npos;
}

bool emitCode(std::string& out, ClassSession& session, const std::vector<ca::u8>& bytes,
              ca::usize index, const jbc::type::MethodDesc& descriptor, bool constructor,
              bool initializer, ca::usize& failed, const std::vector<std::string>& names)
{
    detail::JasmFallback fallback(bytes, session, index);
    auto promoted = jbc::ir::promoteMethod(session, index);
    if (promoted.is_err()) {
        emitWholeFailure(out, fallback, initializer, failed);
        return false;
    }
    auto& code = *promoted.unwrap();
    auto handlers = exceptionHandlers(session, code);
    const bool receiver = !(session.unit().methods[index].access & kStatic);
    ca::usize parameterWords = receiver ? 1 : 0;
    for (const auto& type : descriptor.params) parameterWords += wide(typeDescriptor(type)) ? 2 : 1;
    if (code.dom.order().empty() || !handlers || parameterWords > code.maxLocals ||
        (!handlers->empty() && code.maxStack == 0)) {
        emitWholeFailure(out, fallback, initializer, failed);
        return false;
    }
    const auto blocks = protectedBlocks(code, *handlers);

    const auto returnType = descriptor.ret_void ? std::string("V") : typeDescriptor(descriptor.ret);
    const auto priorFailures = failed;
    const auto entry = code.dom.peek(blocks.front().entry)->srcPc;
    const bool entryProtected = std::any_of(handlers->begin(), handlers->end(),
        [entry](const Handler& handler) { return entry >= handler.start && entry < handler.end; });
    const auto prefix = constructor && !entryProtected
        ? emitConstructorPrefix(out, session, code.dom, blocks.front(), descriptor, names) : 0;
    if (auto source = emitSourceBody(out, session, index, code, blocks, *handlers, prefix,
                                     names, initializer, fallback, failed, returnType)) return *source;
    emitSlots(out, code, descriptor, receiver, entry, names);

    std::string cases;
    ca::usize ordinal = 0;
    for (ca::usize i = 0; i < blocks.size(); ++i) {
        const auto& block = blocks[i];
        const auto pc = code.dom.peek(block.entry)->srcPc;
        std::optional<ca::u32> next;
        if (i + 1 < blocks.size()) next = code.dom.peek(blocks[i + 1].entry)->srcPc;
        line(cases, "                    ", "case " + std::to_string(pc) + ": {");
        std::string translated;
        if (emitBlock(translated, session, code, block, next, i == 0 ? prefix : 0,
                      returnType, initializer)) {
            cases += translated;
        } else {
            ++failed;
            detail::appendFailedBlock(cases, kBlockIndent, fallback.block(code.dom, block.insns, ordinal));
            if (initializer) line(cases, kBlockIndent, "$failed = true;");
            line(cases, kBlockIndent, "break $dispatch;");
        }
        ordinal += block.insns.size();
        line(cases, "                    ", "}");
    }
    if (initializer && failed != priorFailures) line(out, kBodyIndent, "boolean $failed = false;");
    line(out, kBodyIndent, "$dispatch: while (true) {");
    if (initializer)
        line(out, "            ", "if ($pc < 0) break $dispatch;");
    line(out, "            ", "try {");
    line(out, "                ", "switch ($pc) {");
    out += cases;
    line(out, "                    ", "default: throw new java.lang.IllegalStateException(\"JVM pc \" + $pc);");
    line(out, "                ", "}");
    line(out, "            ", "} catch (java.lang.Throwable $exception) {");
    emitHandlers(out, *handlers);
    line(out, "            ", "}");
    line(out, kBodyIndent, "}");
    if (failed != priorFailures) {
        std::string failure = "throw new java.lang.UnsupportedOperationException(\"JVM block \" + $pc);";
        if (initializer) failure = "if ($failed) " + failure;
        line(out, kBodyIndent, failure);
    }
    return true;
}

std::string fieldConstant(ClassSession& session, const jbc::ir::FieldUnit& field,
                          std::string_view descriptor)
{
    if (!(field.access & kStatic)) return {};
    auto& backing = session.backing();
    if (field.backingIndex >= backing.fields.size()) return {};
    for (auto& slot : backing.fields[field.backingIndex].attrs) {
        if (backing.utf8(slot.nameCp) != "ConstantValue") continue;
        auto decoded = backing.decodeAttr(slot);
        if (decoded.is_err()) return {};
        const auto* value =
            ca::core::tag_cast::dyn_cast<jbc::core::ConstantValueAttr>(decoded.unwrap());
        if (!value) return {};
        Insn load;
        load.op = wide(descriptor) ? Op::LDC2_W : Op::LDC_W;
        load.cp = value->constantValueCp;
        ClassSession::ConstSem constant;
        if (!session.constOf(load, constant)) return {};
        using Kind = ClassSession::ConstSem::Kind;
        if (descriptor.size() == 1) {
            if (descriptor == "D" && constant.kind != Kind::Double) return {};
            if (descriptor == "F" && constant.kind != Kind::Float) return {};
            if (descriptor == "J" && constant.kind != Kind::Long) return {};
            if (std::string_view("BCISZ").find(descriptor) != std::string_view::npos &&
                constant.kind != Kind::Int) return {};
        } else if (descriptor != "Ljava/lang/String;" || constant.kind != Kind::String) {
            return {};
        }
        const auto expression = detail::constantExpression(constant);
        if (expression.empty()) return {};
        if (descriptor == "Z") return (constant.num & 1) ? "true" : "false";
        if (descriptor == "B" || descriptor == "C" || descriptor == "S")
            return "(" + javaType(descriptor) + ")(" + expression + ")";
        return expression;
    }
    return {};
}

void emitField(std::string& out, ClassSession& session, const jbc::ir::FieldUnit& field,
               bool isInterface)
{
    const auto& symbols = session.unit().symbols();
    const auto descriptor = symbols.str(field.desc);
    const auto type = javaType(descriptor);
    if (type.empty() || type == "void") {
        line(out, kMemberIndent, "// Invalid JVM field descriptor.");
        return;
    }
    const auto constant = fieldConstant(session, field, descriptor);
    out += kMemberIndent;
    access(out, field.access);
    if (field.access & kStatic) out += "static ";
    if ((field.access & kFinal) && !constant.empty()) out += "final ";
    if (!isInterface && (field.access & kVolatile)) out += "volatile ";
    if (!isInterface && (field.access & kTransient)) out += "transient ";
    out += type + " " + javaIdentifier(symbols.str(field.name));
    if (!constant.empty()) out += " = " + constant;
    else if (isInterface) {
        const char* zero = descriptor == "Z" ? "false" : "0";
        if (descriptor.front() == '[' || descriptor.front() == 'L') zero = "null";
        out += " = ";
        out += zero;
    }
    out += ";\n";
}

void emitThrows(std::string& out, ClassSession& session, const jbc::ir::MethodUnit& method)
{
    auto& backing = session.backing();
    if (method.backingIndex >= backing.methods.size()) return;
    for (auto& slot : backing.methods[method.backingIndex].attrs) {
        if (backing.utf8(slot.nameCp) != "Exceptions") continue;
        auto decoded = backing.decodeAttr(slot);
        if (decoded.is_err()) return;
        const auto* exceptions =
            ca::core::tag_cast::dyn_cast<jbc::core::ExceptionsAttr>(decoded.unwrap());
        if (!exceptions) return;
        bool first = true;
        for (const auto index : exceptions->exceptionCps) {
            const auto name = backing.className(index);
            if (name.empty() || name.front() == '[') continue;
            out += first ? " throws " : ", ";
            out += javaClass(name);
            first = false;
        }
        return;
    }
}

bool emitMethod(std::string& out, ClassSession& session, const std::vector<ca::u8>& bytes,
                ca::usize index, std::string_view shortName, bool isInterface, ca::usize& failed,
                const std::unordered_set<std::string_view>& qualifiers)
{
    const auto& unit = session.unit();
    const auto& method = unit.methods[index];
    const auto& symbols = unit.symbols();
    const auto name = symbols.str(method.name);
    const bool constructor = name == "<init>";
    const bool initializer = name == "<clinit>";
    if (initializer && isInterface) {
        ++failed;
        detail::JasmFallback fallback(bytes, session, index);
        detail::appendFailedBlock(out, kMemberIndent, fallback.wholeMethod());
        return false;
    }
    auto parsed = jbc::type::parseMethodDescriptor(symbols.str(method.desc));
    if (parsed.is_err()) {
        ++failed;
        detail::JasmFallback fallback(bytes, session, index);
        detail::appendFailedBlock(out, kMemberIndent, fallback.wholeMethod());
        return false;
    }
    const auto descriptor = std::move(parsed).unwrap();
    const auto names = parameterNames(session, method, descriptor, qualifiers);

    out += '\n';
    out += kMemberIndent;
    if (initializer && !isInterface) {
        out += "static";
    } else {
        access(out, method.access);
        if (!constructor) {
            if (method.access & kStatic) out += "static ";
            if (!isInterface && (method.access & kFinal)) out += "final ";
            if (!isInterface && (method.access & kSynchronized)) out += "synchronized ";
            if (method.access & kNative) out += "native ";
            if (method.access & kAbstract) out += "abstract ";
            if (isInterface && !(method.access & (kStatic | kPrivate | kNative | kAbstract)))
                out += "default ";
            out += descriptor.ret_void ? "void " : javaType(typeDescriptor(descriptor.ret)) + " ";
        }
        out += constructor ? std::string(shortName) : javaIdentifier(name);
        out += '(';
        for (ca::usize param = 0; param < descriptor.params.size(); ++param) {
            if (param) out += ", ";
            out += javaType(typeDescriptor(descriptor.params[param])) + " " + names[param];
        }
        out += ')';
        emitThrows(out, session, method);
    }
    if (method.access & (kAbstract | kNative)) {
        out += ";\n";
        return false;
    }

    out += " {\n";
    const auto result = emitCode(out, session, bytes, index, descriptor, constructor,
                                 initializer && !isInterface, failed, names);
    line(out, kMemberIndent, "}");
    return result;
}

}   // namespace

ca::core::Result<JavaSource, DecompileError> decompile(const std::vector<ca::u8>& classBytes)
{
    auto opened = jbc::ir::makeSessionFromBytes(jbc::core::ByteView(classBytes));
    if (opened.is_err()) return ca::core::Err(DecompileError::InvalidClass);
    auto session = std::move(opened).unwrap();
    const auto& unit = session->unit();
    const auto& symbols = unit.symbols();
    const auto name = symbols.str(unit.thisClass);
    if (name.empty() || (unit.access & kModule)) return ca::core::Err(DecompileError::InvalidClass);
    const auto slash = name.rfind('/');
    const auto shortName = javaIdentifier(slash == std::string_view::npos ? name : name.substr(slash + 1));
    const auto superclass = symbols.str(unit.superClass);
    const bool isInterface = (unit.access & kInterface) != 0;

    std::string out;
    if (slash != std::string_view::npos) out += "package " + javaClass(name.substr(0, slash)) + ";\n\n";
    if (unit.access & kPublic) out += "public ";
    if (!isInterface && (unit.access & kAbstract)) out += "abstract ";
    if (!isInterface && (unit.access & kFinal)) out += "final ";
    out += isInterface ? "interface " : "class ";
    out += shortName;
    if (!isInterface && !superclass.empty() && superclass != "java/lang/Object")
        out += " extends " + javaClass(superclass);
    if (!unit.interfaces.empty()) {
        out += isInterface ? " extends " : " implements ";
        for (ca::usize i = 0; i < unit.interfaces.size(); ++i) {
            if (i) out += ", ";
            out += javaClass(symbols.str(unit.interfaces[i]));
        }
    }
    out += " {\n";
    for (const auto& field : unit.fields) emitField(out, *session, field, isInterface);

    ca::usize failed = 0;
    std::unordered_set<std::string_view> qualifiers{"java"};
    auto& file = session->backing();
    for (ca::u32 i = 1; i < file.cp.size(); ++i) {
        if (file.cp.tagOf(i) != jbc::core::CpTag::Class) continue;
        const auto className = file.className(i);
        qualifiers.insert(className.substr(0, className.find('/')));
    }
    bool needsThrowHelper = false;
    for (ca::usize i = 0; i < unit.methods.size(); ++i) {
        if (emitMethod(out, *session, classBytes, i, shortName, isInterface, failed, qualifiers))
            needsThrowHelper = true;
    }
    if (needsThrowHelper) {
        out += "\n    @java.lang.SuppressWarnings(\"unchecked\")\n";
        out += "    private static <E extends java.lang.Throwable> java.lang.RuntimeException\n";
        out += "    $mj$raise(java.lang.Throwable exception) throws E {\n";
        out += "        throw (E) exception;\n    }\n";
    }
    out += "}\n";
    detail::qualifyMemberClasses(out, file);
    return ca::core::Ok(JavaSource{
        ca::str::Utf8String::from_data_unchecked(reinterpret_cast<const ca::u8*>(out.data()), out.size()),
        failed});
}

}   // namespace mjbase::decompile

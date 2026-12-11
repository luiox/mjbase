#include "jvm_internal.hpp"

#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "jstr/conversion.hpp"
#include "mjbase/asm/sem/insert_prim.hpp"

namespace mjbase::decompile::detail {

namespace {

using jbc::core::Op;
using jbc::ir::ClassSession;
using jbc::ir::Insn;

constexpr std::array<std::string_view, 4> numericTypes{"I", "J", "F", "D"};

void line(std::string& out, std::string_view indent, std::string_view text)
{
    out.append(indent);
    out.append(text);
    out += '\n';
}

std::string indexed(std::string_view array, std::string_view index)
{
    return std::string(array) + "[" + std::string(index) + "]";
}

std::string word(ca::usize offset)
{
    return indexed("$stack", offset == 0 ? "$sp" : "$sp + " + std::to_string(offset));
}

ca::usize width(std::string_view type)
{
    return type == "J" || type == "D" ? 2 : 1;
}

void discard(std::string& out, std::string_view indent, ca::usize count)
{
    if (count != 0) line(out, indent, "$sp -= " + std::to_string(count) + ";");
}

void push(std::string& out, std::string_view indent, const std::string& expression,
          ca::usize slots = 1)
{
    line(out, indent, "$stack[$sp] = " + expression + ";");
    if (slots == 2) line(out, indent, "$stack[$sp + 1] = null;");
    line(out, indent, "$sp += " + std::to_string(slots) + ";");
}

std::string value(ca::usize offset, std::string_view descriptor)
{
    return javaValue(word(offset), descriptor);
}

std::string hex(ca::u64 bits, ca::usize digits)
{
    constexpr std::string_view alphabet = "0123456789abcdef";
    std::string text(digits, '0');
    for (ca::usize i = digits; i > 0; --i) {
        text[i - 1] = alphabet[bits & 0x0f];
        bits >>= 4;
    }
    return text;
}

struct Literal
{
    std::string expression;
    char family = '\0';
};

Literal literalExpression(ClassSession& session, const Insn& in, bool classConstants)
{
    const auto op = in.op;
    const auto opcode = static_cast<ca::u8>(op);
    if (op >= Op::ICONST_M1 && op <= Op::ICONST_5)
        return {std::to_string(opcode - static_cast<int>(Op::ICONST_0)), 'I'};
    if (op >= Op::LCONST_0 && op <= Op::DCONST_1) {
        const bool isDouble = op >= Op::DCONST_0;
        const bool isFloat = op >= Op::FCONST_0 && !isDouble;
        const auto first = isDouble ? Op::DCONST_0 : isFloat ? Op::FCONST_0 : Op::LCONST_0;
        const auto suffix = isDouble ? ".0d" : isFloat ? ".0f" : "L";
        return {std::to_string(opcode - static_cast<int>(first)) + suffix,
                isDouble ? 'D' : isFloat ? 'F' : 'J'};
    }
    if (op == Op::ACONST_NULL) return {"null", 'A'};
    if (op == Op::BIPUSH || op == Op::SIPUSH) return {std::to_string(in.a), 'I'};
    if (op != Op::LDC && op != Op::LDC_W && op != Op::LDC2_W) return {};

    ClassSession::ConstSem constant;
    if (!session.constOf(in, constant)) return {};
    using Kind = ClassSession::ConstSem::Kind;
    if (!classConstants && constant.kind == Kind::Class) return {};
    const bool wide = constant.kind == Kind::Long || constant.kind == Kind::Double;
    if (wide != (op == Op::LDC2_W)) return {};

    switch (constant.kind) {
    case Kind::Int: return {constantExpression(constant), 'I'};
    case Kind::Long: return {constantExpression(constant), 'J'};
    case Kind::Float: return {constantExpression(constant), 'F'};
    case Kind::Double: return {constantExpression(constant), 'D'};
    case Kind::String:
    case Kind::Class: return {constantExpression(constant), 'A'};
    default: return {};
    }
}

char descriptorFamily(std::string_view descriptor)
{
    switch (descriptor.front()) {
    case 'B':
    case 'C':
    case 'S':
    case 'Z': return 'I';
    case '[':
    case 'L': return 'A';
    default: return descriptor.front();
    }
}

std::string initializerArgument(ClassSession& session, const Insn& in,
                                std::string_view descriptor, ca::usize localCount)
{
    const char family = descriptorFamily(descriptor);
    const auto op = asm_sem::explicitLocalOp(in.op);
    if (op >= Op::ILOAD && op <= Op::ALOAD) {
        constexpr std::string_view families = "IJFDA";
        if (family != families[static_cast<ca::u8>(op) - static_cast<ca::u8>(Op::ILOAD)])
            return {};
        const ca::usize slot = asm_sem::localOperandSlot(in);
        if (slot >= localCount || width(descriptor) > localCount - slot) return {};
        return javaValue(indexed("$locals", std::to_string(slot)), descriptor);
    }

    auto literal = literalExpression(session, in, false);
    if (literal.family != family || literal.expression.empty()) return {};
    if (descriptor == "Z") return "((" + literal.expression + " & 1) != 0)";
    if (family == 'A' && literal.expression != "null" && descriptor != "Ljava/lang/String;") {
        // The verifier may accept a String as an interface or Object argument. Cast
        // through Object so javac also accepts the exact declared parameter type.
        literal.expression = "(java.lang.Object)(" + literal.expression + ")";
    }
    return "((" + javaType(descriptor) + ")(" + literal.expression + "))";
}

bool emitLocal(const Insn& in, std::string& out, std::string_view indent, ca::usize localCount)
{
    const auto op = asm_sem::explicitLocalOp(in.op);
    const ca::usize slot = asm_sem::localOperandSlot(in);
    const ca::usize slots = op == Op::LLOAD || op == Op::DLOAD ||
                            op == Op::LSTORE || op == Op::DSTORE ? 2 : 1;
    if (slot >= localCount || slots > localCount - slot) return false;

    const auto local = indexed("$locals", std::to_string(slot));
    if (op == Op::IINC) {
        line(out, indent, local + " = " + javaValue(local, "I") + " + (" +
                          std::to_string(in.b) + ");");
    }
    else if (op >= Op::ILOAD && op <= Op::ALOAD) {
        push(out, indent, local, slots);
    }
    else {
        discard(out, indent, slots);
        line(out, indent, local + " = " + word(0) + ";");
        if (slots == 2) {
            line(out, indent, indexed("$locals", std::to_string(slot + 1)) + " = null;");
        }
    }
    return true;
}

void duplicate(std::string& out, std::string_view indent, ca::usize slots, ca::usize beneath)
{
    // A valid JVM dup instruction copies one or two words, then inserts the copy beneath
    // up to two words. The reserved word of a category-2 value travels with the value.
    line(out, indent, "{");
    const auto inner = std::string(indent) + "    ";
    discard(out, inner, slots + beneath);
    for (ca::usize i = 0; i < slots; ++i)
        line(out, inner, "java.lang.Object $word" + std::to_string(i) + " = " +
                         word(beneath + i) + ";");
    for (ca::usize i = beneath; i > 0; --i)
        line(out, inner, word(i - 1 + slots) + " = " + word(i - 1) + ";");
    for (ca::usize i = 0; i < slots; ++i) {
        line(out, inner, word(i) + " = $word" + std::to_string(i) + ";");
        line(out, inner, word(slots + beneath + i) + " = $word" + std::to_string(i) + ";");
    }
    line(out, inner, "$sp += " + std::to_string(2 * slots + beneath) + ";");
    line(out, indent, "}");
}

void binary(std::string& out, std::string_view indent, std::string_view leftType,
            std::string_view rightType, std::string_view op)
{
    discard(out, indent, width(leftType) + width(rightType));
    push(out, indent, value(0, leftType) + " " + std::string(op) + " " +
                      value(width(leftType), rightType), width(leftType));
}

void convert(std::string& out, std::string_view indent, std::string_view from, std::string_view to)
{
    discard(out, indent, width(from));
    push(out, indent, slotValue("(" + javaType(to) + ")(" + value(0, from) + ")", to),
         width(to));
}

void compare(std::string& out, std::string_view indent, Op opcode)
{
    if (opcode == Op::LCMP) {
        discard(out, indent, 4);
        push(out, indent, "java.lang.Long.compare(" + value(0, "J") + ", " + value(2, "J") + ")");
        return;
    }

    const std::string_view type = opcode == Op::FCMPL || opcode == Op::FCMPG ? "F" : "D";
    const auto left = value(0, type);
    const auto right = value(width(type), type);
    const auto nan = opcode == Op::FCMPL || opcode == Op::DCMPL ? "-1" : "1";
    discard(out, indent, 2 * width(type));
    // JVM comparisons identify both signs of zero. Java Float.compare and Double.compare
    // impose a total order and would instead distinguish them.
    const auto wrapper = type == "F" ? "java.lang.Float" : "java.lang.Double";
    push(out, indent, std::string(wrapper) + ".isNaN(" + left + ") || " + wrapper +
                     ".isNaN(" + right + ") ? " + nan + " : (" + left + " > " + right +
                     " ? 1 : (" + left + " == " + right + " ? 0 : -1))");
}

void emitArrayAccess(const Insn& in, std::string& out, std::string_view indent, bool store)
{
    constexpr std::array<std::string_view, 8> types{"I", "J", "F", "D", "Ljava/lang/Object;",
                                                   "B", "C", "S"};
    const auto first = store ? Op::IASTORE : Op::IALOAD;
    const auto type = types[static_cast<ca::u8>(in.op) - static_cast<ca::u8>(first)];
    discard(out, indent, 2 + (store ? width(type) : 0));

    const auto array = word(0);
    const auto index = value(1, "I");
    const auto element = "((" + javaType("[" + std::string(type)) + ") " + array + ")[" +
                         index + "]";
    if (type == "B") {
        const auto booleanElement = "((boolean[]) " + array + ")[" + index + "]";
        const auto test = array + " instanceof boolean[]";
        if (store) {
            line(out, indent, "if (" + test + ") " + booleanElement + " = (" +
                              value(2, "I") + " & 1) != 0;");
            line(out, indent, "else " + element + " = " + value(2, type) + ";");
        }
        else {
            push(out, indent, test + " ? (" + booleanElement + " ? 1 : 0) : (int)" + element);
        }
    }
    else if (store) {
        line(out, indent, element + " = " + value(2, type) + ";");
    }
    else {
        push(out, indent, slotValue(element, type), width(type));
    }
}

std::string classDescriptor(std::string_view name)
{
    if (name.empty()) return {};
    return name.front() == '[' ? std::string(name) : "L" + std::string(name) + ";";
}

bool emitArrayAllocation(ClassSession& session, const Insn& in, std::string& out,
                         std::string_view indent)
{
    std::string descriptor;
    ca::usize dimensions = 1;
    if (in.op == Op::NEWARRAY) {
        constexpr std::array<char, 8> atype{'Z', 'C', 'F', 'D', 'B', 'S', 'I', 'J'};
        if (in.a < 4 || in.a > 11) return false;
        descriptor = {'[', atype[static_cast<ca::usize>(in.a - 4)]};
    }
    else {
        auto element = classDescriptor(session.classOf(in));
        if (element.empty()) return false;
        if (in.op == Op::MULTIANEWARRAY) {
            if (in.a <= 0) return false;
            dimensions = static_cast<ca::usize>(in.a);
            descriptor = std::move(element);
        }
        else {
            descriptor = "[" + element;
        }
    }

    const auto base = descriptor.find_first_not_of('[');
    if (base == std::string::npos || dimensions > base ||
        jbc::type::parseFieldType(descriptor).is_err()) return false;
    auto expression = "new " + javaType(std::string_view(descriptor).substr(base));
    discard(out, indent, dimensions);
    for (ca::usize i = 0; i < dimensions; ++i)
        expression += "[" + value(i, "I") + "]";
    for (ca::usize i = dimensions; i < base; ++i) expression += "[]";
    push(out, indent, expression);
    return true;
}

bool emitTypeTest(ClassSession& session, const Insn& in, std::string& out,
                  std::string_view indent)
{
    const auto descriptor = classDescriptor(session.classOf(in));
    if (jbc::type::parseFieldType(descriptor).is_err()) return false;
    const auto type = javaType(descriptor);
    discard(out, indent, 1);
    if (in.op == Op::CHECKCAST)
        push(out, indent, "(" + type + ") " + word(0));
    else
        push(out, indent, word(0) + " instanceof " + type + " ? 1 : 0");
    return true;
}

bool emitField(ClassSession& session, const Insn& in, std::string& out, std::string_view indent)
{
    ClassSession::MemberSem member;
    if (!session.memberOf(in, member) || member.kind != ClassSession::MemberSem::Kind::Field ||
        member.owner.empty() || member.name.empty() ||
        jbc::type::parseFieldType(member.desc).is_err()) return false;

    const bool instance = in.op == Op::GETFIELD || in.op == Op::PUTFIELD;
    const bool store = in.op == Op::PUTFIELD || in.op == Op::PUTSTATIC;
    const ca::usize receiver = instance ? 1 : 0;
    discard(out, indent, receiver + (store ? width(member.desc) : 0));
    const auto owner = javaClass(member.owner);
    const auto target = instance ? "((" + owner + ") " + word(0) + ")" : owner;
    const auto access = target + "." + javaIdentifier(member.name);
    if (store)
        line(out, indent, access + " = " + value(receiver, member.desc) + ";");
    else
        push(out, indent, slotValue(access, member.desc), width(member.desc));
    return true;
}

bool emitCall(ClassSession& session, const Insn& in, std::string& out,
              std::string_view indent, std::string_view currentOwner)
{
    ClassSession::MemberSem member;
    if (!session.memberOf(in, member) || member.kind == ClassSession::MemberSem::Kind::Field ||
        member.kind == ClassSession::MemberSem::Kind::InvokeDynamic ||
        member.owner.empty() || member.name.empty() || member.name.front() == '<') return false;
    if (in.op == Op::INVOKESPECIAL) {
        constexpr ca::u32 privateInstance = 0x0002;
        constexpr ca::u32 privateAndStatic = 0x0002 | 0x0008;
        if (member.owner != currentOwner) return false;
        const auto index = session.unit().findMethod(member.name, member.desc);
        if (index == jbc::ir::kNoMethod ||
            (session.unit().methods[index].access & privateAndStatic) != privateInstance) return false;
    }
    auto parsed = jbc::type::parseMethodDescriptor(member.desc);
    if (parsed.is_err()) return false;
    const auto signature = std::move(parsed).unwrap();
    const bool instance = in.op != Op::INVOKESTATIC;
    const auto receiver = classDescriptor(member.owner);
    if (jbc::type::parseFieldType(receiver).is_err()) return false;
    if (receiver.front() == '[' &&
        (member.name != "clone" || member.desc != "()Ljava/lang/Object;")) return false;
    if ((member.owner == "java/lang/invoke/MethodHandle" &&
         (member.name == "invoke" || member.name == "invokeExact" || member.name == "invokeBasic")) ||
        member.owner == "java/lang/invoke/VarHandle") {
        // JVM signature-polymorphic calls depend on the descriptor at the call site.
        // A Java call would need to preserve its compile-time return context as well.
        return false;
    }

    const ca::usize start = instance ? 1 : 0;
    discard(out, indent, start + jbc::type::paramSlotCount(signature));
    const auto target = instance ? "(" + value(0, receiver) + ")" : javaClass(member.owner);
    auto expression = target + "." + javaIdentifier(member.name) + "(";
    ca::usize offset = start;
    for (const auto& parameter : signature.params) {
        if (offset != start) expression += ", ";
        expression += value(offset, typeDescriptor(parameter));
        offset += jbc::type::slotWidth(parameter);
    }
    expression += ")";
    if (signature.ret_void)
        line(out, indent, expression + ";");
    else
        push(out, indent, slotValue(expression, typeDescriptor(signature.ret)),
             jbc::type::slotWidth(signature.ret));
    return true;
}

}   // namespace

std::string javaStringLiteral(std::u16string_view text)
{
    std::string result = "\"";
    for (const char16_t ch : text) {
        if (ch == '"' || ch == '\\') {
            result += '\\';
            result += static_cast<char>(ch);
        }
        else if (ch >= 32 && ch <= 126) {
            result += static_cast<char>(ch);
        }
        else if (ch <= 255) {
            // Java expands Unicode escapes before tokenization. Octal keeps line breaks
            // and controls within the string token.
            result += '\\';
            result += static_cast<char>('0' + (ch >> 6));
            result += static_cast<char>('0' + ((ch >> 3) & 7));
            result += static_cast<char>('0' + (ch & 7));
        }
        else {
            result += "\\u" + hex(ch, 4);
        }
    }
    result += '"';
    return result;
}

std::string constantExpression(ClassSession::ConstSem constant)
{
    using Kind = ClassSession::ConstSem::Kind;
    switch (constant.kind) {
    case Kind::Int:
        return std::to_string(constant.num);
    case Kind::Long:
        return std::to_string(constant.num) + "L";
    case Kind::Float:
        return "java.lang.Float.intBitsToFloat(0x" + hex(constant.bits, 8) + ")";
    case Kind::Double:
        return "java.lang.Double.longBitsToDouble(0x" + hex(constant.bits, 16) + "L)";
    case Kind::String: {
        auto decoded = jstr::mutf8_to_utf16(jstr::MUtf8StringRef(constant.str));
        if (decoded.is_err()) return {};
        return javaStringLiteral(std::move(decoded).unwrap());
    }
    case Kind::Class:
        if (constant.str.empty()) return {};
        if (constant.str.front() != '[') return javaClass(constant.str) + ".class";
        if (jbc::type::parseFieldType(constant.str).is_err()) return {};
        return javaType(constant.str) + ".class";
    default:
        return {};
    }
}

ca::usize emitNewObject(ClassSession& session, const jbc::ir::CodeDom& dom,
                        const std::vector<jbc::ir::InsnId>& instructions, ca::usize index,
                        std::string& out, std::string_view indent, ca::usize localCount)
{
    if (index >= instructions.size() || instructions.size() - index < 3) return 0;
    const auto* allocation = dom.peek(instructions[index]);
    const auto* duplicate = dom.peek(instructions[index + 1]);
    if (!allocation || allocation->op != Op::NEW || !duplicate || duplicate->op != Op::DUP)
        return 0;

    const auto owner = session.classOf(*allocation);
    if (owner.empty() || owner.front() == '[' ||
        jbc::type::parseFieldType(classDescriptor(owner)).is_err()) return 0;

    // One literal or local load supplies each argument. Anything else may have
    // effects between allocation and initialization and requires separate lowering.
    const auto start = index + 2;
    ca::usize end = start;
    for (; end < instructions.size(); ++end) {
        const auto* insn = dom.peek(instructions[end]);
        if (!insn) return 0;
        if (insn->op == Op::INVOKESPECIAL) break;
        if (!(insn->op >= Op::ACONST_NULL && insn->op <= Op::ALOAD_3)) return 0;
    }
    if (end == instructions.size()) return 0;

    ClassSession::MemberSem member;
    if (!session.memberOf(*dom.peek(instructions[end]), member) ||
        member.kind != ClassSession::MemberSem::Kind::Method ||
        member.owner != owner || member.name != "<init>") return 0;
    auto parsed = jbc::type::parseMethodDescriptor(member.desc);
    if (parsed.is_err()) return 0;
    const auto signature = std::move(parsed).unwrap();
    if (!signature.ret_void || signature.params.size() != end - start) return 0;

    auto expression = "new " + javaClass(owner) + "(";
    for (ca::usize arg = 0; arg < signature.params.size(); ++arg) {
        const auto descriptor = typeDescriptor(signature.params[arg]);
        const auto text = initializerArgument(session, *dom.peek(instructions[start + arg]),
                                              descriptor, localCount);
        if (text.empty()) return 0;
        if (arg != 0) expression += ", ";
        expression += text;
    }
    expression += ")";
    push(out, indent, expression);
    return end - index + 1;
}

bool emitOperation(ClassSession& session, const Insn& in, std::string& out,
                   std::string_view indent, ca::usize localCount, std::string_view currentOwner)
{
    const auto op = in.op;
    const auto opcode = static_cast<ca::u8>(op);
    if ((op >= Op::ILOAD && op <= Op::ALOAD_3) ||
        (op >= Op::ISTORE && op <= Op::ASTORE_3) || op == Op::IINC)
        return emitLocal(in, out, indent, localCount);

    if (op >= Op::IADD && op <= Op::DREM) {
        constexpr std::array<std::string_view, 5> operators{"+", "-", "*", "/", "%"};
        const auto index = opcode - static_cast<ca::u8>(Op::IADD);
        const auto type = numericTypes[index % 4];
        binary(out, indent, type, type, operators[index / 4]);
        return true;
    }
    if (op >= Op::INEG && op <= Op::DNEG) {
        const auto type = numericTypes[opcode - static_cast<ca::u8>(Op::INEG)];
        discard(out, indent, width(type));
        push(out, indent, "-(" + value(0, type) + ")", width(type));
        return true;
    }
    if (op >= Op::ISHL && op <= Op::LXOR) {
        constexpr std::array<std::string_view, 6> operators{"<<", ">>", ">>>", "&", "|", "^"};
        const auto index = opcode - static_cast<ca::u8>(Op::ISHL);
        const auto left = numericTypes[index % 2];
        binary(out, indent, left, index < 6 ? "I" : left, operators[index / 2]);
        return true;
    }
    if (op >= Op::I2L && op <= Op::I2S) {
        constexpr std::array<std::string_view, 15> targets{"J", "F", "D", "I", "F", "D",
                                                           "I", "J", "D", "I", "J", "F",
                                                           "B", "C", "S"};
        const auto index = opcode - static_cast<ca::u8>(Op::I2L);
        const auto from = index < 12 ? numericTypes[index / 3] : "I";
        convert(out, indent, from, targets[index]);
        return true;
    }
    if (op >= Op::LCMP && op <= Op::DCMPG) {
        compare(out, indent, op);
        return true;
    }
    if ((op >= Op::IALOAD && op <= Op::SALOAD) || (op >= Op::IASTORE && op <= Op::SASTORE)) {
        emitArrayAccess(in, out, indent, op >= Op::IASTORE);
        return true;
    }
    if (op >= Op::ACONST_NULL && op <= Op::LDC2_W) {
        const auto literal = literalExpression(session, in, true);
        if (literal.expression.empty()) return false;
        push(out, indent, literal.expression, literal.family == 'J' || literal.family == 'D' ? 2 : 1);
        return true;
    }

    switch (op) {
    case Op::NOP:
        return true;
    case Op::POP:
    case Op::POP2:
        discard(out, indent, op == Op::POP ? 1 : 2);
        return true;
    case Op::DUP:
    case Op::DUP_X1:
    case Op::DUP_X2:
    case Op::DUP2:
    case Op::DUP2_X1:
    case Op::DUP2_X2: {
        const auto index = opcode - static_cast<ca::u8>(Op::DUP);
        duplicate(out, indent, index / 3 + 1, index % 3);
        return true;
    }
    case Op::SWAP:
        line(out, indent, "{");
        line(out, std::string(indent) + "    ", "java.lang.Object $word = $stack[$sp - 1];");
        line(out, std::string(indent) + "    ", "$stack[$sp - 1] = $stack[$sp - 2];");
        line(out, std::string(indent) + "    ", "$stack[$sp - 2] = $word;");
        line(out, indent, "}");
        return true;
    case Op::NEWARRAY:
    case Op::ANEWARRAY:
    case Op::MULTIANEWARRAY:
        return emitArrayAllocation(session, in, out, indent);
    case Op::ARRAYLENGTH:
        discard(out, indent, 1);
        push(out, indent, "java.lang.reflect.Array.getLength(" + word(0) + ")");
        return true;
    case Op::CHECKCAST:
    case Op::INSTANCEOF:
        return emitTypeTest(session, in, out, indent);
    case Op::GETSTATIC:
    case Op::PUTSTATIC:
    case Op::GETFIELD:
    case Op::PUTFIELD:
        return emitField(session, in, out, indent);
    case Op::INVOKEVIRTUAL:
    case Op::INVOKESTATIC:
    case Op::INVOKEINTERFACE:
    case Op::INVOKESPECIAL:
        return emitCall(session, in, out, indent, currentOwner);
    case Op::INVOKEDYNAMIC:
        return emitStringConcat(session, in, out, indent);
    default:
        return false;
    }
}

}   // namespace mjbase::decompile::detail

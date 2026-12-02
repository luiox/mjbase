#include "jvm_source_expression.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

#include "jbc/analysis/domain.hpp"
#include "jvm_internal.hpp"
#include "mjbase/asm/insn/insn_op.hpp"
#include "mjbase/asm/sem/insert_prim.hpp"

namespace mjbase::decompile::detail {
namespace {

using jbc::analysis::VKind;
using jbc::analysis::VType;
using jbc::core::Op;
using jbc::ir::ClassSession;
using jbc::ir::CodeEditor;
using jbc::ir::CodeUnit;
using jbc::ir::Insn;
using Frame = jbc::analysis::FrameV<VType>;

constexpr const char* objectType = "Ljava/lang/Object;";
constexpr ca::u32 noPc = jbc::ir::kNoPc;

std::string descriptor(std::string_view owner)
{
    if (owner.empty()) return {};
    return owner.front() == '[' ? std::string(owner) : "L" + std::string(owner) + ";";
}

std::string descriptor(VType type)
{
    switch (type.k) {
    case VKind::Int: return "I";
    case VKind::Long: return "J";
    case VKind::Float: return "F";
    case VKind::Double: return "D";
    case VKind::Ref: return type.name.empty() ? objectType : descriptor(type.name);
    case VKind::Null: return objectType;
    default: return {};
    }
}

char family(std::string_view type)
{
    if (type.empty()) return 0;
    if (type.front() == 'L' || type.front() == '[') return 'A';
    return std::string_view("ZBCS").find(type.front()) != std::string_view::npos ? 'I' : type.front();
}

bool wide(std::string_view type)
{
    return type == "J" || type == "D";
}

/// The binding power is used only when embedding an expression as an operand.
enum Precedence { Ternary, Or, Xor, And, Equality, Relation, Shift, Sum, Product, Unary, Primary };

struct Value
{
    std::string text;
    std::string type;
    int precedence = Primary;
    bool stable = false;      ///< Safe to evaluate after a write, or multiple times.
    ca::u32 allocation = noPc;
    bool binding = false;     ///< A Java method-local read cannot call user code or throw.

    std::string at(int required) const
    {
        return precedence < required ? "(" + text + ")" : text;
    }
};

Value converted(Value v, const std::string& target)
{
    // The null literal itself has no static reference type. Its descriptor
    // selects the original overload even when that descriptor is Object.
    if (v.text == "null" && family(target) == 'A')
        return {"(" + javaType(target) + ") null", target, Unary, true};
    if (v.type == target) return v;
    if (v.type.empty() || v.allocation != noPc || family(v.type) != family(target)) return {};
    if (target == "Z") {
        if (v.text == "0" || v.text == "1") return {v.text == "0" ? "false" : "true", "Z", Primary, true};
        return {"(" + v.at(And) + " & 1) != 0", "Z", Equality, v.stable};
    }
    if (v.type == "Z") v = {v.at(Equality) + " ? 1 : 0", "I", Ternary, v.stable};
    if (target == "I") {
        // Widening byte, char and short must be explicit at overloaded call sites.
        if (v.type == "I") return v;
    }
    if (target == objectType && v.text != "null")
        return {"(java.lang.Object) " + v.at(Unary), target, Unary, v.stable};
    const auto type = javaType(target);
    if (type.empty()) return {};
    // A verifier-merged reference may have a Java static type unrelated to the
    // desired declaring class. The intermediate Object cast also handles interfaces.
    auto via = family(target) == 'A' && v.type != objectType && v.text != "null"
        ? "(java.lang.Object) " : "";
    return {"(" + type + ") " + via + v.at(Unary), target, Unary, v.stable};
}

struct Local
{
    std::string name;
    std::string type;
};

using LocalKey = std::pair<ca::u32, char>;

struct Method
{
    ClassSession& session;
    const CodeUnit& code;
    std::string owner;
    std::string ret;
    SourceMethod source;
    std::map<LocalKey, Local> locals;
    std::unordered_map<ca::u32, std::vector<Value>> entries;
    std::set<ca::u32> handlers;
    ca::u32 nextTemp = 0;
    ca::u32 chainEntry = noPc;  ///< Only the first constructor block may produce a chaining call.

    ca::u32 pc(jbc::ir::LabelId label) const
    {
        const auto t = code.dom.resolveLabel(label);
        if (t.is_err() || t.unwrap().isEnd()) return noPc;
        const auto* in = code.dom.peek(t.unwrap().insn);
        return in ? in->srcPc : noPc;
    }
};

Value literal(ClassSession& session, const Insn& in)
{
    const auto op = in.op;
    const auto number = static_cast<int>(op);
    if (op == Op::ACONST_NULL) return {"null", objectType, Primary, true};
    if (op >= Op::ICONST_M1 && op <= Op::ICONST_5)
        return {std::to_string(number - static_cast<int>(Op::ICONST_0)), "I", Primary, true};
    if (op == Op::BIPUSH || op == Op::SIPUSH) return {std::to_string(in.a), "I", Primary, true};
    if (op >= Op::LCONST_0 && op <= Op::DCONST_1) {
        const auto base = op < Op::FCONST_0 ? Op::LCONST_0 : op < Op::DCONST_0 ? Op::FCONST_0 : Op::DCONST_0;
        const auto type = base == Op::LCONST_0 ? "J" : base == Op::FCONST_0 ? "F" : "D";
        const auto suffix = base == Op::LCONST_0 ? "L" : base == Op::FCONST_0 ? ".0f" : ".0d";
        return {std::to_string(number - static_cast<int>(base)) + suffix, type, Primary, true};
    }
    ClassSession::ConstSem c;
    if (!session.constOf(in, c)) return {};
    using Kind = ClassSession::ConstSem::Kind;
    std::string type;
    switch (c.kind) {
    case Kind::Int: type = "I"; break;
    case Kind::Float: type = "F"; break;
    case Kind::Long: type = "J"; break;
    case Kind::Double: type = "D"; break;
    case Kind::String: type = "Ljava/lang/String;"; break;
    case Kind::Class: type = "Ljava/lang/Class;"; break;
    default: return {};
    }
    if (wide(type) != (op == Op::LDC2_W)) return {};
    return {constantExpression(c), type, Primary, c.kind != Kind::Class && c.kind != Kind::String};
}

class Block
{
public:
    Block(Method& m, SourceBlock& b) : method(m), block(b), stack(m.entries.at(b.pc)) {}

    bool run(const CodeEditor::Block&, ca::usize skip, ca::u32 next);
private:
    Method& method;
    SourceBlock& block;
    std::vector<Value> stack;
    bool ok = true;

    Value take(char kind = 0)
    {
        if (stack.empty()) { ok = false; return {}; }
        auto v = std::move(stack.back());
        stack.pop_back();
        if (kind && family(v.type) != kind) ok = false;
        return v;
    }

    Value as(Value v, const std::string& type)
    {
        auto result = converted(std::move(v), type);
        if (result.text.empty()) ok = false;
        return result;
    }

    bool push(Value v)
    {
        if (v.text.empty() || v.type.empty() || v.text.size() > 16384) return false;
        stack.push_back(std::move(v));
        return ok;
    }

    void freeze(Value& v)
    {
        if (v.stable) return;
        if (v.allocation != noPc || v.text.empty()) { ok = false; return; }
        const auto name = "$tmp" + std::to_string(method.nextTemp++);
        block.statements.push_back(javaType(v.type) + " " + name + " = " + v.text + ";");
        v = {name, v.type, Primary, true, noPc, true};
    }

    void flush()
    {
        for (auto& v : stack) freeze(v);
    }

    // Calls and branch tests cannot write a Java caller's local variable. At an
    // edge only pending computations must run before evaluating its predicate.
    void evaluatePending()
    {
        for (auto& v : stack) if (!v.binding) freeze(v);
    }

    bool statement(std::string text)
    {
        flush();
        if (!ok) return false;
        block.statements.push_back(std::move(text));
        return true;
    }

    bool operation(const Insn&);
    bool local(const Insn&);
    bool arithmetic(Op);
    bool shuffle(Op);
    bool array(const Insn&);
    bool call(const Insn&);
    bool field(const Insn&);
    bool transfer(const Insn&, ca::u32 next);
    bool spill();
};

bool Block::local(const Insn& in)
{
    const auto op = asm_sem::explicitLocalOp(in.op);
    const auto slot = asm_sem::localOperandSlot(in);
    const bool load = op >= Op::ILOAD && op <= Op::ALOAD;
    const auto kind = op == Op::IINC ? 'I' : "IJFDA"[static_cast<int>(op) -
        static_cast<int>(load ? Op::ILOAD : Op::ISTORE)];
    const auto it = method.locals.find({slot, kind});
    if (it == method.locals.end()) return false;
    const auto& binding = it->second;
    if (load) return push({binding.name, binding.type, Primary, binding.name == "this", noPc, true});
    if (binding.name == "this") return false;
    if (op == Op::IINC) {
        if (binding.type != "I") return false;
        return statement(binding.name + (in.b == 1 ? "++;" : in.b == -1 ? "--;" : " += " + std::to_string(in.b) + ";"));
    }
    auto v = as(take(kind), binding.type);
    if (!ok || v.allocation != noPc) return false;
    return statement(binding.name + " = " + v.text + ";");
}

bool Block::arithmetic(Op op)
{
    const int number = static_cast<int>(op);
    if (op >= Op::INEG && op <= Op::DNEG) {
        const std::string type(1, "IJFD"[number - static_cast<int>(Op::INEG)]);
        auto v = as(take(), type);
        return push({"-(" + v.text + ")", type, Unary});
    }
    if (op >= Op::I2L && op <= Op::I2S) {
        const auto i = number - static_cast<int>(Op::I2L);
        constexpr std::string_view targets = "JFD" "IFD" "IJD" "IJF" "BCS";
        const std::string target(1, targets[i]);
        const std::string from(1, i < 12 ? "IJFD"[i / 3] : 'I');
        auto v = as(take(), from);
        return push({"(" + javaType(target) + ") " + v.at(Unary), target, Unary});
    }
    if (op >= Op::LCMP && op <= Op::DCMPG) {
        const auto type = op == Op::LCMP ? "J" : op <= Op::FCMPG ? "F" : "D";
        auto right = as(take(), type);
        auto left = as(take(), type);
        if (op == Op::LCMP) return push({"java.lang.Long.compare(" + left.text + ", " + right.text + ")", "I"});
        flush();
        freeze(left);
        freeze(right);
        // Both signed zeroes compare equal. When either input is NaN, every
        // Java relational test here is false, selecting the opcode's last arm.
        const bool less = op == Op::FCMPL || op == Op::DCMPL;
        return push({left.text + (less ? " > " : " < ") + right.text + (less ? " ? 1 : " : " ? -1 : ") +
            left.text + " == " + right.text + (less ? " ? 0 : -1" : " ? 0 : 1"), "I", Ternary});
    }
    const bool shift = op >= Op::ISHL;
    const auto i = number - static_cast<int>(shift ? Op::ISHL : Op::IADD);
    const std::string type(1, shift ? "IJ"[i % 2] : "IJFD"[i % 4]);
    constexpr const char* numeric[] = {"+", "-", "*", "/", "%"};
    constexpr const char* bitwise[] = {"<<", ">>", ">>>", "&", "|", "^"};
    constexpr int levels[] = {Shift, Shift, Shift, And, Or, Xor};
    const auto precedence = shift ? levels[i / 2] : i / 4 < 2 ? Sum : Product;
    const auto symbol = shift ? bitwise[i / 2] : numeric[i / 4];
    auto right = as(take(), shift && i < 6 ? "I" : type);
    auto left = as(take(), type);
    return push({left.at(precedence) + " " + symbol + " " + right.at(precedence + 1), type, precedence});
}

bool Block::shuffle(Op op)
{
    // Reordering deferred expressions or duplicating a call would change effects.
    // A NEW token has no Java value until its matching invokespecial.
    if (op == Op::DUP && !stack.empty() && stack.back().allocation != noPc) {
        stack.push_back(stack.back());
        return true;
    }
    flush();
    if (!ok) return false;
    if (op == Op::SWAP) {
        if (stack.size() < 2 || wide(stack.back().type) || wide(stack[stack.size() - 2].type)) return false;
        std::iter_swap(stack.end() - 1, stack.end() - 2);
        return true;
    }
    auto group = [&](int words) {
        std::vector<Value> values;
        while (words > 0 && ok) {
            auto v = take();
            words -= wide(v.type) ? 2 : 1;
            values.push_back(std::move(v));
        }
        if (words) ok = false;
        std::reverse(values.begin(), values.end());
        return values;
    };
    if (op == Op::POP || op == Op::POP2) {
        group(op == Op::POP ? 1 : 2);
        return ok;
    }
    const auto i = static_cast<int>(op) - static_cast<int>(Op::DUP);
    auto top = group(i / 3 + 1);
    auto lower = group(i % 3);
    for (const auto* part : {&top, &lower, &top}) stack.insert(stack.end(), part->begin(), part->end());
    return ok;
}
bool Block::array(const Insn& in)
{
    const auto op = in.op;
    if (op == Op::NEWARRAY || op == Op::ANEWARRAY || op == Op::MULTIANEWARRAY) {
        std::string type;
        int dims = 1;
        if (op == Op::NEWARRAY) {
            if (in.a < 4 || in.a > 11) return false;
            type = std::string("[") + "ZCFDBSIJ"[in.a - 4];
        } else {
            type = descriptor(method.session.classOf(in));
            if (type.empty()) return false;
            if (op == Op::ANEWARRAY) type.insert(type.begin(), '[');
            else dims = in.a;
        }
        const auto rank = type.find_first_not_of('[');
        if (rank == std::string::npos || dims <= 0 || static_cast<ca::usize>(dims) > rank) return false;
        std::vector<std::string> sizes(dims);
        for (int i = dims; i-- > 0;) sizes[i] = as(take(), "I").text;
        auto text = "new " + javaType(type.substr(rank));
        for (const auto& size : sizes) text += "[" + size + "]";
        for (auto d = static_cast<ca::usize>(dims); d < rank; ++d) text += "[]";
        // An allocation used as an array receiver needs parentheses, e.g. (new int[n])[0].
        return push({std::move(text), type, Unary});
    }
    if (op == Op::ARRAYLENGTH) {
        auto a = take('A');
        if (a.type.empty() || a.type.front() != '[')
            return push({"java.lang.reflect.Array.getLength(" + a.text + ")", "I"});
        return push({a.at(Primary) + ".length", "I"});
    }
    const bool store = op >= Op::IASTORE && op <= Op::SASTORE;
    const auto i = static_cast<int>(op) - static_cast<int>(store ? Op::IASTORE : Op::IALOAD);
    std::string element(1, "IJFDABCS"[i]);
    Value value;
    if (store) value = take();
    auto index = as(take(), "I");
    auto a = take('A');
    if (!ok) return false;
    if (element == "A") {
        // AASTORE performs its own runtime ArrayStoreException check. Inserting
        // a checkcast to the array's static component type would change it to CCE.
        if (!store && a.type.size() > 1 && a.type[0] == '[' && family(a.type.substr(1)) == 'A')
            element = a.type.substr(1);
        else
            element = objectType;
    }
    if (element == "B") {
        if (a.type == "[Z") element = "Z";
        else if (a.type != "[B") return false;
    }
    auto access = as(std::move(a), "[" + element).at(Primary) + "[" + index.text + "]";
    if (store) return statement(access + " = " + as(std::move(value), element).text + ";");
    return push({std::move(access), element});
}

bool Block::field(const Insn& in)
{
    ClassSession::MemberSem member;
    if (!method.session.memberOf(in, member) || member.kind != ClassSession::MemberSem::Kind::Field ||
        member.owner.empty() || javaType(member.desc).empty()) return false;
    const bool store = in.op == Op::PUTSTATIC || in.op == Op::PUTFIELD;
    Value v;
    if (store) v = as(take(), std::string(member.desc));
    auto receiver = javaClass(member.owner);
    if (in.op == Op::PUTFIELD || in.op == Op::GETFIELD)
        receiver = as(take('A'), descriptor(member.owner)).at(Primary);
    const auto target = receiver + "." + javaIdentifier(member.name);
    return store ? statement(target + " = " + v.text + ";") : push({target, std::string(member.desc)});
}

bool Block::call(const Insn& in)
{
    ClassSession::MemberSem member;
    if (!method.session.memberOf(in, member)) return false;
    const auto parsed = jbc::type::parseMethodDescriptor(member.desc);
    if (parsed.is_err()) return false;
    const auto& sig = parsed.unwrap();
    std::vector<Value> actual(sig.params.size());
    for (ca::usize i = actual.size(); i-- > 0;) actual[i] = as(take(), typeDescriptor(sig.params[i]));
    if (!ok) return false;
    const auto op = in.op;
    const bool dynamic = op == Op::INVOKEDYNAMIC;
    if (dynamic) {
        // StringConcatFactory evaluates *all* arguments before converting any
        // to text. Materialize them in order before emitting StringBuilder.append.
        flush();
        std::vector<std::string> args;
        for (auto& v : actual) {
            freeze(v);
            args.push_back(v.text);
        }
        return push({stringConcatExpression(method.session, in, args), "Ljava/lang/String;"});
    }

    std::string args;
    for (const auto& v : actual) {
        if (!args.empty()) args += ", ";
        args += v.text;
    }
    if (member.owner.empty() || member.name.empty()) return false;
    auto receiver = op == Op::INVOKESTATIC ? Value{} : take('A');
    if (member.name == "<init>") {
        if (op != Op::INVOKESPECIAL || !sig.ret_void) return false;
        if (receiver.allocation == noPc) {
            // An explicit this()/super() is legal as a Java constructor's first
            // statement. Keep argument expressions in their original order;
            // a local write or spilled operand preceding the call needs another
            // representation, as does an exception region covering the chain.
            if (receiver.text != "this" || block.pc != method.chainEntry ||
                !block.statements.empty() || !stack.empty() || !method.source.constructorCall.empty()) return false;
            for (const auto& e : method.code.exc) {
                if (method.pc(e.start) <= in.srcPc && in.srcPc < method.pc(e.end)) return false;
            }
            for (const auto& [key, local] : method.locals) {
                if (local.name.compare(0, 6, "$local") == 0 && args.find(local.name) != std::string::npos)
                    return false;
            }
            const auto& unit = method.session.unit();
            const bool self = member.owner == method.owner;
            if (!self && member.owner != unit.symbols().str(unit.superClass)) return false;
            method.source.constructorCall = std::string(self ? "this(" : "super(") + args + ");";
            return true;
        }
        if (receiver.type != descriptor(member.owner)) return false;
        Value created{"new " + javaClass(member.owner) + "(" + args + ")", receiver.type};
        // Keep only a single survivor immediately underneath the consumed
        // receiver and arguments (the normal new/dup/.../invokespecial shape).
        if (stack.empty() || stack.back().allocation != receiver.allocation)
            return statement(created.text + ";");
        stack.back() = std::move(created);
        return ok;
    }
    if (member.name.front() == '<' || member.owner == "java/lang/invoke/VarHandle" ||
        (member.owner == "java/lang/invoke/MethodHandle" && member.name.substr(0, 6) == "invoke")) return false;
    std::string target;
    if (op == Op::INVOKESTATIC) target = javaClass(member.owner);
    else if (op == Op::INVOKESPECIAL && receiver.text == "this" &&
             member.owner == method.session.unit().symbols().str(method.session.unit().superClass)) {
        target = "super";
    } else {
        if (op == Op::INVOKESPECIAL) {
            const auto index = method.session.unit().findMethod(member.name, member.desc);
            if (member.owner != method.owner || index == jbc::ir::kNoMethod ||
                (method.session.unit().methods[index].access & 0x000a) != 0x0002) return false;
        }
        target = as(std::move(receiver), descriptor(member.owner)).at(Primary);
    }
    auto expr = target + "." + javaIdentifier(member.name) + "(" + args + ")";
    // javac gives array.clone() a covariant array result, but the JVM
    // declaration returns Object. Preserve the static type at the next call.
    if (member.owner.front() == '[' && member.name == "clone" && member.desc == "()Ljava/lang/Object;")
        return push({"(java.lang.Object) " + expr, objectType, Unary});
    return sig.ret_void ? statement(expr + ";") : push({std::move(expr), typeDescriptor(sig.ret)});
}

bool Block::operation(const Insn& in)
{
    const auto op = in.op;
    if (op == Op::NOP) return true;
    if (op >= Op::ACONST_NULL && op <= Op::LDC2_W) return push(literal(method.session, in));
    if ((op >= Op::ILOAD && op <= Op::ALOAD_3) || (op >= Op::ISTORE && op <= Op::ASTORE_3) || op == Op::IINC)
        return local(in);
    if ((op >= Op::IADD && op <= Op::LXOR) || (op >= Op::I2L && op <= Op::DCMPG)) return arithmetic(op);
    if (op >= Op::POP && op <= Op::SWAP) return shuffle(op);
    if ((op >= Op::IALOAD && op <= Op::SALOAD) || (op >= Op::IASTORE && op <= Op::SASTORE) ||
        op == Op::NEWARRAY || op == Op::ANEWARRAY || op == Op::MULTIANEWARRAY || op == Op::ARRAYLENGTH)
        return array(in);
    if (op >= Op::GETSTATIC && op <= Op::PUTFIELD) return field(in);
    if (op >= Op::INVOKEVIRTUAL && op <= Op::INVOKEDYNAMIC) return call(in);
    if (op == Op::NEW) {
        auto type = descriptor(method.session.classOf(in));
        if (type.empty() || type.front() != 'L') return false;
        return push({"<new>", std::move(type), Primary, false, in.srcPc});
    }
    if (op == Op::CHECKCAST || op == Op::INSTANCEOF) {
        auto v = take('A');
        auto type = descriptor(method.session.classOf(in));
        if (!ok || type.empty() || v.allocation != noPc) return false;
        if (op == Op::CHECKCAST) {
            auto cast = as(std::move(v), type);
            // A discarded cast must still perform its runtime type check.
            cast.stable = false;
            return push(std::move(cast));
        }
        return push({as(std::move(v), objectType).at(Relation) + " instanceof " + javaType(type), "Z", Relation});
    }
    return false;
}

bool Block::transfer(const Insn& in, ca::u32 next)
{
    const auto op = in.op;
    auto& b = block;
    using Exit = SourceBlock::Exit;
    if ((op >= Op::IRETURN && op <= Op::RETURN) || op == Op::ATHROW) {
        b.exit = Exit::Terminal;
        std::string text;
        if (op == Op::RETURN) {
            if (method.ret != "V") return false;
            text = "return;";
        } else if (op == Op::ATHROW) {
            text = "throw $mj$raise(" + as(take(), "Ljava/lang/Throwable;").text + ");";
        } else {
            if (family(method.ret) != "IJFDA"[static_cast<int>(op) - static_cast<int>(Op::IRETURN)]) return false;
            text = "return " + as(take(), method.ret).text + ";";
        }
        return statement(std::move(text));
    }
    b.target = method.pc(in.target);
    if (b.target == noPc) return false;
    if (op == Op::GOTO || op == Op::GOTO_W) {
        b.exit = Exit::Jump;
        return true;
    }
    if (op == Op::TABLESWITCH || op == Op::LOOKUPSWITCH) {
        b.exit = Exit::Switch;
        auto selector = as(take(), "I");
        if (!stack.empty()) { evaluatePending(); freeze(selector); }
        b.condition = selector.text;
        if (op == Op::LOOKUPSWITCH && in.keys.size() != in.targets.size()) return false;
        for (ca::usize i = 0; i < in.targets.size(); ++i) {
            auto pc = method.pc(in.targets[i]);
            if (pc == noPc) return false;
            const auto key = op == Op::LOOKUPSWITCH ? in.keys[i] : static_cast<ca::i32>(static_cast<ca::i64>(in.a) + i);
            b.cases.emplace_back(key, pc);
        }
        return ok;
    }
    b.exit = Exit::Branch;
    b.fallthrough = next;
    constexpr const char* relations[] = {"==", "!=", "<", ">=", ">", "<="};
    Value left, right;
    const char* cmp;
    if (op == Op::IFNULL || op == Op::IFNONNULL) {
        left = take('A');
        cmp = op == Op::IFNULL ? "==" : "!=";
        right = {"null", objectType};
    } else if (op >= Op::IF_ACMPEQ && op <= Op::IF_ACMPNE) {
        right = take('A');
        left = take('A');
        cmp = op == Op::IF_ACMPEQ ? "==" : "!=";
        if (right.type != left.type && right.text != "null" && left.text != "null")
            left = as(std::move(left), objectType);
    } else if (op >= Op::IF_ICMPEQ && op <= Op::IF_ICMPLE) {
        right = as(take(), "I");
        left = as(take(), "I");
        cmp = relations[static_cast<int>(op) - static_cast<int>(Op::IF_ICMPEQ)];
    } else {
        cmp = relations[static_cast<int>(op) - static_cast<int>(Op::IFEQ)];
        left = take('I');
        if (left.type == "Z" && (op == Op::IFEQ || op == Op::IFNE))
            b.condition = op == Op::IFEQ ? "!" + left.at(Unary) : left.text;
        else left = as(std::move(left), "I");
        right = {"0", "I"};
    }
    if (b.condition.empty())
        b.condition = left.at(Relation + 1) + " " + cmp + " " + right.at(Relation + 1);
    if (!stack.empty()) {
        evaluatePending();
        Value test{b.condition, "Z"};
        freeze(test);
        b.condition = test.text;
    }
    return ok && next != noPc;
}

bool Block::spill()
{
    using Exit = SourceBlock::Exit;
    if (block.exit == Exit::Terminal) return ok;
    std::set<ca::u32> successors{block.target};
    if (block.exit == Exit::Branch) successors.insert(block.fallthrough);
    for (const auto& entry : block.cases) successors.insert(entry.second);
    // One typed variable represents a given stack depth across compatible
    // edges. Preserve parallel-copy semantics for cycles such as bytecode SWAP.
    std::vector<std::map<std::string, std::string>> outputs(stack.size());
    std::set<std::string> overwritten;
    for (auto pc : successors) {
        const auto it = method.entries.find(pc);
        if (it == method.entries.end() || method.handlers.count(pc) || it->second.size() != stack.size()) return false;
        for (ca::usize i = 0; i < stack.size(); ++i) {
            const auto& dest = it->second[i];
            if (stack[i].allocation != noPc || family(stack[i].type) != family(dest.type)) return false;
            if (dest.text != stack[i].text) {
                outputs[i].emplace(dest.text, dest.type);
                overwritten.insert(dest.text);
            }
        }
    }
    if (stack.size() > 1) evaluatePending();
    for (auto& v : stack) if (overwritten.count(v.text)) freeze(v);
    for (ca::usize i = 0; i < stack.size(); ++i) {
        if (outputs[i].size() > 1) freeze(stack[i]);
        for (const auto& [name, type] : outputs[i])
            block.statements.push_back(name + " = " + as(stack[i], type).text + ";");
    }
    return ok;
}

bool Block::run(const CodeEditor::Block& raw, ca::usize skip, ca::u32 next)
{
    bool ended = false;
    for (ca::usize i = skip; i < raw.insns.size(); ++i) {
        const auto* in = method.code.dom.peek(raw.insns[i]);
        if (!in || ended) return false;
        const auto op = in->op;
        ended = (op >= Op::IFEQ && op <= Op::GOTO) || op == Op::GOTO_W || op == Op::IFNULL ||
            op == Op::IFNONNULL || op == Op::TABLESWITCH || op == Op::LOOKUPSWITCH ||
            (op >= Op::IRETURN && op <= Op::RETURN) || op == Op::ATHROW;
        if (!(ended ? transfer(*in, next) : operation(*in)) || !ok) return false;
    }
    if (!ended) {
        block.exit = SourceBlock::Exit::Jump;
        block.target = next;
    }
    return spill();
}

/// Only assignable information shared by both incoming references is available
/// without a classpath. Additional use-site types are recovered from descriptors.
class ReferenceMerge final : public jbc::analysis::ITypeResolver
{
    ca::core::Result<VType, jbc::analysis::TypeMergeError> merge(VType a, VType b) override
    {
        return ca::core::Ok(a.name == b.name ? a : VType::ref("java/lang/Object"));
    }
};

std::string initialValue(const std::string& type)
{
    if (family(type) == 'A') return "null";
    if (type == "Z") return "false";
    return "0";
}

bool prepareLocals(Method& m, bool instance, const jbc::type::MethodDesc& signature,
                   const std::vector<std::string>& names, const std::vector<Frame>& frames)
{
    std::map<LocalKey, Local> params;
    ca::u32 slot = 0;
    if (instance) params[{slot++, 'A'}] = {"this", descriptor(m.owner)};
    for (ca::usize i = 0; i < names.size(); ++i) {
        auto type = typeDescriptor(signature.params[i]);
        params[{slot, family(type)}] = {names[i], type};
        slot += wide(type) ? 2 : 1;
    }
    m.locals = params;

    const auto& order = m.code.dom.order();
    for (ca::usize i = 0; i < order.size(); ++i) {
        if (!frames[i].reachable) continue;
        const auto* in = m.code.dom.peek(order[i]);
        if (!in) return false;
        auto op = asm_sem::explicitLocalOp(in->op);
        if (!(op >= Op::ISTORE && op <= Op::ASTORE) && op != Op::IINC) continue;
        const char kind = op == Op::IINC ? 'I' : "IJFDA"[static_cast<int>(op) - static_cast<int>(Op::ISTORE)];
        const LocalKey key{asm_sem::localOperandSlot(*in), kind};
        auto& local = m.locals[key];
        std::string incoming(1, kind);
        if (kind == 'A') {
            if (frames[i].stack.empty()) return false;
            const auto type = frames[i].stack.back().val;
            if (type.k == VKind::Null && !local.type.empty()) continue;
            incoming = descriptor(type);
            if (family(incoming) != 'A') return false;
        }
        if (local.type.empty()) local.type = incoming;
        if (local.type != incoming || local.name == "this") {
            if (kind == 'A') local.type = objectType;
            else local.type = std::string(1, kind);
            local.name.clear();
        }
    }
    for (auto& [key, v] : m.locals) {
        if (!v.name.empty()) continue;
        v.name = "$local" + std::to_string(key.first) + key.second;
        auto param = params.find(key);
        auto init = param == params.end() ? initialValue(v.type) :
            converted({param->second.name, param->second.type}, v.type).text;
        if (init.empty()) return false;
        m.source.declarations.push_back(javaType(v.type) + " " + v.name + " = " + init + ";");
    }
    return true;
}

bool prepareEntries(Method& m, const std::vector<CodeEditor::Block>& blocks,
                    const std::vector<Frame>& frames)
{
    for (const auto& e : m.code.exc) m.handlers.insert(m.pc(e.handler));
    std::unordered_map<ca::u32, ca::usize> positions;
    const auto& order = m.code.dom.order();
    for (ca::usize i = 0; i < order.size(); ++i) positions.emplace(order[i].slot, i);
    // The same typed depth is one edge variable, even when several branches
    // carry it unchanged through a diamond.
    std::map<std::pair<ca::usize, std::string>, std::string> joins;
    for (const auto& block : blocks) {
        const auto found = positions.find(block.entry.slot);
        if (found == positions.end()) return false;
        const auto& frame = frames[found->second];
        if (!frame.reachable) return false;
        const auto pc = m.code.dom.peek(block.entry)->srcPc;
        const bool handler = m.handlers.count(pc) != 0;
        auto& entry = m.entries[pc];
        for (const auto& row : frame.stack) {
            if (row.bottom) continue;
            const auto type = descriptor(row.val);
            if (type.empty()) return false;
            std::string name = "$caught";
            if (!handler) {
                auto& join = joins[{entry.size(), type}];
                if (join.empty()) {
                    join = "$join" + std::to_string(joins.size() - 1);
                    m.source.declarations.push_back(javaType(type) + " " + join + " = " + initialValue(type) + ";");
                }
                name = join;
            }
            if (handler && type != "Ljava/lang/Throwable;") {
                // The dispatcher catches Throwable and filters in table order.
                // Its Java variable still needs an explicit downcast at the use.
                entry.push_back({"(" + javaType(type) + ") $caught", type, Unary});
            } else {
                entry.push_back({name, type, Primary, false, noPc, true});
            }
        }
        if (handler && (entry.size() != 1 || family(entry[0].type) != 'A')) return false;
    }
    return true;
}

/// Frames are a per-instruction snapshot. Bound their aggregate size using
/// the instruction stream as well as the header (damaged inputs can understate
/// both maxima). Positive stack growth along any simple path is bounded by the
/// sum below. In a verified CFG every cycle has net zero growth.
bool boundedFrames(const Method& m)
{
    const auto& code = m.code;
    const auto count = code.dom.order().size();
    constexpr ca::usize maxFrameRows = 2000000;
    ca::usize growth = 1;   // exceptional entry
    std::set<ca::u32> handlerPcs;
    for (const auto& entry : code.exc) handlerPcs.insert(m.pc(entry.handler));
    for (auto id : code.dom.order()) {
        const auto* in = code.dom.peek(id);
        if (!in) return false;
        const auto local = asm_sem::explicitLocalOp(in->op);
        if ((local >= Op::ILOAD && local <= Op::ALOAD) || (local >= Op::ISTORE && local <= Op::ASTORE) ||
            local == Op::IINC || local == Op::RET) {
            const ca::usize slot = asm_sem::localOperandSlot(*in);
            const ca::usize width = local == Op::LLOAD || local == Op::DLOAD ||
                local == Op::LSTORE || local == Op::DSTORE ? 2 : 1;
            if (slot + width > code.maxLocals) return false;
        }
        // DomainEngine tolerates depth mismatches specifically at handler
        // joins. A normal jump into an exceptional entry needs the raw path.
        if (!handlerPcs.empty()) {
            using Shape = jbc::core::Shape;
            const auto shape = jbc::core::shapeOf(in->op);
            if (shape == Shape::Branch2 || shape == Shape::Branch4 ||
                shape == Shape::TableSwitch || shape == Shape::LookupSwitch) {
                if (handlerPcs.count(m.pc(in->target))) return false;
                for (auto target : in->targets) if (handlerPcs.count(m.pc(target))) return false;
            }
        }
        const auto effect = asm_insn::stackEffectOf(in->op);
        // A descriptor-dependent call or field access produces at most two words.
        growth += effect.push < 0 || effect.pop < 0 ? 2 : std::max(0, effect.push - effect.pop);
    }
    const auto rows = 1 + code.maxLocals + std::max<ca::usize>(growth, code.maxStack) + code.exc.size();
    return count <= maxFrameRows / rows;
}

}   // namespace

std::optional<SourceMethod> translateSource(
    ClassSession& session, ca::usize methodIndex, const CodeUnit& code,
    const std::vector<CodeEditor::Block>& blocks, ca::usize skippedPrefix,
    const std::vector<std::string>& parameterNames)
{
    const auto& unit = session.unit();
    const auto& method = unit.methods[methodIndex];
    const auto& symbols = unit.symbols();
    const jbc::analysis::MethodSig sig{
        (method.access & 8) != 0, symbols.str(method.desc), symbols.str(method.name), symbols.str(unit.thisClass)};
    auto parsed = jbc::type::parseMethodDescriptor(sig.desc);
    if (parsed.is_err() || parsed.unwrap().params.size() != parameterNames.size() || blocks.empty()) return {};
    const auto& signature = parsed.unwrap();
    const auto count = code.dom.order().size();
    Method m{session, code, std::string(sig.thisClass), signature.ret_void ? "V" : typeDescriptor(signature.ret)};
    if (!boundedFrames(m)) return {};
    ReferenceMerge resolver;
    jbc::analysis::StrictDomain domain(session.backing().cp, resolver);
    jbc::analysis::DomainEngine<VType> engine(session.backing().cp, domain);
    const auto analysis = engine.analyze(code, sig);
    if (!analysis.summary.ok || analysis.frames.size() != count) return {};

    if (sig.name == "<init>" && !skippedPrefix) m.chainEntry = code.dom.peek(blocks.front().entry)->srcPc;
    if (!prepareLocals(m, !sig.isStatic, signature, parameterNames, analysis.frames) ||
        !prepareEntries(m, blocks, analysis.frames)) return {};

    for (ca::usize i = 0; i < blocks.size(); ++i) {
        SourceBlock b;
        b.pc = code.dom.peek(blocks[i].entry)->srcPc;
        const auto next = i + 1 == blocks.size() ? noPc : code.dom.peek(blocks[i + 1].entry)->srcPc;
        if (!Block(m, b).run(blocks[i], i == 0 ? skippedPrefix : 0, next)) {
            b = {};
            b.pc = code.dom.peek(blocks[i].entry)->srcPc;
            m.source.failedBlocks.push_back(i);
        }
        m.source.blocks.push_back(std::move(b));
    }
    if (m.chainEntry != noPc && m.source.constructorCall.empty()) return {};
    return std::move(m.source);
}

}   // namespace mjbase::decompile::detail

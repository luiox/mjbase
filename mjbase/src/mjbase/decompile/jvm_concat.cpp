#include "jvm_internal.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jstr/conversion.hpp"
#include "mjbase/asm/classpath/indy.hpp"

namespace mjbase::decompile::detail {
namespace {

using jbc::core::CpTag;
using jbc::ir::ClassSession;
using jbc::ir::Insn;

std::string staticArgument(const ClassSession& session, ca::u32 index)
{
    const auto& cp = session.backing().cp;
    if (!cp.valid(index)) return {};
    const auto tag = cp.at(index).tag;
    switch (tag) {
    case CpTag::Integer:
    case CpTag::Float:
    case CpTag::Long:
    case CpTag::Double:
    case CpTag::String:
        break;
    default:
        // Resolution or conversion of these constants may run at linkage time.
        return {};
    }

    Insn load;
    load.op = jbc::core::cpTagIsWide(tag) ? jbc::core::Op::LDC2_W : jbc::core::Op::LDC;
    load.cp = index;
    ClassSession::ConstSem constant;
    if (!session.constOf(load, constant)) return {};
    return constantExpression(constant);
}

void append(std::string& expression, std::string_view argument)
{
    expression += ".append(";
    expression += argument;
    expression += ')';
}

std::vector<std::string> dynamicArguments(const jbc::type::MethodDesc& signature)
{
    std::vector<std::string> args;
    args.reserve(signature.params.size());
    ca::u32 slot = 0;
    for (const auto& type : signature.params) {
        auto descriptor = typeDescriptor(type);
        // String conversion of an array or another reference uses Object semantics.
        // It must not select StringBuilder.append(char[]) or append(CharSequence).
        if (descriptor != "Ljava/lang/String;" && (descriptor[0] == '[' || descriptor[0] == 'L'))
            descriptor = "Ljava/lang/Object;";
        const auto stack = "$stack[$sp + " + std::to_string(slot) + "]";
        args.push_back(javaValue(stack, descriptor));
        slot += jbc::type::slotWidth(type);
    }
    return args;
}

bool appendRecipe(std::string& expression, std::u16string_view recipe,
                  const std::vector<std::string>& dynamic, const std::vector<std::string>& constants)
{
    ca::usize argumentIndex = 0;
    ca::usize constantIndex = 0;
    ca::usize literalStart = 0;
    for (ca::usize i = 0; i < recipe.size(); ++i) {
        const auto tag = recipe[i];
        if (tag != 1 && tag != 2) continue;

        if (literalStart != i)
            append(expression, javaStringLiteral(recipe.substr(literalStart, i - literalStart)));
        if (tag == 1) {
            if (argumentIndex >= dynamic.size()) return false;
            append(expression, dynamic[argumentIndex++]);
        } else {
            if (constantIndex >= constants.size()) return false;
            append(expression, constants[constantIndex++]);
        }
        literalStart = i + 1;
    }
    if (literalStart < recipe.size())
        append(expression, javaStringLiteral(recipe.substr(literalStart)));
    return argumentIndex == dynamic.size() && constantIndex == constants.size();
}

}   // namespace

bool emitStringConcat(ClassSession& session, const Insn& in, std::string& out, std::string_view indent)
{
    using asm_classpath::BootstrapFamily;
    using asm_classpath::HandleDispatch;
    using jbc::core::BootstrapMethodsAttr;

    asm_classpath::IndyResolution indy;
    if (!asm_classpath::resolveIndyInsn(session, in, indy) ||
        indy.family != BootstrapFamily::StringConcatFactory || indy.name.empty() ||
        indy.bootstrap.dispatch() != HandleDispatch::Static || indy.bootstrap.isInterface) return false;

    constexpr std::string_view plainType = "(Ljava/lang/invoke/MethodHandles$Lookup;"
        "Ljava/lang/String;Ljava/lang/invoke/MethodType;)Ljava/lang/invoke/CallSite;";
    constexpr std::string_view recipeType = "(Ljava/lang/invoke/MethodHandles$Lookup;"
        "Ljava/lang/String;Ljava/lang/invoke/MethodType;Ljava/lang/String;[Ljava/lang/Object;)"
        "Ljava/lang/invoke/CallSite;";
    const bool plain = indy.bootstrap.name == "makeConcat" && indy.bootstrap.desc == plainType;
    const bool withRecipe = indy.bootstrap.name == "makeConcatWithConstants"
        && indy.bootstrap.desc == recipeType;
    if (!plain && !withRecipe) return false;

    auto parsed = jbc::type::parseMethodDescriptor(indy.desc);
    if (parsed.is_err()) return false;
    const auto signature = std::move(parsed).unwrap();
    const auto words = jbc::type::paramSlotCount(signature);
    if (signature.ret_void || typeDescriptor(signature.ret) != "Ljava/lang/String;" || words > 200)
        return false;

    auto& file = session.backing();
    const auto& cp = file.cp;
    auto* slot = file.findClassAttr("BootstrapMethods");
    if (!slot) return false;
    auto decoded = file.decodeAttr(*slot);
    if (decoded.is_err()) return false;
    const auto* table = ca::core::tag_cast::dyn_cast<BootstrapMethodsAttr>(decoded.unwrap());
    const auto bootstrapIndex = cp.at(in.cp).a;
    if (!table || bootstrapIndex >= table->entries.size()) return false;

    const auto& staticArgs = table->entries[bootstrapIndex].args;
    const auto dynamic = dynamicArguments(signature);
    std::string expression = "new java.lang.StringBuilder()";
    if (plain) {
        if (!staticArgs.empty()) return false;
        for (const auto& argument : dynamic) append(expression, argument);
    } else {
        if (staticArgs.empty() || !cp.valid(staticArgs.front())) return false;
        const auto& recipe = cp.at(staticArgs.front());
        if (recipe.tag != CpTag::String || !cp.valid(recipe.a) || cp.at(recipe.a).tag != CpTag::Utf8)
            return false;
        auto text = jstr::mutf8_to_utf16(jstr::MUtf8StringRef(cp.utf8Of(recipe.a)));
        if (text.is_err()) return false;

        std::vector<std::string> constants;
        constants.reserve(staticArgs.size() - 1);
        for (ca::usize i = 1; i < staticArgs.size(); ++i) {
            auto value = staticArgument(session, staticArgs[i]);
            if (value.empty()) return false;
            constants.push_back(std::move(value));
        }
        if (!appendRecipe(expression, text.unwrap(), dynamic, constants)) return false;
    }

    if (words != 0) {
        out.append(indent);
        out += "$sp -= " + std::to_string(words) + ";\n";
    }
    out.append(indent);
    out += "$stack[$sp] = " + expression + ".toString();\n";
    out.append(indent);
    out += "$sp += 1;\n";
    return true;
}

}   // namespace mjbase::decompile::detail

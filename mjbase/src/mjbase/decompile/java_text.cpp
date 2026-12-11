#include "jvm_internal.hpp"

#include <algorithm>
#include <array>

namespace mjbase::decompile::detail {
namespace {

constexpr std::string_view kPrimitiveDescriptors = "BCDFIJSZ";
constexpr std::array<std::string_view, 8> kPrimitiveTypes = {
    "byte", "char", "double", "float", "int", "long", "short", "boolean"
};

bool identifierStart(unsigned char byte)
{
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
        || byte == '_' || byte == '$';
}

bool identifierPart(unsigned char byte)
{
    return identifierStart(byte) || (byte >= '0' && byte <= '9');
}

}   // namespace

std::string javaIdentifier(std::string_view name)
{
    static constexpr std::string_view reserved =
        " abstract assert boolean break byte case catch char class const continue default do "
        "double else enum extends false final finally float for goto if implements import instanceof "
        "int interface long module native new null open opens package private protected provides "
        "public record requires return sealed short static strictfp super switch synchronized this "
        "throw throws to transient transitive true try uses var void volatile while with yield _ ";
    if (!name.empty() && name.substr(0, 4) != "$mj$" && identifierStart(name.front()) &&
        std::all_of(name.begin(), name.end(), identifierPart) &&
        reserved.find(" " + std::string(name) + " ") == std::string_view::npos)
        return std::string(name);

    constexpr char hex[] = "0123456789abcdef";
    std::string result = "$mj$id";
    for (const unsigned char byte : name) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string javaClass(std::string_view name)
{
    if (name.empty()) return {};
    if (name.front() == '[') return javaType(name);

    std::string text;
    for (auto separator = name.find('/'); separator != std::string_view::npos;
         separator = name.find('/')) {
        text += javaIdentifier(name.substr(0, separator));
        text += '.';
        name.remove_prefix(separator + 1);
    }
    return text + javaIdentifier(name);
}

std::string typeDescriptor(const jbc::type::TypeDesc& type)
{
    std::string text(type.array_dims, '[');
    if (type.kind == jbc::type::TypeDesc::Kind::Class) {
        text += 'L';
        text += type.class_name;
        text += ';';
    } else {
        text += kPrimitiveDescriptors[static_cast<ca::usize>(type.primitive)];
    }
    return text;
}

std::string javaType(std::string_view descriptor)
{
    if (descriptor == "V") return "void";
    auto parsed = jbc::type::parseFieldType(descriptor);
    if (parsed.is_err()) return {};
    const auto type = parsed.unwrap();
    std::string text = type.kind == jbc::type::TypeDesc::Kind::Class
                           ? javaClass(type.class_name)
                           : std::string(kPrimitiveTypes[static_cast<ca::usize>(type.primitive)]);
    for (ca::u32 index = 0; index < type.array_dims; ++index) text += "[]";
    return text;
}

std::string slotValue(std::string_view expression, std::string_view descriptor)
{
    if (descriptor == "Z") return "(" + std::string(expression) + " ? 1 : 0)";
    if (descriptor == "B" || descriptor == "C" || descriptor == "S")
        return "(int)(" + std::string(expression) + ")";
    return std::string(expression);
}

std::string javaValue(std::string_view expression, std::string_view descriptor)
{
    const std::string value(expression);
    if (descriptor == "Z") return "(((java.lang.Integer)(" + value + ") & 1) != 0)";
    if (descriptor == "B" || descriptor == "C" || descriptor == "S")
        return "((" + javaType(descriptor) + ")(int)(java.lang.Integer)(" + value + "))";
    if (descriptor == "I") return "((int)(java.lang.Integer)(" + value + "))";
    if (descriptor == "J") return "((long)(java.lang.Long)(" + value + "))";
    if (descriptor == "F") return "((float)(java.lang.Float)(" + value + "))";
    if (descriptor == "D") return "((double)(java.lang.Double)(" + value + "))";
    return "((" + javaType(descriptor) + ")(" + value + "))";
}

}   // namespace mjbase::decompile::detail

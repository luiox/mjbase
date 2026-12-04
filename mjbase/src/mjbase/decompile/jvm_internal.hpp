#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "jbc/ir/units.hpp"
#include "jbc/type/descriptor.hpp"

namespace mjbase::decompile::detail {

std::string javaIdentifier(std::string_view name);
std::string javaClass(std::string_view internalName);
std::string javaType(std::string_view descriptor);
std::string typeDescriptor(const jbc::type::TypeDesc& type);
std::string slotValue(std::string_view expression, std::string_view descriptor);
std::string javaValue(std::string_view expression, std::string_view descriptor);
std::string constantExpression(jbc::ir::ClassSession::ConstSem constant);
std::string javaStringLiteral(std::u16string_view text);

/// Arguments are evaluated JVM values, ordered and typed by the call-site descriptor.
std::string stringConcatExpression(jbc::ir::ClassSession& session, const jbc::ir::Insn& instruction,
                                   const std::vector<std::string>& arguments);

bool emitStringConcat(jbc::ir::ClassSession& session, const jbc::ir::Insn& instruction,
                      std::string& out, std::string_view indent);

bool emitOperation(jbc::ir::ClassSession& session, const jbc::ir::Insn& instruction,
                   std::string& out, std::string_view indent, ca::usize localCount,
                   std::string_view owner);
ca::usize emitNewObject(jbc::ir::ClassSession& session, const jbc::ir::CodeDom& dom,
                        const std::vector<jbc::ir::InsnId>& instructions, ca::usize start,
                        std::string& out, std::string_view indent, ca::usize localCount);

}   // namespace mjbase::decompile::detail

#pragma once

#include <string>

#include "jbc/core/class_file.hpp"

namespace mjbase::decompile::detail {

/// Recover qualified external member-class names recorded in the input classfile.
void qualifyMemberClasses(std::string& java, jbc::core::ClassFile& file);

}   // namespace mjbase::decompile::detail

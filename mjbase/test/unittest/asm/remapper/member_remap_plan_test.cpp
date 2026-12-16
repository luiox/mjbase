/// @file        member_remap_plan_test.cpp
/// @brief       asm/remapper 模块测试：计划/类改写器/资源改写器/映射门面。
///
/// 夹具用 class_bytes_builder.hpp 受控装配字节并经 libjbc 会话往返；断言面是
/// writeClass → readClass 的产物字节。另含 MappingRemapper 用例。
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jbc/core/attr_codec.hpp"
#include "jbc/core/attribute.hpp"
#include "jbc/core/class_file.hpp"
#include "jbc/core/constant_pool.hpp"
#include "jbc/core/reader.hpp"
#include "jbc/core/writer.hpp"
#include "jbc/ir/units.hpp"
#include "jbc/type/signature.hpp"

#include "mjbase/asm/analyzer/alias_analysis.hpp"
#include "mjbase/asm/remapper/mapping_remapper.hpp"
#include "mjbase/asm/remapper/member_remap_plan.hpp"
#include "mjbase/asm/remapper/member_remapper.hpp"
#include "mjbase/asm/remapper/resource_remapper.hpp"
#include "mjbase/jar/manifest.hpp"
#include "mjbase/model/resource_container.hpp"
#include "mjbase/model/resource_model.hpp"

#include "class_bytes_builder.hpp"

namespace {

namespace test = mjbase::asm_remapper::test_support;
using test::ClassBytesBuilder;

using jbc::core::ClassFile;
using jbc::core::MemberInfo;
using Bytes = std::vector<ca::u8>;

using mjbase::asm_remapper::FieldRemapRule;
using mjbase::asm_remapper::MappingRemapper;
using mjbase::asm_remapper::MemberRemapPlan;
using mjbase::asm_remapper::MethodRemapRule;
using mjbase::asm_remapper::RemapPolicy;
using mjbase::asm_remapper::RemapError;

// ---------------------------------------------------------------------------
// 样板助手：会话开字节 / 写回 / 重解析 / CP 读取 / 指令定位。
// ---------------------------------------------------------------------------

/// @brief 字节 → 会话；失败即本用例失败（返回空指针，用例自行 ASSERT）。
std::shared_ptr<jbc::ir::ClassSession> openSession(const Bytes& bytes)
{
    auto r = jbc::ir::makeSessionFromBytes(jbc::core::ByteView(bytes));
    if (r.is_err()) {
        ADD_FAILURE() << "makeSessionFromBytes failed";
        return nullptr;
    }
    return std::move(r).unwrap();
}

/// @brief 字节 → 独立 ClassFile（测试断言只读解析产物）。
std::unique_ptr<ClassFile> parseClass(const Bytes& bytes)
{
    auto r = jbc::core::readClass(jbc::core::ByteView(bytes));
    if (r.is_err()) {
        ADD_FAILURE() << "readClass failed";
        return nullptr;
    }
    return std::move(r).unwrap().file;
}

/// @brief 会话 backing 写回字节（失败即用例失败，返回空字节）。
Bytes writeClassOf(jbc::ir::ClassSession& session)
{
    auto r = jbc::core::writeClass(session.backing());
    if (r.is_err()) {
        ADD_FAILURE() << "writeClass failed";
        return {};
    }
    return std::move(r).unwrap();
}

/// @brief 应用计划并把产物字节重解析成只读 ClassFile；任一步失败返回空。
std::unique_ptr<ClassFile> applyAndReparse(jbc::ir::ClassSession&                     session,
                                           const mjbase::asm_remapper::MemberRemapPlan& plan,
                                           const RemapPolicy&                           policy)
{
    auto applied = mjbase::asm_remapper::applyMemberRemapPlan(session, plan, policy);
    if (applied.is_err()) {
        ADD_FAILURE() << "applyMemberRemapPlan err "
                      << mjbase::asm_remapper::to_string(std::move(applied).unwrap_err());
        return nullptr;
    }
    Bytes out = writeClassOf(session);
    if (out.empty()) return nullptr;
    return parseClass(out);
}

std::string utf8TextOf(const ClassFile& cf, ca::u32 index)
{
    return std::string(cf.cp.utf8Of(index));
}

/// @brief 字面文本 → 字节（资源面夹具用）。
Bytes toBytes(const char* text)
{
    return Bytes(text, text + std::strlen(text));
}

/// @brief CP Class 条目 → 内部名；非 Class/越界返回空串。
std::string classTextOf(const ClassFile& cf, ca::u32 index)
{
    if (!cf.cp.valid(index)) return {};
    const auto& entry = cf.cp.at(index);
    if (entry.tag != jbc::core::CpTag::Class) return {};
    return utf8TextOf(cf, entry.a);
}

/// @brief 成员引用三段（owner/name/desc）；非引用条目 ok=false。
struct MemberRefText
{
    std::string owner;
    std::string name;
    std::string desc;
    bool        ok = false;
};

MemberRefText memberRefOf(const ClassFile& cf, ca::u32 index)
{
    MemberRefText text;
    if (!cf.cp.valid(index)) return text;
    const auto& entry = cf.cp.at(index);
    if (entry.tag != jbc::core::CpTag::Fieldref && entry.tag != jbc::core::CpTag::Methodref &&
        entry.tag != jbc::core::CpTag::InterfaceMethodref) {
        return text;
    }
    if (!cf.cp.valid(entry.b)) return text;
    const auto& nat = cf.cp.at(entry.b);
    text.owner      = classTextOf(cf, entry.a);
    text.name       = utf8TextOf(cf, nat.a);
    text.desc       = utf8TextOf(cf, nat.b);
    text.ok         = true;
    return text;
}

MemberInfo* methodOf(ClassFile& cf, std::string_view name)
{
    for (MemberInfo& m : cf.methods) {
        if (cf.cp.utf8Of(m.nameCp) == name) return &m;
    }
    return nullptr;
}

MemberInfo* fieldOf(ClassFile& cf, std::string_view name)
{
    for (MemberInfo& m : cf.fields) {
        if (cf.cp.utf8Of(m.nameCp) == name) return &m;
    }
    return nullptr;
}

/// @brief 属性槽按名字定位（比较名字字节；fresh 解析的 cf 直接可变）。
const jbc::core::AttrSlot* slotOf(const ClassFile&                        cf,
                                  const std::vector<jbc::core::AttrSlot>& attrs,
                                  std::string_view                        name)
{
    for (const jbc::core::AttrSlot& slot : attrs) {
        if (cf.cp.utf8Equals(slot.nameCp, name)) return &slot;
    }
    return nullptr;
}

/// @brief 解码注解属性槽（RuntimeVisible/InvisibleAnnotations）。
const jbc::core::AnnotationsAttr* annotationsOf(ClassFile& cf, const jbc::core::AttrSlot& slot)
{
    if (!slot.decoded()) {
        if (cf.decodeAttr(const_cast<jbc::core::AttrSlot&>(slot)).is_err()) return nullptr;
    }
    return ca::core::tag_cast::cast<const jbc::core::AnnotationsAttr>(slot.peek());
}

/// @brief 注解列表首个注解的类型描述符；无注解返回空。
std::string annotationTypeText(ClassFile& cf, const jbc::core::AttrSlot& slot)
{
    const jbc::core::AnnotationsAttr* body = annotationsOf(cf, slot);
    if (body == nullptr || body->annos.empty()) return {};
    return utf8TextOf(cf, body->annos[0].typeCp);
}

/// @brief 注解首元素的 'c' 载荷文本；无注解/无元素返回空。
std::string annotationElementText(ClassFile& cf, const jbc::core::AttrSlot& slot)
{
    const jbc::core::AnnotationsAttr* body = annotationsOf(cf, slot);
    if (body == nullptr || body->annos.empty() || body->annos[0].values.empty()) return {};
    return utf8TextOf(cf, body->annos[0].values[0].second.cp);
}

/// @brief 解码 TypeAnnotations 槽（Runtime{Visible,Invisible}TypeAnnotations）。
const jbc::core::TypeAnnotationsAttr* typeAnnotationsOf(ClassFile&                 cf,
                                                        const jbc::core::AttrSlot& slot)
{
    if (!slot.decoded()) {
        if (cf.decodeAttr(const_cast<jbc::core::AttrSlot&>(slot)).is_err()) return nullptr;
    }
    return ca::core::tag_cast::cast<const jbc::core::TypeAnnotationsAttr>(slot.peek());
}

/// @brief 解码 ParameterAnnotations 槽（Runtime{Visible,Invisible}Parameter-
///        Annotations）。
const jbc::core::ParameterAnnotationsAttr* parameterAnnotationsOf(
    ClassFile& cf, const jbc::core::AttrSlot& slot)
{
    if (!slot.decoded()) {
        if (cf.decodeAttr(const_cast<jbc::core::AttrSlot&>(slot)).is_err()) return nullptr;
    }
    return ca::core::tag_cast::cast<const jbc::core::ParameterAnnotationsAttr>(slot.peek());
}

/// @brief 解码 AnnotationDefault 槽。
const jbc::core::AnnotationDefaultAttr* annotationDefaultOf(ClassFile&                 cf,
                                                            const jbc::core::AttrSlot& slot)
{
    if (!slot.decoded()) {
        if (cf.decodeAttr(const_cast<jbc::core::AttrSlot&>(slot)).is_err()) return nullptr;
    }
    return ca::core::tag_cast::cast<const jbc::core::AnnotationDefaultAttr>(slot.peek());
}

/// @brief 解码属性槽并按 tag_cast 取 typed SignatureAttr；不匹配返回空。
const jbc::core::SignatureAttr* signatureAttrOf(ClassFile&         cf,
                                                const jbc::core::AttrSlot& slot)
{
    if (!slot.decoded()) {
        if (cf.decodeAttr(const_cast<jbc::core::AttrSlot&>(slot)).is_err()) return nullptr;
    }
    return ca::core::tag_cast::cast<const jbc::core::SignatureAttr>(slot.peek());
}

/// @brief Signature 属性文本（typed SignatureAttr）；无该属性返回空。
std::string signatureOf(ClassFile& cf, std::vector<jbc::core::AttrSlot>& attrs)
{
    const jbc::core::AttrSlot* slot = slotOf(cf, attrs, "Signature");
    if (slot == nullptr) return {};
    const jbc::core::SignatureAttr* attr = signatureAttrOf(cf, *slot);
    if (attr == nullptr) return {};
    return utf8TextOf(cf, attr->signatureCp);
}

/// @brief Exceptions 属性的异常类内部名列表；无该属性返回空。
///
/// typed ExceptionsAttr 体经公开解码入口读出（不依赖
/// decodeAttr 的分派形态）。
std::vector<std::string> exceptionsOf(ClassFile& cf, MemberInfo& member)
{
    std::vector<std::string>          names;
    const jbc::core::AttrSlot* slot = slotOf(cf, member.attrs, "Exceptions");
    if (slot == nullptr) return names;
    auto d = decodeExceptionsBody(cf, *slot);
    if (d.is_err()) return names;
    const auto body = std::move(d).unwrap();
    const auto& exc = static_cast<const jbc::core::ExceptionsAttr&>(*body);
    names.reserve(exc.exceptionCps.size());
    for (const ca::u32 classCp : exc.exceptionCps) {
        names.push_back(classTextOf(cf, classCp));
    }
    return names;
}

/// @brief 解码 Code 属性（含嵌套属性一并解码）；无 Code 返回空。
const jbc::core::CodeAttr* codeOf(ClassFile& cf, MemberInfo& member)
{
    jbc::core::AttrSlot* slot =
        const_cast<jbc::core::AttrSlot*>(slotOf(cf, member.attrs, "Code"));
    if (slot == nullptr) return nullptr;
    if (!slot->decoded()) {
        if (cf.decodeAttr(*slot).is_err()) return nullptr;
    }
    const auto* code = ca::core::tag_cast::cast<const jbc::core::CodeAttr>(slot->peek());
    if (code == nullptr) return nullptr;
    for (jbc::core::AttrSlot& nested : const_cast<jbc::core::CodeAttr*>(code)->attrs) {
        if (!nested.decoded()) {
            (void)cf.decodeAttr(nested);
        }
    }
    return code;
}

/// @brief 方法体内 LVT/LVTT 行（二者合并列出；行含属性名归属）。
struct LvtRowText
{
    std::string attrName;
    std::string name;
    std::string desc;
    ca::u32     slot = 0;
};

std::vector<LvtRowText> localVariablesOf(ClassFile& cf, const jbc::core::CodeAttr& code)
{
    std::vector<LvtRowText> rows;
    for (const jbc::core::AttrSlot& slot : code.attrs) {
        const std::string_view attrName = cf.cp.utf8Of(slot.nameCp);
        if (attrName != "LocalVariableTable" && attrName != "LocalVariableTypeTable") continue;
        const auto* body = ca::core::tag_cast::cast<const jbc::core::LocalVariableTableAttr>(slot.peek());
        if (body == nullptr) continue;
        for (const jbc::core::LocalVariableTableAttr::Row& row : body->rows) {
            rows.push_back(LvtRowText{std::string(attrName), utf8TextOf(cf, row.nameCp),
                                      utf8TextOf(cf, row.descCp), row.slot});
        }
    }
    return rows;
}

/// @brief 提升指定方法体（按名定位），返回 CodeUnit；无方法/失败返回空。
const jbc::ir::CodeUnit* promoteCodeOf(jbc::ir::ClassSession& session, std::string_view name)
{
    auto& unit = session.unit();
    for (ca::usize i = 0; i < unit.methods.size(); ++i) {
        if (unit.symbols().str(unit.methods[i].name) != name) continue;
        auto r = jbc::ir::promoteMethod(session, i);
        if (r.is_err()) {
            ADD_FAILURE() << "promoteMethod failed for " << name;
            return nullptr;
        }
        return &*std::move(r).unwrap();
    }
    ADD_FAILURE() << "method not found: " << name;
    return nullptr;
}

const jbc::ir::Insn* insnAt(jbc::ir::ClassSession& session, std::string_view method, ca::usize pos)
{
    const jbc::ir::CodeUnit* code = promoteCodeOf(session, method);
    if (code == nullptr) return nullptr;
    const std::vector<jbc::ir::InsnId>& order = code->dom.order();
    if (pos >= order.size()) {
        ADD_FAILURE() << "insn index out of range: " << pos;
        return nullptr;
    }
    return code->dom.peek(order[pos]);
}

/// @brief 方法体内 LDC 字符串常量全量收集（反射面断言用「改名后不再出现」）。
std::vector<std::string> ldcStringsOf(jbc::ir::ClassSession& session, std::string_view method)
{
    std::vector<std::string>      strings;
    const jbc::ir::CodeUnit* code = promoteCodeOf(session, method);
    if (code == nullptr) return strings;
    for (const jbc::ir::InsnId id : code->dom.order()) {
        const jbc::ir::Insn* insn = code->dom.peek(id);
        if (insn == nullptr || insn->op != jbc::core::Op::LDC) continue;
        if (!session.backing().cp.valid(insn->cp)) continue;
        const auto& entry = session.backing().cp.at(insn->cp);
        if (entry.tag == jbc::core::CpTag::String) {
            strings.push_back(utf8TextOf(session.backing(), entry.a));
        }
    }
    return strings;
}

bool contains(const std::vector<std::string>& values, std::string_view value)
{
    for (const std::string& v : values) {
        if (v == value) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 共享夹具装配器。
// ---------------------------------------------------------------------------

/// @brief buildRemapClass：OldOwner 族 + 反射字符串 + 注解/签名三面。
///        字段 oldField、方法 oldMethod/use；use 体覆盖 invoke/getfield/
///        NEW/ANEWARRAY/MULTIANEWARRAY/ldc 字符串。
Bytes buildRemapClass()
{
    ClassBytesBuilder b("OldOwner");
    b.setSuper("OldIface");
    b.setInterfaces({"OldMarker"});
    b.setClassSignature("Ljava/lang/Object;LOldGeneric;");
    test::AnnotationSpec anno;
    anno.type = "LOldAnno;";
    b.addClassAnnotation(anno);

    test::FieldSpec field;
    field.access    = 0x0001;   // public
    field.name      = "oldField";
    field.desc      = "LOldType;";
    field.signature = "LOldGeneric;";
    b.addField(field);

    test::MethodSpec oldMethod;
    oldMethod.access    = 0x0009;   // public static
    oldMethod.name      = "oldMethod";
    oldMethod.desc      = "(LOldType;)LOldType;";
    oldMethod.signature = "LOldGeneric;";
    oldMethod.emit      = [](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.op(jbc::core::Op::ARETURN);
    };

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "(LOldType;)LOldType;";
    use.signature = "()LOldMethodGeneric;";
    use.maxStack  = 3;
    use.maxLocals = 1;
    use.emit      = [](test::CodeEmit& e) {
        e.ldcstring("pkg.OldReflect");
        e.invoke(jbc::core::Op::INVOKESTATIC, "java/lang/Class", "forName",
                 "(Ljava/lang/String;)Ljava/lang/Class;");
        e.op(jbc::core::Op::POP);
        e.ldcstring("pkg.OldNoise");
        e.op(jbc::core::Op::POP);
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.invoke(jbc::core::Op::INVOKESTATIC, "OldOwner", "oldMethod",
                 "(LOldType;)LOldType;");
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.fieldInsn(jbc::core::Op::GETFIELD, "OldOwner", "oldField", "LOldType;");
        e.op(jbc::core::Op::POP);
        e.typeInsn(jbc::core::Op::NEW, "OldType");
        e.op(jbc::core::Op::POP);
        e.i32const(1);
        e.typeInsn(jbc::core::Op::ANEWARRAY, "OldType");
        e.op(jbc::core::Op::POP);
        e.i32const(1);
        e.i32const(1);
        e.multiANewArray("[[LOldType;", 2);
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::ARETURN);
    };
    return b.assemble({oldMethod, use});
}

/// @brief 夹具：类常量/方法句柄/invokedynamic/condy/SMT 全帧。
Bytes buildTypeHandleClass()
{
    ClassBytesBuilder b("pkg/Caller");
    const ca::u16 bsmMeta  = b.addBootstrapMethod(
        "java/lang/invoke/LambdaMetafactory", "metafactory",
        "(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/"
        "MethodType;Ljava/lang/invoke/MethodType;Ljava/lang/invoke/MethodHandle;Ljava/lang/"
        "invoke/MethodType;)Ljava/lang/invoke/CallSite;",
        {test::BsmArg{'M', "()V"}, test::BsmArg{'H', "", 6, "pkg/OldOwner", "oldMethod", "()V"}});
    const ca::u16 bsmRaw = b.addBootstrapMethod(
        "pkg/Bootstrap", "bootstrap",
        "(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/"
        "MethodType;)Ljava/lang/invoke/CallSite;",
        {test::BsmArg{'M', "()V"}});
    const ca::u16 bsmConst = b.addBootstrapMethod(
        "pkg/Bootstrap", "bootstrap",
        "(Ljava/lang/invoke/MethodHandles$Lookup;Ljava/lang/String;Ljava/lang/invoke/"
        "MethodType;)Ljava/lang/Object;",
        {test::BsmArg{'C', "", 6, "pkg/OldType", "", ""}});

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 4;
    use.maxLocals = 0;
    use.emit      = [&](test::CodeEmit& e) {
        e.ldcClass("pkg/OldType");
        e.ldcMethodHandle(6, "pkg/OldOwner", "oldMethod", "()V");
        e.invokedynamic(bsmMeta, "run", "()Lpkg/OldIface;");
        e.invokedynamic(bsmRaw, "run", "()Lpkg/OldIface;");
        e.ldcDynamic(bsmConst, "constant", "Lpkg/OldType;");
        e.op(jbc::core::Op::RETURN);
    };
    use.stackMapFrames.push_back(
        test::FullFrameSpec{{{test::VTypeSpec{"pkg/OldType"}}, {test::VTypeSpec{"[Lpkg/OldType;"}}}, {}});
    return b.assemble({use});
}

/// @brief 夹具：模块属性 + Exceptions + try/catch + LVT/LVTT。
Bytes buildModuleAndDebugClass()
{
    ClassBytesBuilder b("pkg/OldMain");
    b.setModule("app.module", "pkg/OldMain", {"pkg/OldService"},
                {{"pkg/OldService", {"pkg/OldProvider"}}});

    test::MethodSpec debug;
    debug.access     = 0x0009;
    debug.name       = "debug";
    debug.desc       = "()V";
    debug.exceptions = {"pkg/OldException"};
    debug.maxStack   = 1;
    debug.maxLocals  = 1;
    const std::size_t l0 = 0;
    const std::size_t l1 = 1;
    const std::size_t l2 = 2;
    debug.emit           = [l0, l1, l2](test::CodeEmit& e) {
        e.bindLabel(l0);
        e.i32const(0);
        e.varInsn(jbc::core::Op::ISTORE, 0);
        e.bindLabel(l1);
        e.op(jbc::core::Op::RETURN);
        e.bindLabel(l2);
        e.op(jbc::core::Op::RETURN);
    };
    debug.excTable.push_back(test::ExcSpec{l0, l1, l2, "pkg/OldException"});
    debug.lineNumbers.push_back(test::LineSpec{123, l0});
    debug.localVariables.push_back(
        test::LvtSpec{"value", "Lpkg/OldType;", "Ljava/util/List<Lpkg/OldType;>;", l0, l1, 0});
    return b.assemble({debug});
}

/// @brief 夹具：EnclosingMethod/Nest/Permitted/InnerClasses/Record 全家桶。
Bytes buildStructuralClass()
{
    ClassBytesBuilder b("OldOwner");
    b.setSuper("OldIface");
    b.setEnclosingMethod("OldOuter", "oldOuter", "(LOldType;)LOldReturn;");
    b.setNestHost("OldNestHost");
    b.addNestMember("OldNestMember");
    b.addPermittedSubclass("OldPermitted");
    b.addInnerClass("OldOuter$OldInner", "OldOuter", "OldInner", 0x0001);

    test::RecordComponentSpec component;
    component.name       = "oldComponent";
    component.desc       = "LOldType;";
    component.signature  = "LOldGeneric;";
    test::AnnotationSpec compAnno;
    compAnno.type   = "LOldAnno;";
    compAnno.pairs  = {};
    component.annotations = {compAnno};
    b.addRecordComponent(component);

    test::MethodSpec nothing;
    nothing.access   = 0x0009;
    nothing.name     = "noop";
    nothing.desc     = "()V";
    nothing.emit     = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };
    return b.assemble({nothing});
}

/// @brief 夹具：owner+name 无描述符字段规则的目标类。
Bytes buildDescriptorlessClass()
{
    ClassBytesBuilder b("OldOwner");
    test::FieldSpec field;
    field.access = 0x0001;
    field.name   = "oldField";
    field.desc   = "LOldType;";
    b.addField(field);

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 1;
    use.maxLocals = 0;
    use.emit      = [](test::CodeEmit& e) {
        e.i32const(0);
        e.fieldInsn(jbc::core::Op::GETFIELD, "OldOwner", "oldField", "LOldType;");
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::RETURN);
    };
    return b.assemble({use});
}

/// @brief 夹具：常量反射成员查找（getDeclaredMethod/getMethod/
///        getDeclaredField + forName）。
Bytes buildReflectionMemberClass()
{
    ClassBytesBuilder b("pkg/OldOwner");

    test::FieldSpec field;
    field.access = 0x0009;
    field.name   = "oldField";
    field.desc   = "I";
    b.addField(field);

    test::MethodSpec oldMethod;
    oldMethod.access = 0x0009;
    oldMethod.name   = "oldMethod";
    oldMethod.desc   = "()V";
    oldMethod.emit   = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };

    test::MethodSpec oldStringMethod;
    oldStringMethod.access = 0x0009;
    oldStringMethod.name   = "oldStringMethod";
    oldStringMethod.desc   = "(Ljava/lang/String;)V";
    oldStringMethod.emit   = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };

    test::MethodSpec oldForNameStringMethod;
    oldForNameStringMethod.access = 0x0009;
    oldForNameStringMethod.name   = "oldForNameStringMethod";
    oldForNameStringMethod.desc   = "(Ljava/lang/String;)V";
    oldForNameStringMethod.emit   = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 6;
    use.maxLocals = 0;
    use.emit      = [](test::CodeEmit& e) {
        e.ldcstring("noise");
        e.op(jbc::core::Op::POP);
        e.ldcClass("pkg/OldOwner");
        e.ldcstring("oldMethod");
        e.op(jbc::core::Op::ACONST_NULL);
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/lang/Class", "getDeclaredMethod",
                 "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        e.op(jbc::core::Op::POP);
        e.ldcClass("pkg/OldOwner");
        e.ldcstring("oldStringMethod");
        e.i32const(1);
        e.typeInsn(jbc::core::Op::ANEWARRAY, "java/lang/Class");
        e.op(jbc::core::Op::DUP);
        e.i32const(0);
        e.ldcClass("java/lang/String");
        e.op(jbc::core::Op::AASTORE);
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/lang/Class", "getDeclaredMethod",
                 "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        e.op(jbc::core::Op::POP);
        e.ldcstring("pkg.OldOwner");
        e.invoke(jbc::core::Op::INVOKESTATIC, "java/lang/Class", "forName",
                 "(Ljava/lang/String;)Ljava/lang/Class;");
        e.op(jbc::core::Op::POP);
        e.ldcstring("oldForNameStringMethod");
        e.i32const(1);
        e.typeInsn(jbc::core::Op::ANEWARRAY, "java/lang/Class");
        e.op(jbc::core::Op::DUP);
        e.i32const(0);
        e.ldcClass("java/lang/String");
        e.op(jbc::core::Op::AASTORE);
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/lang/Class", "getMethod",
                 "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        e.op(jbc::core::Op::POP);
        e.ldcstring("pkg.OldOwner");
        e.invoke(jbc::core::Op::INVOKESTATIC, "java/lang/Class", "forName",
                 "(Ljava/lang/String;)Ljava/lang/Class;");
        e.op(jbc::core::Op::POP);
        e.ldcstring("oldField");
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/lang/Class", "getDeclaredField",
                 "(Ljava/lang/String;)Ljava/lang/reflect/Field;");
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::RETURN);
    };
    return b.assemble({oldMethod, oldStringMethod, oldForNameStringMethod, use});
}

/// @brief 夹具：类注解携带 'c'（class literal）元素。
Bytes buildAnnotationClass()
{
    ClassBytesBuilder b("pkg/Holder");
    test::AnnotationSpec anno;
    anno.type = "Lpkg/Anno;";
    anno.pairs.push_back(test::AnnotationPair{"value", test::ElementValue{'c', "Lpkg/OldClass;"}});
    b.addClassAnnotation(anno);

    test::MethodSpec use;
    use.access = 0x0009;
    use.name   = "use";
    use.desc   = "()V";
    use.emit   = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };
    return b.assemble({use});
}

/// @brief 夹具：反射接收者别名形态全家桶（identity/静态槽/容器/字段/
///        消费队列），各 use 方法各覆盖一条别名来源。
Bytes buildAliasReflectionClass()
{
    ClassBytesBuilder b("pkg/Caller");

    test::FieldSpec classSlot;
    classSlot.access = 0x0009;
    classSlot.name   = "classSlot";
    classSlot.desc   = "Ljava/lang/Class;";
    b.addField(classSlot);

    test::FieldSpec instanceClass;
    instanceClass.access = 0x0001;
    instanceClass.name   = "instanceClass";
    instanceClass.desc   = "Ljava/lang/Class;";
    b.addField(instanceClass);

    test::MethodSpec clinit;
    clinit.access = 0x0008;   // static
    clinit.name   = "<clinit>";
    clinit.desc   = "()V";
    clinit.emit   = [](test::CodeEmit& e) {
        e.ldcClass("pkg/Target");
        e.fieldInsn(jbc::core::Op::PUTSTATIC, "pkg/Caller", "classSlot", "Ljava/lang/Class;");
        e.op(jbc::core::Op::RETURN);
    };

    test::MethodSpec identityClass;
    identityClass.access = 0x0009;
    identityClass.name   = "identityClass";
    identityClass.desc   = "(Ljava/lang/Class;)Ljava/lang/Class;";
    identityClass.emit   = [](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.op(jbc::core::Op::ARETURN);
    };

    test::MethodSpec classFromField;
    classFromField.access = 0x0009;
    classFromField.name   = "classFromField";
    classFromField.desc   = "()Ljava/lang/Class;";
    classFromField.emit   = [](test::CodeEmit& e) {
        e.fieldInsn(jbc::core::Op::GETSTATIC, "pkg/Caller", "classSlot", "Ljava/lang/Class;");
        e.op(jbc::core::Op::ARETURN);
    };

    test::MethodSpec classFromMap;
    classFromMap.access   = 0x0009;
    classFromMap.name     = "classFromMap";
    classFromMap.desc     = "(Ljava/util/Map;)Ljava/lang/Class;";
    classFromMap.maxStack = 4;
    classFromMap.emit     = [](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.ldcstring("target");
        e.ldcClass("pkg/Target");
        e.invokeInterface("java/util/Map", "put",
                          "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", 3);
        e.op(jbc::core::Op::POP);
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.ldcstring("target");
        e.invokeInterface("java/util/Map", "get", "(Ljava/lang/Object;)Ljava/lang/Object;", 2);
        e.typeInsn(jbc::core::Op::CHECKCAST, "java/lang/Class");
        e.op(jbc::core::Op::ARETURN);
    };

    test::MethodSpec setInstance;
    setInstance.access = 0x0009;
    setInstance.name   = "setInstance";
    setInstance.desc   = "(Lpkg/Caller;)V";
    setInstance.emit   = [](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.ldcClass("pkg/Target");
        e.fieldInsn(jbc::core::Op::PUTFIELD, "pkg/Caller", "instanceClass", "Ljava/lang/Class;");
        e.op(jbc::core::Op::RETURN);
    };

    auto lookupTail = [](test::CodeEmit& e) {
        e.i32const(0);
        e.typeInsn(jbc::core::Op::ANEWARRAY, "java/lang/Class");
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/lang/Class", "getDeclaredMethod",
                 "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::RETURN);
    };

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 3;
    use.maxLocals = 0;
    use.emit      = [lookupTail](test::CodeEmit& e) {
        e.ldcClass("pkg/Target");
        e.invoke(jbc::core::Op::INVOKESTATIC, "pkg/Caller", "identityClass",
                 "(Ljava/lang/Class;)Ljava/lang/Class;");
        e.ldcstring("oldMethod");
        lookupTail(e);
    };

    test::MethodSpec fieldUse;
    fieldUse.access    = 0x0009;
    fieldUse.name      = "fieldUse";
    fieldUse.desc      = "()V";
    fieldUse.maxStack  = 3;
    fieldUse.maxLocals = 0;
    fieldUse.emit      = [lookupTail](test::CodeEmit& e) {
        e.invoke(jbc::core::Op::INVOKESTATIC, "pkg/Caller", "classFromField",
                 "()Ljava/lang/Class;");
        e.ldcstring("oldMethod");
        lookupTail(e);
    };

    test::MethodSpec containerUse;
    containerUse.access    = 0x0009;
    containerUse.name      = "containerUse";
    containerUse.desc      = "()V";
    containerUse.maxStack  = 4;
    containerUse.maxLocals = 0;
    containerUse.emit      = [lookupTail](test::CodeEmit& e) {
        e.typeInsn(jbc::core::Op::NEW, "java/util/HashMap");
        e.op(jbc::core::Op::DUP);
        e.invoke(jbc::core::Op::INVOKESPECIAL, "java/util/HashMap", "<init>", "()V");
        e.invoke(jbc::core::Op::INVOKESTATIC, "pkg/Caller", "classFromMap",
                 "(Ljava/util/Map;)Ljava/lang/Class;");
        e.ldcstring("oldMethod");
        lookupTail(e);
    };

    test::MethodSpec instanceUse;
    instanceUse.access    = 0x0009;
    instanceUse.name      = "instanceUse";
    instanceUse.desc      = "(Lpkg/Caller;)V";
    instanceUse.maxStack  = 3;
    instanceUse.maxLocals = 1;
    instanceUse.emit      = [lookupTail](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.invoke(jbc::core::Op::INVOKESTATIC, "pkg/Caller", "setInstance", "(Lpkg/Caller;)V");
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.fieldInsn(jbc::core::Op::GETFIELD, "pkg/Caller", "instanceClass", "Ljava/lang/Class;");
        e.ldcstring("oldMethod");
        lookupTail(e);
    };

    test::MethodSpec consumedQueueUse;
    consumedQueueUse.access    = 0x0009;
    consumedQueueUse.name      = "consumedQueueUse";
    consumedQueueUse.desc      = "()V";
    consumedQueueUse.maxStack  = 4;
    consumedQueueUse.maxLocals = 1;
    consumedQueueUse.emit      = [lookupTail](test::CodeEmit& e) {
        e.typeInsn(jbc::core::Op::NEW, "java/util/ArrayDeque");
        e.op(jbc::core::Op::DUP);
        e.invoke(jbc::core::Op::INVOKESPECIAL, "java/util/ArrayDeque", "<init>", "()V");
        e.varInsn(jbc::core::Op::ASTORE, 0);
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.ldcClass("pkg/Target");
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/util/ArrayDeque", "offer",
                 "(Ljava/lang/Object;)Z");
        e.op(jbc::core::Op::POP);
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/util/ArrayDeque", "poll",
                 "()Ljava/lang/Object;");
        e.op(jbc::core::Op::POP);
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.invoke(jbc::core::Op::INVOKEVIRTUAL, "java/util/ArrayDeque", "poll",
                 "()Ljava/lang/Object;");
        e.typeInsn(jbc::core::Op::CHECKCAST, "java/lang/Class");
        e.ldcstring("oldMethod");
        lookupTail(e);
    };

    return b.assemble({clinit, identityClass, classFromField, classFromMap, setInstance, use,
                       fieldUse, containerUse, instanceUse, consumedQueueUse});
}

/// @brief 夹具：行号表 + 无签名 LVT 的调试元数据。
Bytes buildDebugClass()
{
    ClassBytesBuilder b("pkg/Debug");

    test::MethodSpec debug;
    debug.access    = 0x0009;
    debug.name      = "debug";
    debug.desc      = "(I)V";
    debug.maxStack  = 1;
    debug.maxLocals = 1;
    const std::size_t l0 = 0;
    const std::size_t l1 = 1;
    debug.emit           = [l0, l1](test::CodeEmit& e) {
        e.bindLabel(l0);
        e.varInsn(jbc::core::Op::ILOAD, 0);
        e.bindLabel(l1);
        e.op(jbc::core::Op::RETURN);
    };
    debug.lineNumbers.push_back(test::LineSpec{123, l0});
    debug.localVariables.push_back(test::LvtSpec{"arg", "I", "", l0, l1, 0});
    return b.assemble({debug});
}

/// @brief 简单单方法类（run()V；容器面夹具用）。
Bytes buildSimpleClass(std::string_view name)
{
    ClassBytesBuilder b(name);
    test::MethodSpec  run;
    run.access = 0x0009;
    run.name   = "run";
    run.desc   = "()V";
    run.emit   = [](test::CodeEmit& e) { e.op(jbc::core::Op::RETURN); };
    return b.assemble({run});
}

/// @brief 向容器添加一份类字节资源（URI 即资源路径）。
void addClassBytes(mjbase::model::ResourceContainer& container, std::string_view uri, Bytes bytes)
{
    container.addResource(uri,
                          std::make_unique<mjbase::model::ClassResource>(uri, std::move(bytes)));
}

mjbase::model::ClassResource* classResourceOf(mjbase::model::IResource* resource)
{
    return ca::core::tag_cast::cast<mjbase::model::ClassResource>(resource);
}

mjbase::model::UnknownResource* unknownResourceOf(mjbase::model::IResource* resource)
{
    return ca::core::tag_cast::cast<mjbase::model::UnknownResource>(resource);
}

mjbase::model::ManifestResource* manifestResourceOf(mjbase::model::IResource* resource)
{
    return ca::core::tag_cast::cast<mjbase::model::ManifestResource>(resource);
}

std::string manifestText(const mjbase::jar::Manifest& manifest, const char* key)
{
    return std::string(static_cast<std::string_view>(manifest.getMainAttribute(
        ca::str::Utf8StringRef::from_cstr(key))));
}

// ---------------------------------------------------------------------------
// 用例。
// ---------------------------------------------------------------------------

TEST(MjAsmRemapperTest, rewritesClassDescriptorsAndCallSites)
{
    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapClass("OldIface", "NewIface");
    plan.mapMethod("OldOwner", "oldMethod", "(LOldType;)LOldType;", "NewOwner", "newMethod",
                   "(LNewType;)LNewType;");
    plan.mapField("OldOwner", "oldField", "LOldType;", "NewOwner", "newField", "LNewType;");

    const Bytes bytes = buildRemapClass();
    auto        session = openSession(bytes);
    ASSERT_TRUE(session);
    auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
    ASSERT_TRUE(cf);

    EXPECT_EQ("NewOwner", classTextOf(*cf, cf->thisClass));
    EXPECT_EQ("NewIface", classTextOf(*cf, cf->superClass));
    ASSERT_EQ(1U, cf->interfaces.size());
    EXPECT_EQ("OldMarker", classTextOf(*cf, cf->interfaces[0]));

    const MemberInfo* field = fieldOf(*cf, "newField");
    ASSERT_TRUE(field != nullptr);
    EXPECT_EQ("LNewType;", utf8TextOf(*cf, field->descCp));

    const MemberInfo* oldMethod = methodOf(*cf, "newMethod");
    ASSERT_TRUE(oldMethod != nullptr);
    EXPECT_EQ("(LNewType;)LNewType;", utf8TextOf(*cf, oldMethod->descCp));
    const MemberInfo* use = methodOf(*cf, "use");
    ASSERT_TRUE(use != nullptr);
    EXPECT_EQ("(LNewType;)LNewType;", utf8TextOf(*cf, use->descCp));

    auto out = writeClassOf(*session);
    ASSERT_FALSE(out.empty());
    auto back = openSession(out);
    ASSERT_TRUE(back);

    const jbc::ir::Insn* call = insnAt(*back, "use", 6);
    ASSERT_TRUE(call != nullptr);
    const MemberRefText target = memberRefOf(back->backing(), call->cp);
    ASSERT_TRUE(target.ok);
    EXPECT_EQ("NewOwner", target.owner);
    EXPECT_EQ("newMethod", target.name);
    EXPECT_EQ("(LNewType;)LNewType;", target.desc);

    const jbc::ir::Insn* getfield = insnAt(*back, "use", 8);
    ASSERT_TRUE(getfield != nullptr);
    const MemberRefText fieldRef = memberRefOf(back->backing(), getfield->cp);
    ASSERT_TRUE(fieldRef.ok);
    EXPECT_EQ("NewOwner", fieldRef.owner);
    EXPECT_EQ("newField", fieldRef.name);
    EXPECT_EQ("LNewType;", fieldRef.desc);

    const jbc::ir::Insn* newInsn = insnAt(*back, "use", 10);
    ASSERT_TRUE(newInsn != nullptr);
    EXPECT_EQ("NewType", classTextOf(back->backing(), newInsn->cp));
    const jbc::ir::Insn* arrayInsn = insnAt(*back, "use", 13);
    ASSERT_TRUE(arrayInsn != nullptr);
    EXPECT_EQ("NewType", classTextOf(back->backing(), arrayInsn->cp));
    const jbc::ir::Insn* multiInsn = insnAt(*back, "use", 17);
    ASSERT_TRUE(multiInsn != nullptr);
    EXPECT_EQ("[[LNewType;", classTextOf(back->backing(), multiInsn->cp));
}

/// invokestatic / invokespecial 引接口方法（接口的静态 / 私有方法）：引用条目是
/// InterfaceMethodref，改写后形态不变。按操作码定成 Methodref 的话运行期解析会抛
/// IncompatibleClassChangeError（JVMS 5.4.3.3），往返也回不到原样
TEST(MjAsmRemapperTest, keepsInterfaceMethodrefBehindStaticAndSpecialCalls)
{
    ClassBytesBuilder b("OldCaller");
    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 1;
    use.maxLocals = 0;
    use.emit      = [](test::CodeEmit& e) {
        e.op(jbc::core::Op::INVOKESTATIC);
        e.u16(e.ifaceMethodRef("OldIface", "oldStatic", "()V"));
        e.op(jbc::core::Op::INVOKESPECIAL);
        e.u16(e.ifaceMethodRef("OldIface", "oldPrivate", "()V"));
        e.invoke(jbc::core::Op::INVOKESTATIC, "OldOwner", "oldMethod", "()V");
        e.op(jbc::core::Op::RETURN);
    };
    const Bytes bytes = b.assemble({use});

    MemberRemapPlan plan;
    plan.mapClass("OldIface", "NewIface");
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapMethod("OldIface", "oldStatic", "()V", "NewIface", "newStatic", "()V");
    plan.mapMethod("OldIface", "oldPrivate", "()V", "NewIface", "newPrivate", "()V");
    plan.mapMethod("OldOwner", "oldMethod", "()V", "NewOwner", "newMethod", "()V");

    auto session = openSession(bytes);
    ASSERT_TRUE(session);
    // 夹具自检：前两处的引用条目是 InterfaceMethodref（tag 11），第三处是 Methodref
    for (ca::usize pos = 0; pos < 3; ++pos) {
        const jbc::ir::Insn* insn = insnAt(*session, "use", pos);
        ASSERT_NE(insn, nullptr) << pos;
        ASSERT_TRUE(session->backing().cp.valid(insn->cp)) << pos;
        EXPECT_EQ(static_cast<int>(session->backing().cp.tagOf(insn->cp)), pos == 2 ? 10 : 11)
            << pos;
    }
    auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
    ASSERT_TRUE(cf);

    auto out = writeClassOf(*session);
    ASSERT_FALSE(out.empty());
    auto back = openSession(out);
    ASSERT_TRUE(back);

    struct Call
    {
        ca::usize          pos;
        jbc::core::Op      op;
        jbc::core::CpTag   tag;
        std::string_view   owner;
        std::string_view   name;
    };
    const Call calls[] = {
        {0, jbc::core::Op::INVOKESTATIC, jbc::core::CpTag::InterfaceMethodref, "NewIface",
         "newStatic"},
        {1, jbc::core::Op::INVOKESPECIAL, jbc::core::CpTag::InterfaceMethodref, "NewIface",
         "newPrivate"},
        // 类方法：Methodref 改写后还是 Methodref
        {2, jbc::core::Op::INVOKESTATIC, jbc::core::CpTag::Methodref, "NewOwner", "newMethod"},
    };
    for (const Call& call : calls) {
        const jbc::ir::Insn* insn = insnAt(*back, "use", call.pos);
        ASSERT_NE(insn, nullptr) << call.pos;
        EXPECT_EQ(insn->op, call.op) << call.pos;
        ASSERT_TRUE(back->backing().cp.valid(insn->cp)) << call.pos;
        EXPECT_EQ(back->backing().cp.tagOf(insn->cp), call.tag) << call.pos;
        const MemberRefText target = memberRefOf(back->backing(), insn->cp);
        ASSERT_TRUE(target.ok) << call.pos;
        EXPECT_EQ(call.owner, target.owner) << call.pos;
        EXPECT_EQ(call.name, target.name) << call.pos;
        EXPECT_EQ("()V", target.desc) << call.pos;
    }
}

TEST(MjAsmRemapperTest, mapsDescriptorsWithoutApplyingClassTree)
{
    MemberRemapPlan empty;
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ("LOldOwner;", std::string(empty.mapFieldDescriptor("LOldOwner;")));
    EXPECT_EQ("(LOldOwner;)LOldOwner;",
              std::string(empty.mapMethodDescriptor("(LOldOwner;)LOldOwner;")));

    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    EXPECT_FALSE(plan.empty());
    EXPECT_EQ("NewOwner", std::string(plan.mapInternalName("OldOwner")));
    EXPECT_EQ("Other", std::string(plan.mapInternalName("Other")));
    EXPECT_EQ("LNewOwner;", std::string(plan.mapFieldDescriptor("LOldOwner;")));
    EXPECT_EQ("[LNewOwner;", std::string(plan.mapFieldDescriptor("[LOldOwner;")));
    EXPECT_EQ("I", std::string(plan.mapFieldDescriptor("I")));
    EXPECT_EQ("(LNewOwner;)LNewOwner;",
              std::string(plan.mapMethodDescriptor("(LOldOwner;)LOldOwner;")));
    EXPECT_EQ("(I)V", std::string(plan.mapMethodDescriptor("(I)V")));
    EXPECT_EQ("Ljava/lang/Object;LNewOwner;",
              std::string(plan.mapSignature("Ljava/lang/Object;LOldOwner;")));

    // 池驻留视图稳定性：同一输入重复查询得到同一文本。
    EXPECT_EQ(std::string(plan.mapFieldDescriptor("LOldOwner;")),
              std::string(plan.mapFieldDescriptor("LOldOwner;")));
}

/// 身份注记消费面：类映射与字段/方法规则的全量枚举（applyRemap 漏斗推导
/// LedgerIdentityRename 的输入）。无序枚举 → 断言前排序。
TEST(MjAsmRemapperTest, enumeratesClassMappingsAndMemberRules)
{
    MemberRemapPlan plan;
    EXPECT_TRUE(plan.classMappings().empty());
    EXPECT_TRUE(plan.fieldRules().empty());
    EXPECT_TRUE(plan.methodRules().empty());

    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapField("OldOwner", "oldField", "LOldType;", "NewOwner", "newField", "LNewType;");
    plan.mapMethod("OldOwner", "oldMethod", "(LOldType;)V", "NewOwner", "newMethod",
                   "(LNewType;)V");

    auto mappings = plan.classMappings();
    ASSERT_EQ(2U, mappings.size());
    std::vector<std::pair<std::string, std::string>> sorted;
    for (const auto& [from, to] : mappings) sorted.emplace_back(from, to);
    std::sort(sorted.begin(), sorted.end());
    EXPECT_EQ("OldOwner", sorted[0].first);
    EXPECT_EQ("NewOwner", sorted[0].second);
    EXPECT_EQ("OldType", sorted[1].first);
    EXPECT_EQ("NewType", sorted[1].second);

    //规则键/值三段经 pool() 展开（视图寿命 = 计划）。
    ASSERT_EQ(1U, plan.fieldRules().size());
    const auto& field = plan.fieldRules().front();
    EXPECT_EQ("OldOwner", std::string(plan.pool().str(field.oldKey.cls)));
    EXPECT_EQ("oldField", std::string(plan.pool().str(field.oldKey.name)));
    EXPECT_EQ("LOldType;", std::string(plan.pool().str(field.oldKey.desc)));
    EXPECT_EQ("NewOwner", std::string(plan.pool().str(field.newKey.cls)));
    EXPECT_EQ("newField", std::string(plan.pool().str(field.newKey.name)));
    EXPECT_EQ("LNewType;", std::string(plan.pool().str(field.newKey.desc)));

    ASSERT_EQ(1U, plan.methodRules().size());
    const auto& method = plan.methodRules().front();
    EXPECT_EQ("oldMethod", std::string(plan.pool().str(method.oldKey.name)));
    EXPECT_EQ("newMethod", std::string(plan.pool().str(method.newKey.name)));
    EXPECT_EQ("(LNewType;)V", std::string(plan.pool().str(method.newKey.desc)));
}

TEST(MjAsmRemapperTest, descriptorCacheFollowsClassMappingUpdates)
{
    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    EXPECT_EQ("LNewOwner;", std::string(plan.mapFieldDescriptor("LOldOwner;")));
    EXPECT_EQ("(LNewOwner;)V", std::string(plan.mapMethodDescriptor("(LOldOwner;)V")));
    EXPECT_EQ("LNewOwner;", std::string(plan.mapSignature("LNewOwner;")));

    // 同名旧类二次映射：描述符缓存必须整体失效，不得吐旧结果。
    plan.mapClass("OldOwner", "FinalOwner");
    EXPECT_EQ("LFinalOwner;", std::string(plan.mapFieldDescriptor("LOldOwner;")));
    EXPECT_EQ("(LFinalOwner;)V", std::string(plan.mapMethodDescriptor("(LOldOwner;)V")));
    EXPECT_EQ("LFinalOwner;", std::string(plan.mapSignature("LOldOwner;")));
}

TEST(MjAsmRemapperTest, remapsTypeHandleInvokeDynamicAndFrameConstants)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldType", "pkg/NewType");
    plan.mapClass("pkg/OldOwner", "pkg/NewOwner");
    plan.mapClass("pkg/OldIface", "pkg/NewIface");
    plan.mapMethod("pkg/OldOwner", "oldMethod", "()V", "pkg/NewOwner", "renamedMethod", "()V");
    // 接口方法规则按真实方法描述符（= BSM 首参 SAM MethodType）登记。
    plan.mapMethod("pkg/OldIface", "run", "()V", "pkg/NewIface", "renamedRun", "()V");

    const Bytes bytes = buildTypeHandleClass();
    auto        session = openSession(bytes);
    ASSERT_TRUE(session);
    auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
    ASSERT_TRUE(cf);

    auto out = writeClassOf(*session);
    ASSERT_FALSE(out.empty());
    auto back = openSession(out);
    ASSERT_TRUE(back);

    ClassFile& bcf = back->backing();
    const jbc::ir::Insn* ldcClass = insnAt(*back, "use", 0);
    ASSERT_TRUE(ldcClass != nullptr);
    EXPECT_EQ("pkg/NewType", classTextOf(bcf, ldcClass->cp));

    const jbc::ir::Insn* ldcHandle = insnAt(*back, "use", 1);
    ASSERT_TRUE(ldcHandle != nullptr);
    ASSERT_TRUE(bcf.cp.valid(ldcHandle->cp));
    ASSERT_EQ(jbc::core::CpTag::MethodHandle, bcf.cp.at(ldcHandle->cp).tag);
    const MemberRefText handleRef = memberRefOf(bcf, bcf.cp.at(ldcHandle->cp).b);
    ASSERT_TRUE(handleRef.ok);
    EXPECT_EQ("pkg/NewOwner", handleRef.owner);
    EXPECT_EQ("renamedMethod", handleRef.name);
    EXPECT_EQ("()V", handleRef.desc);

    // indy0：LambdaMetafactory 形态 —— SAM 名与描述符随接口映射，BSM 句柄实参
    // 随方法规则改名。
    const jbc::ir::Insn* indy0 = insnAt(*back, "use", 2);
    ASSERT_TRUE(indy0 != nullptr);
    ASSERT_EQ(jbc::core::CpTag::InvokeDynamic, bcf.cp.at(indy0->cp).tag);
    {
        const auto& entry = bcf.cp.at(indy0->cp);
        const auto& nat   = bcf.cp.at(entry.b);
        EXPECT_EQ("renamedRun", utf8TextOf(bcf, nat.a));
        EXPECT_EQ("()Lpkg/NewIface;", utf8TextOf(bcf, nat.b));
    }
    const jbc::core::AttrSlot* bsmSlot = slotOf(bcf, bcf.attrs, "BootstrapMethods");
    ASSERT_TRUE(bsmSlot != nullptr);
    if (!bsmSlot->decoded()) {
        ASSERT_FALSE(bcf.decodeAttr(const_cast<jbc::core::AttrSlot&>(*bsmSlot)).is_err());
    }
    const auto* bsm = ca::core::tag_cast::cast<const jbc::core::BootstrapMethodsAttr>(bsmSlot->peek());
    ASSERT_TRUE(bsm != nullptr);
    ASSERT_EQ(3U, bsm->entries.size());
    ASSERT_EQ(2U, bsm->entries[0].args.size());
    ASSERT_EQ(jbc::core::CpTag::MethodType, bcf.cp.at(bsm->entries[0].args[0]).tag);
    EXPECT_EQ("()V", utf8TextOf(bcf, bcf.cp.at(bsm->entries[0].args[0]).a));
    ASSERT_EQ(jbc::core::CpTag::MethodHandle, bcf.cp.at(bsm->entries[0].args[1]).tag);
    {
        const MemberRefText samRef = memberRefOf(bcf, bcf.cp.at(bsm->entries[0].args[1]).b);
        ASSERT_TRUE(samRef.ok);
        EXPECT_EQ("pkg/NewOwner", samRef.owner);
        EXPECT_EQ("renamedMethod", samRef.name);
    }

    // indy1：非 LambdaMetafactory 形态 —— 名字保留、描述符仍重映射。
    const jbc::ir::Insn* indy1 = insnAt(*back, "use", 3);
    ASSERT_TRUE(indy1 != nullptr);
    {
        const auto& entry = bcf.cp.at(indy1->cp);
        const auto& nat   = bcf.cp.at(entry.b);
        EXPECT_EQ("run", utf8TextOf(bcf, nat.a));
        EXPECT_EQ("()Lpkg/NewIface;", utf8TextOf(bcf, nat.b));
    }

    // condy：描述符重映射 + BSM Class 实参重映射（entry.b 重指向新 NAT）。
    const jbc::ir::Insn* ldcCondy = insnAt(*back, "use", 4);
    ASSERT_TRUE(ldcCondy != nullptr);
    ASSERT_EQ(jbc::core::CpTag::Dynamic, bcf.cp.at(ldcCondy->cp).tag);
    {
        const auto& entry = bcf.cp.at(ldcCondy->cp);
        const auto& nat   = bcf.cp.at(entry.b);
        EXPECT_EQ("constant", utf8TextOf(bcf, nat.a));
        EXPECT_EQ("Lpkg/NewType;", utf8TextOf(bcf, nat.b));
        const auto& constBsm = bsm->entries[2];
        ASSERT_EQ(1U, constBsm.args.size());
        EXPECT_EQ("pkg/NewType", classTextOf(bcf, constBsm.args[0]));
        // condy 的 BSM 方法句柄本身（pkg/Bootstrap.bootstrap）不在映射内，保持。
        ASSERT_EQ(jbc::core::CpTag::MethodHandle, bcf.cp.at(constBsm.methodRef).tag);
        const MemberRefText bootRef = memberRefOf(bcf, bcf.cp.at(constBsm.methodRef).b);
        ASSERT_TRUE(bootRef.ok);
        EXPECT_EQ("pkg/Bootstrap", bootRef.owner);
        EXPECT_EQ("bootstrap", bootRef.name);
    }

    // SMT 全帧 Object 校验类型重映射。
    MemberInfo* use = methodOf(bcf, "use");
    ASSERT_TRUE(use != nullptr);
    const jbc::core::CodeAttr* code = codeOf(bcf, *use);
    ASSERT_TRUE(code != nullptr);
    const jbc::core::AttrSlot* smtSlot = slotOf(bcf, code->attrs, "StackMapTable");
    ASSERT_TRUE(smtSlot != nullptr);
    const auto* smt = ca::core::tag_cast::cast<const jbc::core::StackMapTableAttr>(smtSlot->peek());
    ASSERT_TRUE(smt != nullptr);
    ASSERT_EQ(1U, smt->frames.size());
    ASSERT_EQ(2U, smt->frames[0].locals.size());
    ASSERT_EQ(7, smt->frames[0].locals[0].tag);
    EXPECT_EQ("pkg/NewType", classTextOf(bcf, smt->frames[0].locals[0].cp));
    ASSERT_EQ(7, smt->frames[0].locals[1].tag);
    EXPECT_EQ("[Lpkg/NewType;", classTextOf(bcf, smt->frames[0].locals[1].cp));
}

// libjbc resolveHandleCp 严格口径：reference_kind 域检失败 → 条目整体跳过，
// 不走方法分支（对合法类零影响：JVM 解析即拒、libjbc 读闸即拦，此用例
// 覆盖的是改写器对污染池的防御深度）。
//
// 接缝说明：readClass 的 CP 引用校验对畸形 kind 整类拒读，畸形输入到不了
// 公开读路径；这里 parse 合法类后就地污染句柄 kind 再 makeSession（不走
// 读闸），直达改写器的解析层。产物断言落在 session backing——重解析会被
// 读闸拒，不是有效的观察面。
TEST(MjAsmRemapperTest, skipsMalformedHandleKindInsteadOfMethodFallback)
{
    MemberRemapPlan plan;
    plan.mapMethod("pkg/OldOwner", "oldMethod", "()V", "pkg/NewOwner", "newMethod", "()V");

    ClassBytesBuilder b("pkg/HandleCaller");
    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "()V";
    use.maxStack  = 2;
    use.maxLocals = 0;
    use.emit      = [&](test::CodeEmit& e) {
        e.ldcMethodHandle(6, "pkg/OldOwner", "oldMethod", "()V");   // 合法 kind，事后污染
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::RETURN);
    };

    // 合法类 parse 通过后，就地把句柄 reference_kind 污染成域外值 10。
    const Bytes bytes = b.assemble({use});
    auto        parsed = jbc::core::readClass(jbc::core::ByteView(bytes));
    ASSERT_TRUE(parsed.is_ok());
    auto file = std::move(parsed).unwrap().file;
    ASSERT_TRUE(file != nullptr);
    bool mutated = false;
    for (ca::u32 i = 1; i < file->cp.size(); ++i) {
        auto& entry = file->cp.at(i);
        if (entry.tag != jbc::core::CpTag::MethodHandle) continue;
        entry.a     = 10;
        entry.dirty = true;
        mutated     = true;
    }
    ASSERT_TRUE(mutated);

    auto session = jbc::ir::makeSession(std::move(file));
    ASSERT_TRUE(session.is_ok());
    auto sessionPtr = std::move(session).unwrap();
    auto applied    = mjbase::asm_remapper::applyMemberRemapPlan(*sessionPtr, plan,
                                                               RemapPolicy::bytecodeOnly());
    ASSERT_FALSE(applied.is_err());

    // 畸形 kind 句柄整体跳过，引用三段保持原形（不走方法分支，不被改写成
    // pkg/NewOwner.newMethod）。
    const ClassFile& out       = sessionPtr->backing();
    bool             sawHandle = false;
    for (ca::u32 i = 1; i < out.cp.size(); ++i) {
        const auto& entry = out.cp.at(i);
        if (entry.tag != jbc::core::CpTag::MethodHandle) continue;
        sawHandle = true;
        ASSERT_EQ(10, static_cast<int>(entry.a));
        const MemberRefText ref = memberRefOf(out, entry.b);
        ASSERT_TRUE(ref.ok);
        EXPECT_EQ("pkg/OldOwner", ref.owner);
        EXPECT_EQ("oldMethod", ref.name);
    }
    EXPECT_TRUE(sawHandle);
}

TEST(MjAsmRemapperTest, remapsMethodDebugExceptionAndModuleClassMetadata)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldMain", "pkg/NewMain");
    plan.mapClass("pkg/OldException", "pkg/NewException");
    plan.mapClass("pkg/OldType", "pkg/NewType");
    plan.mapClass("pkg/OldService", "pkg/NewService");
    plan.mapClass("pkg/OldProvider", "pkg/NewProvider");

    const Bytes bytes = buildModuleAndDebugClass();
    auto        session = openSession(bytes);
    ASSERT_TRUE(session);
    auto cf = applyAndReparse(*session, plan, RemapPolicy::all());
    ASSERT_TRUE(cf);

    const MemberInfo* debug = methodOf(*cf, "debug");
    ASSERT_TRUE(debug != nullptr);
    const std::vector<std::string> exceptions = exceptionsOf(*cf, const_cast<MemberInfo&>(*debug));
    ASSERT_EQ(1U, exceptions.size());
    EXPECT_EQ("pkg/NewException", exceptions[0]);

    const jbc::core::CodeAttr* code = codeOf(*cf, const_cast<MemberInfo&>(*debug));
    ASSERT_TRUE(code != nullptr);
    ASSERT_EQ(1U, code->excTable.size());
    EXPECT_NE(0U, code->excTable[0].catchType);
    EXPECT_EQ("pkg/NewException", classTextOf(*cf, code->excTable[0].catchType));

    // LVT 行描述符重映射；LVTT 行（desc=签名）按签名重映射。行序随装配，
    // 按属性名各自定位断言。
    const std::vector<LvtRowText> rows = localVariablesOf(*cf, *code);
    ASSERT_EQ(2U, rows.size());
    bool sawLvt  = false;
    bool sawLvtt = false;
    for (const LvtRowText& row : rows) {
        if (row.attrName == "LocalVariableTable") {
            sawLvt = true;
            EXPECT_EQ("value", row.name);
            EXPECT_EQ("Lpkg/NewType;", row.desc);
        }
        else if (row.attrName == "LocalVariableTypeTable") {
            sawLvtt = true;
            EXPECT_EQ("value", row.name);
            EXPECT_EQ("Ljava/util/List<Lpkg/NewType;>;", row.desc);
        }
    }
    EXPECT_TRUE(sawLvt);
    EXPECT_TRUE(sawLvtt);

    // Module 族：uses/provides 重映射；ModuleMainClass 重映射。typed 体经
    // 公开解码入口直读。
    const jbc::core::AttrSlot* moduleSlot = slotOf(*cf, cf->attrs, "Module");
    ASSERT_TRUE(moduleSlot != nullptr);
    {
        auto d = jbc::core::decodeModuleBody(*cf, *moduleSlot);
        ASSERT_TRUE(d.is_ok());
        auto body = std::move(d).unwrap();
        const auto& mod = static_cast<const jbc::core::ModuleAttr&>(*body);
        // 夹具 requires/exports/opens 全空：uses 1 条、provides 1 服务 1 实现。
        ASSERT_EQ(1U, mod.usesCps.size());
        EXPECT_EQ("pkg/NewService", classTextOf(*cf, mod.usesCps[0]));
        ASSERT_EQ(1U, mod.provides.size());
        EXPECT_EQ("pkg/NewService", classTextOf(*cf, mod.provides[0].serviceCp));
        ASSERT_EQ(1U, mod.provides[0].withCps.size());
        EXPECT_EQ("pkg/NewProvider", classTextOf(*cf, mod.provides[0].withCps[0]));
    }

    const jbc::core::AttrSlot* mainSlot = slotOf(*cf, cf->attrs, "ModuleMainClass");
    ASSERT_TRUE(mainSlot != nullptr);
    {
        auto d = jbc::core::decodeModuleMainClassBody(*cf, *mainSlot);
        ASSERT_TRUE(d.is_ok());
        auto body = std::move(d).unwrap();
        const auto& mc = static_cast<const jbc::core::ModuleMainClassAttr&>(*body);
        EXPECT_EQ("pkg/NewMain", classTextOf(*cf, mc.mainClassCp));
    }
}

TEST(MjAsmRemapperTest, remapsStructuralClassMetadata)
{
    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapClass("OldIface", "NewIface");
    plan.mapClass("OldOuter", "NewOuter");
    plan.mapClass("OldOuter$OldInner", "NewOuter$NewInner");
    plan.mapClass("OldInner", "NewInner");
    plan.mapClass("OldReturn", "NewReturn");
    plan.mapClass("OldNestHost", "NewNestHost");
    plan.mapClass("OldNestMember", "NewNestMember");
    plan.mapClass("OldPermitted", "NewPermitted");
    plan.mapClass("OldGeneric", "NewGeneric");
    plan.mapClass("OldAnno", "NewAnno");
    plan.mapMethod("OldOuter", "oldOuter", "(LOldType;)LOldReturn;", "NewOuter", "newOuter",
                   "(LNewType;)LNewReturn;");
    plan.mapField("OldOwner", "oldComponent", "LOldType;", "NewOwner", "newComponent",
                  "LNewType;");

    const Bytes bytes = buildStructuralClass();

    // 面一：默认策略（仅 bytecode）—— 结构面改名，Record 组件签名/注解不动。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
        ASSERT_TRUE(cf);

        const jbc::core::AttrSlot* enclosingSlot = slotOf(*cf, cf->attrs, "EnclosingMethod");
        ASSERT_TRUE(enclosingSlot != nullptr);
        // typed 体公开入口读槽：两槽语义逐字段断言。
        {
            auto d = decodeEnclosingMethodBody(*cf, *enclosingSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& em  = static_cast<const jbc::core::EnclosingMethodAttr&>(*body);
            EXPECT_EQ("NewOuter", classTextOf(*cf, em.classCp));
            const auto& nat = cf->cp.at(em.methodNatCp);
            EXPECT_EQ("newOuter", utf8TextOf(*cf, nat.a));
            EXPECT_EQ("(LNewType;)LNewReturn;", utf8TextOf(*cf, nat.b));
        }

        // Nest 族三件 typed 体公开入口读槽。
        const jbc::core::AttrSlot* nestHostSlot = slotOf(*cf, cf->attrs, "NestHost");
        ASSERT_TRUE(nestHostSlot != nullptr);
        {
            auto d = jbc::core::decodeNestHostBody(*cf, *nestHostSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& nh  = static_cast<const jbc::core::NestHostAttr&>(*body);
            EXPECT_EQ("NewNestHost", classTextOf(*cf, nh.hostClassCp));
        }

        const jbc::core::AttrSlot* nestMembersSlot = slotOf(*cf, cf->attrs, "NestMembers");
        ASSERT_TRUE(nestMembersSlot != nullptr);
        {
            auto d = jbc::core::decodeNestMembersBody(*cf, *nestMembersSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& nm  = static_cast<const jbc::core::NestMembersAttr&>(*body);
            ASSERT_GE(nm.memberCps.size(), 1U);
            EXPECT_EQ("NewNestMember", classTextOf(*cf, nm.memberCps[0]));
        }

        const jbc::core::AttrSlot* permittedSlot = slotOf(*cf, cf->attrs, "PermittedSubclasses");
        ASSERT_TRUE(permittedSlot != nullptr);
        {
            auto d = jbc::core::decodePermittedSubclassesBody(*cf, *permittedSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& ps  = static_cast<const jbc::core::PermittedSubclassesAttr&>(*body);
            ASSERT_GE(ps.permittedCps.size(), 1U);
            EXPECT_EQ("NewPermitted", classTextOf(*cf, ps.permittedCps[0]));
        }

        const jbc::core::AttrSlot* innerSlot = slotOf(*cf, cf->attrs, "InnerClasses");
        ASSERT_TRUE(innerSlot != nullptr);
        // typed 体公开入口读槽（同上）：行三槽语义逐字段断言。
        {
            auto d = decodeInnerClassesBody(*cf, *innerSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& ic  = static_cast<const jbc::core::InnerClassesAttr&>(*body);
            ASSERT_GE(ic.rows.size(), 1U);
            EXPECT_EQ("NewOuter$NewInner", classTextOf(*cf, ic.rows[0].innerClassInfoCp));
            EXPECT_EQ("NewOuter", classTextOf(*cf, ic.rows[0].outerClassInfoCp));
            EXPECT_EQ("NewInner", utf8TextOf(*cf, ic.rows[0].innerNameCp));
        }

        // Record 组件 typed 体公开入口读槽。
        const jbc::core::AttrSlot* recordSlot = slotOf(*cf, cf->attrs, "Record");
        ASSERT_TRUE(recordSlot != nullptr);
        {
            auto d = jbc::core::decodeRecordBody(*cf, *recordSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& rec = static_cast<const jbc::core::RecordAttr&>(*body);
            ASSERT_EQ(1U, rec.components.size());
            const auto& comp = rec.components[0];
            EXPECT_EQ("newComponent", utf8TextOf(*cf, comp.nameCp));
            EXPECT_EQ("LNewType;", utf8TextOf(*cf, comp.descriptorCp));
            // 组件 Signature/注解属性未开面：原样保留。
            ASSERT_EQ(2U, comp.attrs.size());
            const jbc::core::AttrSlot* sigSlot = slotOf(*cf, comp.attrs, "Signature");
            ASSERT_TRUE(sigSlot != nullptr);
            const jbc::core::SignatureAttr* sig = signatureAttrOf(*cf, *sigSlot);
            ASSERT_TRUE(sig != nullptr);
            EXPECT_EQ("LOldGeneric;", utf8TextOf(*cf, sig->signatureCp));
            const jbc::core::AttrSlot* annoSlot =
                slotOf(*cf, comp.attrs, "RuntimeVisibleAnnotations");
            ASSERT_TRUE(annoSlot != nullptr);
            EXPECT_EQ("LOldAnno;", annotationTypeText(*cf, *annoSlot));
        }
    }

    // 面二：全开策略 —— Record 组件签名/注解一并重映射。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::all());
        ASSERT_TRUE(cf);
        const jbc::core::AttrSlot* recordSlot = slotOf(*cf, cf->attrs, "Record");
        ASSERT_TRUE(recordSlot != nullptr);
        {
            auto d = jbc::core::decodeRecordBody(*cf, *recordSlot);
            ASSERT_TRUE(d.is_ok());
            const auto body = std::move(d).unwrap();
            const auto& rec = static_cast<const jbc::core::RecordAttr&>(*body);
            ASSERT_EQ(1U, rec.components.size());
            const auto& comp = rec.components[0];
            EXPECT_EQ("newComponent", utf8TextOf(*cf, comp.nameCp));
            EXPECT_EQ("LNewType;", utf8TextOf(*cf, comp.descriptorCp));
            const jbc::core::AttrSlot* sigSlot = slotOf(*cf, comp.attrs, "Signature");
            ASSERT_TRUE(sigSlot != nullptr);
            const jbc::core::SignatureAttr* sig = signatureAttrOf(*cf, *sigSlot);
            ASSERT_TRUE(sig != nullptr);
            EXPECT_EQ("LNewGeneric;", utf8TextOf(*cf, sig->signatureCp));
            const jbc::core::AttrSlot* annoSlot =
                slotOf(*cf, comp.attrs, "RuntimeVisibleAnnotations");
            ASSERT_TRUE(annoSlot != nullptr);
            EXPECT_EQ("LNewAnno;", annotationTypeText(*cf, *annoSlot));
        }
    }
}

TEST(MjAsmRemapperTest, descriptorlessFieldRuleMatchesByOwnerAndName)
{
    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapField("OldOwner", "oldField", "", "NewOwner", "newField", "");

    const FieldRemapRule* rule = plan.findField("OldOwner", "oldField", "LOldType;");
    ASSERT_TRUE(rule != nullptr);
    EXPECT_EQ("", std::string(plan.pool().str(rule->oldKey.desc)));

    const Bytes bytes = buildDescriptorlessClass();
    auto        session = openSession(bytes);
    ASSERT_TRUE(session);
    auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
    ASSERT_TRUE(cf);

    const MemberInfo* field = fieldOf(*cf, "newField");
    ASSERT_TRUE(field != nullptr);
    EXPECT_EQ("LOldType;", utf8TextOf(*cf, field->descCp));

    auto out  = writeClassOf(*session);
    auto back = openSession(out);
    ASSERT_TRUE(back);
    const jbc::ir::Insn* getfield = insnAt(*back, "use", 1);
    ASSERT_TRUE(getfield != nullptr);
    const MemberRefText ref = memberRefOf(back->backing(), getfield->cp);
    ASSERT_TRUE(ref.ok);
    EXPECT_EQ("NewOwner", ref.owner);
    EXPECT_EQ("newField", ref.name);
    EXPECT_EQ("LOldType;", ref.desc);
}

TEST(MjAsmRemapperTest, policyControlsReflectionStringsAnnotationsAndSignatures)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldReflect", "pkg/NewReflect");
    plan.mapClass("pkg/OldNoise", "pkg/NewNoise");
    plan.mapClass("OldGeneric", "NewGeneric");
    plan.mapClass("OldMethodGeneric", "NewMethodGeneric");
    plan.mapClass("OldAnno", "NewAnno");

    const Bytes bytes = buildRemapClass();

    // 默认策略：签名/注解/反射字符串全部不动，改写器如实报 false。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto applied = mjbase::asm_remapper::applyMemberRemapPlan(*session, plan);
        ASSERT_FALSE(applied.is_err());
        EXPECT_FALSE(applied.unwrap());
        auto cf = parseClass(writeClassOf(*session));
        ASSERT_TRUE(cf);
        EXPECT_EQ("Ljava/lang/Object;LOldGeneric;", signatureOf(*cf, cf->attrs));
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        ASSERT_TRUE(annotationsOf(*cf, *annoSlot) != nullptr);
        EXPECT_EQ("LOldAnno;", annotationTypeText(*cf, *annoSlot));
        auto back = openSession(writeClassOf(*session));
        ASSERT_TRUE(back);
        const jbc::ir::Insn* ldc = insnAt(*back, "use", 0);
        ASSERT_TRUE(ldc != nullptr);
        const auto& entry = back->backing().cp.at(ldc->cp);
        EXPECT_EQ("pkg.OldReflect", utf8TextOf(back->backing(), entry.a));
    }

    // 全开：签名/注解/反射字符串各就各位；非类名字符串（pkg.OldNoise）保持。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::all());
        ASSERT_TRUE(cf);
        EXPECT_EQ("Ljava/lang/Object;LNewGeneric;", signatureOf(*cf, cf->attrs));
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        EXPECT_EQ("LNewAnno;", annotationTypeText(*cf, *annoSlot));

        const MemberInfo* field = fieldOf(*cf, "oldField");
        ASSERT_TRUE(field != nullptr);
        EXPECT_EQ("LNewGeneric;", signatureOf(*cf, const_cast<MemberInfo&>(*field).attrs));

        const MemberInfo* use = methodOf(*cf, "use");
        ASSERT_TRUE(use != nullptr);
        EXPECT_EQ("()LNewMethodGeneric;", signatureOf(*cf, const_cast<MemberInfo&>(*use).attrs));

        auto out  = writeClassOf(*session);
        auto back = openSession(out);
        ASSERT_TRUE(back);
        const std::vector<std::string> strings = ldcStringsOf(*back, "use");
        EXPECT_TRUE(contains(strings, "pkg.NewReflect"));
        EXPECT_TRUE(contains(strings, "pkg.OldNoise"));
        EXPECT_FALSE(contains(strings, "pkg.OldReflect"));
    }
}

TEST(MjAsmRemapperTest, reflectionPolicyRewritesConstantMemberLookupNames)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldOwner", "pkg/NewOwner");
    plan.mapField("pkg/OldOwner", "oldField", "I", "pkg/NewOwner", "renamedField", "I");
    plan.mapMethod("pkg/OldOwner", "oldMethod", "()V", "pkg/NewOwner", "renamedMethod", "()V");
    plan.mapMethod("pkg/OldOwner", "oldStringMethod", "(Ljava/lang/String;)V", "pkg/NewOwner",
                   "renamedStringMethod", "(Ljava/lang/String;)V");
    plan.mapMethod("pkg/OldOwner", "oldForNameStringMethod", "(Ljava/lang/String;)V",
                   "pkg/NewOwner", "renamedForNameStringMethod", "(Ljava/lang/String;)V");

    const Bytes bytes = buildReflectionMemberClass();

    // 默认策略：反射字符串不动（类面 pkg/OldOwner→pkg/NewOwner 照常生效）。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto applied = mjbase::asm_remapper::applyMemberRemapPlan(*session, plan);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        const std::vector<std::string> strings = ldcStringsOf(*session, "use");
        EXPECT_TRUE(contains(strings, "oldMethod"));
        EXPECT_TRUE(contains(strings, "oldField"));
    }

    // 反射字符串开启：三条 getDeclaredMethod/getMethod 与 getDeclaredField 的
    // 名称常量各自改名；forName 的类名常量随之改名。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto applied = mjbase::asm_remapper::applyMemberRemapPlan(
            *session, plan, RemapPolicy::bytecodeAndReflectionStrings());
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        const std::vector<std::string> strings = ldcStringsOf(*session, "use");
        EXPECT_TRUE(contains(strings, "renamedMethod"));
        EXPECT_TRUE(contains(strings, "renamedStringMethod"));
        EXPECT_TRUE(contains(strings, "renamedForNameStringMethod"));
        EXPECT_TRUE(contains(strings, "renamedField"));
        EXPECT_TRUE(contains(strings, "pkg.NewOwner"));
        EXPECT_FALSE(contains(strings, "oldMethod"));
        EXPECT_FALSE(contains(strings, "oldStringMethod"));
        EXPECT_FALSE(contains(strings, "oldForNameStringMethod"));
        EXPECT_FALSE(contains(strings, "oldField"));
        EXPECT_FALSE(contains(strings, "pkg.OldOwner"));
    }
}

TEST(MjAsmRemapperTest, reflectionMemberLookupKeepsAmbiguousOverloadName)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldOwner", "pkg/NewOwner");
    plan.mapMethod("pkg/OldOwner", "oldMethod", "()V", "pkg/NewOwner", "renamedMethod", "()V");
    plan.mapMethod("pkg/OldOwner", "oldMethod", "(Ljava/lang/String;)V", "pkg/NewOwner",
                   "renamedA", "(Ljava/lang/String;)V");

    const Bytes bytes = buildReflectionMemberClass();
    auto        session = openSession(bytes);
    ASSERT_TRUE(session);
    auto applied = mjbase::asm_remapper::applyMemberRemapPlan(
        *session, plan, RemapPolicy::bytecodeAndReflectionStrings());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    // 名称查询歧义：反射名称常量保持原名；声明面精确匹配照常改名。
    const std::vector<std::string> strings = ldcStringsOf(*session, "use");
    EXPECT_TRUE(contains(strings, "oldMethod"));
    EXPECT_FALSE(contains(strings, "renamedMethod"));
    EXPECT_FALSE(contains(strings, "renamedA"));

    auto out = writeClassOf(*session);
    ASSERT_FALSE(out.empty());
    auto cf = parseClass(out);
    ASSERT_TRUE(cf);
    EXPECT_TRUE(methodOf(*cf, "renamedMethod") != nullptr);
    EXPECT_TRUE(methodOf(*cf, "oldMethod") == nullptr);
}

TEST(MjAsmRemapperTest, policyControlsAnnotationClassLiteralElements)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/Holder", "pkg/NewHolder");
    plan.mapClass("pkg/Anno", "pkg/NewAnno");
    plan.mapClass("pkg/OldClass", "pkg/NewClass");

    const Bytes bytes = buildAnnotationClass();

    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto applied = mjbase::asm_remapper::applyMemberRemapPlan(*session, plan);
        ASSERT_FALSE(applied.is_err());
        // 注解面未开启：注解保持，但类头（pkg/Holder→pkg/NewHolder）已改名。
        EXPECT_TRUE(applied.unwrap());
        auto cf = parseClass(writeClassOf(*session));
        ASSERT_TRUE(cf);
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        ASSERT_TRUE(annotationsOf(*cf, *annoSlot) != nullptr);
        EXPECT_EQ("Lpkg/Anno;", annotationTypeText(*cf, *annoSlot));
        EXPECT_EQ("Lpkg/OldClass;", annotationElementText(*cf, *annoSlot));
    }

    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::all());
        ASSERT_TRUE(cf);
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        EXPECT_EQ("Lpkg/NewAnno;", annotationTypeText(*cf, *annoSlot));
        EXPECT_EQ("Lpkg/NewClass;", annotationElementText(*cf, *annoSlot));
    }
}

// 类 URI 门跟 bytecode 门走（不挂 resources）：改名类只重写字节内 name 而
// 不挪路径会产出坏 jar。
TEST(MjAsmRemapperTest, containerRemapMovesClassUriUnderBytecodeGate)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");
    plan.mapClass("pkg/OldProvider", "pkg/NewProvider");

    const Bytes serviceBytes  = toBytes("pkg/OldProvider\n");
    const Bytes manifestBytes = toBytes("Manifest-Version: 1.0\r\nMain-Class: pkg.OldName\r\n\r\n");
    auto buildContainer = [&serviceBytes, &manifestBytes] {
        mjbase::model::ResourceContainer container;
        addClassBytes(container, "pkg/OldName.class", buildSimpleClass("pkg/OldName"));
        container.addResource("META-INF/services/pkg/OldName",
                              std::make_unique<mjbase::model::UnknownResource>(
                                  "META-INF/services/pkg/OldName", serviceBytes));
        container.addResource(
            mjbase::jar::JarUtil::kManifestFileName,
            std::make_unique<mjbase::model::ManifestResource>(
                mjbase::model::ManifestResource::fromBytes(manifestBytes)));
        return container;
    };

    // bytecodeOnly：类字节与类 URI 随改名走；resources 档关着，services 与
    // manifest（细分门挂 resources 总门下）都不挪。
    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());

        EXPECT_TRUE(container.getResource("pkg/OldName.class") == nullptr);
        auto* moved = classResourceOf(container.getResource("pkg/NewName.class"));
        ASSERT_TRUE(moved != nullptr);
        auto cf = parseClass(moved->get());
        ASSERT_TRUE(cf);
        EXPECT_EQ("pkg/NewName", classTextOf(*cf, cf->thisClass));

        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/OldName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(serviceBytes, service->get());
        EXPECT_TRUE(container.getResource("META-INF/services/pkg/NewName") == nullptr);

        auto* manifestResource = manifestResourceOf(
            container.getResource(mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.OldName", manifestText(manifestResource->get(), "Main-Class"));
    }

    // resources 档开（all()）：services URI 与 manifest 主属性一并随动；类
    // URI 继续走 bytecode 门，与上一块同结果。
    {
        auto container = buildContainer();
        auto applied =
            mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());

        EXPECT_TRUE(container.getResource("pkg/OldName.class") == nullptr);
        auto* moved = classResourceOf(container.getResource("pkg/NewName.class"));
        ASSERT_TRUE(moved != nullptr);
        auto cf = parseClass(moved->get());
        ASSERT_TRUE(cf);
        EXPECT_EQ("pkg/NewName", classTextOf(*cf, cf->thisClass));

        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/NewName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(toBytes("pkg/NewProvider\n"), service->get());

        auto* manifestResource = manifestResourceOf(
            container.getResource(mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.NewName", manifestText(manifestResource->get(), "Main-Class"));
    }
}

TEST(MjAsmRemapperTest, remapsReflectionMemberAfterAliasWrapper)
{
    MemberRemapPlan plan;
    plan.mapMethod("pkg/Target", "oldMethod", "()V", "pkg/Target", "newMethod", "()V");

    mjbase::model::ResourceContainer container;
    addClassBytes(container, "pkg/Caller.class", buildAliasReflectionClass());
    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(
        container, plan, RemapPolicy::bytecodeAndReflectionStrings());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    auto* resource = classResourceOf(container.getResource("pkg/Caller.class"));
    ASSERT_TRUE(resource != nullptr);
    auto session = openSession(resource->get());
    ASSERT_TRUE(session);
    for (const std::string_view method :
         {"use", "fieldUse", "containerUse", "instanceUse"}) {
        const std::vector<std::string> strings = ldcStringsOf(*session, method);
        EXPECT_TRUE(contains(strings, "newMethod")) << method;
        EXPECT_FALSE(contains(strings, "oldMethod")) << method;
    }
    // consumedQueueUse 的 poll→checkcast 队列消费形态，AliasAnalysis 未建模
    //（fail-open 保留原名）。
    {
        const std::vector<std::string> strings = ldcStringsOf(*session, "consumedQueueUse");
        EXPECT_TRUE(contains(strings, "oldMethod"));
        EXPECT_FALSE(contains(strings, "newMethod"));
    }
}

TEST(MjAsmRemapperTest, containerRemapMovesClassResourceNamesWhenPolicyAllows)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");

    mjbase::model::ResourceContainer container;
    addClassBytes(container, "pkg/OldName.class", buildSimpleClass("pkg/OldName"));
    const Bytes textBytes{'O', 'l', 'd', 'N', 'a', 'm', 'e', '\n'};
    container.addResource("data.txt",
                          std::make_unique<mjbase::model::UnknownResource>("data.txt", textBytes));

    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    EXPECT_TRUE(container.getResource("pkg/OldName.class") == nullptr);
    auto* moved = classResourceOf(container.getResource("pkg/NewName.class"));
    ASSERT_TRUE(moved != nullptr);
    auto cf = parseClass(moved->get());
    ASSERT_TRUE(cf);
    EXPECT_EQ("pkg/NewName", classTextOf(*cf, cf->thisClass));

    auto* text = unknownResourceOf(container.getResource("data.txt"));
    ASSERT_TRUE(text != nullptr);
    EXPECT_EQ(textBytes, text->get());
}

TEST(MjAsmRemapperTest, containerRemapRewritesServiceMetadataWhenPolicyAllows)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");
    plan.mapClass("pkg/OldProvider", "pkg/NewProvider");

    const Bytes serviceBytes = toBytes("pkg/OldProvider\npkg/Other\n");
    auto buildContainer = [&serviceBytes] {
        mjbase::model::ResourceContainer container;
        container.addResource("META-INF/services/pkg/OldName",
                              std::make_unique<mjbase::model::UnknownResource>(
                                  "META-INF/services/pkg/OldName", serviceBytes));
        return container;
    };

    // 默认策略：服务文件完全不动。
    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan);
        ASSERT_FALSE(applied.is_err());
        EXPECT_FALSE(applied.unwrap());
        auto* service = unknownResourceOf(container.getResource("META-INF/services/pkg/OldName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(serviceBytes, service->get());
        EXPECT_TRUE(container.getResource("META-INF/services/pkg/NewName") == nullptr);
    }

    // resources 面：URI 与 provider 行各自改名；未映射行保持。
    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        EXPECT_TRUE(container.getResource("META-INF/services/pkg/OldName") == nullptr);
        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/NewName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(toBytes("pkg/NewProvider\npkg/Other\n"), service->get());
    }
}

TEST(MjAsmRemapperTest, containerRemapRewritesEmbeddedMappingTextWhenPolicyAllows)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");
    plan.mapClass("pkg/OldType", "pkg/NewType");
    plan.mapField("pkg/OldName", "oldField", "", "pkg/NewName", "renamedField", "");

    const Bytes mappingBytes = toBytes("pkg/OldName Lpkg/OldType;\npkg/OldName.oldField\n");
    mjbase::model::ResourceContainer container;
    container.addResource("mappings/old.tsrg",
                          std::make_unique<mjbase::model::UnknownResource>("mappings/old.tsrg",
                                                                           mappingBytes));

    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());
    auto* mapping = unknownResourceOf(container.getResource("mappings/old.tsrg"));
    ASSERT_TRUE(mapping != nullptr);
    // 映射文本语义：类 token 整体映射、描述符 token 重映射、成员 token 只随
    // owner 前缀映射（成员名是目标名，不做成员改名）。
    EXPECT_EQ(toBytes("pkg/NewName Lpkg/NewType;\npkg/NewName.oldField\n"), mapping->get());
}

TEST(MjAsmRemapperTest, containerRemapRewritesBusinessTextOnlyWhenExplicitlyAuthorized)
{
    MemberRemapPlan plan;
    plan.mapClass("OldName", "NewName");
    plan.mapClass("OldType", "NewType");

    const Bytes textBytes = toBytes("OldName and OldType\n");
    auto buildContainer = [&textBytes] {
        mjbase::model::ResourceContainer container;
        container.addResource("business.txt",
                              std::make_unique<mjbase::model::UnknownResource>("business.txt",
                                                                               textBytes));
        return container;
    };

    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
        ASSERT_FALSE(applied.is_err());
        EXPECT_FALSE(applied.unwrap());
        auto* text = unknownResourceOf(container.getResource("business.txt"));
        ASSERT_TRUE(text != nullptr);
        EXPECT_EQ(textBytes, text->get());
    }

    {
        RemapPolicy  policy    = RemapPolicy::all();
        policy.authorizedTextResourceUris.emplace_back(ca::str::Utf8String::from_cstr("business.txt"));
        auto      container = buildContainer();
        auto      applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, policy);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* text = unknownResourceOf(container.getResource("business.txt"));
        ASSERT_TRUE(text != nullptr);
        EXPECT_EQ(toBytes("NewName and NewType\n"), text->get());
    }
}

TEST(MjAsmRemapperTest, containerRemapRewritesManifestClassAttributesWhenPolicyAllows)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldMain", "pkg/NewMain");
    plan.mapClass("pkg/OldAgent", "pkg/NewAgent");
    plan.mapClass("pkg/OldPremain", "pkg/NewPremain");
    plan.mapClass("pkg/OldFx", "pkg/NewFx");
    plan.mapClass("pkg/OldOther", "pkg/NewOther");

    const Bytes manifestBytes = toBytes(
        "Manifest-Version: 1.0\r\nMain-Class: pkg.OldMain\r\nLauncher-Agent-Class: "
        "pkg.OldAgent\r\nPremain-Class: pkg.OldPremain\r\nAgent-Class: pkg.OldAgent\r\n"
        "JavaFX-Application-Class: pkg.OldFx\r\nX-Other: pkg.OldOther\r\n\r\n");
    auto buildContainer = [&manifestBytes] {
        mjbase::model::ResourceContainer container;
        container.addResource(
            mjbase::jar::JarUtil::kManifestFileName,
            std::make_unique<mjbase::model::ManifestResource>(
                mjbase::model::ManifestResource::fromBytes(manifestBytes)));
        return container;
    };

    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan);
        ASSERT_FALSE(applied.is_err());
        EXPECT_FALSE(applied.unwrap());
        auto* manifestResource = manifestResourceOf(container.getResource(
            mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.OldMain", manifestText(manifestResource->get(), "Main-Class"));
    }

    {
        auto container = buildContainer();
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* manifestResource = manifestResourceOf(container.getResource(
            mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        const mjbase::jar::Manifest& manifest = manifestResource->get();
        EXPECT_EQ("pkg.NewMain", manifestText(manifest, "Main-Class"));
        EXPECT_EQ("pkg.NewAgent", manifestText(manifest, "Launcher-Agent-Class"));
        EXPECT_EQ("pkg.NewPremain", manifestText(manifest, "Premain-Class"));
        EXPECT_EQ("pkg.NewAgent", manifestText(manifest, "Agent-Class"));
        EXPECT_EQ("pkg.NewFx", manifestText(manifest, "JavaFX-Application-Class"));
        // 非 class 形主属性不做类名口径改写。
        EXPECT_EQ("pkg.OldOther", manifestText(manifest, "X-Other"));
    }
}

TEST(MjAsmRemapperTest, resourceSubSwitchesGateManifestAndServiceLoader)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");
    plan.mapClass("pkg/OldProvider", "pkg/NewProvider");

    const Bytes serviceBytes = toBytes("pkg/OldProvider\n");
    auto buildContainer = [&serviceBytes] {
        mjbase::model::ResourceContainer container;
        container.addResource("META-INF/services/pkg/OldName",
                              std::make_unique<mjbase::model::UnknownResource>(
                                  "META-INF/services/pkg/OldName", serviceBytes));
        const Bytes manifestBytes = toBytes("Manifest-Version: 1.0\r\nMain-Class: pkg.OldName\r\n\r\n");
        container.addResource(
            mjbase::jar::JarUtil::kManifestFileName,
            std::make_unique<mjbase::model::ManifestResource>(
                mjbase::model::ManifestResource::fromBytes(manifestBytes)));
        return container;
    };

    // resources=true 但两个细分门全关：主属性与服务文件都保持。
    {
        RemapPolicy  policy = RemapPolicy::all();
        policy.manifest      = false;
        policy.serviceLoader = false;
        auto container      = buildContainer();
        auto applied        = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, policy);
        ASSERT_FALSE(applied.is_err());
        EXPECT_FALSE(applied.unwrap());
        auto* manifestResource = manifestResourceOf(container.getResource(
            mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.OldName", manifestText(manifestResource->get(), "Main-Class"));
        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/OldName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(serviceBytes, service->get());
    }

    // 只开 manifest：主属性改名，服务文件保持。
    {
        RemapPolicy  policy = RemapPolicy::all();
        policy.serviceLoader = false;
        auto container      = buildContainer();
        auto applied        = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, policy);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* manifestResource = manifestResourceOf(container.getResource(
            mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.NewName", manifestText(manifestResource->get(), "Main-Class"));
        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/OldName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(serviceBytes, service->get());
    }

    // 只开 serviceLoader：服务文件改名，主属性保持。
    {
        RemapPolicy  policy = RemapPolicy::all();
        policy.manifest      = false;
        auto container      = buildContainer();
        auto applied        = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, policy);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* manifestResource = manifestResourceOf(container.getResource(
            mjbase::jar::JarUtil::kManifestFileName));
        ASSERT_TRUE(manifestResource != nullptr);
        EXPECT_EQ("pkg.OldName", manifestText(manifestResource->get(), "Main-Class"));
        EXPECT_TRUE(container.getResource("META-INF/services/pkg/OldName") == nullptr);
        auto* service =
            unknownResourceOf(container.getResource("META-INF/services/pkg/NewName"));
        ASSERT_TRUE(service != nullptr);
        EXPECT_EQ(toBytes("pkg/NewProvider\n"), service->get());
    }
}

TEST(MjAsmRemapperTest, resourceRemapperKeepsAllPolicySurfacesIndependent)
{
    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapClass("OldIface", "NewIface");
    plan.mapClass("pkg/OldReflect", "pkg/NewReflect");
    plan.mapClass("pkg/OldNoise", "pkg/NewNoise");
    plan.mapClass("OldGeneric", "NewGeneric");
    plan.mapClass("OldMethodGeneric", "NewMethodGeneric");
    plan.mapClass("OldAnno", "NewAnno");
    plan.mapMethod("OldOwner", "oldMethod", "(LOldType;)LOldType;", "NewOwner", "newMethod",
                   "(LNewType;)LNewType;");
    plan.mapField("OldOwner", "oldField", "LOldType;", "NewOwner", "newField", "LNewType;");

    const Bytes bytes = buildRemapClass();

    RemapPolicy p1 = RemapPolicy::bytecodeOnly();
    RemapPolicy p2 = p1.clone();
    p2.reflectionStrings = true;
    RemapPolicy p3 = p2.clone();
    p3.annotations = true;
    RemapPolicy p4 = p3.clone();
    p4.signatures  = true;

    // p1：仅字节码面——类树改名；字符串/签名/注解保持。
    {
        mjbase::model::ResourceContainer container;
        addClassBytes(container, "OldOwner.class", bytes);
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, p1);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        // 类 URI 门 = bytecode：字节面改名即随类换 URI（旧 URI 移除）。
        EXPECT_TRUE(container.getResource("OldOwner.class") == nullptr);
        auto* resource = classResourceOf(container.getResource("NewOwner.class"));
        ASSERT_TRUE(resource != nullptr);
        auto session = openSession(resource->get());
        ASSERT_TRUE(session);
        EXPECT_TRUE(contains(ldcStringsOf(*session, "use"), "pkg.OldReflect"));
        auto cf = parseClass(resource->get());
        ASSERT_TRUE(cf);
        EXPECT_EQ("NewOwner", classTextOf(*cf, cf->thisClass));
        EXPECT_EQ("Ljava/lang/Object;LOldGeneric;", signatureOf(*cf, cf->attrs));
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        EXPECT_EQ("LOldAnno;", annotationTypeText(*cf, *annoSlot));
    }
    // p2：+反射字符串。
    {
        mjbase::model::ResourceContainer container;
        addClassBytes(container, "OldOwner.class", bytes);
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, p2);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* resource = classResourceOf(container.getResource("NewOwner.class"));
        ASSERT_TRUE(resource != nullptr);
        auto session = openSession(resource->get());
        ASSERT_TRUE(session);
        EXPECT_TRUE(contains(ldcStringsOf(*session, "use"), "pkg.NewReflect"));
        auto cf = parseClass(resource->get());
        ASSERT_TRUE(cf);
        EXPECT_EQ("Ljava/lang/Object;LOldGeneric;", signatureOf(*cf, cf->attrs));
    }
    // p3：+注解（签名仍保持）。
    {
        mjbase::model::ResourceContainer container;
        addClassBytes(container, "OldOwner.class", bytes);
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, p3);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* resource = classResourceOf(container.getResource("NewOwner.class"));
        ASSERT_TRUE(resource != nullptr);
        auto cf = parseClass(resource->get());
        ASSERT_TRUE(cf);
        const jbc::core::AttrSlot* annoSlot = slotOf(*cf, cf->attrs, "RuntimeVisibleAnnotations");
        ASSERT_TRUE(annoSlot != nullptr);
        EXPECT_EQ("LNewAnno;", annotationTypeText(*cf, *annoSlot));
        EXPECT_EQ("Ljava/lang/Object;LOldGeneric;", signatureOf(*cf, cf->attrs));
    }
    // p4：+签名。
    {
        mjbase::model::ResourceContainer container;
        addClassBytes(container, "OldOwner.class", bytes);
        auto applied   = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, p4);
        ASSERT_FALSE(applied.is_err());
        EXPECT_TRUE(applied.unwrap());
        auto* resource = classResourceOf(container.getResource("NewOwner.class"));
        ASSERT_TRUE(resource != nullptr);
        auto cf = parseClass(resource->get());
        ASSERT_TRUE(cf);
        EXPECT_EQ("Ljava/lang/Object;LNewGeneric;", signatureOf(*cf, cf->attrs));
    }
}

TEST(MjAsmRemapperTest, containerRemapPreservesDebugMetadata)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/Debug", "pkg/Release");
    plan.mapMethod("pkg/Debug", "debug", "(I)V", "pkg/Release", "shown", "(I)V");

    mjbase::model::ResourceContainer container;
    addClassBytes(container, "pkg/Debug.class", buildDebugClass());
    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    auto* resource = classResourceOf(container.getResource("pkg/Release.class"));
    ASSERT_TRUE(resource != nullptr);
    auto cf = parseClass(resource->get());
    ASSERT_TRUE(cf);
    EXPECT_EQ("pkg/Release", classTextOf(*cf, cf->thisClass));

    const MemberInfo* shown = methodOf(*cf, "shown");
    ASSERT_TRUE(shown != nullptr);
    const jbc::core::CodeAttr* code = codeOf(*cf, const_cast<MemberInfo&>(*shown));
    ASSERT_TRUE(code != nullptr);

    const jbc::core::AttrSlot* lntSlot = slotOf(*cf, code->attrs, "LineNumberTable");
    ASSERT_TRUE(lntSlot != nullptr);
    const auto* lnt = ca::core::tag_cast::cast<const jbc::core::LineNumberTableAttr>(lntSlot->peek());
    ASSERT_TRUE(lnt != nullptr);
    ASSERT_EQ(1U, lnt->rows.size());
    EXPECT_EQ(123U, lnt->rows[0].line);

    const std::vector<LvtRowText> rows = localVariablesOf(*cf, *code);
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("arg", rows[0].name);
    EXPECT_EQ("I", rows[0].desc);
    EXPECT_EQ(0U, rows[0].slot);
}

// ---------------------------------------------------------------------------
// MappingRemapper 用例。
// ---------------------------------------------------------------------------

TEST(MjAsmRemapperTest, mappingRemapperMapsClassAndMemberTexts)
{
    using Ref = ca::str::Utf8StringRef;
    mjbase::mapping::IntermediateMapping mappings;
    mappings.addClass(Ref::from_cstr("OldName"), Ref::from_cstr("NewName"));
    mappings.addClass(Ref::from_cstr("OldType"), Ref::from_cstr("NewType"));
    mappings.addField(Ref::from_cstr("OldName"), Ref::from_cstr("LOldType;"),
                      Ref::from_cstr("oldField"), Ref::from_cstr("newField"));
    mappings.addMethod(Ref::from_cstr("OldName"), Ref::from_cstr("()V"),
                       Ref::from_cstr("oldRun"), Ref::from_cstr("newRun"));

    MappingRemapper remapper(mappings);
    EXPECT_TRUE(remapper.hasMappings());
    EXPECT_EQ("NewName", std::string(remapper.map("OldName")));
    EXPECT_EQ("NewType", std::string(remapper.map("OldType")));
    EXPECT_TRUE(remapper.map("Unknown").empty());
    EXPECT_EQ("newField", std::string(remapper.mapField("OldName", "oldField", "LOldType;")));
    EXPECT_TRUE(remapper.mapField("OldName", "missing", "LOldType;").empty());
    EXPECT_EQ("newRun", std::string(remapper.mapMethod("OldName", "oldRun", "()V")));
    EXPECT_TRUE(remapper.mapMethod("OldName", "oldRun", "(I)V").empty());
}

TEST(MjAsmRemapperTest, mappingRemapperRewritesDescriptorsAndSignatures)
{
    using Ref = ca::str::Utf8StringRef;
    mjbase::mapping::IntermediateMapping mappings;
    mappings.addClass(Ref::from_cstr("OldOwner"), Ref::from_cstr("NewOwner"));
    mappings.addClass(Ref::from_cstr("OldType"), Ref::from_cstr("NewType"));

    MappingRemapper remapper(mappings);
    EXPECT_EQ("LNewType;", std::string(remapper.mapFieldDescriptor("LOldType;")));
    EXPECT_EQ("[LNewType;", std::string(remapper.mapFieldDescriptor("[LOldType;")));
    EXPECT_EQ("(LNewType;)LNewType;",
              std::string(remapper.mapMethodDescriptor("(LOldType;)LOldType;")));
    EXPECT_EQ("(LNewOwner;)LNewOwner;",
              std::string(remapper.mapMethodDescriptor("(LOldOwner;)LOldOwner;")));
    // 非描述符文本原样返回（Utf8Remapper 空命中语义）。
    EXPECT_EQ("I", std::string(remapper.mapFieldDescriptor("I")));
    EXPECT_EQ("Ljava/lang/Object;LNewType;",
              std::string(remapper.mapSignature("Ljava/lang/Object;LOldType;")));
    EXPECT_EQ("<T:Ljava/lang/Object;>(LNewType;)LNewOwner;",
              std::string(remapper.mapSignature("<T:Ljava/lang/Object;>(LOldType;)LOldOwner;")));
    EXPECT_TRUE(remapper.mapSignature("").empty());
}


// ── 增补平面类名（modified UTF-8 ↔ UTF-8 形态分裂）回归 ─────────────────────
//
// cp Utf8 是 modified UTF-8（U+1033B = ED A0 80 ED BC BB），zip 条目名/计划
// 键/资源文本是标准 UTF-8（F0 90 8C BB）。计划查表与 URI 比对必须跨形态
// 命中，否则字节码面 miss 而资源面 hit，产出 Main-Class 指新名而类未改写
// 的混合态 jar。

constexpr std::string_view kMutf8OmegaGoth =
    "\xCE\xA9\xED\xA0\x80\xED\xBC\xBB";   // cp 形：Ω + U+1033B（代理对各 3 字节）
constexpr std::string_view kUtf8OmegaGoth =
    "\xCE\xA9\xF0\x90\x8C\xBB";           // 规范形：同码点标准 UTF-8

TEST(MjAsmRemapperTest, containerRemapHitsSupplementaryPlaneAcrossEncodings)
{
    // 计划键是规范形（mjt 参数面/映射文件口径），cp 内是 modified UTF-8 形。
    MemberRemapPlan plan;
    plan.mapClass(std::string(kUtf8OmegaGoth), "Obf0");

    mjbase::model::ResourceContainer container;
    // zip 条目名按 jar 规范是标准 UTF-8 形。
    addClassBytes(container, std::string(kUtf8OmegaGoth) + ".class",
                  buildSimpleClass(std::string(kMutf8OmegaGoth)));
    const Bytes manifestBytes = toBytes(
        "Manifest-Version: 1.0\r\nMain-Class: \xCE\xA9\xF0\x90\x8C\xBB\r\n\r\n");
    container.addResource(
        mjbase::jar::JarUtil::kManifestFileName,
        std::make_unique<mjbase::model::ManifestResource>(
            mjbase::model::ManifestResource::fromBytes(manifestBytes)));

    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    // 条目 URI 随改名迁移，类字节 this_class 改写为同一新名。
    EXPECT_TRUE(container.getResource((std::string(kUtf8OmegaGoth) + ".class").c_str()) == nullptr);
    auto* moved = classResourceOf(container.getResource("Obf0.class"));
    ASSERT_TRUE(moved != nullptr);
    auto cf = parseClass(moved->get());
    ASSERT_TRUE(cf);
    EXPECT_EQ("Obf0", classTextOf(*cf, cf->thisClass));

    // 资源面与字节码面同批命中：MANIFEST 同步指向新名，无混合态。
    auto* manifestResource = manifestResourceOf(
        container.getResource(mjbase::jar::JarUtil::kManifestFileName));
    ASSERT_TRUE(manifestResource != nullptr);
    EXPECT_EQ("Obf0", manifestText(manifestResource->get(), "Main-Class"));
}

TEST(MjAsmRemapperTest, containerRemapFailsClosedWhenPlannedClassUnreadable)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");

    mjbase::model::ResourceContainer container;
    // URI 名在计划内的畸形类：字节读不出，资源面若改写将产出混合态，整批拒绝。
    const Bytes garbage{'F', '0', '0', 'D', 'B', 'A', 'B', 'E'};
    addClassBytes(container, "pkg/OldName.class", garbage);
    const Bytes manifestBytes = toBytes("Manifest-Version: 1.0\r\nMain-Class: pkg.OldName\r\n\r\n");
    container.addResource(
        mjbase::jar::JarUtil::kManifestFileName,
        std::make_unique<mjbase::model::ManifestResource>(
            mjbase::model::ManifestResource::fromBytes(manifestBytes)));

    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_TRUE(applied.is_err());

    // 容器零改动：类条目原样在原 URI，MANIFEST 原文保留。
    auto* untouched = classResourceOf(container.getResource("pkg/OldName.class"));
    ASSERT_TRUE(untouched != nullptr);
    EXPECT_EQ(garbage, untouched->get());
    auto* manifestResource = manifestResourceOf(
        container.getResource(mjbase::jar::JarUtil::kManifestFileName));
    ASSERT_TRUE(manifestResource != nullptr);
    EXPECT_EQ("pkg.OldName", manifestText(manifestResource->get(), "Main-Class"));
}

TEST(MjAsmRemapperTest, containerRemapSkipsUnplannedUnreadableClasses)
{
    MemberRemapPlan plan;
    plan.mapClass("pkg/OldName", "pkg/NewName");

    mjbase::model::ResourceContainer container;
    addClassBytes(container, "pkg/OldName.class", buildSimpleClass("pkg/OldName"));
    // 计划外的畸形类与本次改名无关：跳过，不阻塞整批。
    const Bytes garbage{'F', '0', '0', 'D', 'B', 'A', 'B', 'E'};
    addClassBytes(container, "pkg/Broken.class", garbage);

    auto applied = mjbase::asm_remapper::applyResourceRemapPlan(container, plan, RemapPolicy::all());
    ASSERT_FALSE(applied.is_err());
    EXPECT_TRUE(applied.unwrap());

    EXPECT_TRUE(container.getResource("pkg/OldName.class") == nullptr);
    auto* moved = classResourceOf(container.getResource("pkg/NewName.class"));
    ASSERT_TRUE(moved != nullptr);
    auto cf = parseClass(moved->get());
    ASSERT_TRUE(cf);
    EXPECT_EQ("pkg/NewName", classTextOf(*cf, cf->thisClass));
    // 计划外畸形类原样保留。
    EXPECT_TRUE(classResourceOf(container.getResource("pkg/Broken.class")) != nullptr);
}

// ---------------------------------------------------------------------------
// 结构化签名 / TypeAnnotation / 参数注解 / AnnotationDefault 面。
// ---------------------------------------------------------------------------

// 结构化签名映射的文法边界：解析树定界 + 段级 span 手术（非字符串替换）。
TEST(MjAsmRemapperTest, structuredSignatureMappingFollowsGrammarBoundaries)
{
    MemberRemapPlan plan;
    plan.mapClass("Old", "New");

    // 扁平段链：全名命中整段替换；数组维度原样。
    EXPECT_EQ("LNew;", std::string(plan.mapSignature("LOld;")));
    EXPECT_EQ("[LNew;", std::string(plan.mapSignature("[LOld;")));
    EXPECT_EQ("[[LNew;", std::string(plan.mapSignature("[[LOld;")));

    // 通配符三形态：无界 '*' 原样、上界/下界载荷内的类类型参与改写。
    EXPECT_EQ("LList<*>;", std::string(plan.mapSignature("LList<*>;")));
    EXPECT_EQ("LList<+LNew;>;", std::string(plan.mapSignature("LList<+LOld;>;")));
    EXPECT_EQ("LList<-LNew;>;", std::string(plan.mapSignature("LList<-LOld;>;")));

    // 泛型嵌套：类型实参内的类类型参与改写，类型变量原样。
    EXPECT_EQ("Ljava/util/List<LNew;>;",
              std::string(plan.mapSignature("Ljava/util/List<LOld;>;")));
    EXPECT_EQ("Ljava/util/List<Ljava/util/List<LNew;>;>;",
              std::string(plan.mapSignature("Ljava/util/List<Ljava/util/List<LOld;>;>;")));
    EXPECT_EQ("Ljava/util/Map<TK;LNew;>;",
              std::string(plan.mapSignature("Ljava/util/Map<TK;LOld;>;")));

    // 方法形态：参数/throws 参与改写，类型参数段名与类型变量原样。
    EXPECT_EQ("<T:Ljava/lang/Object;>([LNew;)TT;^LNew;",
              std::string(plan.mapSignature("<T:Ljava/lang/Object;>([LOld;)TT;^LOld;")));
    EXPECT_EQ("(LNew;)V", std::string(plan.mapSignature("(LOld;)V")));

    // 畸形输入 fail-closed：解析失败原样返回（清洗归 IllegalSignatureRemover）。
    EXPECT_EQ("LOld", std::string(plan.mapSignature("LOld")));
    EXPECT_EQ("LOld;;", std::string(plan.mapSignature("LOld;;")));

    // 单遍同时替换语义：A→B 与 B→C 并存时新名不被串链。
    MemberRemapPlan chain;
    chain.mapClass("A", "B");
    chain.mapClass("B", "C");
    EXPECT_EQ("LB;LC;", std::string(chain.mapSignature("LA;LB;")));
}

// 真嵌套段链（'.' 形态）与扁平 '$' 形态的等价改写；部件数不一致不命中。
TEST(MjAsmRemapperTest, structuredSignatureHandlesNestedSegmentChains)
{
    MemberRemapPlan nested;
    nested.mapClass("pkg/Box$Item", "pkg/NewBox$NewItem");

    // '$' 扁平形态：全名命中整段替换（跨形态写满单段）。
    EXPECT_EQ("Lpkg/NewBox$NewItem;", std::string(nested.mapSignature("Lpkg/Box$Item;")));
    // '.' 段链形态：部件对齐替换，段链结构与类型实参原样保留。
    EXPECT_EQ("Lpkg/NewBox<TT;>.NewItem;",
              std::string(nested.mapSignature("Lpkg/Box<TT;>.Item;")));
    // 类型实参里嵌套的段链类类型（深一层）同样命中。
    EXPECT_EQ("Ljava/util/List<Lpkg/NewBox<TT;>.NewItem;>;",
              std::string(nested.mapSignature("Ljava/util/List<Lpkg/Box<TT;>.Item;>;")));
    // 更深段链（两段后缀）：部件逐段消费。类型实参用合法类型变量
    // （'T' 前缀 + 标识符，如 TT;/TV;——裸 UU; 不是合法实参形态）。
    MemberRemapPlan deep;
    deep.mapClass("pkg/Box$Item$Leaf", "pkg/NB$NI$NL");
    EXPECT_EQ("Lpkg/NB<TT;>.NI<TV;>.NL;",
              std::string(deep.mapSignature("Lpkg/Box<TT;>.Item<TV;>.Leaf;")));

    // 部件数不一致：真嵌套链全名命中即整链坍缩为新扁平名（改名 pass 给嵌套
    // 类配独立新名的语义），链间 '.' 与链上实参随旧链结构一并消失。
    MemberRemapPlan flatten;
    flatten.mapClass("pkg/Box$Item", "pkg/Flatten");
    EXPECT_EQ("Lpkg/Flatten;",
              std::string(flatten.mapSignature("Lpkg/Box<TT;>.Item;")));
    EXPECT_EQ("Lpkg/Flatten;", std::string(flatten.mapSignature("Lpkg/Box$Item;")));
}

// Runtime*TypeAnnotations / ParameterAnnotations / AnnotationDefault
// 的结构化改写（typed 模型；type_path/target_info/行结构保真 + 门控面 copy-through）。
TEST(MjAsmRemapperTest, remapsTypeAndParameterAnnotationsStructurally)
{
    // 类级 RVTA：supertype 目标（0x10 指向 superclass）+ type_path 深入实参。
    test::TypeAnnotationSpec classTa;
    classTa.targetType = 0x10;
    classTa.index16    = 0xFFFF;   // superclass_case
    classTa.typePath   = {{3, 0}}; // 深入第一个类型实参（嵌套 type_path）
    classTa.anno.type  = "LOldTa;";
    classTa.anno.pairs.push_back({"v", test::ElementValue{'c', "LOldType;"}});

    test::FieldSpec field;
    field.access    = 0x0001;
    field.name      = "oldField";
    field.desc      = "Ljava/util/List;";
    field.signature = "Ljava/util/List<+LOldType;>;";   // 通配符上界
    // 字段级 RVTA（0x13 空载荷）+ 注解数组元素值（'[' 两项 'c'）。
    test::TypeAnnotationSpec fieldTa;
    fieldTa.anno.type = "LOldArrTa;";
    test::ElementValue arr;
    arr.tag = '[';
    arr.items.push_back(test::ElementValue{'c', "LOldType;"});
    arr.items.push_back(test::ElementValue{'c', "LOldOther;"});
    fieldTa.anno.pairs.push_back({"arr", arr});
    field.typeAnnotations.push_back(fieldTa);

    // 方法级 RVTA：返回类型位（0x14）+ '@' 嵌套注解元素值。
    test::AnnotationSpec innerAnno;
    innerAnno.type = "LOldInner;";
    innerAnno.pairs.push_back({"c", test::ElementValue{'c', "LOldOther;"}});
    test::TypeAnnotationSpec retTa;
    retTa.targetType = 0x14;
    retTa.anno.type  = "LOldRetTa;";
    test::ElementValue nestedElem;
    nestedElem.tag    = '@';
    nestedElem.nested = &innerAnno;
    retTa.anno.pairs.push_back({"n", nestedElem});

    // 方法体：INSTANCEOF 在 pc 2（ALOAD 0x19 0x00 两字节先行），Code 嵌套 RVTA
    // 以 0x43 指向它。
    test::TypeAnnotationSpec codeTa;
    codeTa.targetType = 0x43;
    codeTa.index16    = 2;
    codeTa.anno.type  = "LOldCodeTa;";

    test::MethodSpec use;
    use.access    = 0x0009;
    use.name      = "use";
    use.desc      = "(Ljava/lang/Object;)V";
    use.maxLocals = 1;
    use.emit      = [](test::CodeEmit& e) {
        e.varInsn(jbc::core::Op::ALOAD, 0);
        e.typeInsn(jbc::core::Op::INSTANCEOF, "OldType");
        e.op(jbc::core::Op::POP);
        e.op(jbc::core::Op::RETURN);
    };
    use.typeAnnotations.push_back(retTa);
    use.codeTypeAnnotations.push_back(codeTa);
    // 参数注解 RVPA：两行（行 1 一条注解带 'c' 值；行 2 空 = 无注解参数）。
    test::AnnotationSpec paramAnno;
    paramAnno.type = "LOldParamAnno;";
    paramAnno.pairs.push_back({"c", test::ElementValue{'c', "LOldType;"}});
    use.parameterAnnotations.push_back({paramAnno});
    use.parameterAnnotations.push_back({});

    // AnnotationDefault：注解类型方法的 'c' 默认值。
    test::MethodSpec withDefault;
    withDefault.access               = 0x0009;
    withDefault.name                 = "withDefault";
    withDefault.desc                 = "()V";
    withDefault.hasAnnotationDefault = true;
    withDefault.annotationDefault    = test::ElementValue{'c', "LOldType;"};

    ClassBytesBuilder b("OldOwner");
    b.addClassTypeAnnotation(classTa);
    b.addField(field);
    const Bytes bytes = b.assemble({use, withDefault});

    MemberRemapPlan plan;
    plan.mapClass("OldOwner", "NewOwner");
    plan.mapClass("OldType", "NewType");
    plan.mapClass("OldOther", "NewOther");
    plan.mapClass("OldTa", "NewTa");
    plan.mapClass("OldArrTa", "NewArrTa");
    plan.mapClass("OldInner", "NewInner");
    plan.mapClass("OldRetTa", "NewRetTa");
    plan.mapClass("OldCodeTa", "NewCodeTa");
    plan.mapClass("OldParamAnno", "NewParamAnno");

    // 面一：bytecodeOnly —— 注解/签名族全部 copy-through（门控面）。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session != nullptr);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeOnly());
        ASSERT_TRUE(cf != nullptr);
        MemberInfo* f = fieldOf(*cf, "oldField");
        ASSERT_TRUE(f != nullptr);
        EXPECT_EQ("Ljava/util/List<+LOldType;>;", signatureOf(*cf, f->attrs));
        const jbc::core::AttrSlot* taSlot =
            slotOf(*cf, f->attrs, "RuntimeVisibleTypeAnnotations");
        ASSERT_TRUE(taSlot != nullptr);
        const auto* taBody = typeAnnotationsOf(*cf, *taSlot);
        ASSERT_TRUE(taBody != nullptr);
        ASSERT_EQ(1U, taBody->annotations.size());
        EXPECT_EQ("LOldArrTa;", utf8TextOf(*cf, taBody->annotations[0].typeIndexCp));
    }

    // 面二：bytecodeAndMetadata —— 全族结构化改写。
    {
        auto session = openSession(bytes);
        ASSERT_TRUE(session != nullptr);
        auto cf = applyAndReparse(*session, plan, RemapPolicy::bytecodeAndMetadata());
        ASSERT_TRUE(cf != nullptr);

        // 类级：target_type/supertype/type_path 保真 + type_index/元素值改写。
        const jbc::core::AttrSlot* classTaSlot =
            slotOf(*cf, cf->attrs, "RuntimeVisibleTypeAnnotations");
        ASSERT_TRUE(classTaSlot != nullptr);
        const auto* classTaBody = typeAnnotationsOf(*cf, *classTaSlot);
        ASSERT_TRUE(classTaBody != nullptr);
        ASSERT_EQ(1U, classTaBody->annotations.size());
        {
            const auto& ta = classTaBody->annotations[0];
            EXPECT_EQ(0x10, ta.targetType);
            EXPECT_EQ(0xFFFFU, ta.supertypeIndex);
            ASSERT_EQ(1U, ta.typePath.size());
            EXPECT_EQ(3, ta.typePath[0].kind);
            EXPECT_EQ(0, ta.typePath[0].typeArgIndex);
            EXPECT_EQ("LNewTa;", utf8TextOf(*cf, ta.typeIndexCp));
            ASSERT_EQ(1U, ta.values.size());
            EXPECT_EQ("LNewType;", utf8TextOf(*cf, ta.values[0].second.cp));
        }

        // 字段：泛型签名通配符边界 + 注解数组元素逐项改写。
        MemberInfo* f = fieldOf(*cf, "oldField");
        ASSERT_TRUE(f != nullptr);
        EXPECT_EQ("Ljava/util/List<+LNewType;>;", signatureOf(*cf, f->attrs));
        const jbc::core::AttrSlot* fTaSlot =
            slotOf(*cf, f->attrs, "RuntimeVisibleTypeAnnotations");
        ASSERT_TRUE(fTaSlot != nullptr);
        {
            const auto* body = typeAnnotationsOf(*cf, *fTaSlot);
            ASSERT_TRUE(body != nullptr);
            ASSERT_EQ(1U, body->annotations.size());
            EXPECT_EQ(0x13, body->annotations[0].targetType);
            EXPECT_EQ("LNewArrTa;", utf8TextOf(*cf, body->annotations[0].typeIndexCp));
            ASSERT_EQ(1U, body->annotations[0].values.size());
            const auto& arrVal = body->annotations[0].values[0].second;
            ASSERT_EQ(2U, arrVal.items.size());
            EXPECT_EQ("LNewType;", utf8TextOf(*cf, arrVal.items[0].cp));
            EXPECT_EQ("LNewOther;", utf8TextOf(*cf, arrVal.items[1].cp));
        }

        // 方法：返回位 type annotation（嵌套 '@'）+ 参数注解行结构 + Code 嵌套。
        MemberInfo* m = methodOf(*cf, "use");
        ASSERT_TRUE(m != nullptr);
        const jbc::core::AttrSlot* mTaSlot =
            slotOf(*cf, m->attrs, "RuntimeVisibleTypeAnnotations");
        ASSERT_TRUE(mTaSlot != nullptr);
        {
            const auto* body = typeAnnotationsOf(*cf, *mTaSlot);
            ASSERT_TRUE(body != nullptr);
            ASSERT_EQ(1U, body->annotations.size());
            EXPECT_EQ(0x14, body->annotations[0].targetType);
            EXPECT_EQ("LNewRetTa;", utf8TextOf(*cf, body->annotations[0].typeIndexCp));
            ASSERT_EQ(1U, body->annotations[0].values.size());
            const auto& nestedVal = body->annotations[0].values[0].second;
            ASSERT_TRUE(nestedVal.nested != nullptr);
            EXPECT_EQ("LNewInner;", utf8TextOf(*cf, nestedVal.nested->typeCp));
            ASSERT_EQ(1U, nestedVal.nested->values.size());
            EXPECT_EQ("LNewOther;",
                      utf8TextOf(*cf, nestedVal.nested->values[0].second.cp));
        }
        const jbc::core::AttrSlot* paSlot =
            slotOf(*cf, m->attrs, "RuntimeVisibleParameterAnnotations");
        ASSERT_TRUE(paSlot != nullptr);
        {
            const auto* body = parameterAnnotationsOf(*cf, *paSlot);
            ASSERT_TRUE(body != nullptr);
            // 行结构保真：两行（行 2 空 = 无注解参数），行 1 注解全改写。
            ASSERT_EQ(2U, body->parameters.size());
            ASSERT_EQ(1U, body->parameters[0].size());
            EXPECT_EQ("LNewParamAnno;",
                      utf8TextOf(*cf, body->parameters[0][0].typeCp));
            ASSERT_EQ(1U, body->parameters[0][0].values.size());
            EXPECT_EQ("LNewType;",
                      utf8TextOf(*cf, body->parameters[0][0].values[0].second.cp));
            EXPECT_EQ(0U, body->parameters[1].size());
        }
        const jbc::core::CodeAttr* code = codeOf(*cf, *m);
        ASSERT_TRUE(code != nullptr);
        const jbc::core::AttrSlot* codeTaSlot =
            slotOf(*cf, code->attrs, "RuntimeVisibleTypeAnnotations");
        ASSERT_TRUE(codeTaSlot != nullptr);
        {
            const auto* body = typeAnnotationsOf(*cf, *codeTaSlot);
            ASSERT_TRUE(body != nullptr);
            ASSERT_EQ(1U, body->annotations.size());
            EXPECT_EQ(0x43, body->annotations[0].targetType);
            EXPECT_EQ(2U, body->annotations[0].offset);   // instanceof pc 保真
            EXPECT_EQ("LNewCodeTa;", utf8TextOf(*cf, body->annotations[0].typeIndexCp));
        }

        // AnnotationDefault：typed 体 'c' 默认值改写。
        MemberInfo* d = methodOf(*cf, "withDefault");
        ASSERT_TRUE(d != nullptr);
        const jbc::core::AttrSlot* adSlot = slotOf(*cf, d->attrs, "AnnotationDefault");
        ASSERT_TRUE(adSlot != nullptr);
        {
            const auto* body = annotationDefaultOf(*cf, *adSlot);
            ASSERT_TRUE(body != nullptr);
            EXPECT_EQ('c', body->defaultValue.tag);
            EXPECT_EQ("LNewType;", utf8TextOf(*cf, body->defaultValue.cp));
        }
    }
}

// 规则查询的结果由规则加入的顺序决定，和规则怎么存无关：精确规则优先于
// 无描述符规则，同键重复取第一条，按名查询在改名目标不一致时返回空，
// 一致时取最后一条。
TEST(MjAsmRemapperTest, memberRuleLookupFollowsRuleOrder)
{
    MemberRemapPlan fields;
    fields.mapField("Owner", "field", "", "Owner", "byName", "");
    fields.mapField("Owner", "field", "I", "Owner", "exactFirst", "I");
    fields.mapField("Owner", "field", "I", "Owner", "exactSecond", "I");

    // 无描述符规则排在前，带描述符的查询仍命中精确规则，同键重复取第一条。
    const FieldRemapRule* exact = fields.findField("Owner", "field", "I");
    ASSERT_NE(exact, nullptr);
    EXPECT_EQ("exactFirst", std::string(fields.pool().str(exact->newKey.name)));
    // 描述符对不上任何精确规则时退到无描述符规则；空描述符查询同样命中它。
    const FieldRemapRule* loose = fields.findField("Owner", "field", "J");
    ASSERT_NE(loose, nullptr);
    EXPECT_EQ("byName", std::string(fields.pool().str(loose->newKey.name)));
    const FieldRemapRule* emptyDesc = fields.findField("Owner", "field", "");
    ASSERT_NE(emptyDesc, nullptr);
    EXPECT_EQ("byName", std::string(fields.pool().str(emptyDesc->newKey.name)));
    EXPECT_EQ(fields.findField("Owner", "other", "I"), nullptr);
    EXPECT_EQ(fields.findField("Other", "field", "I"), nullptr);
    // 改名目标不一致，按名查询返回空。
    EXPECT_EQ(fields.findFieldByName("Owner", "field"), nullptr);
    EXPECT_EQ(fields.findFieldByName("Owner", "other"), nullptr);

    MemberRemapPlan methods;
    methods.mapMethod("Owner", "run", "()V", "Owner", "first", "()V");
    methods.mapMethod("Owner", "run", "()V", "Owner", "second", "()V");
    methods.mapMethod("Owner", "call", "(I)V", "Owner", "same", "(I)V");
    methods.mapMethod("Owner", "call", "(J)V", "Owner", "same", "(J)V");
    methods.mapMethod("Owner", "load", "(I)V", "Owner", "loadA", "(I)V");
    methods.mapMethod("Owner", "load", "(J)V", "Owner", "loadB", "(J)V");

    const MethodRemapRule* method = methods.findMethod("Owner", "run", "()V");
    ASSERT_NE(method, nullptr);
    EXPECT_EQ("first", std::string(methods.pool().str(method->newKey.name)));
    // 方法查询没有无描述符兜底。
    EXPECT_EQ(methods.findMethod("Owner", "run", "(I)V"), nullptr);
    // 改名目标一致时按名查询返回最后一条，不一致返回空。
    const MethodRemapRule* same = methods.findMethodByName("Owner", "call");
    ASSERT_NE(same, nullptr);
    EXPECT_EQ("same", std::string(methods.pool().str(same->newKey.name)));
    EXPECT_EQ("(J)V", std::string(methods.pool().str(same->oldKey.desc)));
    EXPECT_EQ(methods.findMethodByName("Owner", "load"), nullptr);
    EXPECT_EQ(methods.findMethodByName("Other", "run"), nullptr);
}

}   // namespace

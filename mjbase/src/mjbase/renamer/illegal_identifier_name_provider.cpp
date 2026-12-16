/// @file        illegal_identifier_name_provider.cpp
/// @brief       非法标识符强制改名 provider 实现（确定性兜底名 + 反射门）。
#include "mjbase/renamer/illegal_identifier_name_provider.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "mjbase/asm/analyzer/alias_analysis.hpp"
#include "mjbase/renamer/name_rules.hpp"
#include "mjbase/renamer/reflection_surface.hpp"

namespace mjbase::renamer {

using mjbase::reference::ReferenceIndex;

namespace {

/// 名字需要强制改名的判定：不可直书源码（非法标识符 / 关键字 / 字面量）。
bool nameNeedsSanitizing(std::string_view name)
{
    if (isJavaLiteralName(name)) return true;
    return !isLegalMemberName(name);
}

}   // namespace

IllegalIdentifierNameProvider::IllegalIdentifierNameProvider(
    IllegalIdentifierNameProviderConfig config)
    : config_(std::move(config))
{}

std::string_view IllegalIdentifierNameProvider::name() const
{
    return "illegal-identifier";
}

ca::core::Result<std::vector<NameProposal>, ca::str::Utf8String>
IllegalIdentifierNameProvider::propose(const RenameContext& context)
{
    const ReferenceIndex&  index    = context.references();
    const ReflectionSurface surface = ReflectionSurface::collect(index);

    std::vector<NameProposal> proposals;

    // owner 序：内部名字典序（确定性）；ACC_MODULE 诱饵类跳过。
    std::vector<std::string> owners;
    for (const auto& declared : index.classDeclarations()) {
        if ((declared.access & 0x8000) != 0) continue;
        owners.push_back(std::string(declared.name));
    }
    std::sort(owners.begin(), owners.end());

    const std::string rationale(
        asm_analyzer::aliasInterned(
            "old name is not a legal java identifier or hits keyword/literal"));

    for (const auto& owner : owners) {
        // ── 方法：非法名 + 反射门（自身槽 / override 闭包成员 / 继承别名槽）──
        std::vector<std::pair<std::string_view, std::string_view>> methods;
        for (const auto& decl : index.declaredMethodsIn(owner)) {
            methods.emplace_back(decl.method.name, decl.method.desc);
        }
        std::sort(methods.begin(), methods.end());
        for (const auto& [methodName, methodDesc] : methods) {
            if (isReservedMethodName(methodName)) continue;
            if (!nameNeedsSanitizing(methodName)) continue;
            if (surface.methodBlocked(owner, methodName, methodDesc)) continue;

            // override 闭包整组同改的反射安全：任一闭包成员被反射触碰则不提议。
            bool                     closureBlocked = false;
            std::vector<std::string> closureOwners;
            if (auto component = context.overrideComponentOf(owner, methodName, methodDesc);
                component.is_ok()) {
                for (const auto& member : std::move(component).unwrap()) {
                    closureOwners.emplace_back(member.owner);
                    if (surface.methodBlocked(member.owner, member.name, member.desc)) {
                        closureBlocked = true;
                    }
                }
            }
            if (closureBlocked) continue;
            if (closureOwners.empty()) closureOwners.push_back(owner);

            // 闭世界继承别名槽的反射安全：容器类继承了该 override 组件（自身
            // 未声明）且其上存在同名反射事实时不提议（保守超集，同证据
            // provider 口径：引擎侧别名规则只铺闭世界子类，开世界继承者上
            // 的事实同样阻断）。
            bool aliasBlocked = false;
            for (const auto& declared : index.classDeclarations()) {
                const std::string_view heir = declared.name;
                if (heir == std::string_view(owner)) continue;
                if (context.methodExists(heir, methodName, methodDesc)) continue;
                bool inheritsClosure = false;
                for (const auto& closureOwner : closureOwners) {
                    if (context.isSubType(heir, closureOwner)) {
                        inheritsClosure = true;
                        break;
                    }
                }
                if (!inheritsClosure) continue;
                if (surface.methodBlocked(heir, methodName, methodDesc)) {
                    aliasBlocked = true;
                    break;
                }
            }
            if (aliasBlocked) continue;

            const std::string newName = sanitizeMemberName(methodName);
            if (newName == std::string(methodName)) continue;   // no-op 防御

            NameProposal proposal(ProposalKind::Method,
                                  owner,
                                  methodName,
                                  methodDesc,
                                  newName,
                                  config_.confidence,
                                  std::string_view{});   // source 由引擎回填 provider 名
            proposal.rationale = rationale;
            proposals.push_back(std::move(proposal));
        }

        // ── 字段：非法名 + 反射门（自身槽 / 继承字段别名槽）──
        std::vector<std::pair<std::string_view, std::string_view>> fields;
        for (const auto& decl : index.declaredFieldsIn(owner)) {
            fields.emplace_back(decl.field.name, decl.field.desc);
        }
        std::sort(fields.begin(), fields.end());
        for (const auto& [fieldName, fieldDesc] : fields) {
            if (!nameNeedsSanitizing(fieldName)) continue;
            if (surface.fieldBlocked(owner, fieldName, fieldDesc)) continue;

            // 继承字段别名槽的反射安全（保守口径：命中反射事实的子类型一律
            // 视为别名槽风险，不区分遮蔽声明；同证据 provider 口径）。
            bool aliasBlocked = false;
            for (const auto& declared : index.classDeclarations()) {
                const std::string_view heir = declared.name;
                if (heir == std::string_view(owner)) continue;
                if (!context.isSubType(heir, owner)) continue;
                if (surface.fieldBlocked(heir, fieldName, fieldDesc)) {
                    aliasBlocked = true;
                    break;
                }
            }
            if (aliasBlocked) continue;

            const std::string newName = sanitizeMemberName(fieldName);
            if (newName == std::string(fieldName)) continue;   // no-op 防御

            NameProposal proposal(ProposalKind::Field,
                                  owner,
                                  fieldName,
                                  fieldDesc,
                                  newName,
                                  config_.confidence,
                                  std::string_view{});
            proposal.rationale = rationale;
            proposals.push_back(std::move(proposal));
        }
    }
    return ca::core::Ok(std::move(proposals));
}

}   // namespace mjbase::renamer

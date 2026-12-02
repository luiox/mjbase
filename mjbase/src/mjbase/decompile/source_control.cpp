#include "source_control.hpp"

#include "jvm_internal.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace mjbase::decompile::detail {
namespace {

using Exit = SourceBlock::Exit;
using Id = ca::usize;
constexpr Id absent = std::numeric_limits<Id>::max();

void writeIndented(std::string& out, std::string_view indent, Id depth, std::string_view text)
{
    for (;;) {
        const Id next = text.find('\n');
        out.append(indent);
        out.append(depth * 4, ' ');
        out.append(text.substr(0, next));
        out += '\n';
        if (next == std::string_view::npos) return;
        text.remove_prefix(next + 1);
    }
}

/// A rope avoids repeatedly copying all the source lines when folding a long chain.
/// Rendering is iterative, as a valid method can contain thousands of basic blocks.
class Lines
{
    struct Piece
    {
        Id first{};
        Id second{};
        bool nested{};
        std::string text;
    };
    std::vector<Piece> pieces_{{}};

public:
    Id text(std::string value)
    {
        pieces_.push_back({0, 0, false, std::move(value)});
        return pieces_.size() - 1;
    }

    Id join(Id first, Id second)
    {
        if (!first || !second) return first ? first : second;
        pieces_.push_back({first, second, false, {}});
        return pieces_.size() - 1;
    }

    Id nest(Id body)
    {
        if (!body) return 0;
        pieces_.push_back({body, 0, true, {}});
        return pieces_.size() - 1;
    }

    Id scope(std::string head, Id body)
    {
        return join(text(std::move(head)), join(nest(body), text("}")));
    }

    bool render(Id root, std::string& out, std::string_view indent) const
    {
        std::string buffer;
        std::vector<std::pair<Id, Id>> pending{{root, 0}};
        while (!pending.empty()) {
            const auto [index, depth] = pending.back();
            pending.pop_back();
            if (!index) continue;
            // Very deep source is expensive in both javac and rendered indentation.
            if (depth > 128) return false;
            const auto& piece = pieces_[index];
            if (piece.first) {
                if (piece.second) pending.emplace_back(piece.second, depth);
                pending.emplace_back(piece.first, depth + (piece.nested ? 1 : 0));
            } else {
                writeIndented(buffer, indent, depth, piece.text);
            }
        }
        out += buffer;
        return true;
    }
};

struct Transfer
{
    Exit kind{Exit::Terminal};
    const SourceBlock* source{};
    std::vector<Id> successors; // unique; a branch lists its true successor first
};

struct Node
{
    Id lines{};
    Id incoming{};
    Transfer flow;
    bool active{true};
};

using Index = std::unordered_map<ca::u32, Id>;

/// Validate the complete edge domain before interpreting PCs as indices.
std::optional<Index> indexBlocks(const std::vector<SourceBlock>& blocks)
{
    if (blocks.empty()) return std::nullopt;
    Index index;
    for (Id i = 0; i < blocks.size(); ++i)
        if (!index.emplace(blocks[i].pc, i).second) return std::nullopt;
    for (const auto& block : blocks) {
        if (block.exit != Exit::Terminal && !index.count(block.target)) return std::nullopt;
        if (block.exit == Exit::Branch && !index.count(block.fallthrough)) return std::nullopt;
        if (block.exit == Exit::Branch || block.exit == Exit::Switch) {
            if (block.condition.empty()) return std::nullopt;
        }
        if (block.exit == Exit::Switch) {
            std::unordered_set<ca::i32> keys;
            for (auto [key, pc] : block.cases)
                if (!index.count(pc) || !keys.insert(key).second) return std::nullopt;
        }
    }
    return index;
}

Transfer edges(const SourceBlock& block, const Index& index)
{
    Transfer flow{block.exit, &block, {}};
    if (block.exit == Exit::Jump || block.exit == Exit::Branch)
        flow.successors.push_back(index.at(block.target));
    if (block.exit == Exit::Branch && block.fallthrough != block.target)
        flow.successors.push_back(index.at(block.fallthrough));
    if (block.exit == Exit::Switch) {
        std::unordered_set<ca::u32> seen;
        for (auto [key, pc] : block.cases)
            if (seen.insert(pc).second) flow.successors.push_back(index.at(pc));
        if (seen.insert(block.target).second) flow.successors.push_back(index.at(block.target));
    }
    return flow;
}

std::string predicate(const std::string& condition, bool positive)
{
    return positive ? condition : "!(" + condition + ")";
}

class Reducer
{
    Lines lines_;
    std::vector<Node> nodes_;
    Id active_;
    std::vector<ca::u32> pcs_;

    /// Exclusive ownership of a region is what permits moving it into a branch.
    /// Never consume method entry: invocation itself is an additional incoming edge.
    bool owns(Id parent, Id child) const
    {
        return child != parent && child != 0 && nodes_[child].incoming == 1;
    }

    Transfer detach(Id index)
    {
        Transfer flow = std::move(nodes_[index].flow);
        nodes_[index].flow = {};
        for (Id next : flow.successors) --nodes_[next].incoming;
        return flow;
    }

    void replace(Id index, Transfer flow)
    {
        detach(index);
        for (Id next : flow.successors) ++nodes_[next].incoming;
        nodes_[index].flow = std::move(flow);
    }

    void jump(Id index, Id next)
    {
        replace(index, {Exit::Jump, nullptr, {next}});
    }

    Id consume(Id index)
    {
        detach(index);
        nodes_[index].active = false;
        --active_;
        return nodes_[index].lines;
    }

    bool jumpTo(Id index, Id target) const
    {
        const auto& flow = nodes_[index].flow;
        return flow.kind == Exit::Jump && flow.successors.front() == target;
    }

    bool chain(Id index)
    {
        const Id next = nodes_[index].flow.successors.front();
        if (next == index) {
            nodes_[index].lines = lines_.scope("while (true) {", nodes_[index].lines);
            replace(index, {});
        } else {
            if (!owns(index, next)) return false;
            auto tail = detach(next);
            nodes_[index].lines = lines_.join(nodes_[index].lines, consume(next));
            replace(index, std::move(tail));
        }
        return true;
    }

    Id ifElse(const std::string& condition, Id yes, Id no)
    {
        auto header = lines_.join(lines_.text("if (" + condition + ") {"), lines_.nest(yes));
        if (no) {
            header = lines_.join(header, lines_.text("} else {"));
            header = lines_.join(header, lines_.nest(no));
        }
        return lines_.join(header, lines_.text("}"));
    }

    bool branch(Id index)
    {
        auto& node = nodes_[index];
        const auto& condition = node.flow.source->condition;
        const Id yes = node.flow.successors.front();
        if (node.flow.successors.size() == 1) {
            // Both outcomes still evaluate a potentially throwing or effectful condition.
            node.lines = lines_.join(node.lines, ifElse(condition, 0, 0));
            jump(index, yes);
            return true;
        }
        const Id no = node.flow.successors.back();
        for (bool positive : {true, false}) {
            const Id body = positive ? yes : no;
            const Id exit = positive ? no : yes;
            if (body == index || (owns(index, body) && jumpTo(body, index))) {
                // A conditional break is legal even when javac folds the test to a constant.
                // Keep every header statement inside the loop, before its test.
                Id loop = lines_.join(node.lines,
                    lines_.text("if (" + predicate(condition, !positive) + ") break;"));
                if (body != index) loop = lines_.join(loop, consume(body));
                node.lines = lines_.scope("while (true) {", loop);
                jump(index, exit);
                return true;
            }
        }

        const auto& a = nodes_[yes].flow;
        const auto& b = nodes_[no].flow;
        const bool bothEnd = a.kind == Exit::Terminal && b.kind == Exit::Terminal;
        const bool sameJoin = a.kind == Exit::Jump && b.kind == Exit::Jump &&
                              a.successors.front() == b.successors.front();
        if (owns(index, yes) && owns(index, no) && (bothEnd || sameJoin)) {
            const Id join = sameJoin ? a.successors.front() : absent;
            Id left = consume(yes);
            Id right = consume(no);
            node.lines = lines_.join(node.lines, ifElse(condition, left, right));
            if (join == absent) replace(index, {});
            else jump(index, join);
            return true;
        }

        for (bool positive : {true, false}) {
            const Id arm = positive ? yes : no;
            const Id following = positive ? no : yes;
            if (!owns(index, arm)) continue;
            if (nodes_[arm].flow.kind != Exit::Terminal && !jumpTo(arm, following)) continue;
            node.lines = lines_.join(node.lines, ifElse(predicate(condition, positive), consume(arm), 0));
            jump(index, following);
            return true;
        }
        return false;
    }

    bool selection(Id index)
    {
        auto& node = nodes_[index];
        const auto& succ = node.flow.successors;
        // Every case ends locally, or transfers to one common continuation. That
        // continuation can itself have a label (e.g. a default doing no work).
        Id join = absent;
        for (Id arm : succ) {
            Id destination;
            if (!owns(index, arm)) destination = arm;
            else if (nodes_[arm].flow.kind == Exit::Jump) destination = nodes_[arm].flow.successors.front();
            else if (nodes_[arm].flow.kind == Exit::Terminal) continue;
            else return false;
            if (join != absent && join != destination) return false;
            join = destination;
        }
        const auto& source = *node.flow.source;
        std::unordered_map<ca::u32, Id> labels;
        for (auto [key, pc] : source.cases) {
            auto& group = labels[pc];
            group = lines_.join(group, lines_.text("case " + std::to_string(key) + ":"));
        }
        labels[source.target] = lines_.join(labels[source.target], lines_.text("default:"));
        Id body = 0;
        for (Id arm : succ) {
            Id code = 0;
            const bool needsBreak = arm == join || nodes_[arm].flow.kind == Exit::Jump;
            if (arm != join) code = consume(arm);
            if (needsBreak) code = lines_.join(code, lines_.text("break;"));
            body = lines_.join(body, labels.at(pcs_[arm]));
            body = lines_.join(body, lines_.scope("{", code));
        }
        node.lines = lines_.join(node.lines, lines_.scope("switch (" + source.condition + ") {", body));
        if (join == absent) replace(index, {});
        else jump(index, join);
        return true;
    }

public:
    Reducer(const std::vector<SourceBlock>& blocks, const Index& index)
        : nodes_(blocks.size()), active_(blocks.size())
    {
        for (Id i = 0; i < blocks.size(); ++i) {
            pcs_.push_back(blocks[i].pc);
            for (const auto& statement : blocks[i].statements)
                nodes_[i].lines = lines_.join(nodes_[i].lines, lines_.text(statement));
            replace(i, edges(blocks[i], index));
        }
    }

    bool run(std::string& out, std::string_view indent)
    {
        // Bound repeated sweeps on adversarial graphs. A typed dispatcher can
        // represent the remaining edges exactly when reductions stall.
        for (Id sweep = 0; sweep < 64; ++sweep) {
            bool changed = false;
            for (Id i = nodes_.size(); i-- > 0;) {
                if (!nodes_[i].active) continue;
                switch (nodes_[i].flow.kind) {
                case Exit::Terminal: break;
                case Exit::Jump: changed |= chain(i); break;
                case Exit::Branch: changed |= branch(i); break;
                case Exit::Switch: changed |= selection(i); break;
                }
            }
            if (active_ == 1 && nodes_[0].flow.kind == Exit::Terminal)
                return lines_.render(nodes_[0].lines, out, indent);
            if (!changed) return false;
        }
        return false;
    }
};

}   // namespace

bool renderStructured(const std::vector<SourceBlock>& blocks, std::string& out, std::string_view indent)
{
    auto index = indexBlocks(blocks);
    return index && Reducer(blocks, *index).run(out, indent);
}

bool renderDispatched(const std::vector<SourceBlock>& blocks, std::string& out, std::string_view indent,
                      const std::vector<SourceHandler>& handlers)
{
    auto index = indexBlocks(blocks);
    if (!index) return false;
    for (const auto& handler : handlers) {
        if (handler.end <= handler.start || !index->count(handler.start) || !index->count(handler.target) ||
            (handler.end != jbc::ir::kNoPc && !index->count(handler.end))) return false;
    }
    const auto line = [&](ca::usize depth, std::string_view value) {
        writeIndented(out, indent, depth, value);
    };
    line(0, "int $pc = " + std::to_string(blocks.front().pc) + ";");
    if (!handlers.empty()) line(0, "java.lang.Throwable $caught = null;");
    line(0, "$dispatch: while (true) {");
    if (!handlers.empty()) line(1, "try {");
    const ca::usize level = handlers.empty() ? 1 : 2;
    line(level, "switch ($pc) {");
    for (const auto& block : blocks) {
        line(level + 1, "case " + std::to_string(block.pc) + ": {");
        for (const auto& statement : block.statements) line(level + 2, statement);
        switch (block.exit) {
        case Exit::Terminal: break;
        case Exit::Jump:
            line(level + 2, "$pc = " + std::to_string(block.target) + ";");
            break;
        case Exit::Branch:
            line(level + 2, "$pc = (" + block.condition + ") ? " + std::to_string(block.target) +
                    " : " + std::to_string(block.fallthrough) + ";");
            break;
        case Exit::Switch:
            line(level + 2, "switch (" + block.condition + ") {");
            for (auto [key, pc] : block.cases)
                line(level + 3, "case " + std::to_string(key) + ": $pc = " + std::to_string(pc) + "; break;");
            line(level + 3, "default: $pc = " + std::to_string(block.target) + ";");
            line(level + 2, "}");
            break;
        }
        if (block.exit != Exit::Terminal) line(level + 2, "continue $dispatch;");
        line(level + 1, "}");
    }
    line(level + 1, "default: throw new java.lang.AssertionError($pc);");
    line(level, "}");
    if (!handlers.empty()) {
        line(1, "} catch (java.lang.Throwable $error) {");
        for (const auto& handler : handlers) {
            auto matches = "$pc >= " + std::to_string(handler.start);
            if (handler.end != jbc::ir::kNoPc) matches += " && $pc < " + std::to_string(handler.end);
            if (!handler.type.empty())
                matches += " && $error instanceof " + javaClass(handler.type);
            line(2, "if (" + matches + ") {");
            line(3, "$caught = $error;");
            line(3, "$pc = " + std::to_string(handler.target) + ";");
            line(3, "continue $dispatch;");
            line(2, "}");
        }
        line(2, "throw $mj$raise($error);");
        line(1, "}");
    }
    line(0, "}");
    return true;
}

}   // namespace mjbase::decompile::detail

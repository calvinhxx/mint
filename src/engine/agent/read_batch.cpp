#include "read_batch.h"
#include "core/text.h"

#include <algorithm>
#include <memory>
#include <utility>

namespace mint {

const ToolSpec& read_files_spec() {
    static const ToolSpec spec{
        "read_files", "Read the first 100 numbered lines of 1-8 known files together. One tool slot per path. "
                      "Use read_file for longer excerpts.",
        {{.name = "paths", .type = ParameterType::Array, .description = "Workspace-relative file paths.",
          .min_items = 1, .max_items = 8,
          .items = std::make_shared<const Parameter>(Parameter{.name = "item", .type = ParameterType::String})}}};
    return spec;
}

std::vector<ToolCall> expand_reads(std::span<const ToolCall> calls) {
    const auto& spec = read_files_spec();
    if (std::ranges::find(calls, spec.name, &ToolCall::name) == calls.end()) return {};
    std::vector<ToolCall> expanded;
    for (const auto& call : calls) {
        if (call.name == spec.name) {
            try {
                const auto args = ToolRegistry::validate(spec, call.arguments);
                // All cached pages belong to the same replay result and expire together.
                // 所有缓存页属于同一条回放结果，一起失效。
                for (const auto& path : std::get<ToolBox<ToolArray>>(args.at("paths"))->items)
                    expanded.push_back({call.id, "read_file", {{"path", path}}});
                continue;
            } catch (const std::invalid_argument&) {
                // Charge a malformed call once and return an error beside the other results.
                // 参数错误的调用计一次，并与其他结果一同返回错误。
            }
        }
        expanded.push_back(call);
    }
    return expanded;
}

void group_reads(Step& step, std::span<const ToolCall> expanded, ToolRegistry::TurnCache& cache) {
    auto leaves = std::move(step.results);
    step.results.clear();
    step.results.reserve(step.reply.calls.size());
    std::size_t i = 0;
    for (const auto& call : step.reply.calls) {
        if (call.name != read_files_spec().name || expanded[i].name != "read_file") {
            step.results.push_back(std::move(leaves[i++]));
            continue;
        }
        auto end = i + 1;
        while (end < expanded.size() && expanded[end].id == call.id) ++end;
        const auto share = 16384 / (end - i);
        ToolResult group{.call_id = call.id, .output = {}, .reused = true};
        for (; i < end; ++i) {
            auto& result = leaves[i];
            group.failed |= result.failed;
            group.reused &= result.reused;
            if (result.reused && result.reused_from != call.id)
                step.reused_sources.push_back(result.reused_from);
            const auto& path = std::get<std::string>(expanded[i].arguments.at("path"));
            group.output += (result.failed ? "ERROR " : "FILE ") + clean_output(path) + "\n";
            if (result.output.size() > share) {
                // Never reuse a full page that was only partially delivered to the model.
                // 不得复用仅向模型展示了一部分的完整页面。
                cache.forget(call.id);
                auto cut = result.output.rfind('\n', share);
                if (cut != std::string::npos) group.output.append(result.output, 0, cut + 1);
                group.output += "[Truncated. Use read_file for this path.]\n";
            } else {
                group.output += result.output;
                if (group.output.back() != '\n') group.output += '\n';
            }
        }
        step.results.push_back(std::move(group));
    }
}

} // namespace mint（命名空间结束）

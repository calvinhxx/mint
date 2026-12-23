#pragma once

#include "core/tool.h"

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

class ToolRegistry {
public:
    static constexpr std::size_t parallel_limit = 8;
    using Handler = std::function<std::string(const ToolArguments&)>;
    using CancellableHandler = std::function<std::string(const ToolArguments&, const std::function<bool()>&)>;

    // Store normalized calls only. The full results already live in the turn.
    // 只记录规范化的调用。完整结果已保存在本轮上下文中。
    class TurnCache {
        friend class ToolRegistry;
        std::vector<ToolCall> successful_;
        const ToolCall* find(std::string_view name, const ToolArguments& args) const;

    public:
        void forget(std::string_view call_id);
        std::span<const std::uint64_t> previous_actions{};
        std::function<void(std::uint64_t)> action_attempted{};
    };

    void add(ToolSpec spec, Handler handler);
    void add_cancellable(ToolSpec spec, CancellableHandler handler);
    void add_write(ToolSpec spec, CancellableHandler handler);
    void add_command(ToolSpec spec, CancellableHandler handler);
    ToolRegistry delegated_reads() const;
    static ToolArguments validate(const ToolSpec& spec, const ToolArguments& args);
    static std::uint64_t action_id(std::string_view name, const ToolArguments& args);
    std::vector<ToolSpec> describe() const;
    bool can_parallel(std::string_view name) const;
    ToolResult execute(const ToolCall& call, TurnCache* cache = nullptr,
                       const std::function<bool()>& cancelled = {}) const;
    // Return an empty vector when the caller should execute the first call serially.
    // 返回空向量时，调用方应串行执行第一个调用。
    std::vector<ToolResult> parallel_reads(std::span<const ToolCall> calls, TurnCache& cache,
        const std::function<bool()>& cancelled,
        const std::function<void(std::size_t calls, std::size_t workers)>& starting) const;

private:
    static void validate_schema(const ToolSpec& spec);
    void register_tool(ToolSpec spec, CancellableHandler handler);

    struct Entry {
        ToolSpec spec;
        CancellableHandler run;
    };
    std::size_t lookup(std::string_view name) const;
    static ToolResult run_validated(const Entry& entry, const std::string& id, const ToolArguments& args,
                                    TurnCache* cache, const std::function<bool()>& cancelled);
    std::vector<Entry> entries_;
};

} // namespace mint（命名空间结束）

#include "tools/tool_registry.h"
#include "core/cancellation.h"
#include "core/hash.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

// Never copy arbitrary provider text into the reuse hint.
// 复用提示中只引用短标识符，不直接插入模型服务返回的任意文本。
bool safe_reference_id(const std::string& id) {
    constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    return !id.empty() && id.size() <= 64 && id.find_first_not_of(allowed) == id.npos;
}

// Lengths and type tags distinguish nested values. Never include a provider's transient call ID.
// 用长度与类型标签区分嵌套参数，排除服务商的临时调用编号。
void field(std::string& bytes, std::string_view value) {
    bytes += std::to_string(value.size()) + ":";
    bytes += value;
}

void encode_value(std::string& bytes, const ToolValue& value) {
    bytes += static_cast<char>(value.index());
    if (auto text = std::get_if<std::string>(&value)) field(bytes, *text);
    else if (auto number = std::get_if<std::int64_t>(&value)) field(bytes, std::to_string(*number));
    else if (auto real = std::get_if<double>(&value)) {
        // Canonicalize -0.0 to 0.0 so equivalent numbers produce identical action hashes.
        // 将 -0.0 规范化为 0.0，确保等价浮点数生成相同的动作哈希。
        const double normalized = *real == 0.0 ? 0.0 : *real;
        std::uint64_t bits = 0;
        std::memcpy(&bits, &normalized, sizeof(bits));
        field(bytes, std::to_string(bits));
    } else if (auto flag = std::get_if<bool>(&value)) bytes += *flag ? '1' : '0';
    else if (auto array = std::get_if<ToolBox<ToolArray>>(&value)) {
        field(bytes, std::to_string((*array)->items.size()));
        for (const auto& item : (*array)->items) encode_value(bytes, item);
    } else if (auto object = std::get_if<ToolBox<ToolObject>>(&value)) {
        field(bytes, std::to_string((*object)->fields.size()));
        for (const auto& [key, item] : (*object)->fields) {
            field(bytes, key);
            encode_value(bytes, item);
        }
    }
}

} // namespace（匿名命名空间）

std::uint64_t ToolRegistry::action_id(std::string_view name, const ToolArguments& args) {
    std::string bytes;
    field(bytes, name);
    for (const auto& [key, item] : args) {
        field(bytes, key);
        encode_value(bytes, item);
    }
    return fnv1a_64(bytes);
}

std::size_t ToolRegistry::lookup(std::string_view name) const {
    for (std::size_t i = 0; i < entries_.size(); ++i)
        if (entries_[i].spec.name == name) return i;
    return entries_.size();
}

const ToolCall* ToolRegistry::TurnCache::find(std::string_view name, const ToolArguments& args) const {
    for (const auto& prior : successful_)
        if (prior.name == name && prior.arguments == args) return &prior;
    return nullptr;
}

void ToolRegistry::TurnCache::forget(std::string_view call_id) {
    std::erase_if(successful_, [&](const auto& call) { return call.id == call_id; });
}

void ToolRegistry::add(ToolSpec spec, Handler handler) {
    if (!handler) throw std::invalid_argument("Invalid tool registration");
    add_cancellable(std::move(spec), [run = std::move(handler)](const auto& args, const auto&) {
        return run(args);
    });
}

void ToolRegistry::add_cancellable(ToolSpec spec, CancellableHandler handler) {
    if (spec.access != ToolAccess::ReadOnly)
        throw std::invalid_argument("Use add_write or add_command for tools with side effects");
    register_tool(std::move(spec), std::move(handler));
}

void ToolRegistry::add_write(ToolSpec spec, CancellableHandler handler) {
    if (spec.access == ToolAccess::Execute) throw std::invalid_argument("Use add_command for commands");
    spec.access = ToolAccess::Write;
    register_tool(std::move(spec), std::move(handler));
}

void ToolRegistry::add_command(ToolSpec spec, CancellableHandler handler) {
    if (spec.access == ToolAccess::Write) throw std::invalid_argument("Use add_write for file edits");
    spec.access = ToolAccess::Execute;
    register_tool(std::move(spec), std::move(handler));
}

void ToolRegistry::register_tool(ToolSpec spec, CancellableHandler handler) {
    if (spec.name.empty() || !handler) throw std::invalid_argument("Invalid tool registration");
    if (spec.access != ToolAccess::ReadOnly && spec.reusable)
        throw std::invalid_argument("Tools with side effects cannot reuse results");
    if (spec.access != ToolAccess::ReadOnly && spec.parallel)
        throw std::invalid_argument("Tools with side effects cannot run in parallel");
    if (spec.delegatable && spec.access != ToolAccess::ReadOnly)
        throw std::invalid_argument("Only read tools can be delegated");
    if (lookup(spec.name) != entries_.size()) throw std::invalid_argument("Duplicate tool: " + spec.name);
    validate_schema(spec);
    entries_.push_back({std::move(spec), std::move(handler)});
}

std::vector<ToolSpec> ToolRegistry::describe() const {
    std::vector<ToolSpec> specs;
    specs.reserve(entries_.size());
    for (const auto& entry : entries_) specs.push_back(entry.spec);
    return specs;
}

bool ToolRegistry::can_parallel(std::string_view name) const {
    const auto index = lookup(name);
    return index != entries_.size() && entries_[index].spec.parallel;
}

ToolRegistry ToolRegistry::delegated_reads() const {
    ToolRegistry reads;
    for (const auto& entry : entries_)
        if (entry.spec.delegatable) reads.entries_.push_back(entry);
    return reads;
}

ToolResult ToolRegistry::execute(const ToolCall& call, TurnCache* cache,
                                 const std::function<bool()>& cancelled) const {
    check_cancelled(cancelled);
    const auto index = lookup(call.name);
    if (index == entries_.size()) return {call.id, "Unknown tool", true};
    const auto& entry = entries_[index];
    ToolArguments args;
    try {
        args = validate(entry.spec, call.arguments);
    } catch (const std::invalid_argument& error) {
        return {call.id, error.what(), true};
    }
    const bool reusable = cache && entry.spec.reusable;
    if (reusable) {
        if (const auto* prior = cache->find(call.name, args)) {
            auto hint = safe_reference_id(prior->id) ? "Reused result from call_id=" + prior->id + "."
                                                     : "Reused the earlier result for these arguments.";
            return {.call_id = call.id, .output = std::move(hint), .reused = true, .reused_from = prior->id};
        }
    }
    if (cache && entry.spec.access != ToolAccess::ReadOnly && !call.id.empty()) {
        const auto action = action_id(call.name, args);
        if (std::ranges::find(cache->previous_actions, action) != cache->previous_actions.end())
            return {call.id, "This action was already attempted before interruption. Inspect current state. "
                             "It was not executed again.", true};
        // A handler can change the workspace and then throw cancellation without returning a result.
        // 处理器可能在修改工作区后因取消而退出，无法返回执行结果。
        if (cache->action_attempted) cache->action_attempted(action);
    }
    auto result = run_validated(entry, call.id, args, cache, cancelled);
    if (reusable && !result.failed) cache->successful_.push_back({call.id, call.name, std::move(args)});
    return result;
}

ToolResult ToolRegistry::run_validated(const Entry& entry, const std::string& id, const ToolArguments& args,
                                       TurnCache* cache, const std::function<bool()>& cancelled) {
    // A write or command may modify files before reporting an error or cancellation.
    // 写入和命令在报错或取消前也可能已经修改了文件。
    if (cache && entry.spec.access != ToolAccess::ReadOnly) cache->successful_.clear();
    // Time the handler on its own worker, excluding queueing and waiting for siblings.
    // 在处理函数所在的线程中计时，排除排队及等待其他工作线程的时间。
    using Clock = std::chrono::steady_clock;
    const auto elapsed = [start = Clock::now()] {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    };
    try {
        auto output = entry.run(args, cancelled);
        const auto duration = elapsed();
        check_cancelled(cancelled);
        return {.call_id = id, .output = std::move(output), .duration = duration};
    } catch (const Cancelled&) {
        throw;
    } catch (const PublicationUncertain& error) {
        return {.call_id = id, .output = error.what(), .failed = true, .duration = elapsed(),
                .publication_uncertain = true};
    } catch (const CommandFailed& error) {
        return {.call_id = id, .output = error.what(), .failed = true, .duration = elapsed(),
                .failed_exit_code = error.exit_code};
    } catch (const std::filesystem::filesystem_error& error) {
        // Never forward the absolute workspace path from filesystem diagnostics.
        // 文件系统错误信息可能包含工作区绝对路径，不要将其传给模型。
        const auto duration = elapsed();
        return {.call_id = id, .output = error.code().message(), .failed = true, .duration = duration};
    } catch (const std::invalid_argument& error) {
        const auto duration = elapsed();
        return {.call_id = id, .output = error.what(), .failed = true, .duration = duration};
    } catch (const std::runtime_error& error) {
        const auto duration = elapsed();
        return {.call_id = id, .output = error.what(), .failed = true, .duration = duration};
    }
}

} // namespace mint（命名空间结束）

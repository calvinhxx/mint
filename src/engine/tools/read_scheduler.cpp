#include "tools/tool_registry.h"
#include "core/cancellation.h"
#include "core/worker_group.h"

#include <stdexcept>
#include <utility>

namespace mint {

std::vector<ToolResult> ToolRegistry::parallel_reads(std::span<const ToolCall> calls, TurnCache& cache,
        const std::function<bool()>& cancelled,
        const std::function<void(std::size_t, std::size_t)>& starting) const {
    struct Job {
        std::size_t index;
        // A start callback may append tools and invalidate pointers into the registry.
        // 启动回调可能追加工具，导致指向注册表内部的指针失效。
        std::size_t entry;
        ToolCall normalized;
    };
    std::vector<Job> jobs;
    std::size_t count = 0;
    for (; count < calls.size() && count < parallel_limit; ++count) {
        const auto& call = calls[count];
        const auto entry = lookup(call.name);
        if (entry == entries_.size() || !entries_[entry].spec.parallel) break;
        const auto& spec = entries_[entry].spec;
        ToolArguments args;
        try {
            args = validate(spec, call.arguments);
        } catch (const std::invalid_argument&) {
            continue;
        }
        if (spec.reusable) {
            if (cache.find(call.name, args)) continue;
            bool duplicate = false;
            for (const auto& job : jobs)
                if (job.entry == entry && job.normalized.arguments == args) duplicate = true;
            if (duplicate) continue;
        }
        jobs.push_back({count, entry, {call.id, call.name, std::move(args)}});
    }
    if (jobs.size() < 2) return {};

    // Each worker owns one result slot. Only the caller can publish results or change the cache.
    // 每个工作线程独占一个结果槽，只有调用线程可以发布结果或修改缓存。
    std::vector<ToolResult> results(count);
    if (starting) starting(count, jobs.size());
    run_group(jobs.size(), cancelled, [&](std::size_t i, const auto& stopped) {
        check_cancelled(stopped);
        const auto& job = jobs[i];
        results[job.index] = run_validated(entries_[job.entry], job.normalized.id,
                                           job.normalized.arguments, nullptr, stopped);
    });

    auto job = jobs.begin();
    for (std::size_t i = 0; i < count; ++i) {
        check_cancelled(cancelled);
        if (job != jobs.end() && job->index == i) {
            if (entries_[job->entry].spec.reusable && !results[i].failed)
                cache.successful_.push_back(std::move(job->normalized));
            ++job;
        } else {
            // Preserve serial behavior for invalid arguments, cache hits and retries after a failure.
            // 无效参数、缓存命中和失败后的重试均沿用串行语义。
            results[i] = execute(calls[i], &cache, cancelled);
        }
    }
    return results;
}

} // namespace mint（命名空间结束）

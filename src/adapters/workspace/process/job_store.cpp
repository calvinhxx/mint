#include "job_store.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {

void JobStore::require_slot() {
    std::size_t running = 0;
    for (auto& entry : entries_) {
        entry.process->poll();
        if (entry.process->running()) ++running;
    }
    if (running >= 4) throw std::runtime_error("Maximum of 4 concurrent background jobs already running.");
}

void JobStore::check_capacity() {
    const std::lock_guard lock(mutex_);
    require_slot();
}

std::string JobStore::start(const ShellDirectory& directory, std::string command, ShellSandbox sandbox) {
    const std::lock_guard lock(mutex_);
    // Another request may have filled the last slot while approval was pending.
    // 等待审批期间，其他请求可能已占用最后一个名额。
    require_slot();
    auto process = directory.spawn_background(command, sandbox);
    constexpr std::size_t max_retained = 16;
    if (entries_.size() >= max_retained) {
        const auto finished = std::ranges::find_if(entries_, [](const Entry& entry) { return !entry.process->running(); });
        if (finished != entries_.end()) entries_.erase(finished);
    }
    auto id = "job-" + std::to_string(++next_id_);
    entries_.push_back({id, std::move(command), std::move(process)});
    return id;
}

JobStore::Entry& JobStore::find(std::string_view id) {
    const auto it = std::ranges::find(entries_, id, &Entry::id);
    if (it == entries_.end()) throw std::runtime_error("Unknown background job: " + std::string(id));
    return *it;
}

std::vector<BackgroundJobInfo> JobStore::list() {
    const std::lock_guard lock(mutex_);
    std::vector<BackgroundJobInfo> list;
    list.reserve(entries_.size());
    for (auto& entry : entries_) {
        entry.process->poll();
        list.push_back({entry.id, entry.command, entry.process->running(), entry.process->exit_code(),
                        entry.process->signal(), entry.process->truncated(), entry.process->output().size()});
    }
    return list;
}

std::string JobStore::read(std::string_view id) {
    const std::lock_guard lock(mutex_);
    auto& entry = find(id);
    entry.process->poll();
    std::string header = "Job " + entry.id + " [";
    if (entry.process->running()) header += "running";
    else if (entry.process->signal()) header += "signal " + std::to_string(entry.process->signal());
    else header += "exit " + std::to_string(entry.process->exit_code());
    header.push_back(']');
    if (entry.process->truncated()) header += " (output truncated to newest 256 KiB)";
    header.push_back('\n');
    const auto& raw = entry.process->output();
    if (!raw.empty()) {
        header += clean_output(raw);
        if (!header.ends_with('\n')) header.push_back('\n');
    }
    return header;
}

std::string JobStore::stop(std::string_view id) {
    const std::lock_guard lock(mutex_);
    auto& entry = find(id);
    return entry.process->stop() ? "Stopped " + entry.id + ".\n" : "Job " + entry.id + " is already finished.\n";
}

void JobStore::stop_all() {
    const std::lock_guard lock(mutex_);
    for (auto& entry : entries_) entry.process->stop();
}

} // namespace mint（命名空间结束）

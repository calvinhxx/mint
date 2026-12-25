#include "shell_process.h"
#include "spill_store.h"

#include <algorithm>

namespace mint {

void ProcessResult::capture(std::string_view bytes, std::size_t limit, bool prefix_only) {
    if (prefix_only) {
        const auto take = std::min(bytes.size(), limit - output.size());
        output.append(bytes.substr(0, take));
        if (take < bytes.size()) truncated = true;
        return;
    }
    const auto take = std::min(bytes.size(), SpillStore::max_spill_bytes - full_output.size());
    full_output.append(bytes.substr(0, take));
    if (take < bytes.size()) full_output_truncated = true;
    output.append(bytes);
    if (output.size() > preview_bytes) {
        truncated = true;
        output.erase(preview_bytes / 2, output.size() - preview_bytes);
    }
}

void ProcessResult::finish_preview() {
    if (truncated) output.insert(preview_bytes / 2, "\n[output truncated]\n");
    else std::string{}.swap(full_output);
}

void BackgroundProcess::append(std::string_view bytes) {
    const std::lock_guard lock(output_mutex_);
    output_.append(bytes);
    if (output_.size() > output_limit) {
        output_.erase(0, output_.size() - output_limit);
        truncated_ = true;
    }
}

bool BackgroundProcess::truncated() const noexcept {
    const std::lock_guard lock(output_mutex_);
    return truncated_;
}

std::string BackgroundProcess::output() const {
    const std::lock_guard lock(output_mutex_);
    return output_;
}

} // namespace mint（命名空间结束）

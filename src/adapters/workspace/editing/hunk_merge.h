#pragma once

#include "checkpoints/checkpoint_hunks.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct HunkPlan {
    CheckpointHunks changes;
    std::string result;
    std::vector<std::size_t> selected, skipped, omitted;
    bool complete = false;
    bool external = false;
};

HunkPlan plan_hunk_undo(std::string_view before, std::string_view after,
                        const std::vector<std::size_t>& undone, std::string_view live,
                        const std::vector<std::size_t>& requested, const std::function<bool()>& cancelled = {},
                        bool extended = true);

} // namespace mint（命名空间结束）

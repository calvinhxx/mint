#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct CheckpointArgs {
    std::size_t id = 0;
    std::vector<std::string> paths;
    bool skip_conflicts = false;
    // An empty selection means all remaining hunks. No selection leaves file-level undo unchanged.
    // 空列表表示所有剩余变更块，未指定列表时沿用整文件撤销。
    std::optional<std::vector<std::size_t>> hunks{};
};

CheckpointArgs parse_checkpoint_args(std::string_view argument, bool undo);

} // namespace mint（命名空间结束）

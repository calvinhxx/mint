#pragma once

#include <span>
#include <string>
#include <string_view>

namespace mint {

struct CheckpointHunks;

std::string checkpoint_diff(std::string_view path, bool created,
                            std::string_view before, std::string_view after,
                            std::span<const std::size_t> omitted = {}, bool numbered = false, bool extended = true,
                            const CheckpointHunks* prepared = nullptr);

} // namespace mint（命名空间结束）

#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Each variant is a complete private draft against the same immutable file.
// 每份变体都是基于同一不可变文件的完整私有草稿。
std::string merge_worker_text(std::string_view base, const std::vector<std::string>& variants,
                              const std::function<bool()>& cancelled = {});

} // namespace mint（命名空间结束）

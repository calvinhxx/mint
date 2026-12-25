#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace mint::workspace_detail {

// Reserve 32 bytes for the pagination marker.
// 为分页标记预留 32 字节。
inline constexpr std::size_t max_payload = 16 * 1024 - 32;
inline constexpr std::size_t max_line = 12 * 1024;
inline constexpr std::size_t max_file = 4 * 1024 * 1024;
inline constexpr std::size_t chunk_bytes = 64 * 1024;
inline constexpr std::size_t max_search_bytes = 16 * 1024 * 1024;

struct SearchBudget {
    std::size_t remaining = max_search_bytes;
    bool truncated = false;
};

bool valid_file_text(std::string_view text, const std::function<bool()>& cancelled);
std::string numbered_lines(std::string_view text, std::size_t offset, std::size_t limit,
                           const std::function<bool()>& cancelled);
std::string load_text(const std::filesystem::path& path, const std::function<bool()>& cancelled,
                      SearchBudget* budget = nullptr);

struct Lines {
    std::string_view remaining;
    std::string_view text{};
    std::size_t number = 0;

    bool next(const std::function<bool()>& cancelled);
};

} // namespace mint::workspace_detail（命名空间结束）

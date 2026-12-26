#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mint::settings_detail {

// Read a regular, symlink-free configuration file up to max_bytes.
// 读取不含符号链接的普通配置文件，并限制最大字节数。
std::optional<std::string> read_regular_config_file(const std::filesystem::path& path,
                                                    std::size_t max_bytes,
                                                    std::string_view label);

} // namespace mint::settings_detail（命名空间结束）

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace mint::workspace_detail {

std::string utf8(const std::filesystem::path& path);
bool visible(std::string_view name);
bool build_directory(std::string name);
bool allowed_dot_component(std::string_view name, bool is_final) noexcept;

} // namespace mint::workspace_detail（命名空间结束）

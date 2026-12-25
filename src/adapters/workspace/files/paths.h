#pragma once

#include "core/project_path.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace mint::workspace_detail {

std::string utf8(const std::filesystem::path& path);
bool visible(std::string_view name);
bool build_directory(std::string name);
std::filesystem::file_type entry_type(const std::filesystem::directory_entry& entry, std::error_code& error);
using project_path::allowed_dot_component;

} // namespace mint::workspace_detail（命名空间结束）

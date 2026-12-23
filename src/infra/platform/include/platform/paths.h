#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace mint::platform {

// Read an ASCII-named setting in the native path encoding. Only an unset variable returns nullopt.
// 使用系统原生路径编码读取名称为 ASCII 的设置，只有变量未设置时才返回 nullopt。
std::optional<std::filesystem::path> environment_path(const std::string& name);

// Preserve explicit overrides, even empty or relative ones. Callers validate the resulting path.
// 保留显式指定的路径，即使为空或相对路径也不回退。由调用方验证最终路径。
std::optional<std::filesystem::path> mint_home();

} // namespace mint::platform（命名空间结束）

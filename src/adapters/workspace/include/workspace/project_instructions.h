#pragma once

#include "core/project.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>

namespace mint {

inline constexpr std::size_t max_project_instructions_bytes = 16 * 1024;

// Read only root/AGENTS.md. Absence returns nullopt, blank text returns an empty string.
// 只读取根目录下的 AGENTS.md。文件缺失时返回 nullopt，内容空白时返回空字符串。
std::optional<std::string> load_project_instructions(const std::filesystem::path& root);

// Copies share one question's snapshot, including missing files. Blank rules have empty text.
// 副本共用同一轮提问的快照，包含缺失记录。空白规则的正文为空字符串。
ProjectResolver make_project_resolver(const std::filesystem::path& root);

} // namespace mint（命名空间结束）

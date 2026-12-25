#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct SkillInfo {
    std::string name;
    std::string description;
    std::string source; // "project" or "user"
    std::size_t bytes = 0;
};

struct SkillDocument {
    SkillInfo info;
    std::string body;
};

inline constexpr std::size_t max_skill_bytes = 16 * 1024;
inline constexpr std::size_t max_active_skills = 4;
inline constexpr std::size_t max_combined_skill_bytes = 32 * 1024;

bool valid_skill_name(std::string_view name) noexcept;
std::vector<SkillInfo> discover_skills(const std::filesystem::path& root);
SkillDocument load_skill(const std::filesystem::path& root, std::string_view name);
std::string format_active_skills(const std::vector<SkillDocument>& skills);
std::string format_skill_catalog(const std::vector<SkillInfo>& skills);

} // namespace mint（命名空间结束）

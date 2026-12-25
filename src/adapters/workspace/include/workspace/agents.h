#pragma once

#include "core/agent_profile.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

constexpr std::size_t max_agent_profile_bytes = 16 * 1024;
constexpr std::size_t max_agent_profiles = 32;

// Discover declarative custom agent profiles from project and user agent directories.
// 从项目与用户代理目录发现声明式自定义代理配置。
std::vector<AgentProfile> discover_agent_profiles(const std::filesystem::path& workspace_root);
AgentProfile load_agent_profile(const std::filesystem::path& workspace_root, std::string_view name);
std::string format_agent_catalog(const std::vector<AgentProfile>& profiles);

} // namespace mint（命名空间结束）

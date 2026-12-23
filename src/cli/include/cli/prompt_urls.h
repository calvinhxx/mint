#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct PromptUrl {
    std::string url;
    // Only an exact public GitHub repository root yields an owner/name pair.
    // 仅当链接明确指向 GitHub 公共站点的仓库根目录时才提取 owner/name。
    std::string github_repo;
};

std::vector<PromptUrl> prompt_urls(std::string_view text);

} // namespace mint（命名空间结束）

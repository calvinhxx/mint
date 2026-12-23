#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mint::models_dev_cache {

struct Snapshot {
    std::string body;
    bool fresh;
};

std::filesystem::path default_path();
std::optional<Snapshot> read(const std::filesystem::path& path);
void write(const std::filesystem::path& path, std::string_view body);

} // namespace mint::models_dev_cache（命名空间结束）

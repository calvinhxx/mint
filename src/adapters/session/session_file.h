#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint::session_file {

// The new name is already visible. Do not discard either generation on a sync error.
// 新名称已经可见，目录同步失败时不得清理任一代存档。
struct PublishedError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void ensure_directory(const std::filesystem::path& path, bool create = true);
struct Source;
using ReadReceipt = std::shared_ptr<const Source>;
std::string read(const std::filesystem::path& path, std::size_t max_bytes, ReadReceipt* receipt = nullptr);
bool unchanged(const std::filesystem::path& path, const ReadReceipt& receipt) noexcept;
void replace(const std::filesystem::path& path, std::string_view data, bool create_only);

class Lock {
public:
    explicit Lock(const std::filesystem::path& directory, const std::filesystem::path& leaf = ".lock",
                  std::string_view conflict = {});
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;

private:
#ifdef _WIN32
    void* handle_;
#else
    int handle_;
#endif
};

} // namespace mint::session_file（命名空间结束）

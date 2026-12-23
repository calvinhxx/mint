#include "catalog/models_dev_cache.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#include <chrono>
#include <source_location>
#include <string_view>

namespace {
namespace fs = std::filesystem;
namespace cache = mint::models_dev_cache;

using mint::test::check;

void rejected(auto operation, std::source_location where = std::source_location::current()) {
    const auto error = mint::test::expect_error(operation, where);
    check(error.find("private-home") == error.npos, "Cache error leaked the local path", where);
}

} // namespace（匿名命名空间）

int main() {
    using namespace std::chrono_literals;
    const mint::test::TempDir temp("models-dev-cache");
    const auto home = temp.path / "private-home";
    const mint::test::EnvVar mint_home("MINT_HOME", "relative-home");
    rejected([] { cache::default_path(); });
    mint_home.set(home);
    const auto path = cache::default_path();
    check(path == home / "cache" / "models.dev.json");
    check(!cache::read(path) && !fs::exists(home));

    cache::write(path, "first");
    const auto first = cache::read(path);
    check(first && first->fresh && first->body == "first");
    const auto now = fs::file_time_type::clock::now();
    fs::last_write_time(path, now - 25h);
    const auto stale = cache::read(path);
    check(stale && !stale->fresh && stale->body == "first");
    fs::last_write_time(path, now + 1h);
    check(!cache::read(path).value().fresh);
    cache::write(path, "next");
    const auto updated = cache::read(path);
    check(updated && updated->fresh && updated->body == "next");

    // A failed update must preserve the previous snapshot and leave no temporary files.
    // 更新失败时应保留原快照，并且不应遗留临时文件。
    constexpr std::size_t limit = 16 * 1024 * 1024;
    std::string full(limit, 'x');
    full.back() = 'y';
    cache::write(path, full);
    check(cache::read(path).value().body == full);
    full.push_back('z');
    rejected([&] { cache::write(path, full); });
    check(cache::read(path).value().body == std::string_view(full).substr(0, limit));
    for (const auto& file : fs::directory_iterator(path.parent_path())) check(file.path() == path);
    fs::resize_file(path, limit + 1);
    rejected([&] { cache::read(path); });

    const auto directory = home / "directory";
    fs::create_directory(directory);
    rejected([&] { cache::read(directory); });
    rejected([&] { cache::write(directory, "replacement"); });
    check(fs::is_directory(directory));
    cache::write(path, "original");
    const auto link = home / "redirect";
    std::error_code error;
    fs::create_symlink(path, link, error);
#ifdef _WIN32
    // Creating symlinks can require additional privileges on Windows.
    // Windows 可能需要额外权限才能创建符号链接。
    if (error) return 0;
#endif
    check(!error);
    rejected([&] { cache::read(link); });
    rejected([&] { cache::write(link, "replacement"); });
    check(fs::is_symlink(link) && cache::read(path).value().body == "original");
}

#include "platform/paths.h"
#include "platform/publication.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#if defined(MINT_TEST_NO_PROCESS) && __has_include("platform/child_process.h")
#error "The platform target exposed disabled process support"
#endif

int main() {
    namespace fs = std::filesystem;
    using mint::test::check;
    using mint::platform::environment_path;
    using mint::platform::mint_home;

#ifdef _WIN32
    constexpr auto profile = "USERPROFILE";
#else
    constexpr auto profile = "HOME";
#endif
    const mint::test::EnvVar home("MINT_HOME");
    const mint::test::EnvVar user_profile(profile);
    check(!mint_home());
    user_profile.set(fs::path{});
    check(!mint_home());

    const auto user = fs::current_path() / u8"用户 目录";
    user_profile.set(user);
    check(mint_home() == user / ".mint");
    const auto custom = user / u8"自定义";
    home.set(custom);
    check(mint_home() == custom);
    {
        const mint::test::EnvVar override_home("MINT_HOME", user);
        check(mint_home() == user);
    }
    check(mint_home() == custom, "A nested override must restore the previous value");
    home.set(fs::path("relative"));
    check(mint_home() == fs::path("relative"));
#ifndef _WIN32
    // The Windows CRT removes a variable when assigned an empty string.
    // Windows CRT 会在赋值为空字符串时移除该变量。
    home.set(fs::path{});
    check(mint_home() == fs::path{});
#endif
    home.set();
    check(mint_home() == user / ".mint");

    const mint::test::EnvVar models("MINT_MODELS_DEV");
    check(!environment_path("MINT_MODELS_DEV"));
    const auto snapshot = custom / u8"模型.json";
    models.set(snapshot);
    check(environment_path("MINT_MODELS_DEV") == snapshot);

    // Exercise TOCTOU-safe regular file reads across status cases.
    // 测试单次打开的普通文件读取在各类状态下的行为。
    const mint::test::TempDir temp("read_regular");
    const auto regular = temp.path / "data.txt";
    const auto empty = temp.path / "empty.txt";
    const auto dir = temp.path / "subdir";
    fs::create_directory(dir);
    mint::test::write_file(regular, "hello");
    mint::test::write_file(empty, "");
    using mint::platform::ReadFileStatus;
    using mint::platform::read_regular_file;
    const auto ok = read_regular_file(regular, 16);
    check(ok.status == ReadFileStatus::Ok && ok.content == "hello");
    const auto ok_empty = read_regular_file(empty, 16);
    check(ok_empty.status == ReadFileStatus::Ok && ok_empty.content.empty());
    check(read_regular_file(temp.path / "missing.txt", 16).status == ReadFileStatus::NotFound);
    check(read_regular_file(dir, 16).status == ReadFileStatus::NotRegular);
    check(read_regular_file(regular, 4).status == ReadFileStatus::TooLarge);
#ifndef _WIN32
    const auto link = temp.path / "link.txt";
    fs::create_symlink(regular, link);
    check(read_regular_file(link, 16).status == ReadFileStatus::NotRegular);
#endif
}

#include "platform/desktop.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace {

fs::path quote_command_arg(const fs::path& path) {
#ifdef _WIN32
    const std::wstring raw = path.native();
    std::wstring quoted;
    quoted.reserve(raw.size() + 2);
    quoted.push_back(L'"');
    std::size_t slashes = 0;
    for (const wchar_t ch : raw) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        quoted.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        quoted.push_back(ch);
        slashes = 0;
    }
    quoted.append(slashes * 2, L'\\');
    quoted.push_back(L'"');
    return fs::path(quoted);
#else
    const std::string raw = path.native();
    std::string quoted;
    quoted.reserve(raw.size() + 2);
    quoted.push_back('\'');
    for (const char ch : raw) {
        if (ch == '\'') quoted.append("'\\''");
        else quoted.push_back(ch);
    }
    quoted.push_back('\'');
    return fs::path(quoted);
#endif
}

fs::path make_editor_command(const fs::path& self_path, std::string_view flag) {
    auto cmd = quote_command_arg(self_path).native();
#ifdef _WIN32
    cmd.push_back(L' ');
    cmd.append(flag.begin(), flag.end());
#else
    cmd.push_back(' ');
    cmd.append(flag);
#endif
    return fs::path(cmd);
}

int run_mock_editor(const fs::path& target) {
    const auto original = mint::test::read_bytes(target);
    mint::test::write_file(target, original + "\nEDITED_BY_MOCK");
    return 0;
}

int run_tests(const fs::path& self_path) {
    using mint::platform::clipboard_image_available;
    using mint::platform::external_editor_available;
    using mint::platform::launch_external_editor;
    using mint::test::check;
    using mint::test::EnvVar;
    using mint::test::expect_error;

    // Only probe availability so the user's clipboard contents are never modified or read.
    // 仅探测剪贴板可用性，绝不修改或读取用户剪贴板内容。
    static_cast<void>(clipboard_image_available());

    const EnvVar editor("MINT_EDITOR", make_editor_command(self_path, "--mock-editor"));
    if (external_editor_available()) {
        const auto edited = launch_external_editor("hello");
        check(edited.has_value() && *edited == "hello\nEDITED_BY_MOCK",
              "Mock external editor roundtrip mismatch");

        // Non-zero exit codes must report cancellation via std::nullopt.
        // 编辑器返回非零退出码时必须以 std::nullopt 表示取消。
        editor.set(make_editor_command(self_path, "--mock-fail"));
        const auto failed = launch_external_editor("hello");
        check(!failed.has_value(), "Expected std::nullopt when editor exits non-zero");
    } else {
        expect_error([&] { static_cast<void>(launch_external_editor("hello")); });
    }
    return 0;
}

} // namespace（匿名命名空间）

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) try {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--mock-editor")
        return run_mock_editor(fs::path(argv[2]));
    if (argc >= 2 && std::wstring_view(argv[1]) == L"--mock-fail")
        return 3;
    return run_tests(fs::absolute(argv[0]));
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
#else
int main(int argc, char** argv) try {
    if (argc == 3 && std::string_view(argv[1]) == "--mock-editor")
        return run_mock_editor(fs::path(argv[2]));
    if (argc >= 2 && std::string_view(argv[1]) == "--mock-fail")
        return 3;
    return run_tests(fs::absolute(argv[0]));
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
#endif

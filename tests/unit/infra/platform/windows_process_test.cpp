#include "platform/windows_process.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <windows.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using mint::test::check;
using mint::platform::WindowsProcess;

namespace {

std::string utf8_path(const fs::path& path) {
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}

std::string read_all_wait(WindowsProcess& child) {
    std::string out;
    char bytes[128];
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (;;) {
        check(std::chrono::steady_clock::now() < deadline, "Timed out draining overlapped output");
        const auto n = child.read_wait(bytes, sizeof bytes, 200ms);
        if (n < 0) break;
        if (n > 0) out.append(bytes, static_cast<std::size_t>(n));
    }
    return out;
}

void expect_invalid(auto&& operation) {
    bool threw = false;
    try {
        operation();
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "Expected invalid_argument");
}

void test_overlapped_wait(const std::string& self) {
    WindowsProcess child({self, "--read-wait-child"}, {.input = true});
    char bytes[64];
    // Timeout before the child prints must return 0 without corrupting state.
    // 子进程输出前超时应返回 0 且不破坏后续状态。
    check(child.read_wait(bytes, sizeof bytes, 20ms) == 0, "Expected initial read_wait timeout");
    std::string got;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (got.find("delayed") == got.npos && std::chrono::steady_clock::now() < deadline) {
        const auto n = child.read_wait(bytes, sizeof bytes, 100ms);
        check(n >= 0, "Unexpected EOF before delayed output");
        if (n > 0) got.append(bytes, static_cast<std::size_t>(n));
    }
    check(got == "delayed", "Missing delayed overlapped output");
    check(child.write_wait("go", 2s) == 2, "write_wait failed");
    child.close_input();
    check(read_all_wait(child) == "done", "Missing post-write overlapped output");
    check(child.wait(5s) && child.exit_code() == 0, "Overlapped child failed");
    check(child.read_wait(bytes, sizeof bytes, 50ms) < 0, "Expected EOF after close");

    // interrupt_io must wake a blocked read_wait promptly.
    // interrupt_io 必须立即唤醒阻塞中的 read_wait。
    WindowsProcess sleeping({self, "--read-wait-idle"}, {.input = true});
    std::thread waker([&] {
        std::this_thread::sleep_for(40ms);
        sleeping.interrupt_io();
    });
    const auto start = std::chrono::steady_clock::now();
    const auto interrupted = sleeping.read_wait(bytes, sizeof bytes, 5s);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    waker.join();
    check(interrupted == 0 && elapsed < 1s, "interrupt_io did not wake read_wait promptly");
    sleeping.stop();
}

void test_cmd_shims(const fs::path& self_path) {
    const mint::test::TempDir temp("cmd-shim");
    const auto shim = temp.path / "echo_args.cmd";
    {
        std::ofstream out(shim, std::ios::binary);
        out << "@echo off\r\n"
               "echo ARG1=%~1\r\n"
               "echo ARG2=%~2\r\n";
    }
    const auto shim_utf8 = utf8_path(shim);
    // Without allow_cmd_shim, .cmd must be rejected.
    // 未开启 allow_cmd_shim 时必须拒绝 .cmd 脚本。
    expect_invalid([&] {
        WindowsProcess rejected({shim_utf8, "safe"}, {});
    });

    WindowsProcess ok({shim_utf8, "hello world", "plain_42"}, {.allow_cmd_shim = true});
    const auto output = read_all_wait(ok);
    check(ok.wait(5s) && ok.exit_code() == 0, "Plain .cmd shim failed");
    check(output.find("ARG1=hello world") != output.npos &&
          output.find("ARG2=plain_42") != output.npos, "Unexpected .cmd shim output");

    // Reject cmd.exe metacharacters on the non-unwrapped fallback path.
    // 在走 cmd.exe 回退路径时严格拒绝所有命令元字符。
    for (const char* bad : {"a&b", "a|b", "a<b", "a>b", "a^b", "%PATH%", "!VAR!", "a\"b", "a\rb", "a\nb"}) {
        expect_invalid([&] {
            WindowsProcess rejected({shim_utf8, bad}, {.allow_cmd_shim = true});
        });
    }

    // Verify standard npm .cmd shim unwrapping executes node.exe directly, bypassing cmd.exe.
    // 验证标准 npm .cmd 包装脚本会直接解包为 node.exe，从而绕过 cmd.exe。
    const auto bin_dir = temp.path / "npm-bin";
    const auto pkg_dir = bin_dir / "node_modules" / "fake";
    fs::create_directories(pkg_dir);
    fs::copy_file(self_path, bin_dir / "node.exe");
    const auto script = pkg_dir / "cli.js";
    std::ofstream(script) << "// placeholder script\n";
    const auto npm_shim = bin_dir / "fake.cmd";
    {
        std::ofstream out(npm_shim, std::ios::binary);
        out << "@ECHO off\r\n"
               "SET dp0=%~dp0\r\n"
               "IF EXIST \"%dp0%\\node.exe\" (\r\n"
               "  SET \"_prog=%dp0%\\node.exe\"\r\n"
               ") ELSE (\r\n"
               "  SET \"_prog=node\"\r\n"
               ")\r\n"
               "endLocal & goto #_undefined_# 2>NUL || title %COMSPEC% & "
               "\"%_prog%\"  \"%dp0%\\node_modules\\fake\\cli.js\" %*\r\n";
    }
    WindowsProcess unwrapped({utf8_path(npm_shim), "--shim-echo", "a&b|c%d!e"}, {.allow_cmd_shim = true});
    const auto unwrapped_out = read_all_wait(unwrapped);
    check(unwrapped.wait(5s) && unwrapped.exit_code() == 0, "Unwrapped npm shim failed");
    check(unwrapped_out.find("cli.js") != unwrapped_out.npos &&
          unwrapped_out.find("a&b|c%d!e") != unwrapped_out.npos,
          "Unwrapped npm shim did not preserve metacharacter argument");
}

} // namespace（匿名命名空间）

int wmain(int argc, wchar_t** argv) try {
    if (argc == 2 && std::wstring_view(argv[1]) == L"--read-wait-child") {
        std::this_thread::sleep_for(120ms);
        std::fputs("delayed", stdout);
        std::fflush(stdout);
        char buf[2]{};
        DWORD count = 0;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, 2, &count, nullptr) ||
            count != 2 || buf[0] != 'g' || buf[1] != 'o') return 11;
        std::fputs("done", stdout);
        std::fflush(stdout);
        return 0;
    }
    if (argc == 2 && std::wstring_view(argv[1]) == L"--read-wait-idle") {
        std::this_thread::sleep_for(5s);
        return 0;
    }
    if (argc >= 3 && std::wstring_view(argv[2]) == L"--shim-echo") {
        for (int i = 1; i < argc; ++i) {
            const auto utf8 = utf8_path(argv[i]);
            std::fwrite(utf8.data(), 1, utf8.size(), stdout);
            std::fputc('\n', stdout);
        }
        return 0;
    }
    if (argc > 1) {
        if (argc != 5 || *argv[2] || std::wstring_view(argv[3]) != L"空 格\\" ||
            std::wstring_view(argv[4]) != L"a\\\"b") return 2;
        if (GetEnvironmentVariableW(L"MINT_TEST_EXCLUDE", nullptr, 0) ||
            !GetEnvironmentVariableW(L"MINT_TEST_INCLUDE", nullptr, 0)) return 3;
        if (SetEvent(reinterpret_cast<HANDLE>(std::stoull(argv[1])))) return 4;
        char byte{};
        DWORD count = 0;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &byte, 1, &count, nullptr) || count != 1 || byte != 'q') return 5;
        if (ReadFile(GetStdHandle(STD_INPUT_HANDLE), &byte, 1, &count, nullptr) && count) return 6;
        std::fputs("output", stdout);
        std::fputs("diagnostic", stderr);
        return 17;
    }
    const mint::test::EnvVar passed("MINT_TEST_INCLUDE", "pass");
    const mint::test::EnvVar skipped("MINT_TEST_EXCLUDE", "skip");
    SECURITY_ATTRIBUTES attrs{sizeof attrs, nullptr, TRUE};
    // This inheritable event is unrelated to the child and must not cross the handle allowlist.
    // 此可继承事件与子进程无关，不应通过句柄白名单。
    const auto event = CreateEventW(&attrs, TRUE, FALSE, nullptr);
    check(event != nullptr);
    const auto self_path = fs::absolute(argv[0]);
    const auto self = utf8_path(self_path);
    WindowsProcess child({self, std::to_string(reinterpret_cast<std::uintptr_t>(event)),
                          "", "空 格\\", "a\\\"b"},
                         {.input = true, .capture_error = true, .extra_environment = {"MINT_TEST_INCLUDE"}});
    check(child.write("q") == 1);
    child.close_input();
    check(child.wait(5s) && child.exit_code() == 17, "Child stream, argument or inheritance mismatch");
    check(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    CloseHandle(event);
    char bytes[64];
    check(child.read(bytes, sizeof bytes) == 6 && std::string_view(bytes, 6) == "output");
    check(child.read(bytes, sizeof bytes, true) == 10 && std::string_view(bytes, 10) == "diagnostic");
    check(child.read(bytes, sizeof bytes) < 0);
    child.stop();
    child.stop();

    test_overlapped_wait(self);
    test_cmd_shims(self_path);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}

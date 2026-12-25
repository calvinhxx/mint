#include "stdio/process.h"
#include "stdio/rpc_transport.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <filesystem>
#include <source_location>
#include <stdexcept>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#endif

namespace {
using namespace std::chrono_literals;
using mint::StdioProcess;
#ifdef _WIN32
// Reuse this executable as a byte-for-byte child without relying on a shell or PATH.
// 将测试程序自身作为原样回显字节的子进程，无需依赖 Shell 或 PATH。
int fixture(int argc, wchar_t** argv) {
    if (std::wstring_view(argv[1]) == L"stall") {
        std::this_thread::sleep_for(10s);
        return 0;
    }
    if (argc != 5 || std::wstring_view(argv[1]) != L"echo" || *argv[2] ||
        std::wstring_view(argv[3]) != L"带 空格\\" || std::wstring_view(argv[4]) != L"a\\\"b") return 2;
    if (_setmode(0, _O_BINARY) < 0 || _setmode(1, _O_BINARY) < 0) return 3;
    char buffer[4096];
    for (;;) {
        const int count = _read(0, buffer, sizeof buffer);
        if (count <= 0) return count == 0 ? 0 : 4;
        if (_write(1, buffer, static_cast<unsigned>(count)) != count) return 5;
    }
}
#else
void handler(int) {}
#endif

void expect_error(std::string_view expected, const auto& operation,
                  std::source_location where = std::source_location::current()) {
    const auto error = mint::test::expect_error(operation, where);
    mint::test::check(error.find(expected) != error.npos, error, where);
}
} // namespace（匿名命名空间）

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    if (argc > 1) return fixture(argc, argv);
    const auto self = std::filesystem::absolute(argv[0]).u8string();
    const std::string executable(self.begin(), self.end());
    const std::vector<std::string> command{executable, "echo", "", "带 空格\\", "a\\\"b"};
    StdioProcess echo(command, "Echo");
    {
        StdioProcess blocked({executable, "stall"}, "Stalled");
        std::string data;
        const std::string large(2 * 1024 * 1024, 'x');
        expect_error("Timed out waiting", [&] { blocked.read_into(data, StdioProcess::Clock::now() + 40ms, {}); });
        expect_error("Timed out writing", [&] { blocked.write(large, 40ms, {}); });
        int polls = 0;
        expect_error("Cancelled", [&] { blocked.write(large, 2s, [&] { return ++polls == 3; }); });
    }
#else
int main() {
    const auto previous = std::signal(SIGPIPE, handler);
    if (previous == SIG_ERR) throw std::logic_error("Cannot install host signal handler");
    const std::vector<std::string> command{"/bin/cat"};
    StdioProcess echo(command, "Echo");
    if (std::signal(SIGPIPE, previous) != handler) throw std::logic_error("Spawn changed the host signal handler");
#endif
    std::string buffer;
    expect_error("Timed out waiting", [&] { echo.read_into(buffer, StdioProcess::Clock::now(), {}); });
    expect_error("Timed out writing", [&] { echo.write("unused", 0ms, {}); });
    const auto cancel = [] { return true; };
    expect_error("Cancelled", [&] { echo.write("unused", 1s, cancel); });
    expect_error("Cancelled", [&] { echo.read_into(buffer, StdioProcess::Clock::now() + 1s, cancel); });

    // The byte stream must not interpret delimiters reserved for individual protocols.
    // 字节流不解析由各协议定义的分隔符。
    constexpr std::string_view payload("a\0b\r\nc", 6);
    echo.write(payload, 2s, {});
    const auto deadline = StdioProcess::Clock::now() + 2s;
    while (buffer.size() < payload.size()) echo.read_into(buffer, deadline, {});
    if (buffer != payload) throw std::logic_error("Stdio altered the payload");
    echo.close();
    echo.close();
    expect_error("connection is closed", [&] { echo.write("x", 1s, {}); });
    expect_error("connection is closed", [&] { echo.read_into(buffer, deadline, {}); });

    // Exercise StdioRpcTransport cursor compaction across >64 KiB and small frames.
    // 测试 StdioRpcTransport 在超过 64 KiB 大帧与小帧交替时的游标压缩。
    const std::string big(70 * 1024, 'K');
    {
        mint::StdioRpcTransport line_rpc(command, "LineEcho", mint::StdioFraming::Line);
        std::thread writer([&] {
            line_rpc.write_frame(big, 5s, {});
            line_rpc.write_frame("small-1", 5s, {});
            line_rpc.write_frame("small-2", 5s, {});
        });
        mint::test::check(line_rpc.read_frame(5s, 128 * 1024, {}) == big);
        mint::test::check(line_rpc.read_frame(5s, 128 * 1024, {}) == "small-1");
        mint::test::check(line_rpc.read_frame(5s, 128 * 1024, {}) == "small-2");
        writer.join();
        line_rpc.close();
    }
    {
        mint::StdioRpcTransport cl_rpc(command, "ClEcho", mint::StdioFraming::ContentLength);
        std::thread writer([&] {
            cl_rpc.write_frame(big, 5s, {});
            cl_rpc.write_frame("cl-1", 5s, {});
            cl_rpc.write_frame("cl-2", 5s, {});
        });
        mint::test::check(cl_rpc.read_frame(5s, 128 * 1024, {}) == big);
        mint::test::check(cl_rpc.read_frame(5s, 128 * 1024, {}) == "cl-1");
        mint::test::check(cl_rpc.read_frame(5s, 128 * 1024, {}) == "cl-2");
        writer.join();
        cl_rpc.close();
    }
}

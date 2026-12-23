#include "stdio/process.h"
#include "stdio/rpc_transport.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <csignal>
#include <source_location>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;
using mint::StdioProcess;
void handler(int) {}

void expect_error(std::string_view expected, const auto& operation,
                  std::source_location where = std::source_location::current()) {
    const auto error = mint::test::expect_error(operation, where);
    mint::test::check(error.find(expected) != error.npos, error, where);
}
} // namespace（匿名命名空间）

int main() {
    const auto previous = std::signal(SIGPIPE, handler);
    if (previous == SIG_ERR) throw std::logic_error("Cannot install host signal handler");
    StdioProcess echo({"/bin/cat"}, "Echo");
    if (std::signal(SIGPIPE, previous) != handler) throw std::logic_error("Spawn changed the host signal handler");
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
        mint::StdioRpcTransport line_rpc({"/bin/cat"}, "LineEcho", mint::StdioFraming::Line);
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
        mint::StdioRpcTransport cl_rpc({"/bin/cat"}, "ClEcho", mint::StdioFraming::ContentLength);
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

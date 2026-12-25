#include "stdio/process.h"
#include "stdio/rpc_transport.h"

#include <filesystem>
#include <stdexcept>

#if __has_include("core/cancellation.h") || __has_include("platform/child_process.h") || __has_include("platform/windows_process.h")
#error "The stdio target exposed private process dependencies"
#endif

namespace {

void rejected(std::string_view command) {
    try {
        mint::split_server_command(command, "Example");
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).starts_with("Example ")) return;
        throw;
    }
    throw std::logic_error("Accepted an invalid server command");
}

} // namespace（匿名命名空间）

int main() {
    const auto args = mint::split_server_command(R"(  'my server' "" "$HOME" a\ b 'a\b'  )", "Example");
    if (args != std::vector<std::string>{"my server", "", "$HOME", "a b", "a\\b"})
        throw std::logic_error("Server arguments must preserve empty and literal values");
    if constexpr (std::filesystem::path::preferred_separator == '\\') {
        const auto paths = mint::split_server_command(
            R"(C:\tools\server.exe "D:\中文 项目\server.py" "\\host\share\dir" 'C:\x y\' --log=C:\logs\file)", "Example");
        if (paths != std::vector<std::string>{R"(C:\tools\server.exe)", R"(D:\中文 项目\server.py)",
                                              R"(\\host\share\dir)", R"(C:\x y\)", R"(--log=C:\logs\file)"})
            throw std::logic_error("Windows server paths lost a separator");
    }
    rejected("'' arg");
    rejected("server 'unfinished");
    rejected("server \\");
    rejected("server \\\narg");
    rejected("server \"a\\\rb\"");
    rejected(std::string_view("server \\\0arg", 12));

    if (mint::parse_content_length("Content-Length: 42", 1024) != 42)
        throw std::logic_error("Failed to parse Content-Length");
    if (mint::parse_content_length("content-type: application/json\r\ncontent-length: 128", 1024) != 128)
        throw std::logic_error("Failed case-insensitive Content-Length parse");
    for (const std::string_view bad : {"", "Content-Length: 0", "Content-Length: 2048", "Content-Length: abc"}) {
        bool threw = false;
        try {
            static_cast<void>(mint::parse_content_length(bad, 1024));
        } catch (const std::runtime_error&) {
            threw = true;
        }
        if (!threw) throw std::logic_error("Accepted invalid Content-Length header");
    }
}

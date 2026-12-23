#include "mcp/mcp_client.h"
#include "support/check.h"

#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace {
using mint::test::check;

void rejected(std::string_view cmd, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { static_cast<void>(mint::split_mcp_command(cmd)); }, where);
}

} // namespace（匿名命名空间）

int main() {
    check(mint::split_mcp_command("python3 server.py") == std::vector<std::string>({"python3", "server.py"}),
           "Simple command split failed");
    check(mint::split_mcp_command("  node  'my dir/server.js'  \"--flag=a\\\"b\"  \\ value  ") ==
               std::vector<std::string>({"node", "my dir/server.js", "--flag=a\"b", " value"}),
           "Quoted/escaped command split failed");

    rejected("");
    rejected("   \t  ");
    rejected("python3 'unclosed");
    rejected("python3 \"unclosed");
    rejected("python3 trailing\\");
    rejected("python3\nbad");

    check(mint::valid_mcp_tool_name("lookup_item-1"), "Valid tool name rejected");
    check(!mint::valid_mcp_tool_name(""), "Empty tool name accepted");
    check(!mint::valid_mcp_tool_name("bad name"), "Space in tool name accepted");
    check(!mint::valid_mcp_tool_name("bad/name"), "Slash in tool name accepted");
    check(!mint::valid_mcp_tool_name(std::string(49, 'a')), "Oversized tool name accepted");

    mint::test::expect_error([] {
        mint::McpServerConfig cfg;
        cfg.allowed_tools = {"alpha"};
        static_cast<void>(mint::McpClient::connect(cfg));
    });
    mint::test::expect_error([] {
        mint::McpServerConfig cfg;
        cfg.command = {"python3", "srv.py"};
        cfg.url = "https://example.com/mcp";
        cfg.allowed_tools = {"alpha"};
        static_cast<void>(mint::McpClient::connect(cfg));
    });
    for (const std::vector<std::string>& bad_headers : std::vector<std::vector<std::string>>{
             {"X-Bad\r\nInject: 1"},
             {"NoColon"},
             {"Host: evil.example"},
             {"Mcp-Session-Id: forged"},
             std::vector<std::string>(17, "X-Num: 1"),
         }) {
        mint::test::expect_error([&] {
            mint::McpServerConfig cfg;
            cfg.url = "https://example.com/mcp";
            cfg.headers = bad_headers;
            cfg.allowed_tools = {"alpha"};
            static_cast<void>(mint::McpClient::connect(cfg));
        });
    }
    mint::test::expect_error([] {
        mint::McpServerConfig cfg;
        cfg.command = {"python3", "srv.py"};
        cfg.headers = {"X-Test: 1"};
        cfg.allowed_tools = {"alpha"};
        static_cast<void>(mint::McpClient::connect(cfg));
    });
}

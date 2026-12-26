#include "mcp/mcp_client.h"
#include "support/check.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace {
using mint::test::check;

void rejected(std::string_view cmd, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { static_cast<void>(mint::split_mcp_command(cmd)); }, where);
}

std::string extract_id(std::string_view line) {
    const auto key = line.find("\"id\":");
    if (key == line.npos) return {};
    auto pos = key + 5;
    while (pos < line.size() && line[pos] == ' ') ++pos;
    std::string out;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') out.push_back(line[pos++]);
    return out;
}

int run_mock_mcp_server(bool with_resources, bool resources_only = false) {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto id = extract_id(line);
        if (id.empty()) continue;
        if (line.find("\"method\":\"initialize\"") != line.npos) {
            const std::string caps = resources_only ? R"({"resources":{}})" :
                                     with_resources ? R"({"tools":{},"resources":{}})" : "{}";
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id
                      << ",\"result\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":" << caps
                      << ",\"serverInfo\":{\"name\":\"mock\",\"version\":\"1.0\"}}}\n"
                      << std::flush;
        } else if (line.find("\"method\":\"tools/list\"") != line.npos) {
            if (resources_only) return 2;
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id << ",\"result\":{\"tools\":["
                      << "{\"name\":\"read_ref\",\"description\":\"Read item\","
                         "\"annotations\":{\"readOnlyHint\":true},"
                         "\"inputSchema\":{\"type\":\"object\",\"additionalProperties\":false,"
                         "\"$defs\":{\"Target\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}}}},"
                         "\"properties\":{"
                         "\"target\":{\"$ref\":\"#/$defs/Target\"},"
                         "\"opt\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"null\"}]},"
                         "\"meta\":{\"properties\":{\"tag\":{\"type\":\"string\"}}}}"
                         ",\"required\":[\"target\"]}},"
                      << "{\"name\":\"write_item\",\"description\":\"Write item\","
                         "\"inputSchema\":{\"type\":\"object\",\"additionalProperties\":{\"type\":\"string\"},"
                         "\"definitions\":{\"Item\":{\"type\":\"object\",\"properties\":{\"v\":{\"type\":\"integer\"}}}},"
                         "\"properties\":{"
                         "\"item\":{\"$ref\":\"#/definitions/Item\"},"
                         "\"multi\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]},"
                         "\"note\":{}},"
                         "\"required\":[\"item\",\"multi\"]}},"
                      << "{\"name\":\"delete_item\",\"description\":\"Delete item\","
                         "\"annotations\":{\"readOnlyHint\":false,\"destructiveHint\":true},"
                         "\"inputSchema\":{\"type\":\"object\"}},"
                      << "{\"name\":\"bad/name\",\"description\":\"Skipped invalid name\","
                         "\"inputSchema\":{\"type\":\"object\"}}"
                      << "]}}\n"
                      << std::flush;
        } else if (line.find("\"method\":\"tools/call\"") != line.npos) {
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id
                      << ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"called\"}]}}\n"
                      << std::flush;
        } else if (line.find("\"method\":\"resources/list\"") != line.npos) {
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id
                      << ",\"result\":{\"resources\":[{\"uri\":\"file:///guide.md\",\"name\":\"Guide\","
                         "\"mimeType\":\"text/markdown\",\"description\":\"Docs\"}]}}\n"
                      << std::flush;
        } else if (line.find("\"method\":\"resources/read\"") != line.npos) {
            std::cout << "{\"jsonrpc\":\"2.0\",\"id\":" << id
                      << ",\"result\":{\"contents\":[{\"uri\":\"file:///guide.md\","
                         "\"mimeType\":\"text/markdown\",\"text\":\"Hello MCP resource\"}]}}\n"
                      << std::flush;
        }
    }
    return 0;
}

#ifndef MINT_TEST_NO_PROCESS
const mint::ToolSpec* find_spec(const std::vector<mint::ToolSpec>& specs, std::string_view name) {
    const auto it = std::ranges::find(specs, name, &mint::ToolSpec::name);
    return it == specs.end() ? nullptr : &*it;
}

const mint::Parameter* find_param(const mint::ToolSpec& spec, std::string_view name) {
    const auto it = std::ranges::find(spec.parameters, name, &mint::Parameter::name);
    return it == spec.parameters.end() ? nullptr : &*it;
}
#endif

} // namespace（匿名命名空间）

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--mock-mcp-server")
        return run_mock_mcp_server(false);
    if (argc > 1 && std::string_view(argv[1]) == "--mock-mcp-resources")
        return run_mock_mcp_server(true);
    if (argc > 1 && std::string_view(argv[1]) == "--mock-resources-only")
        return run_mock_mcp_server(true, true);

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

    // Exercise wildcard discovery, $ref/$defs, anyOf, additionalProperties, and ToolAnnotations approval.
    // 测试通配符发现、$ref/$defs、anyOf、additionalProperties 以及 ToolAnnotations 审批门禁。
    const auto self_u8 = std::filesystem::absolute(argv[0]).u8string();
    const std::string self(self_u8.begin(), self_u8.end());
#ifdef MINT_TEST_NO_PROCESS
    // Still exercise configuration validation and require the stub to reject an otherwise valid server.
    // 保留配置校验测试，并确认桩实现会拒绝配置有效的标准输入输出服务器。
    mint::McpServerConfig cfg;
    cfg.command = {self, "--mock-mcp-server"};
    cfg.allowed_tools = {"*"};
    const auto error = mint::test::expect_error([&] { static_cast<void>(mint::McpClient::connect(cfg)); });
    check(error.find("stdio servers are unavailable") != error.npos, error);
#else
    mint::ToolObject target_obj{{{"id", std::string("t1")}}};
    mint::ToolObject item_obj{{{"v", std::int64_t{7}}}};
    const mint::ToolArguments read_args{{"target", mint::ToolBox<mint::ToolObject>(target_obj)}};
    const mint::ToolArguments write_args{{"item", mint::ToolBox<mint::ToolObject>(item_obj)},
                                         {"multi", std::string("abc")}};

    {
        mint::McpServerConfig cfg;
        cfg.command = {self, "--mock-mcp-server"};
        cfg.allowed_tools = {"*"};
        auto client = mint::McpClient::connect(cfg);
        mint::ToolRegistry registry;
        const auto names = client->register_tools(registry);
        check(names.size() == 3, "Wildcard should register 3 valid tools and skip bad/name");
        const auto specs = registry.describe();
        const auto* read_spec = find_spec(specs, "mcp_read_ref");
        const auto* write_spec = find_spec(specs, "mcp_write_item");
        const auto* delete_spec = find_spec(specs, "mcp_delete_item");
        check(read_spec && write_spec && delete_spec, "Expected translated MCP tool specs");
        check(read_spec->access == mint::ToolAccess::ReadOnly &&
              read_spec->description.starts_with("[MCP read-only]"));
        check(write_spec->access == mint::ToolAccess::Write &&
              write_spec->description.starts_with("[MCP tool]"));
        check(delete_spec->access == mint::ToolAccess::Write &&
              delete_spec->description.starts_with("[MCP tool, destructive]"));

        const auto* target = find_param(*read_spec, "target");
        const auto* opt = find_param(*read_spec, "opt");
        const auto* meta = find_param(*read_spec, "meta");
        check(target && target->type == mint::ParameterType::Object && target->properties.size() == 1);
        check(opt && opt->type == mint::ParameterType::String && opt->fallback.has_value());
        check(meta && meta->type == mint::ParameterType::Object && meta->properties.size() == 1);

        const auto* item = find_param(*write_spec, "item");
        const auto* multi = find_param(*write_spec, "multi");
        const auto* note = find_param(*write_spec, "note");
        check(item && item->type == mint::ParameterType::Object && item->properties.size() == 1);
        check(multi && multi->type == mint::ParameterType::String);
        check(note && note->type == mint::ParameterType::String);

        const auto read_res = registry.execute({"r1", "mcp_read_ref", read_args});
        check(!read_res.failed && read_res.output == "called", "Read-only MCP tool should run without approval");
        const auto write_res = registry.execute({"w1", "mcp_write_item", write_args});
        check(write_res.failed && write_res.output.find("approval handler") != std::string::npos,
              "Write MCP tool must fail closed without approve_tool");
        client->close();
    }

    for (bool allow : {false, true}) {
        std::string approved_tool;
        std::string approved_preview;
        mint::McpServerConfig cfg;
        cfg.command = {self, "--mock-mcp-server"};
        cfg.allowed_tools = {"*"};
        cfg.approve_tool = [&](std::string_view tool, std::string_view preview) {
            approved_tool = std::string(tool);
            approved_preview = std::string(preview);
            return allow;
        };
        auto client = mint::McpClient::connect(cfg);
        mint::ToolRegistry registry;
        static_cast<void>(client->register_tools(registry));
        const auto res = registry.execute({"w2", "mcp_write_item", write_args});
        check(approved_tool == "mcp_write_item", "approve_tool was not invoked with tool name");
        check(approved_preview.find("multi=\"abc\"") != std::string::npos &&
              approved_preview.find("v=7") != std::string::npos,
              "Approval preview should include sanitized argument values: " + approved_preview);
        if (allow) {
            check(!res.failed && res.output == "called", "Approved MCP write tool should succeed");
        } else {
            check(res.failed && res.output.find("declined") != std::string::npos,
                  "Declined MCP write tool should return error");
        }
        client->close();
    }

    // Explicit allowlist keeps unannotated tools read-only while destructive/non-readOnly remain Write.
    // 显式白名单保持无注解工具为只读，而破坏性或显式非只读工具仍需审批。
    {
        mint::McpServerConfig cfg;
        cfg.command = {self, "--mock-mcp-server"};
        cfg.allowed_tools = {"write_item", "delete_item"};
        auto client = mint::McpClient::connect(cfg);
        mint::ToolRegistry registry;
        static_cast<void>(client->register_tools(registry));
        const auto specs = registry.describe();
        const auto* write_spec = find_spec(specs, "mcp_write_item");
        const auto* delete_spec = find_spec(specs, "mcp_delete_item");
        check(write_spec && write_spec->access == mint::ToolAccess::ReadOnly,
              "Explicitly allowlisted unannotated MCP tool should stay read-only");
        check(delete_spec && delete_spec->access == mint::ToolAccess::Write,
              "Destructive MCP tool must remain write-gated even on explicit allowlist");
        const auto read_res = registry.execute({"e1", "mcp_write_item", write_args});
        check(!read_res.failed && read_res.output == "called");
        const auto del_res = registry.execute({"e2", "mcp_delete_item", {}});
        check(del_res.failed && del_res.output.find("approval handler") != std::string::npos);
        client->close();
    }

    // Wildcard servers advertising capabilities.resources register read-only list/read resource tools.
    // 启用通配符且服务端声明 capabilities.resources 时，自动注册只读资源列举与读取工具。
    for (const bool only : {false, true}) {
        mint::McpServerConfig cfg;
        cfg.server_name = "docs";
        cfg.command = {self, only ? "--mock-resources-only" : "--mock-mcp-resources"};
        cfg.allowed_tools = {"*"};
        auto client = mint::McpClient::connect(cfg);
        mint::ToolRegistry registry;
        const auto names = client->register_tools(registry);
        check(names.size() == (only ? 2u : 5u), "Expected resources and any advertised tools");
        const auto specs = registry.describe();
        const auto* list_spec = find_spec(specs, "mcp_docs_list_resources");
        const auto* read_spec = find_spec(specs, "mcp_docs_read_resource");
        check(list_spec && list_spec->access == mint::ToolAccess::ReadOnly && !list_spec->delegatable);
        check(read_spec && read_spec->access == mint::ToolAccess::ReadOnly && !read_spec->delegatable);
        const auto list_res = registry.execute({"mr1", "mcp_docs_list_resources", {}});
        check(!list_res.failed && list_res.output.find("file:///guide.md") != std::string::npos, list_res.output);
        const auto read_res = registry.execute(
            {"mr2", "mcp_docs_read_resource", {{"uri", std::string("file:///guide.md")}}});
        check(!read_res.failed && read_res.output.find("Hello MCP resource") != std::string::npos, read_res.output);
        client->close();
    }
#endif
}

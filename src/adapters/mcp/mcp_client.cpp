#include "mcp/mcp_client.h"
#include "channel.h"
#include "core/cancellation.h"
#include "stdio/process.h"
#include "tool_schema.h"

#include <nlohmann/json.hpp>

#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using Json = nlohmann::json;
constexpr std::size_t max_list_pages = 8;

} // namespace（匿名命名空间）

bool valid_mcp_tool_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 48) return false;
    for (const char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

std::vector<std::string> split_mcp_command(std::string_view command_line) {
    return split_server_command(command_line, "MCP");
}

struct McpClient::Impl {
    struct RegisteredTool {
        std::string original_name;
        ToolSpec spec;
    };

    explicit Impl(const McpServerConfig& config) : channel(config) {}

    mcp_detail::Channel channel;
    std::vector<RegisteredTool> tools;
};

McpClient::McpClient(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

McpClient::~McpClient() {
    close();
}

std::shared_ptr<McpClient> McpClient::connect(const McpServerConfig& config,
                                              const std::function<bool()>& cancelled) {
    if (config.command.empty() == config.url.empty())
        throw std::runtime_error("MCP server requires exactly one of command or url.");
    if (!config.server_name.empty() && !valid_mcp_tool_name(config.server_name))
        throw std::runtime_error("Invalid MCP server name: " + config.server_name);
    if (config.allowed_tools.empty())
        throw std::runtime_error("At least one --mcp-tool allowlist entry is required.");
    mcp_detail::validate_http_headers(config);
    std::set<std::string> seen;
    for (const auto& name : config.allowed_tools) {
        if (!valid_mcp_tool_name(name))
            throw std::runtime_error("Invalid MCP tool name: " + name);
        if (!seen.insert(name).second)
            throw std::runtime_error("Duplicate MCP tool name: " + name);
    }

    auto impl = std::make_shared<Impl>(config);
    try {
        check_cancelled(cancelled);
        static_cast<void>(impl->channel.request(
            "initialize",
            {{"protocolVersion", "2025-03-26"},
             {"capabilities", Json::object()},
             {"clientInfo", {{"name", "mint"}, {"version", "0.1"}}}},
            cancelled));
        impl->channel.notify("notifications/initialized", Json::object(), cancelled);

        std::map<std::string, Json> discovered;
        std::string cursor;
        for (std::size_t page = 0; page < max_list_pages; ++page) {
            Json params = Json::object();
            if (!cursor.empty()) params["cursor"] = cursor;
            const auto listed = impl->channel.request("tools/list", params, cancelled);
            const auto tools_it = listed.find("tools");
            if (tools_it == listed.end() || !tools_it->is_array())
                throw std::runtime_error("MCP server tools/list response is missing tools array.");
            for (const auto& tool : *tools_it) {
                if (!tool.is_object() || !tool.contains("name") || !tool["name"].is_string()) continue;
                const auto name = tool["name"].get<std::string>();
                if (seen.contains(name)) discovered.emplace(name, tool);
            }
            if (discovered.size() == seen.size()) break;
            if (const auto next_it = listed.find("nextCursor");
                next_it != listed.end() && next_it->is_string() && !next_it->get_ref<const std::string&>().empty()) {
                cursor = next_it->get<std::string>();
            } else {
                break;
            }
        }

        for (const auto& name : config.allowed_tools) {
            const auto it = discovered.find(name);
            if (it == discovered.end())
                throw std::runtime_error("MCP tool not found on server: " + name);
            impl->tools.push_back({name, mcp_detail::translate_tool_spec(name, it->second, config.server_name)});
        }
        return std::shared_ptr<McpClient>(new McpClient(std::move(impl)));
    } catch (...) {
        impl->channel.close();
        throw;
    }
}

std::vector<std::string> McpClient::register_tools(ToolRegistry& registry) const {
    std::vector<std::string> names;
    if (!impl_) return names;
    const std::weak_ptr<Impl> weak = impl_;
    for (const auto& entry : impl_->tools) {
        names.push_back(entry.spec.name);
        registry.add_cancellable(
            entry.spec,
            [weak, original = entry.original_name](const ToolArguments& args, const std::function<bool()>& cancelled) {
                const auto locked = weak.lock();
                if (!locked) throw std::runtime_error("MCP server connection is closed.");
                return locked->channel.call(original, args, cancelled);
            });
    }
    return names;
}

void McpClient::close() noexcept {
    if (impl_) impl_->channel.close();
}

} // namespace mint（命名空间结束）

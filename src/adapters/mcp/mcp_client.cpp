#include "mcp/mcp_client.h"
#include "channel.h"
#include "core/cancellation.h"
#include "core/text.h"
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
constexpr std::size_t max_wildcard_tools = 64;

std::string format_approval_preview(const std::string& original_name, const ToolArguments& args) {
    std::string out = original_name + "(";
    bool first = true;
    for (const auto& [key, _] : args) {
        if (!first) out += ", ";
        out += key;
        first = false;
    }
    out += ")";
    return truncate_utf8(clean_output(out), 160);
}

std::string format_resources_list(const Json& res, std::size_t max_bytes) {
    if (!res.contains("resources") || !res["resources"].is_array())
        throw std::runtime_error("MCP resources/list response is missing resources array.");
    std::string out;
    for (const auto& item : res["resources"]) {
        if (!item.is_object() || !item.contains("uri") || !item["uri"].is_string()) continue;
        out += clean_output(item["uri"].get_ref<const std::string&>());
        if (item.contains("name") && item["name"].is_string() && !item["name"].get_ref<const std::string&>().empty())
            out += "  " + clean_output(item["name"].get_ref<const std::string&>());
        if (item.contains("mimeType") && item["mimeType"].is_string() &&
            !item["mimeType"].get_ref<const std::string&>().empty())
            out += "  [" + clean_output(item["mimeType"].get_ref<const std::string&>()) + "]";
        if (item.contains("description") && item["description"].is_string() &&
            !item["description"].get_ref<const std::string&>().empty())
            out += "  " + clean_output(item["description"].get_ref<const std::string&>());
        out.push_back('\n');
    }
    if (res.contains("nextCursor") && res["nextCursor"].is_string() &&
        !res["nextCursor"].get_ref<const std::string&>().empty()) {
        out.insert(0, "nextCursor: " + clean_output(res["nextCursor"].get_ref<const std::string&>()) + "\n");
    }
    return truncate_utf8(out.empty() ? "No MCP resources available.\n" : out, max_bytes, "\n[output truncated]");
}

std::string format_resource_contents(const Json& res, std::size_t max_bytes) {
    if (!res.contains("contents") || !res["contents"].is_array())
        throw std::runtime_error("MCP resources/read response is missing contents array.");
    std::string out;
    for (const auto& item : res["contents"]) {
        if (!item.is_object()) continue;
        if (!out.empty() && !out.ends_with('\n')) out.push_back('\n');
        if (item.contains("text") && item["text"].is_string()) {
            out += item["text"].get_ref<const std::string&>();
        } else if (item.contains("blob") && item["blob"].is_string()) {
            out += "[binary resource blob: " +
                   std::to_string(item["blob"].get_ref<const std::string&>().size()) + " base64 bytes]";
        }
    }
    if (out.empty()) return "(empty resource)\n";
    return truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]");
}

} // namespace（匿名命名空间）

bool valid_mcp_tool_name(std::string_view name) noexcept {
    return valid_identifier(name);
}

std::vector<std::string> split_mcp_command(std::string_view command_line) {
    return split_server_command(command_line, "MCP");
}

struct McpClient::Impl {
    enum class EntryKind { Tool, ListResources, ReadResource };

    struct RegisteredTool {
        std::string original_name;
        ToolSpec spec;
        EntryKind kind = EntryKind::Tool;
    };

    explicit Impl(const McpServerConfig& config)
        : channel(config), approve_tool(config.approve_tool), max_output_bytes(config.max_output_bytes) {}

    mcp_detail::Channel channel;
    std::function<bool(std::string_view tool, std::string_view preview)> approve_tool;
    std::size_t max_output_bytes = 16 * 1024;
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
    const bool wildcard = config.allowed_tools.size() == 1 && config.allowed_tools.front() == "*";
    std::set<std::string> seen;
    if (!wildcard) {
        for (const auto& name : config.allowed_tools) {
            if (!valid_mcp_tool_name(name))
                throw std::runtime_error("Invalid MCP tool name: " + name);
            if (!seen.insert(name).second)
                throw std::runtime_error("Duplicate MCP tool name: " + name);
        }
    }

    auto impl = std::make_shared<Impl>(config);
    try {
        check_cancelled(cancelled);
        const auto init_result = impl->channel.request(
            "initialize",
            {{"protocolVersion", "2025-03-26"},
             {"capabilities", Json::object()},
             {"clientInfo", {{"name", "mint"}, {"version", "0.1"}}}},
            cancelled);
        impl->channel.notify("notifications/initialized", Json::object(), cancelled);

        const auto capabilities = init_result.find("capabilities");
        const auto supports = [&](const char* name) {
            return capabilities != init_result.end() && capabilities->contains(name) && (*capabilities)[name].is_object();
        };
        const bool resources = wildcard && supports("resources");
        // A resource-only server need not implement tools/list. Legacy servers may omit capabilities.
        // 仅提供资源的服务器无须实现 tools/list。兼容省略能力声明的旧服务器。
        const bool list_tools = !resources || supports("tools");
        std::map<std::string, Json> discovered;
        std::string cursor;
        for (std::size_t page = 0; list_tools && page < max_list_pages; ++page) {
            Json params = Json::object();
            if (!cursor.empty()) params["cursor"] = cursor;
            const auto listed = impl->channel.request("tools/list", params, cancelled);
            const auto tools_it = listed.find("tools");
            if (tools_it == listed.end() || !tools_it->is_array())
                throw std::runtime_error("MCP server tools/list response is missing tools array.");
            for (const auto& tool : *tools_it) {
                if (!tool.is_object() || !tool.contains("name") || !tool["name"].is_string()) continue;
                const auto name = tool["name"].get<std::string>();
                if (wildcard) {
                    if (discovered.size() >= max_wildcard_tools) break;
                    if (!valid_mcp_tool_name(name)) continue;
                    discovered.emplace(name, tool);
                } else if (seen.contains(name)) {
                    discovered.emplace(name, tool);
                }
            }
            if (!wildcard && discovered.size() == seen.size()) break;
            if (wildcard && discovered.size() >= max_wildcard_tools) break;
            if (const auto next_it = listed.find("nextCursor");
                next_it != listed.end() && next_it->is_string() && !next_it->get_ref<const std::string&>().empty()) {
                cursor = next_it->get<std::string>();
            } else {
                break;
            }
        }

        if (wildcard) {
            for (const auto& [name, tool] : discovered) {
                impl->tools.push_back({name, mcp_detail::translate_tool_spec(name, tool, config.server_name, true)});
            }
            if (resources) {
                const std::string prefix = config.server_name.empty() ? "mcp_" : "mcp_" + config.server_name + "_";
                if (!discovered.contains("list_resources")) {
                    impl->tools.push_back({
                        "list_resources",
                        {.name = prefix + "list_resources",
                         .description = "[MCP read-only] List resources exposed by this MCP server.",
                         .parameters = {{"cursor", ParameterType::String,
                                         "Optional pagination cursor, or empty string.", std::string{}}},
                         .reusable = false,
                         .access = ToolAccess::ReadOnly,
                         .parallel = false,
                         .delegatable = false},
                        Impl::EntryKind::ListResources,
                    });
                }
                if (!discovered.contains("read_resource")) {
                    impl->tools.push_back({
                        "read_resource",
                        {.name = prefix + "read_resource",
                         .description = "[MCP read-only] Read one MCP resource by URI.",
                         .parameters = {{"uri", ParameterType::String,
                                         "Resource URI returned by list_resources."}},
                         .reusable = false,
                         .access = ToolAccess::ReadOnly,
                         .parallel = false,
                         .delegatable = false},
                        Impl::EntryKind::ReadResource,
                    });
                }
            }
        } else {
            for (const auto& name : config.allowed_tools) {
                const auto it = discovered.find(name);
                if (it == discovered.end())
                    throw std::runtime_error("MCP tool not found on server: " + name);
                impl->tools.push_back({name, mcp_detail::translate_tool_spec(name, it->second, config.server_name, false)});
            }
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
        if (entry.spec.access == ToolAccess::ReadOnly) {
            registry.add_cancellable(
                entry.spec,
                [weak, kind = entry.kind, original = entry.original_name](
                    const ToolArguments& args, const std::function<bool()>& cancelled) {
                    const auto locked = weak.lock();
                    if (!locked) throw std::runtime_error("MCP server connection is closed.");
                    if (kind == Impl::EntryKind::Tool) return locked->channel.call(original, args, cancelled);
                    if (kind == Impl::EntryKind::ReadResource) {
                        const auto& uri = std::get<std::string>(args.at("uri"));
                        if (uri.empty() || unsafe_display(uri)) throw std::runtime_error("Invalid MCP resource URI.");
                        const auto res = locked->channel.request("resources/read", {{"uri", uri}}, cancelled);
                        return format_resource_contents(res, locked->max_output_bytes);
                    }
                    Json params = Json::object();
                    const auto& cursor = std::get<std::string>(args.at("cursor"));
                    if (!cursor.empty()) params["cursor"] = cursor;
                    const auto res = locked->channel.request("resources/list", params, cancelled);
                    return format_resources_list(res, locked->max_output_bytes);
                });
        } else {
            // Require explicit approval before invoking any MCP tool not marked readOnlyHint=true.
            // 调用未标记 readOnlyHint=true 的 MCP 工具前必须通过审批回调。
            registry.add_write(
                entry.spec,
                [weak, original = entry.original_name, tool_name = entry.spec.name](
                    const ToolArguments& args, const std::function<bool()>& cancelled) {
                    const auto locked = weak.lock();
                    if (!locked) throw std::runtime_error("MCP server connection is closed.");
                    if (!locked->approve_tool)
                        throw std::runtime_error("MCP write tool requires approval handler.");
                    if (!locked->approve_tool(tool_name, format_approval_preview(original, args)))
                        throw std::runtime_error("User declined MCP tool call.");
                    return locked->channel.call(original, args, cancelled);
                });
        }
    }
    return names;
}

void McpClient::close() noexcept {
    if (impl_) impl_->channel.close();
}

} // namespace mint（命名空间结束）

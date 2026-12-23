#include "channel.h"
#include "core/text.h"

#include <nlohmann/json.hpp>

#include <utility>

namespace mint::lsp_detail {
namespace {
using Json = nlohmann::json;
constexpr std::size_t max_rpc_body_bytes = 1024 * 1024;
constexpr std::size_t max_skipped_messages = 128;
} // namespace（匿名命名空间）

Channel::Channel(const std::vector<std::string>& argv, Publish publish)
    : transport(argv, "LSP", StdioFraming::ContentLength, {"VCPKG_ROOT", "SDKROOT", "DEVELOPER_DIR"}),
      publish_(std::move(publish)) {}

void Channel::reply_server_request(const Json& msg, std::chrono::milliseconds timeout,
                                   const std::function<bool()>& cancelled) {
    Json result = nullptr;
    if (msg.contains("method") && msg["method"].is_string() &&
        msg["method"].get_ref<const std::string&>() == "workspace/configuration") {
        // Return one null per requested configuration item so servers like rust-analyzer/pyright proceed.
        // 按请求的配置项数量返回等长 null 数组，避免 rust-analyzer/pyright 等服务端卡住。
        result = Json::array();
        if (const auto params_it = msg.find("params"); params_it != msg.end() && params_it->is_object()) {
            if (const auto items_it = params_it->find("items");
                items_it != params_it->end() && items_it->is_array()) {
                for (std::size_t i = 0; i < items_it->size(); ++i) result.push_back(nullptr);
            }
        }
    }
    const Json reply{{"jsonrpc", "2.0"}, {"id", msg["id"]}, {"result", std::move(result)}};
    transport.write_frame(reply.dump(), timeout, cancelled);
}

bool Channel::handle_message(const Json& msg, std::chrono::milliseconds timeout, const std::function<bool()>& cancelled) {
    if (!msg.contains("method")) return false;
    if (msg.contains("id") && !msg["id"].is_null()) {
        reply_server_request(msg, timeout, cancelled);
    } else if (msg["method"] == "textDocument/publishDiagnostics" && msg.contains("params")) {
        publish_(msg["params"]);
    }
    return true;
}

Json Channel::request(std::string_view method, const Json& params,
                      std::chrono::milliseconds timeout, const std::function<bool()>& cancelled) {
    if (closed_) throw std::runtime_error("LSP server connection is closed.");
    // Unsolicited notifications share the original deadline.
    // 服务端主动通知与当前请求共享同一截止时间。
    const auto deadline = StdioProcess::Clock::now() + timeout;
    const auto remaining = [&] {
        const auto left = std::chrono::ceil<Timeout>(deadline - StdioProcess::Clock::now());
        if (left <= Timeout::zero()) throw StdioTimeout("Timed out waiting for LSP response.");
        return left;
    };
    const auto id = next_id++;
    const Json message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
    transport.write_frame(message.dump(), timeout, cancelled);
    for (std::size_t skipped = 0; skipped <= max_skipped_messages; ++skipped) {
        const auto raw = transport.read_frame(remaining(), max_rpc_body_bytes, cancelled);
        const auto msg = Json::parse(raw, nullptr, false);
        if (msg.is_discarded() || !msg.is_object())
            throw std::runtime_error("LSP server returned invalid JSON-RPC data.");
        if (handle_message(msg, remaining(), cancelled)) continue;
        if (!msg.contains("id") || msg["id"].is_null()) continue;
        if (!msg["id"].is_number_integer() && !msg["id"].is_number_unsigned()) continue;
        if (msg["id"].get<std::int64_t>() != id) continue;
        if (const auto err_it = msg.find("error"); err_it != msg.end() && err_it->is_object()) {
            const auto text = err_it->contains("message") && err_it->at("message").is_string()
                                  ? clean_output(err_it->at("message").get_ref<const std::string&>())
                                  : std::string("LSP RPC error.");
            throw std::runtime_error(text);
        }
        const auto res_it = msg.find("result");
        if (res_it == msg.end()) return nullptr;
        return *res_it;
    }
    throw std::runtime_error("LSP server emitted too many unsolicited messages.");
}

void Channel::notify(std::string_view method, const Json& params,
                     std::chrono::milliseconds timeout, const std::function<bool()>& cancelled) {
    if (closed_) return;
    const Json message{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
    transport.write_frame(message.dump(), timeout, cancelled);
}

bool Channel::receive(Timeout wait, const Stop& cancelled) {
    const auto raw = transport.try_read_frame(wait, max_rpc_body_bytes, cancelled);
    if (!raw) return false;
    const auto msg = Json::parse(*raw, nullptr, false);
    if (msg.is_object()) handle_message(msg, wait, cancelled);
    return true;
}

void Channel::close(bool initialized) noexcept {
    if (closed_) return;
    try {
        if (initialized) {
            static_cast<void>(request("shutdown", nullptr, std::chrono::milliseconds(300), {}));
            notify("exit", nullptr, std::chrono::milliseconds(300), {});
        }
    } catch (...) {
        // Fall through to force process-group termination.
        // 忽略关闭握手错误并继续强制回收进程组。
    }
    closed_ = true;
    transport.close();
}

} // namespace mint::lsp_detail（命名空间结束）

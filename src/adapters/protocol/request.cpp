#include "protocol/request.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <set>
#include <stdexcept>

namespace mint::protocol {
namespace {

using Json = nlohmann::json;

const std::string& read_string(const Json& value) {
    if (!value.is_string()) throw std::runtime_error("Expected string in JSON request.");
    return value.get_ref<const std::string&>();
}

bool read_bool(const Json& value) {
    if (!value.is_boolean()) throw std::runtime_error("Expected boolean in JSON request.");
    return value.get<bool>();
}

// Apply a validated payload field from either the root object or JSON-RPC params.
// 从顶层对象或 JSON-RPC params 对象应用经过校验的载荷字段。
void apply_field(Request& req, std::string_view key, const Json& value) {
    if (key == "prompt") req.prompt = read_string(value);
    else if (key == "stream") req.stream = read_bool(value);
    else if (key == "expand_mentions") req.expand_mentions = read_bool(value);
    else if (key == "live") req.live = read_bool(value);
    else if (key == "target_id") req.target_id = read_string(value);
    else if (key == "approval_id") req.approval_id = read_string(value);
    else if (key == "decision") req.decision = read_string(value);
    else if (key == "reason") req.reason = read_string(value);
    else if (key == "schema_version") {
        req.schema = value.is_number_unsigned() ? value.get<std::uint64_t>() : 0;
    } else if (key == "versions") {
        if (value.is_array() && value.size() <= 16) {
            req.versions.clear();
            for (const auto& candidate : value) {
                if (!candidate.is_number_unsigned() || candidate.get<std::uint64_t>() == 0) {
                    req.versions.clear();
                    break;
                }
                req.versions.push_back(candidate.get<std::uint64_t>());
            }
        }
    } else if (key == "count") {
        if (!value.is_number_unsigned() || !value.get<std::uint64_t>() ||
            value.get<std::uint64_t>() > std::numeric_limits<std::size_t>::max())
            throw std::runtime_error("Expected positive integer for 'count'.");
        req.count = value.get<std::size_t>();
    } else if (key == "attachments") {
        if (!value.is_array()) throw std::runtime_error("Expected an array of attachment paths.");
        if (value.size() > 4) throw std::runtime_error("At most 4 attachments are supported per request.");
        req.attachments.clear();
        for (const auto& item : value) {
            const auto& path = read_string(item);
            if (path.find('\0') != path.npos) throw std::runtime_error("Invalid attachment path.");
            req.attachments.push_back(path);
        }
    }
}

} // namespace（匿名命名空间）

Request parse_request(std::string_view line) {
    if (line.size() > max_line_bytes) throw std::runtime_error("JSON request line exceeds 256 KiB.");
    if (line.find('\0') != line.npos) throw std::runtime_error("Unexpected null byte in JSON request.");
    // Bound depth during parsing and reject duplicate fields at root and inside params before DOM construction.
    // 在解析过程中限制深度，并在构造 DOM 覆盖重复字段前拒绝顶层及 params 内的重复键。
    std::set<std::string> fields;
    std::set<std::string> param_fields;
    std::string top_key;
    bool params_is_object = false;
    const auto check = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 9) throw std::runtime_error("JSON request exceeds maximum nesting depth.");
        if (depth == 1) {
            if (event == Json::parse_event_t::key) {
                top_key = read_string(value);
                params_is_object = false;
                if (!fields.insert(top_key).second)
                    throw std::runtime_error("Duplicate field in JSON request: " + top_key);
            } else if (event == Json::parse_event_t::object_start && top_key == "params") {
                params_is_object = true;
            } else if (event == Json::parse_event_t::object_end) {
                params_is_object = false;
            }
        } else if (depth == 2 && params_is_object && event == Json::parse_event_t::key) {
            const auto& key = read_string(value);
            if (!param_fields.insert(key).second)
                throw std::runtime_error("Duplicate field in JSON request params: " + key);
        }
        return true;
    };
    const auto data = Json::parse(line.begin(), line.end(), check, false);
    if (!data.is_object()) throw std::runtime_error("Malformed JSON request. Expected an object.");
    Request req;
    if (const auto it = data.find("jsonrpc"); it != data.end()) {
        if (!it->is_string() || it->get_ref<const std::string&>() != "2.0")
            throw std::runtime_error("Expected 'jsonrpc' to be \"2.0\".");
        req.jsonrpc = true;
    }
    // Resolve the envelope and ID before payload validation so a rejected request stays correlated.
    // 先解析封装格式和请求编号，再校验参数，确保被拒绝的请求也能关联到对应响应。
    int code = -32600;
    try {
        if (const auto id = data.find("id"); id != data.end()) {
            if (req.jsonrpc && id->is_number_integer()) {
                req.id = id->dump();
                req.numeric_id = true;
            } else {
                req.id = read_string(*id);
            }
        }
        if (const auto method = data.find("method"); method != data.end()) req.method = read_string(*method);
        if (req.method.empty()) throw std::runtime_error("JSON request requires a non-empty 'method' string.");
        code = -32602;
        for (const auto& [key, value] : data.items()) {
            if (key == "method" || key == "id" || key == "jsonrpc" || key == "params") continue;
            apply_field(req, key, value);
        }
        if (const auto it = data.find("params"); req.jsonrpc && it != data.end()) {
            if (!it->is_object()) throw std::runtime_error("Expected object for 'params' in JSON-RPC request.");
            for (const auto& [key, value] : it->items()) apply_field(req, key, value);
        }
    } catch (const std::runtime_error& error) {
        if (req.jsonrpc) throw RpcRequestError(std::move(req.id), code, error.what(), req.numeric_id);
        throw;
    }
    return req;
}

} // namespace mint::protocol（命名空间结束）

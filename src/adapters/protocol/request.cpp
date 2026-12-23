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

} // namespace（匿名命名空间）

Request parse_request(std::string_view line) {
    if (line.size() > max_line_bytes) throw std::runtime_error("JSON request line exceeds 256 KiB.");
    if (line.find('\0') != line.npos) throw std::runtime_error("Unexpected null byte in JSON request.");
    // Bound depth during parsing and reject duplicate fields before the DOM can replace them.
    // 在解析过程中限制深度，在构造 DOM 覆盖重复字段前将其拒绝。
    std::set<std::string> fields;
    const auto check = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 9) throw std::runtime_error("JSON request exceeds maximum nesting depth.");
        if (depth == 1 && event == Json::parse_event_t::key && !fields.insert(read_string(value)).second)
            throw std::runtime_error("Duplicate field in JSON request: " + read_string(value));
        return true;
    };
    const auto data = Json::parse(line.begin(), line.end(), check, false);
    if (!data.is_object()) throw std::runtime_error("Malformed JSON request. Expected an object.");
    Request req;
    for (const auto& [key, value] : data.items()) {
        if (key == "method") req.method = read_string(value);
        else if (key == "id") req.id = read_string(value);
        else if (key == "prompt") req.prompt = read_string(value);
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
            for (const auto& item : value) {
                const auto& path = read_string(item);
                if (path.find('\0') != path.npos) throw std::runtime_error("Invalid attachment path.");
                req.attachments.push_back(path);
            }
        }
    }
    if (req.method.empty()) throw std::runtime_error("JSON request requires a non-empty 'method' string.");
    return req;
}

} // namespace mint::protocol（命名空间结束）

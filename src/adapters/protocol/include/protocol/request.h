#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mint::protocol {

inline constexpr std::size_t max_line_bytes = 256 * 1024;
inline constexpr std::size_t max_pending = 16;
inline constexpr std::uint64_t schema_version = 1;

struct RpcRequestError : std::runtime_error {
    RpcRequestError(std::string request_id, int error_code, const std::string& message, bool is_numeric_id = false)
        : std::runtime_error(message), id(std::move(request_id)), code(error_code), numeric_id(is_numeric_id) {}
    std::string id;
    int code;
    bool numeric_id = false;
};

struct Request {
    std::string id;
    bool numeric_id = false;
    std::string method;
    bool jsonrpc = false;
    std::optional<std::string> prompt;
    bool stream = false;
    bool expand_mentions = true;
    std::optional<std::size_t> count;
    std::vector<std::string> attachments;
    bool live = false;
    std::string target_id;
    std::string approval_id;
    std::string decision;
    std::string reason;
    std::optional<std::uint64_t> schema;
    std::vector<std::uint64_t> versions;
};

Request parse_request(std::string_view line);

} // namespace mint::protocol（命名空间结束）

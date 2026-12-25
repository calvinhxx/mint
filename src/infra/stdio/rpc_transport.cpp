#include "stdio/rpc_transport.h"

#include <cctype>
#include <charconv>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::size_t max_header_bytes = 16 * 1024;

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

} // namespace（匿名命名空间）

std::size_t parse_content_length(std::string_view headers, std::size_t max_bytes) {
    std::size_t length = 0;
    bool found = false;
    std::size_t pos = 0;
    while (pos < headers.size()) {
        const auto nl = headers.find('\n', pos);
        auto line = headers.substr(pos, nl == headers.npos ? headers.size() - pos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (const auto colon = line.find(':'); colon != line.npos) {
            auto key = line.substr(0, colon);
            auto value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
            while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
            if (ascii_iequals(key, "content-length")) {
                std::size_t parsed = 0;
                const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (ec != std::errc{} || ptr != value.data() + value.size() || parsed == 0 || parsed > max_bytes)
                    throw std::runtime_error("Invalid or oversized Content-Length header.");
                length = parsed;
                found = true;
            }
        }
        if (nl == headers.npos) break;
        pos = nl + 1;
    }
    if (!found) throw std::runtime_error("RPC message is missing Content-Length header.");
    return length;
}

StdioRpcTransport::StdioRpcTransport(const std::vector<std::string>& argv, std::string_view label,
                                     StdioFraming framing, std::initializer_list<const char*> extra_env)
    : process_(argv, std::string(label), extra_env), label_(label), framing_(framing) {}

std::chrono::milliseconds StdioRpcTransport::remaining(StdioProcess::Clock::time_point deadline) const {
    using namespace std::chrono;
    const auto left = ceil<milliseconds>(deadline - StdioProcess::Clock::now());
    if (left <= milliseconds::zero()) throw StdioTimeout("Timed out waiting for " + label_ + " response.");
    return left;
}

void StdioRpcTransport::write_frame(std::string_view payload, std::chrono::milliseconds timeout,
                                    const std::function<bool()>& cancelled) {
    if (framing_ == StdioFraming::Line) {
        std::string line;
        line.reserve(payload.size() + 1);
        line.append(payload);
        line.push_back('\n');
        process_.write(line, timeout, cancelled);
        return;
    }
    std::string framed = "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n";
    framed.append(payload);
    process_.write(framed, timeout, cancelled);
}

std::string StdioRpcTransport::read_frame(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                          const std::function<bool()>& cancelled) {
    return framing_ == StdioFraming::Line ? read_line(timeout, max_bytes, cancelled)
                                          : read_content_length(timeout, max_bytes, cancelled);
}

std::optional<std::string> StdioRpcTransport::try_read_frame(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                                             const std::function<bool()>& cancelled) {
    try {
        return read_frame(timeout, max_bytes, cancelled);
    } catch (const StdioTimeout&) {
        return std::nullopt;
    }
}

void StdioRpcTransport::consume_pending(std::size_t count) noexcept {
    pending_offset_ += count;
    if (pending_offset_ >= pending_.size()) {
        // Release oversized backing storage once drained to keep steady-state memory bounded.
        // 排空后释放过大的底层缓冲，控制常驻内存占用。
        if (pending_.capacity() > 256 * 1024) std::string().swap(pending_);
        else pending_.clear();
        pending_offset_ = 0;
    } else if (pending_offset_ >= 65536 || pending_offset_ * 2 >= pending_.size()) {
        pending_.erase(0, pending_offset_);
        pending_offset_ = 0;
    }
}

std::string StdioRpcTransport::read_line(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                         const std::function<bool()>& cancelled) {
    const auto deadline = StdioProcess::Clock::now() + timeout;
    for (;;) {
        const auto view = std::string_view(pending_).substr(pending_offset_);
        if (const auto nl = view.find('\n'); nl != std::string_view::npos) {
            std::string line(view.substr(0, nl));
            consume_pending(nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() > max_bytes)
                throw std::runtime_error(label_ + " response exceeded maximum line size.");
            return line;
        }
        if (view.size() > max_bytes)
            throw std::runtime_error(label_ + " response exceeded maximum line size.");
        process_.read_into(pending_, deadline, cancelled);
    }
}

std::string StdioRpcTransport::read_content_length(std::chrono::milliseconds timeout, std::size_t max_bytes,
                                                   const std::function<bool()>& cancelled) {
    const auto deadline = StdioProcess::Clock::now() + timeout;
    std::size_t content_length = 0;
    std::size_t body_offset = 0;
    bool have_header = false;

    for (;;) {
        const auto view = std::string_view(pending_).substr(pending_offset_);
        if (!have_header) {
            std::size_t delim = view.find("\r\n\r\n");
            std::size_t delim_len = 4;
            if (delim == std::string_view::npos) {
                delim = view.find("\n\n");
                delim_len = 2;
            }
            if (delim != std::string_view::npos) {
                if (delim > max_header_bytes)
                    throw std::runtime_error(label_ + " header block exceeded limit.");
                content_length = parse_content_length(view.substr(0, delim), max_bytes);
                body_offset = delim + delim_len;
                have_header = true;
            } else if (view.size() > max_header_bytes) {
                throw std::runtime_error(label_ + " header block exceeded limit.");
            }
        }
        if (have_header && view.size() >= body_offset + content_length) {
            std::string body(view.substr(body_offset, content_length));
            consume_pending(body_offset + content_length);
            return body;
        }
        process_.read_into(pending_, deadline, cancelled);
    }
}

} // namespace mint（命名空间结束）

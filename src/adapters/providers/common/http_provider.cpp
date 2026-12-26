#include "common/http_provider.h"
#include "common/api_auth.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "transport/event_stream.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>

namespace mint {
namespace {

bool is_retryable_status(long status) noexcept {
    return status == 408 || status == 429 || status == 500 ||
           status == 502 || status == 503 || status == 504 || status == 529;
}

std::chrono::milliseconds retry_delay(std::size_t attempt, std::optional<long> retry_after_ms) noexcept {
    if (retry_after_ms) {
        return std::chrono::milliseconds(std::clamp(*retry_after_ms, 0L, 60000L));
    }
    const auto shift = std::min<std::size_t>(attempt, 4);
    const auto base = 250u << shift;
    // Add 0-25% jitter to exponential backoff while keeping Retry-After exact.
    // 为指数退避加入 0-25% 抖动，同时精确遵循 Retry-After。
    thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<unsigned int> jitter(0, base / 4);
    return std::chrono::milliseconds(base + jitter(rng));
}

struct SafeErrorDetail {
    std::string code;
    std::string type;
    std::string status;
    std::string excerpt;
};

bool equals_ascii_ci(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

bool contains_ascii_ci(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (equals_ascii_ci(haystack.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

// Recognize context-window overflow errors across OpenAI, Anthropic, Gemini, and compatible gateways.
// 识别 OpenAI、Anthropic、Gemini 及兼容网关的上下文窗口超限错误。
bool is_context_limit_error(long status, const SafeErrorDetail& detail) noexcept {
    if (status != 400 && status != 413 && status != 422) return false;
    const auto has_token = [&](std::string_view expected) {
        return detail.code == expected || detail.type == expected || detail.status == expected;
    };
    if (has_token("context_length_exceeded") || has_token("string_above_max_length")) return true;
    const std::string_view msg = detail.excerpt;
    if (msg.empty()) return false;
    if (contains_ascii_ci(msg, "prompt is too long") ||
        contains_ascii_ci(msg, "too many tokens") ||
        contains_ascii_ci(msg, "maximum context length") ||
        contains_ascii_ci(msg, "context_length_exceeded") ||
        contains_ascii_ci(msg, "exceeds the maximum number of tokens")) {
        return true;
    }
    const bool limit_word = contains_ascii_ci(msg, "exceed") || contains_ascii_ci(msg, "limit") ||
                            contains_ascii_ci(msg, "maximum");
    return limit_word && (contains_ascii_ci(msg, "token count") || contains_ascii_ci(msg, "context window"));
}

bool is_token_char(unsigned char ch) noexcept {
    return std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == '+';
}

bool is_value_boundary(unsigned char ch) noexcept {
    return std::isspace(ch) || ch == '&' || ch == ';' || ch == ',' || ch == '"' || ch == '\'' || ch == '}';
}

// Sanitize provider error messages by stripping control chars, redacting secrets, and bounding length.
// 清洗服务端错误文本：去除控制字符、脱敏密钥并限制长度。
std::string sanitize_error_excerpt(std::string_view raw) {
    if (raw.empty()) return {};
    std::string flat;
    flat.reserve(std::min<std::size_t>(raw.size(), 512));
    bool last_space = true;
    for (const char value : raw) {
        const auto ch = static_cast<unsigned char>(value);
        if (ch < 0x20u || ch == 0x7fu || std::isspace(ch)) {
            if (!last_space) {
                flat.push_back(' ');
                last_space = true;
            }
        } else {
            flat.push_back(value);
            last_space = false;
        }
        if (flat.size() >= 512) break;
    }
    while (!flat.empty() && flat.back() == ' ') flat.pop_back();

    std::string out;
    out.reserve(flat.size());
    for (std::size_t i = 0; i < flat.size();) {
        const std::string_view rest(flat.data() + i, flat.size() - i);
        const bool at_word_start = i == 0 ||
                                   (!std::isalnum(static_cast<unsigned char>(flat[i - 1])) && flat[i - 1] != '_');
        if (at_word_start && rest.size() > 7 && equals_ascii_ci(rest.substr(0, 7), "bearer ")) {
            out += "Bearer [redacted]";
            i += 7;
            while (i < flat.size() && !is_value_boundary(static_cast<unsigned char>(flat[i]))) ++i;
            continue;
        }
        if (at_word_start && rest.size() > 3 && rest.starts_with("sk-")) {
            out += "[redacted]";
            i += 3;
            while (i < flat.size() && is_token_char(static_cast<unsigned char>(flat[i]))) ++i;
            continue;
        }
        if (at_word_start && rest.size() > 4 && rest.starts_with("AIza")) {
            out += "[redacted]";
            i += 4;
            while (i < flat.size() && is_token_char(static_cast<unsigned char>(flat[i]))) ++i;
            continue;
        }
        if (at_word_start && rest.size() > 4 && equals_ascii_ci(rest.substr(0, 4), "key=")) {
            out += "key=[redacted]";
            i += 4;
            while (i < flat.size() && !is_value_boundary(static_cast<unsigned char>(flat[i]))) ++i;
            continue;
        }
        if (at_word_start && rest.size() > 8 && equals_ascii_ci(rest.substr(0, 8), "api_key=")) {
            out += "api_key=[redacted]";
            i += 8;
            while (i < flat.size() && !is_value_boundary(static_cast<unsigned char>(flat[i]))) ++i;
            continue;
        }
        out.push_back(flat[i++]);
    }
    return truncate_utf8(clean_output(out), 200, "...");
}

// Extract allowlisted identifier tokens plus a sanitized, secret-redacted message excerpt.
// 提取白名单标识字段以及经过脱敏和长度限制的错误摘要。
SafeErrorDetail parse_error_detail(std::string_view body) noexcept {
    if (body.empty() || body.size() > 64 * 1024) return {};
    try {
        const auto json = nlohmann::json::parse(body);
        if (!json.is_object()) return {};
        const auto err = json.find("error");
        const auto& obj = (err != json.end() && err->is_object()) ? *err : json;
        auto read_token = [&](const char* key) -> std::string {
            const auto it = obj.find(key);
            if (it == obj.end() || !it->is_string()) return {};
            const auto& s = it->get_ref<const std::string&>();
            if (s.empty() || s.size() > 64) return {};
            for (const char value : s) {
                const auto ch = static_cast<unsigned char>(value);
                if (!std::isalnum(ch) && ch != '_' && ch != '-' && ch != '.') return {};
            }
            return s;
        };
        std::string excerpt;
        if (const auto msg = obj.find("message"); msg != obj.end() && msg->is_string()) {
            excerpt = sanitize_error_excerpt(msg->get_ref<const std::string&>());
        } else if (&obj != &json) {
            if (const auto top = json.find("message"); top != json.end() && top->is_string())
                excerpt = sanitize_error_excerpt(top->get_ref<const std::string&>());
        }
        return {read_token("code"), read_token("type"), read_token("status"), std::move(excerpt)};
    } catch (...) {
        return {};
    }
}

void sleep_cancellable(std::chrono::milliseconds delay, const std::function<bool()>& cancelled) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + delay;
    for (;;) {
        check_cancelled(cancelled);
        const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now());
        if (remaining <= 0ms) return;
        std::this_thread::sleep_for(std::min(remaining, 25ms));
    }
}

} // namespace（匿名命名空间）

HttpProvider::HttpProvider(ModelProfile profile, KeySource key_variable, const WireCodec& codec, std::size_t max_retries)
    : Provider(std::move(profile)), key_variable_(std::move(key_variable)), codec_(codec), api_(codec.api()), max_retries_(max_retries) {
    if (this->profile().price.free()) HttpClient::validate_base_url(this->profile().base_url, true);
}

std::string_view HttpProvider::protocol() const {
    return api_protocol_name(api_);
}

void HttpProvider::preflight() const {
    if (profile().price.free()) return;
    HttpClient::validate_base_url(profile().base_url);
    static_cast<void>(api_key(key_variable_));
}

HttpResponse HttpProvider::exchange(const Turn& turn, TurnBudget& budget, std::size_t target,
                                    nlohmann::json body, const HttpClient::StreamReceiver& on_event,
                                    const std::function<bool()>& can_retry_stream,
                                    const std::function<void()>& reset_stream) {
    if (turn.steps.empty()) context_ = {};
    // A free local route never receives credentials from the process environment.
    // 免费本地路由不接收进程环境中的任何密钥。
    const auto headers = api_headers(api_, profile().price.free() ? "" : api_key(key_variable_));
    const bool streaming = (turn.text_delta || turn.thinking_delta) && !turn.subagent;
    QueryParameter query{};
    if (streaming) {
        if (api_ == Api::Gemini) query = {"alt", "sse"};
        else body["stream"] = true;
        if (api_ == Api::ChatCompletions) body["stream_options"] = {{"include_usage", true}};
    }
    const auto path = api_endpoint_path(api_, profile().model, streaming);
    // Encode and reserve budget once so retries reuse the exact same request payload.
    // 请求只编码和预留一次预算，重试直接复用同一份请求体。
    std::optional<std::string> encoded_body;
    const auto make_body = [&]() -> std::string {
        if (!encoded_body) {
            const auto& endpoint = api_ == Api::Gemini ? profile().base_url + path : profile().base_url;
            encoded_body = context_.encode(std::move(body), turn, target, budget, codec_, profile().window, endpoint);
        }
        return *encoded_body;
    };

    HttpResponse reply;
    for (std::size_t attempt = 0;; ++attempt) {
        const auto wait_for_retry = [&](long status, std::optional<long> after) {
            const auto delay = retry_delay(attempt, after);
            if (turn.on_retry)
                turn.on_retry({turn.steps.size() + 1, attempt + 2, status, static_cast<std::size_t>(delay.count())});
            sleep_cancellable(delay, turn.cancelled);
        };
        bool complete = false;
        bool streamed_any_event = false;
        EventStream events([&](std::string_view data) {
            streamed_any_event = true;
            if (!complete) complete = on_event(data);
        });
        HttpClient::StreamReceiver on_stream;
        if (streaming) {
            on_stream = [&](std::string_view bytes) {
                events.feed(bytes);
                return complete;
            };
        }
        const auto allow_stream_retry = [&] {
            return can_retry_stream ? can_retry_stream() : !streamed_any_event;
        };
        try {
            reply = client_.post_json(profile().base_url, path, headers, make_body, on_stream, turn.cancelled, query);
        } catch (const HttpConnectionError& error) {
            if (attempt < max_retries_ && allow_stream_retry()) {
                if (reset_stream) reset_stream();
                wait_for_retry(0, std::nullopt);
                continue;
            }
            throw ProviderConnectionError(error.what());
        } catch (const ProviderUnavailable&) {
            if (attempt < max_retries_ && can_retry_stream && can_retry_stream()) {
                if (reset_stream) reset_stream();
                wait_for_retry(0, std::nullopt);
                continue;
            }
            throw;
        }
        if (is_retryable_status(reply.status) && attempt < max_retries_ && !streamed_any_event) {
            if (reply.status == 429) {
                const auto detail = parse_error_detail(reply.body);
                if (detail.code == "insufficient_quota" || detail.type == "insufficient_quota") break;
            }
            wait_for_retry(reply.status, reply.retry_after_ms);
            continue;
        }
        break;
    }

    // Map allowlisted error codes/types and append only sanitized, secret-redacted excerpts on 400/404/422/other errors.
    // 映射白名单错误码或类型，仅在 400/404/422 等错误上附加脱敏后的错误摘要。
    const auto req_suffix = reply.request_id.empty() ? std::string{} : " [request_id=" + reply.request_id + "]";
    const auto detail = reply.status != 200 ? parse_error_detail(reply.body) : SafeErrorDetail{};
    const auto excerpt_suffix = detail.excerpt.empty() ? std::string{} : ": " + detail.excerpt;
    const auto has_token = [&](std::string_view expected) {
        return detail.code == expected || detail.type == expected || detail.status == expected;
    };
    if (reply.status == 401 || (api_ == Api::Gemini && reply.status == 403) ||
        has_token("invalid_api_key") || has_token("authentication_error"))
        throw std::runtime_error("API authentication failed (" + std::to_string(reply.status) + "). Check " +
                                 key_variable_.variable + "." + req_suffix);
    if (reply.status == 403)
        throw std::runtime_error("API access denied (403). Check " + key_variable_.variable +
                                 " permissions and model access." + req_suffix);
    if (reply.status == 429) {
        if (has_token("insufficient_quota"))
            throw std::runtime_error("API quota exceeded (429, insufficient_quota). Check billing or plan limits." +
                                     req_suffix);
        throw ProviderUnavailable("API rate limit or quota exceeded (429)." + req_suffix);
    }
    // Release pending hold only on confirmed context-limit rejections so compaction retries can proceed,
    // while keeping accounting conservative on 401/403/other errors.
    // 仅在确认上下文超限拒绝时释放挂起预留以便压缩重试，401/403 等错误继续保持保守记账。
    if (is_context_limit_error(reply.status, detail)) {
        budget.release_pending();
        const char* reason = has_token("context_length_exceeded") ? "context_length_exceeded"
                             : has_token("string_above_max_length") ? "string_above_max_length"
                                                                    : "context_limit";
        throw ContextLengthExceeded("API request exceeded the model context limit (HTTP " + std::to_string(reply.status) +
                                    ", " + reason + "). Narrow the question or run /context compact." +
                                    req_suffix);
    }
    if ((reply.status == 400 || reply.status == 404) && has_token("model_not_found"))
        throw std::runtime_error("Model not found or inaccessible (HTTP " + std::to_string(reply.status) +
                                 ", model_not_found). Check --model or /models." + req_suffix);
    if (reply.status == 408 || (reply.status >= 500 && reply.status < 600))
        throw ProviderUnavailable(std::string(protocol()) + " API request failed (HTTP " +
                                  std::to_string(reply.status) + ")" + req_suffix);
    if ((reply.status == 400 || reply.status == 422) && api_ == Api::Responses && profile().base_url != openai_base)
        throw std::runtime_error("Responses API request failed (HTTP " + std::to_string(reply.status) +
                                 "). For a gateway with limited Responses "
                                 "support, use --provider openai-compatible and MINT_COMPAT_BASE_URL." +
                                 req_suffix + excerpt_suffix);
    if (reply.status != 200)
        throw std::runtime_error(std::string(protocol()) + " API request failed (HTTP " +
                                 std::to_string(reply.status) + ")" + req_suffix + excerpt_suffix);
    // The HTTP limit includes all bytes. Strip only JSON whitespace before buffered decoding.
    // HTTP 上限计入所有字节。解析缓冲响应前只去掉 JSON 允许的尾部空白。
    if (!reply.event_stream) {
        const auto* bytes = reply.body.data();
        auto length = reply.body.size();
        while (length) {
            const auto c = bytes[length - 1];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            --length;
        }
        reply.body.resize(length);
    }
    return reply;
}

} // namespace mint（命名空间结束）

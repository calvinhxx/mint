#include "common/http_provider.h"
#include "common/api_auth.h"
#include "core/cancellation.h"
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

std::chrono::milliseconds retry_delay(std::size_t attempt, std::optional<long> retry_after) noexcept {
    if (retry_after) {
        return std::chrono::milliseconds(std::min(*retry_after, 10L) * 1000L);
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
};

// Extract only allowlisted identifier tokens; never surface raw error.message.
// 仅提取安全的标识字段，禁止将原始 error.message 暴露给用户。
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
        return {read_token("code"), read_token("type"), read_token("status")};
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
            wait_for_retry(reply.status, reply.retry_after_seconds);
            continue;
        }
        break;
    }

    // Never print server error bodies. Map only allowlisted error codes/types.
    // 服务端的错误响应正文可能包含凭据或文件内容，仅映射白名单错误码或类型。
    const auto req_suffix = reply.request_id.empty() ? std::string{} : " [request_id=" + reply.request_id + "]";
    const auto detail = reply.status != 200 ? parse_error_detail(reply.body) : SafeErrorDetail{};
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
    if ((reply.status == 400 || reply.status == 422) &&
        (has_token("context_length_exceeded") || has_token("string_above_max_length"))) {
        const auto reason = has_token("context_length_exceeded") ? "context_length_exceeded" : "string_above_max_length";
        throw std::runtime_error("API request exceeded the model context limit (HTTP " + std::to_string(reply.status) +
                                 ", " + reason + "). Narrow the question or run /context compact." + req_suffix);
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
                                 "support, use --provider openai-compatible and MINT_COMPAT_BASE_URL." + req_suffix);
    if (reply.status != 200)
        throw std::runtime_error(std::string(protocol()) + " API request failed (HTTP " +
                                 std::to_string(reply.status) + ")" + req_suffix);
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

#pragma once

#include "common/api_auth.h"
#include "common/context.h"
#include "transport/http.h"

namespace mint {

class HttpProvider : public Provider {
public:
    HttpProvider(ModelProfile profile, KeySource key_variable, const WireCodec& codec, std::size_t max_retries = 2);
    std::string_view protocol() const override;
    void preflight() const override;
    ContextReport take_context() override { return std::exchange(context_, ContextWindow{}).report(); }

protected:
    HttpResponse exchange(const Turn& turn, TurnBudget& budget, std::size_t target, nlohmann::json body,
                          const HttpClient::StreamReceiver& on_event,
                          const std::function<bool()>& can_retry_stream = {},
                          const std::function<void()>& reset_stream = {});
    const KeySource& key_variable() const noexcept { return key_variable_; }
    Api api() const noexcept { return api_; }
    std::size_t max_retries() const noexcept { return max_retries_; }

private:
    KeySource key_variable_;
    const WireCodec& codec_;
    Api api_;
    std::size_t max_retries_;
    ContextWindow context_;
    HttpClient client_;
};

} // namespace mint（命名空间结束）

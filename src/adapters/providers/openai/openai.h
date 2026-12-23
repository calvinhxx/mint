#pragma once

#include "common/http_provider.h"
#include "openai/responses_codec.h"

namespace mint {

class OpenAIResponses final : public HttpProvider {
public:
    OpenAIResponses(ModelProfile profile, KeySource key_variable, Api api, std::size_t max_retries = 2)
        : HttpProvider(std::move(profile), std::move(key_variable), responses_wire_codec(api), max_retries),
          capabilities_(responses_capabilities(api)) {}
    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) override;
    std::unique_ptr<Provider> clone() const override {
        return std::make_unique<OpenAIResponses>(profile(), key_variable(), api(), max_retries());
    }

private:
    ProviderCapabilities capabilities_;
};

} // namespace mint（命名空间结束）

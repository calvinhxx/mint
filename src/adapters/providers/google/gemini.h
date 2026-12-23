#pragma once

#include "common/http_provider.h"
#include "google/gemini_codec.h"

namespace mint {

class Gemini final : public HttpProvider {
public:
    Gemini(ModelProfile profile, KeySource key_variable, std::size_t max_retries = 2)
        : HttpProvider(std::move(profile), std::move(key_variable), gemini_wire_codec(), max_retries) {}
    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) override;
    std::unique_ptr<Provider> clone() const override {
        return std::make_unique<Gemini>(profile(), key_variable(), max_retries());
    }
};

} // namespace mint（命名空间结束）

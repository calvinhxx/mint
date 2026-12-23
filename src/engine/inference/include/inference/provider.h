#pragma once

#include "core/model.h"
#include "inference/context_policy.h"
#include "inference/usage.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace mint {

struct ProviderConnectionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ProviderUnavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ModelProfile {
    std::string model;
    std::string base_url;
    Price price;
    std::string price_source{};
    ModelWindow window{};
    bool fixed_price = false;
    ReasoningProfile reasoning_profile{};
};

// Each concurrent agent owns its own provider, replay state and transport.
// 每个并发代理独占服务实例、回放状态与传输连接。
class Provider {
public:
    explicit Provider(ModelProfile profile) : profile_(std::move(profile)) {}
    virtual ~Provider() = default;
    const ModelProfile& profile() const { return profile_; }
    virtual std::string_view protocol() const = 0;
    virtual void preflight() const = 0;
    virtual ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) = 0;
    virtual ContextReport take_context() = 0;
    // Optional isolated clone with fresh transport/context state for extra concurrent worker slots.
    // 为额外的并发工作槽位提供拥有独立传输与上下文状态的克隆实例。
    virtual std::unique_ptr<Provider> clone() const { return nullptr; }

private:
    ModelProfile profile_;
};

} // namespace mint（命名空间结束）

#pragma once

#include "core/model.h"

#include <nlohmann/json.hpp>

namespace mint {

class AnthropicStream {
public:
    explicit AnthropicStream(const Turn& turn) : turn_(turn) {}
    void receive(std::string_view data);
    bool complete() const { return phase_ == Phase::Done; }
    bool has_output() const { return saw_output_; }
    const nlohmann::json& partial_message() const { return message_; }
    nlohmann::json finish();

private:
    enum class Phase { Start, Content, Block, Tail, Done, Failed };
    void append(const nlohmann::json& delta);
    void preview(std::string_view text, bool first);

    const Turn& turn_;
    Phase phase_ = Phase::Start;
    nlohmann::json message_;
    std::string arguments_;
    bool previewed_ = false;
    bool saw_output_ = false;
};

} // namespace mint（命名空间结束）

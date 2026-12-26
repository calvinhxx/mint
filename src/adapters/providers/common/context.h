#pragma once

#include "common/wire_codec.h"
#include "core/summary.h"
#include "inference/provider.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

// A request projection lasts one question. Keep the session and provider replay intact.
// 请求视图只在本轮提问内有效。会话和模型服务的回放数据保持完整。
class ContextWindow {
public:
    ContextWindow();
    ContextWindow(ContextWindow&&) noexcept;
    ContextWindow& operator=(ContextWindow&&) noexcept;
    ~ContextWindow();

    std::string encode(nlohmann::json body, const Turn& turn, std::size_t target, TurnBudget& budget,
                       const WireCodec& codec, ModelWindow window = {}, std::string_view base_url = {});
    ContextReport report() const { return report_; }

private:
    struct ReplayCache;
    std::unique_ptr<ReplayCache> replays_;
    std::map<std::string, std::string> excerpts_;
    ConversationSummary summary_;
    std::size_t archived_bytes_ = 0;
    std::size_t compacted_bytes_ = 0;
    std::size_t last_messages_size_ = 0;
    std::size_t last_steps_size_ = 0;
    ContextReport report_;
};

} // namespace mint（命名空间结束）

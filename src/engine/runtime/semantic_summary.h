#pragma once

#include "core/session.h"
#include "inference/model_router.h"

#include <functional>
#include <span>

namespace mint {

Turn prepare_summary_turn(const ConversationSummary& archive, std::span<const Message> retiring,
                          const std::function<bool()>& cancelled = {});
SummaryStatus update_summary(ModelRouter& models, TurnBudget& budget, Session& session, const Turn& request);

} // namespace mint（命名空间结束）

#pragma once

#include "runtime/event.h"

namespace mint {

inline const char* turn_status_text(TurnStatus status) noexcept {
    switch (status) {
    case TurnStatus::Completed: return "completed";
    case TurnStatus::Cancelled: return "cancelled";
    case TurnStatus::Failed: return "failed";
    case TurnStatus::SaveFailed: return "save_failed";
    }
    return "unknown";
}

inline const char* execution_status_text(ExecutionStatus status) noexcept {
    switch (status) {
    case ExecutionStatus::Succeeded: return "succeeded";
    case ExecutionStatus::Failed: return "failed";
    case ExecutionStatus::Cancelled: return "cancelled";
    }
    return "unknown";
}

} // namespace mint（命名空间结束）

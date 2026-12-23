#pragma once

#include <functional>
#include <stdexcept>

namespace mint {

struct Cancelled : std::runtime_error {
    Cancelled() : std::runtime_error("Cancelled.") {}
};

inline void check_cancelled(const std::function<bool()>& cancelled) {
    if (cancelled && cancelled()) throw Cancelled{};
}

} // namespace mint（命名空间结束）

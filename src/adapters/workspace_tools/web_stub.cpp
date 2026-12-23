#include "web_fetch.h"

#include <stdexcept>

namespace mint {
bool web_fetch_available() noexcept { return false; }

std::string web_read_target(const std::string&, const std::string&, bool) {
    throw std::runtime_error("Web access is unavailable in this build.");
}

std::string fetch_web_context(const std::string&, const std::string&, const std::function<bool()>&, bool) {
    throw std::runtime_error("Web access is unavailable in this build.");
}

void add_web_fetch(ToolRegistry&, const WorkspaceApprovals&) {
    throw std::runtime_error("Web access is unavailable in this build.");
}
} // namespace mint（命名空间结束）

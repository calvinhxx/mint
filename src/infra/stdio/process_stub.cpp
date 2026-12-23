#include "stdio/process.h"

#include <stdexcept>

namespace mint {

struct StdioProcess::Handle {};

StdioProcess::StdioProcess(const std::vector<std::string>&, std::string label,
                           std::initializer_list<const char*>) {
    throw std::runtime_error(label + " stdio servers are unavailable in this build.");
}

StdioProcess::~StdioProcess() = default;
void StdioProcess::close() noexcept {}

void StdioProcess::write(std::string_view, std::chrono::milliseconds, const CancelledCheck&) {
    throw std::runtime_error("Stdio transport unavailable.");
}

void StdioProcess::read_into(std::string&, Clock::time_point, const CancelledCheck&) {
    throw std::runtime_error("Stdio transport unavailable.");
}

} // namespace mint（命名空间结束）

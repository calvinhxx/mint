#pragma once

#include <cstddef>
#include <functional>

namespace mint {

using GroupWorker = std::function<void(std::size_t, const std::function<bool()>&)>;

// Join every worker before returning or propagating the first error.
// 返回或传播首个错误之前，等待全部工作线程退出。
void run_group(std::size_t count, const std::function<bool()>& cancelled, const GroupWorker& run);

} // namespace mint（命名空间结束）

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace mint {

// Persist interactive prompt history across sessions under $MINT_HOME/history.
// 在 $MINT_HOME/history 下跨会话保存交互提示历史。
std::vector<std::string> load_prompt_history(std::size_t max_entries = 500);
void append_prompt_history(const std::string& entry, std::size_t max_entries = 500);
void save_prompt_history(const std::vector<std::string>& entries, std::size_t max_entries = 500);

} // namespace mint（命名空间结束）

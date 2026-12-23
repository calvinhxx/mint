#pragma once

#include "stored_files.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mint::snapshot_codec {

inline constexpr std::size_t max_bytes = 4 * 1024 * 1024;

[[noreturn]] void invalid();
void validate_name(const std::string& name);

// Only the store resolves on-disk paths and owns the publication lock.
// 仅由会话存储层解析磁盘路径并持有发布锁。
ConversationState decode(std::string_view bytes, std::string_view workspace,
                         std::optional<std::string_view> expected_endpoint);
std::string encode(const ConversationState& state, const std::string& name, std::uint64_t revision,
                   const std::string& workspace, const std::string& endpoint, const std::string& id,
                   const JournalIndex& journal, const UndoProgress* undo = nullptr);

} // namespace mint::snapshot_codec（命名空间结束）

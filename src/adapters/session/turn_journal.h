#pragma once

#include "stored_files.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace mint::turn_journal {

using Publish = std::function<void(JournalIndex)>;

std::unique_ptr<EditJournal> create(std::filesystem::path session, std::string scope, Publish publish);
InterruptedTurn read(const std::filesystem::path& session, const std::string& scope, const JournalIndex& index);
void discard(const std::filesystem::path& session, const std::string& scope, const JournalIndex& index) noexcept;
bool valid_id(std::string_view id);
std::string generation();

} // namespace mint::turn_journal（命名空间结束）

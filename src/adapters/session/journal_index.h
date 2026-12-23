#pragma once

#include "stored_files.h"

#include <nlohmann/json_fwd.hpp>

#include <string>

namespace mint::journal_index {

JournalIndex load_journal(const nlohmann::json& data);
nlohmann::json save_journal(const JournalIndex& index);
UndoProgress load_undo(const nlohmann::json& data, const std::string& checkpoint_id);
nlohmann::json save_undo(const UndoProgress& progress, const std::string& checkpoint_id);

} // namespace mint::journal_index（命名空间结束）

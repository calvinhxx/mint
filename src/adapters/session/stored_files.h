#pragma once

#include "session_api/session_repository.h"

#include <utility>
#include <vector>

namespace mint {

struct JournalFile {
    std::string id;
    std::string version;
    bool operator==(const JournalFile&) const = default;
};

struct JournalIndex {
    std::vector<JournalFile> applied;
    std::string pending;
    std::size_t commands = 0;
    bool empty() const { return applied.empty() && pending.empty(); }
    bool operator==(const JournalIndex&) const = default;
};

struct StoredFiles final : SessionMetadata {
    StoredFiles() = default;
    StoredFiles(std::string id, JournalIndex index) : checkpoint_id(std::move(id)), journal(std::move(index)) {}
    std::string endpoint_id;
    bool inspection_only = false;
    std::string checkpoint_id;
    JournalIndex journal;
    bool has_checkpoints() const noexcept override { return !checkpoint_id.empty(); }
    bool has_interrupted_edits() const noexcept override { return !journal.empty(); }
};

inline const StoredFiles& stored_files(const ConversationState& state) {
    static const StoredFiles empty;
    if (!state.metadata) return empty;
    const auto* files = dynamic_cast<const StoredFiles*>(state.metadata.get());
    if (!files) throw std::invalid_argument("Incompatible session repository.");
    return *files;
}

} // namespace mint（命名空间结束）

#include "journal_index.h"
#include "turn_journal.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mint::journal_index {
namespace {
using Json = nlohmann::json;

[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or incompatible saved session.");
}

std::size_t positive(const Json& value, std::size_t limit) {
    if (!value.is_number_unsigned()) invalid();
    const auto number = value.get<std::uint64_t>();
    if (!number || number > limit) invalid();
    return static_cast<std::size_t>(number);
}

const std::string& token(const Json& value) {
    if (!value.is_string()) invalid();
    const auto& text = value.get_ref<const std::string&>();
    if (text.size() > CheckpointArchive::max_version) invalid();
    return text;
}

} // namespace（匿名命名空间）

JournalIndex load_journal(const Json& data) {
    if (!data.is_object() || data.size() != 3 || !data.at("commands").is_number_unsigned() ||
        data.at("commands").get<std::uint64_t>() > CheckpointArchive::max_commands) invalid();
    JournalIndex index;
    index.commands = data.at("commands").get<std::size_t>();
    index.pending = data.at("pending").get<std::string>();
    if (!index.pending.empty() && !turn_journal::valid_id(index.pending)) invalid();
    const auto& files = data.at("applied");
    if (!files.is_array() || files.size() > CheckpointArchive::max_files) invalid();
    for (const auto& item : files) {
        if (!item.is_object() || item.size() != 2) invalid();
        auto id = item.at("id").get<std::string>();
        auto version = item.at("version").get<std::string>();
        if (!turn_journal::valid_id(id) || id == index.pending || version.empty() ||
            version.size() > CheckpointArchive::max_version) invalid();
        index.applied.push_back({std::move(id), std::move(version)});
    }
    if (index.empty()) invalid();
    return index;
}

Json save_journal(const JournalIndex& index) {
    if (index.commands > CheckpointArchive::max_commands) invalid();
    auto files = Json::array();
    for (const auto& file : index.applied) files.push_back({{"id", file.id}, {"version", file.version}});
    return {{"commands", index.commands}, {"pending", index.pending}, {"applied", std::move(files)}};
}

// Receipts follow reverse file order and apply only to the exact archive generation.
// 回执按文件逆序排列，仅适用于所记录的存档版本。
UndoProgress load_undo(const Json& data, const std::string& checkpoint_id) try {
    const bool selective = data.contains("slots");
    const bool earlier = data.contains("newer");
    const bool partial = data.contains("hunks");
    const auto fields = 5u + (selective ? 1u : 0u) + (earlier ? 1u : 0u) + (partial ? 2u : 0u);
    if (!turn_journal::valid_id(checkpoint_id) || !data.is_object() || data.size() != fields ||
        data.at("base") != checkpoint_id) invalid();
    UndoProgress progress;
    progress.checkpoint = positive(data.at("checkpoint"), std::numeric_limits<std::size_t>::max());
    progress.total = positive(data.at("total"), CheckpointArchive::max_files);
    if (earlier) progress.newer = positive(data.at("newer"), CheckpointArchive::max_turns - 1);
    const auto& completed = data.at("completed");
    if (!completed.is_array() || completed.size() > progress.total) invalid();
    progress.completed.reserve(completed.size());
    for (const auto& receipt : completed) progress.completed.push_back(UndoReceipt::parse(token(receipt)));
    progress.pending = UndoIntent::parse(token(data.at("pending")));
    if (selective) {
        const auto& slots = data.at("slots");
        if (!slots.is_array() || slots.empty() || slots.size() > progress.total) invalid();
        for (const auto& index : slots) {
            if (!index.is_number_unsigned() || index.get<std::uint64_t>() >= progress.total) invalid();
            progress.slots.push_back(index.get<std::size_t>());
        }
    }
    if (partial) {
        const auto& hunks = data.at("hunks");
        const auto& checksum = data.at("hunk_checksum");
        if (!hunks.is_array() || hunks.empty() || hunks.size() > CheckpointArchive::max_hunks ||
            !checksum.is_number_unsigned()) invalid();
        for (const auto& id : hunks) progress.hunks.push_back(positive(id, CheckpointArchive::max_hunks));
        progress.hunk_checksum = checksum.get<std::uint64_t>();
    }
    progress.validate();
    return progress;
} catch (const Json::exception&) {
    invalid();
}

Json save_undo(const UndoProgress& progress, const std::string& checkpoint_id) {
    if (!turn_journal::valid_id(checkpoint_id)) invalid();
    progress.validate();
    auto completed = Json::array();
    for (const auto& receipt : progress.completed) completed.push_back(receipt.format());
    Json data{{"base", checkpoint_id}, {"checkpoint", progress.checkpoint}, {"total", progress.total},
              {"completed", std::move(completed)}, {"pending", progress.pending.format()}};
    if (!progress.slots.empty()) data["slots"] = progress.slots;
    if (progress.newer) data["newer"] = progress.newer;
    if (!progress.hunks.empty()) {
        data["hunks"] = progress.hunks;
        data["hunk_checksum"] = progress.hunk_checksum;
    }
    return data;
}

} // namespace mint::journal_index（命名空间结束）

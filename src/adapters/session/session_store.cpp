#include "session/session_store.h"
#include "checkpoint_codec.h"
#include "core/hash.h"
#include "snapshot_codec.h"
#include "platform/paths.h"
#include "session_file.h"
#include "turn_journal.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint {
namespace fs = std::filesystem;
namespace {

using snapshot_codec::invalid;

const ConversationState& require_opened(const ConversationState& state) {
    if (stored_files(state).inspection_only) throw std::runtime_error("Open this session before editing it.");
    return state;
}

// Stable path components avoid exposing names or API URLs in filenames.
// 用稳定的标识符构造路径，避免在文件名中暴露会话名称或 API 地址。
std::string tag(std::string_view text) {
    return std::to_string(fnv1a_64(text));
}

std::string filename(const std::string& name) {
    snapshot_codec::validate_name(name);
    return "s-" + tag(name) + ".json";
}

// The OS releases this per-session lock on process exit. The path stays in place across restarts.
// 操作系统在进程退出时释放会话专属锁，重启时保留同一锁文件。
struct FileTaskLease final : TaskLease {
    FileTaskLease(const fs::path& directory, const std::string& leaf)
        : lock(directory, fs::path(leaf).replace_extension(".task-lock"),
               "A task is already active in this session.") {}
    session_file::Lock lock;
};

bool present(const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) return false;
    if (error) throw std::runtime_error("Cannot inspect session storage.");
    return fs::exists(status);
}

fs::path checkpoint_file(fs::path session, const std::string& id) {
    if (!turn_journal::valid_id(id)) invalid();
    return session.replace_extension(id + ".checkpoints");
}

std::string scope(const std::string& workspace, const std::string& endpoint,
                  const std::string& name, const std::string& id) {
    return workspace + '\0' + endpoint + '\0' + name + '\0' + id;
}

// Cleanup must never remove an unrelated file placed at an old archive path.
// 清理历史存档时，不能删除后来占用该路径的无关文件。
void discard_archive(const fs::path& file, const std::string& expected_scope,
                     const session_file::ReadReceipt& receipt = {}) noexcept {
    try {
        if (receipt) {
            if (!session_file::unchanged(file, receipt)) return;
        } else {
            const auto bytes = session_file::read(file, checkpoint_codec::max_size);
            checkpoint_codec::checked_payload(bytes, expected_scope);
        }
        std::error_code ignored;
        if (fs::is_regular_file(fs::symlink_status(file, ignored))) fs::remove(file, ignored);
    } catch (...) {
        // Leave missing, inaccessible or altered archives alone.
        // 不处理已丢失、无法访问或已被改动的存档。
    }
}

} // namespace（匿名命名空间）

SessionStore::SessionStore(const fs::path& workspace, std::string_view endpoint) {
    const auto path = fs::canonical(workspace).generic_u8string();
    workspace_.assign(path.begin(), path.end());
    while (endpoint.ends_with('/')) endpoint.remove_suffix(1);
    endpoint_id_ = tag(endpoint);
}

fs::path SessionStore::directory(bool create) const {
    const auto setting = platform::mint_home();
    if (!setting) throw std::runtime_error("Set MINT_HOME to an absolute directory for saved sessions.");
    const auto home = setting->lexically_normal();
    if (!home.is_absolute()) throw std::runtime_error("MINT_HOME must be an absolute directory.");
    const auto sessions = home / "sessions";
    // A hidden project directory also keeps snapshots out of workspace searches.
    // 即使存储目录位于工作区内，隐藏的项目目录也能让搜索跳过会话快照。
    const auto dir = sessions / ("." + tag(workspace_));
    for (const auto& path : {home, sessions, dir}) {
        if (!create && !present(path)) return {};
        session_file::ensure_directory(path, create);
    }
    return dir;
}

ConversationState SessionStore::load(const fs::path& file, bool check_endpoint) const {
    const auto bytes = session_file::read(file, snapshot_codec::max_bytes);
    auto state = snapshot_codec::decode(bytes, workspace_, check_endpoint ? std::optional<std::string_view>(endpoint_id_)
                                                                         : std::nullopt);
    if (file.filename() != filename(state.name)) invalid();
    return state;
}

ConversationState SessionStore::open(const std::string& name, bool allow_new) const {
    return lookup(name, allow_new, true);
}

ConversationState SessionStore::inspect(const std::string& name) const {
    return lookup(name, false, false);
}

ConversationState SessionStore::lookup(const std::string& name, bool allow_new, bool check_endpoint) const {
    const auto leaf = filename(name);
    const auto dir = directory(allow_new);
    if (dir.empty() || !present(dir / leaf)) {
        if (allow_new) return {Session{}, name, 0};
        throw std::runtime_error("Session not found in this workspace.");
    }
    auto result = load(dir / leaf, check_endpoint);
    if (result.name != name) invalid();
    return result;
}

void SessionStore::check_current(const ConversationState& state) const {
    require_opened(state);
    if (state.requires_resume) throw std::runtime_error("Session sync uncertain. Resume " + state.name + " first.");
    if (state.name.empty()) return;
    const auto previous = open(state.name, state.revision == 0);
    if (previous.revision != state.revision || stored_files(previous).checkpoint_id != stored_files(state).checkpoint_id ||
        stored_files(previous).journal != stored_files(state).journal || previous.undo != state.undo)
        throw std::runtime_error("Session changed in another process. Resume it or save under a new name.");
}

namespace {

CheckpointArchive read_archive(const fs::path& session, const std::string& id, const std::string& binding,
                               session_file::ReadReceipt* receipt = nullptr) {
    const auto file = checkpoint_file(session, id);
    std::string bytes;
    try {
        bytes = session_file::read(file, checkpoint_codec::max_size, receipt);
    } catch (const std::runtime_error&) {
        throw std::runtime_error("Checkpoint archive is missing, too large or inaccessible.");
    }
    return checkpoint_codec::decode(bytes, binding);
}

} // namespace（匿名命名空间）

CheckpointArchive SessionStore::load_checkpoints(const ConversationState& state) const {
    require_opened(state);
    if (!state.has_checkpoints()) return {};
    const auto dir = directory(false);
    if (dir.empty()) throw std::runtime_error("Missing checkpoint storage.");
    const auto& id = stored_files(state).checkpoint_id;
    return read_archive(dir / filename(state.name), id, scope(workspace_, endpoint_id_, state.name, id));
}

class SessionStore::Update final : public CheckpointUpdate {
public:
    Update(const SessionStore& store, ConversationState& state, std::string name)
        : store_(store), state_(state), name_(std::move(name)),
          revision_(require_opened(state_).name == name_ ? state_.revision : 0),
          file_(store.directory(true) / filename(name_)), lock_(file_.parent_path()) {
        if (state_.requires_resume || revision_) store_.check_current(state_);
        else if (present(file_))
            throw std::runtime_error("Session already exists. Use /resume or choose another name.");
    }

    void record(const UndoProgress& progress) override {
        if (state_.requires_resume || published_ || !revision_ || !state_.has_checkpoints() ||
            state_.has_interrupted_edits()) invalid();
        progress.validate_next(state_.undo ? &*state_.undo : nullptr);
        if (!target_ || !state_.undo) {
            const auto slot = progress.hunks.empty() ? CheckpointArchive::max_files : progress.slot(0);
            const auto& id = stored_files(state_).checkpoint_id;
            const auto binding = scope(store_.workspace_, store_.endpoint_id_, name_, id);
            session_file::ReadReceipt receipt;
            target_ = read_archive(file_, id, binding, &receipt).undo_target(progress.newer, slot);
            verified_ = std::move(receipt);
        }
        progress.validate_against(*target_);
        // Keep the same immutable archive and directory lock until the reduced stack is published.
        // 在发布缩减后的检查点栈之前，保留原有的不可变存档并持续持有目录锁。
        auto durable = progress;
        const auto bytes = snapshot_codec::encode(state_, name_, revision_, store_.workspace_, store_.endpoint_id_,
                                         stored_files(state_).checkpoint_id, {}, &durable);
        replace_index(bytes, [&]() noexcept {
            state_.undo = std::move(durable);
            state_.revision = ++revision_;
        });
    }

    bool abandon_intent() override {
        if (state_.requires_resume || published_ || !state_.undo || !target_) return false;
        for (const auto& outcome : state_.undo->completed)
            if (outcome.kind != UndoReceipt::Kind::Skipped) return false;
        save_chat(stored_files(state_).checkpoint_id);
        return true;
    }

    void publish(const CheckpointArchive& archive) override {
        if (state_.requires_resume || published_) throw std::logic_error("Checkpoint update already published.");
        auto id = turn_journal::generation();
        const auto finished = revision_ ? stored_files(state_).journal : JournalIndex{};
        const auto file = checkpoint_file(file_, id);
        const auto previous = revision_ && !stored_files(state_).checkpoint_id.empty()
                                  ? checkpoint_file(file_, stored_files(state_).checkpoint_id) : fs::path{};
        const auto previous_scope = scope(store_.workspace_, store_.endpoint_id_, name_, stored_files(state_).checkpoint_id);
        const auto next_scope = scope(store_.workspace_, store_.endpoint_id_, name_, id);
        // Publish immutable file bodies first. The JSON rename switches both snapshots together.
        // 先写入不可变的文件快照，再通过 JSON 重命名同时切换会话和检查点。
        session_file::replace(file, checkpoint_codec::encode(archive, next_scope), true);
        try {
            save_chat(std::move(id));
        } catch (const session_file::PublishedError&) {
            throw;
        } catch (...) {
            discard_archive(file, next_scope);
            throw;
        }
        if (!previous.empty()) discard_archive(previous, previous_scope, verified_);
        turn_journal::discard(file_, previous_scope, finished);
    }

    void save_chat(std::string id, JournalIndex journal = {}) {
        const auto bytes = snapshot_codec::encode(state_, name_, revision_, store_.workspace_, store_.endpoint_id_, id, journal);
        auto metadata = std::make_shared<StoredFiles>(std::move(id), std::move(journal));
        metadata->endpoint_id = store_.endpoint_id_;
        replace_index(bytes, [&]() noexcept {
            state_.name = std::move(name_);
            state_.revision = revision_ + 1;
            state_.metadata = std::move(metadata);
            state_.undo.reset();
            published_ = true;
        });
    }

private:
    // The rename changed the visible revision even if the directory sync failed. Require reconciliation.
    // 目录同步失败时，重命名仍已改变可见版本。同步内存状态并要求重新加载。
    void replace_index(std::string_view bytes, const auto& adopt) {
        if (state_.requires_resume) throw std::runtime_error("Resume the session before writing.");
        try {
            session_file::replace(file_, bytes, !revision_);
        } catch (const session_file::PublishedError&) {
            adopt();
            state_.requires_resume = true;
            throw;
        }
        adopt();
    }

    const SessionStore& store_;
    ConversationState& state_;
    std::string name_;
    std::uint64_t revision_;
    fs::path file_;
    session_file::Lock lock_;
    std::optional<UndoTarget> target_;
    session_file::ReadReceipt verified_;
    bool published_ = false;
};

std::unique_ptr<CheckpointUpdate> SessionStore::checkpoint_update(ConversationState& state, std::string name) const {
    return std::make_unique<Update>(*this, state, std::move(name));
}

void SessionStore::save(ConversationState& state, std::string name) const {
    if (state.undo) throw std::runtime_error("Resume the interrupted undo before saving.");
    if (state.has_interrupted_edits()) throw std::runtime_error("Resume the interrupted turn before saving.");
    const bool copy = state.name != name && state.has_checkpoints();
    Update update(*this, state, std::move(name));
    if (copy) update.publish(load_checkpoints(state));
    else update.save_chat(stored_files(state).checkpoint_id);
}

std::unique_ptr<TaskLease> SessionStore::acquire_task(const ConversationState& state) const {
    require_opened(state);
    const auto leaf = filename(state.name);
    auto lease = std::make_unique<FileTaskLease>(directory(true), leaf);
    check_current(state);
    return lease;
}

void SessionStore::save_progress(ConversationState& state) const {
    if (state.name.empty() || !state.session.paused() || !state.session.paused()->durable)
        throw std::runtime_error("Durable progress requires a named session with an active task.");
    if (state.undo) throw std::runtime_error("Resume the interrupted undo before saving progress.");
    // The same index owns both generations. A worker update must never finalize a pending edit.
    // 同一索引保存两类进度，子任务更新不得提前结束尚未提交的编辑。
    Update update(*this, state, state.name);
    const auto& files = stored_files(state);
    update.save_chat(files.checkpoint_id, files.journal);
}

std::unique_ptr<EditJournal> SessionStore::edit_journal(ConversationState& state) const {
    require_opened(state);
    if (state.undo) throw std::runtime_error("Resume the interrupted undo before editing.");
    if (state.has_interrupted_edits()) throw std::runtime_error("Resume the interrupted turn before editing.");
    const auto path = directory(true) / filename(state.name);
    return turn_journal::create(path, scope(workspace_, endpoint_id_, state.name, stored_files(state).checkpoint_id),
        [this, &state](JournalIndex index) {
            Update update(*this, state, state.name);
            update.save_chat(stored_files(state).checkpoint_id, std::move(index));
        });
}

InterruptedTurn SessionStore::load_interrupted(const ConversationState& state) const {
    require_opened(state);
    const auto dir = directory(false);
    if (dir.empty()) throw std::runtime_error("Missing recovery storage.");
    return turn_journal::read(dir / filename(state.name),
                              scope(workspace_, endpoint_id_, state.name, stored_files(state).checkpoint_id), stored_files(state).journal);
}

bool SessionStore::remove(const std::string& name) const {
    const auto leaf = filename(name);
    const auto dir = directory(false);
    if (dir.empty()) return false;
    const FileTaskLease idle(dir, leaf);
    session_file::Lock lock(dir);
    const auto file = dir / leaf;
    if (!present(file)) return false;
    const auto state = load(file, false);
    if (state.name != name) invalid();
    const auto& stored = stored_files(state);
    const auto& id = stored.checkpoint_id;
    std::error_code ec;
    if (!fs::remove(file, ec) || ec) throw std::runtime_error("Cannot remove saved session.");
    if (!id.empty()) {
        // Use the loaded session's endpoint ID so archives from other endpoints are also cleaned up.
        // 使用会话文件中记录的端点标识，确保其他端点的存档与日志也能正确清理。
        const auto entry_scope = scope(workspace_, stored.endpoint_id, name, id);
        discard_archive(checkpoint_file(file, id), entry_scope);
        turn_journal::discard(file, entry_scope, stored.journal);
    }
    return true;
}

std::vector<std::string> SessionStore::recent(std::size_t limit) const {
    std::vector<std::string> names;
    for (auto& entry : recent_entries(limit)) names.push_back(std::move(entry.first));
    return names;
}

std::vector<std::pair<std::string, std::string>> SessionStore::recent_entries(std::size_t limit) const {
    const auto dir = directory(false);
    if (dir.empty() || !limit) return {};
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".json") continue;
        std::error_code ec;
        if (!fs::is_regular_file(entry.symlink_status(ec)) || ec) continue;
        const auto modified = entry.last_write_time(ec);
        if (!ec) files.emplace_back(modified, entry.path());
    }
    std::ranges::sort(files, std::greater{});
    std::vector<std::pair<std::string, std::string>> entries;
    for (const auto& file : files) {
        try {
            auto state = load(file.second, true);
            entries.emplace_back(std::move(state.name), std::move(state.title));
            if (entries.size() == limit) break;
        } catch (const std::runtime_error&) {
            // Skip invalid snapshots and sessions bound to another model endpoint.
            // 跳过无效快照和绑定到其他模型端点的会话。
        }
    }
    return entries;
}

std::string SessionStore::list() const try {
    const auto dir = directory(false);
    if (dir.empty()) return "No saved sessions in this workspace.\n";
    std::vector<std::string> rows;
    std::size_t skipped = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".json") continue;
        try {
            auto state = load(entry.path(), false);
            rows.push_back(state.name + "  turns=" + std::to_string(state.session.history().size() / 2) +
                           "  revision=" + std::to_string(state.revision) +
                           (state.title.empty() ? "" : "  title=" + state.title) +
                           (state.session.awaiting_approval() ? "  plan pending" : "") +
                           (state.session.paused() ? "  task paused" : "") +
                           (state.forked_from.empty() ? "" : "  forked_from=" + state.forked_from) +
                           (state.undo ? "  unfinished undo\n" : state.has_interrupted_edits() ? "  unfinished edits\n" : "\n"));
        } catch (const std::runtime_error&) {
            ++skipped;
        }
    }
    std::ranges::sort(rows);
    std::string result;
    for (const auto& row : rows) result += row;
    if (skipped) result += "Unreadable sessions skipped: " + std::to_string(skipped) + "\n";
    return result.empty() ? "No saved sessions in this workspace.\n" : result;
} catch (const fs::filesystem_error&) {
    throw std::runtime_error("Cannot list saved sessions.");
}

} // namespace mint（命名空间结束）

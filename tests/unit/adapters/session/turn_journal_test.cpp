#include "session/session_store.h"
#include "workspace/workspace.h"
#include "editing/edit_history.h"
#include "journal_index.h"
#include "session_file.h"
#include "turn_journal.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace mint;
namespace fs = std::filesystem;

using mint::test::check;
using mint::test::read_bytes;

constexpr auto approve = [](std::string_view) { return true; };

enum class Point { Staged, Published, Recorded };

// Simulate a failure on either side of the index rename using the real on-disk journal.
// 使用真实磁盘日志，分别模拟索引重命名前后的失败。
void publication_failure(bool visible) {
    const test::TempDir temp("journal-publication");
    const auto session = temp.path / "work.json";
    const std::string scope = "work";
    bool failing = false;
    std::string attempted;
    auto journal = turn_journal::create(session, scope, [&](JournalIndex next) {
        if (failing) {
            attempted = next.pending;
            if (!visible) throw std::runtime_error("Failed before rename");
        }
        session_file::replace(session, journal_index::save_journal(next).dump(), !fs::exists(session));
        if (failing) throw session_file::PublishedError("Directory sync failed after rename");
    });
    journal->prepare({"note", false, "base", "first", "stage1"}, 0, 1);
    journal->applied("confirmed");
    failing = true;
    try {
        journal->prepare({"note", false, "base", "second", "stage2"}, 0, 2);
        check(false);
    } catch (const session_file::PublishedError&) {
        check(visible);
    } catch (const std::runtime_error&) {
        check(!visible);
    }
    journal.reset();
    check(!attempted.empty());
    check(fs::exists(temp.path / ("work." + attempted + ".edit")) == visible);
    const auto index = journal_index::load_journal(nlohmann::json::parse(read_bytes(session)));
    const auto turn = turn_journal::read(session, scope, index);
    turn.validate();
    check(turn.applied.size() == 1 && turn.applied.front().after == "first");
    check(turn.commands == (visible ? 2u : 1u));
    check(turn.pending.after == (visible ? "second" : ""));
}

void approval_failure(bool visible) {
    const test::TempDir temp("approval-sync");
    Workspace workspace(temp.path);
    const auto history = std::dynamic_pointer_cast<EditHistory>(workspace.enable_checkpoints());
    JournalIndex published;
    bool failing = false;
    auto journal = turn_journal::create(temp.path / "work.json", "work", [&](JournalIndex next) {
        if (failing && !visible) throw std::runtime_error("Index not published");
        published = std::move(next);
        if (failing) throw session_file::PublishedError("Index not synced");
    });
    history->begin_turn(journal.get());
    workspace.apply({"note", std::nullopt, "first"}, approve);
    history->approve_command([] {});
    failing = true;
    try {
        history->approve_command([] {});
        check(false);
    } catch (const std::runtime_error&) {}
    check(journal->requires_resume() == visible);
    if (visible) {
        try {
            history->approve_command([] { check(false); });
            check(false);
        } catch (const std::runtime_error&) {}
    }
    history->finish_turn();
    check(published.commands == (visible ? 2u : 1u));
    check(history->archive().turns.front().commands == published.commands);
}

void approval_limits() {
    const test::TempDir temp("journal-limit");
    const test::EnvVar mint_home("MINT_HOME", temp.path / "state");
    SessionStore store(temp.path, "loopback");
    auto state = store.open("limits", true);
    auto journal = store.edit_journal(state);
    constexpr auto limit = CheckpointArchive::max_commands;
    try {
        journal->prepare({"note", true, "", "test", "stage"}, 0, limit + 1);
        check(false);
    } catch (const std::invalid_argument&) {}
    check(state.revision == 0 && !state.has_interrupted_edits());
    Workspace workspace(temp.path);
    const auto history = std::dynamic_pointer_cast<EditHistory>(workspace.enable_checkpoints());
    history->begin_turn(journal.get());
    std::size_t approvals = 0;
    const auto confirm = [&] { ++approvals; };
    for (std::size_t i = 1; i < limit; ++i) history->approve_command(confirm);
    check(state.revision == 0);
    workspace.apply({"note", std::nullopt, "test"}, approve);
    check(stored_files(store.open("limits")).journal.commands == limit - 1);
    history->approve_command(confirm);
    try {
        history->approve_command(confirm);
        check(false);
    } catch (const std::runtime_error&) {}
    check(approvals == limit);
    check(stored_files(store.open("limits")).journal.commands == limit);
    workspace.apply({"note", "test", "next"}, approve);
    history->finish_turn();
    journal.reset();
    auto saved = store.open("limits");
    const auto recovered = history->recover({}, store.load_interrupted(saved));
    check(recovered.turns.at(0).commands == limit);
    store.checkpoint_update(saved, saved.name)->publish(history->archive());
    check(store.load_checkpoints(store.open("limits")).turns.at(0).commands == limit);
}

#ifndef _WIN32
// Interrupt only the isolated child. No production fault injection or timing window is needed.
// 只终止隔离的子进程，无需在生产代码中注入故障或依赖时序。
class Interrupt final : public EditJournal {
public:
    Interrupt(EditJournal& journal, Point point) : journal_(journal), point_(point) {}
    void prepare(const ArchivedEdit& edit, std::size_t slot, std::size_t commands) override {
        journal_.prepare(edit, slot, commands);
        if (point_ == Point::Staged) std::raise(SIGKILL);
    }
    void applied(std::string version) override {
        if (point_ == Point::Published) std::raise(SIGKILL);
        journal_.applied(std::move(version));
        std::raise(SIGKILL);
    }

private:
    EditJournal& journal_;
    Point point_;
};

void interruption(Point point, bool create, bool replace = false) {
    const mint::test::TempDir temp("journal");
    const auto root = temp.path / "workspace";
    fs::create_directory(root);
    const auto path = root / "note";
    if (!create) std::ofstream(path) << "draft";
    const test::EnvVar mint_home("MINT_HOME", temp.path / "state");
    const SessionStore store(root, "loopback");
    const auto child = ::fork();
    check(child >= 0);
    if (child == 0) {
        try {
            Workspace workspace(root);
            auto state = store.open("test", true);
            auto journal = store.edit_journal(state);
            Interrupt interrupt(*journal, point);
            const auto history = workspace.enable_checkpoints();
            history->begin_turn(&interrupt);
            if (create) workspace.apply({"note", std::nullopt, "after"}, approve);
            else workspace.apply({"note", "draft", "after"}, approve);
        } catch (...) {
            std::_Exit(2);
        }
        std::_Exit(3);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) check(errno == EINTR);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    if (replace) {
        std::ofstream(root / "replacement") << "after";
        fs::permissions(root / "replacement", fs::status(path).permissions());
        fs::rename(root / "replacement", path);
    }

    auto state = store.open("test");
    check(state.session.history().empty() && stored_files(state).journal.pending.empty() == (point == Point::Recorded));
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto archive = history->recover(store.load_checkpoints(state), store.load_interrupted(state));
    store.checkpoint_update(state, state.name)->publish(archive);
    check(!store.open("test").has_interrupted_edits());
    history->restore(store.load_checkpoints(state));
    if (point == Point::Staged) {
        check(history->empty());
        check(create ? !fs::exists(path) : read_bytes(path) == "draft");
        return;
    }
    check(!history->empty() && read_bytes(path) == "after");
    if (replace) {
        check(history->diff().find("unverified") != std::string::npos);
        try {
            history->undo(0, [](std::string_view) -> bool { throw std::logic_error("Unexpected prompt"); });
            throw std::logic_error("Replacement was accepted");
        } catch (const std::runtime_error&) {}
        check(read_bytes(path) == "after");
        return;
    }
    check(history->undo(0, approve).starts_with("Undid checkpoint #1"));
    check(create ? !fs::exists(path) : read_bytes(path) == "draft");
}
#endif

} // namespace（匿名命名空间）

int main() {
    publication_failure(false);
    publication_failure(true);
    approval_failure(false);
    approval_failure(true);
    approval_limits();
#ifndef _WIN32
    // Crash-recovery subtests rely on POSIX fork()/SIGKILL.
    // 崩溃恢复子测试依赖 POSIX 的 fork()/SIGKILL。
    for (const bool create : {true, false}) {
        interruption(Point::Staged, create);
        interruption(Point::Published, create);
        interruption(Point::Published, create, true);
        interruption(Point::Recorded, create);
    }
#endif
}

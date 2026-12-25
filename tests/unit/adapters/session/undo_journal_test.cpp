#include "session/session_store.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
using namespace mint;
namespace fs = std::filesystem;

using mint::test::check;

constexpr auto yes = [](std::string_view) { return true; };
constexpr auto never = [](std::string_view) -> bool { throw std::logic_error("Unexpected undo prompt"); };

struct File {
    ino_t inode;
    std::string bytes;
    bool operator==(const File&) const = default;
};

File inspect(const fs::path& path) {
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        check(errno == ENOENT);
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    check(in.good());
    return {info.st_ino, {std::istreambuf_iterator<char>(in), {}}};
}

void prepare(const fs::path& root, const SessionStore& store, bool remove_first,
             const std::vector<EditRequest>& newer = {}) {
    std::ofstream(root / "linked") << "user draft";
    std::ofstream(root / "todo") << "original";
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    history->begin_turn();
    workspace.apply({"linked", "user draft", "first"}, yes);
    history->finish_turn();
    history->begin_turn();
    workspace.apply({"todo", "original", "changed"}, yes);
    const EditRequest create{"created.txt", std::nullopt, "new"};
    const EditRequest replace{"linked", "first", "second"};
    workspace.apply(remove_first ? replace : create, yes);
    workspace.apply(remove_first ? create : replace, yes);
    history->finish_turn();
    if (!newer.empty()) {
        history->begin_turn();
        for (const auto& edit : newer) workspace.apply(edit, yes);
        history->finish_turn();
    }
    auto state = store.open("test", true);
    state.session.remember("question", "answer");
    store.checkpoint_update(state, state.name)->publish(history->archive());
}

enum class Point { Prepared, Published, Recorded };
enum class UserChange { None, Completed, Replaced, Remaining };

// Kill only the child, either side of a file operation or immediately after its durable receipt.
// 仅终止子进程，时点选在文件操作前、操作后或完成回执落盘后。
void interrupt(const fs::path& root, const SessionStore& store, Point point, std::size_t step,
               const UndoOptions& options = {}, bool late_change = false) {
    const auto child = ::fork();
    check(child >= 0);
    if (child == 0) {
        try {
            Workspace workspace(root);
            const auto history = workspace.enable_checkpoints();
            auto state = store.open("test");
            history->restore(store.load_checkpoints(state));
            const auto update = store.checkpoint_update(state, state.name);
            history->undo(2, yes, {}, [&](const UndoProgress& progress) {
                const bool done = progress.pending.empty() && progress.completed.size() == step;
                if (done && point == Point::Published) std::raise(SIGKILL);
                update->record(progress);
                // Change the middle file after its intent is durable but before publication.
                // 在中间文件的撤销意图落盘后、实际发布前，模拟用户修改。
                if (late_change && !progress.pending.empty() && progress.slots.at(progress.completed.size()) == 1)
                    std::ofstream(root / "linked") << "user change";
                if (done && point == Point::Recorded) std::raise(SIGKILL);
                if (point == Point::Prepared && !progress.pending.empty() &&
                    progress.completed.size() + 1 == step) std::raise(SIGKILL);
            }, options);
        } catch (...) {
            std::_Exit(2);
        }
        std::_Exit(3);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) check(errno == EINTR);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

void refused(Checkpoints& history, std::size_t id) {
    try {
        history.undo(id, never);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::logic_error("Expected undo conflict");
}

void scenario(bool remove_first, Point point, std::size_t step, UserChange change = UserChange::None) {
    const test::TempDir temp("undo-journal");
    const auto root = temp.path / "workspace";
    fs::create_directory(root);
    const test::EnvVar mint_home("MINT_HOME", temp.path / "store");
    const SessionStore store(root, "loopback");
    prepare(root, store, remove_first);
    interrupt(root, store, point, step);

    const auto first = root / (remove_first ? "created.txt" : "linked");
    const auto second = root / (remove_first ? "linked" : "created.txt");
    const auto todo = root / "todo";
    const auto done = point == Point::Prepared ? step - 1 : step;
    auto state = store.open("test");
    check(state.undo && state.undo->checkpoint == 2 && state.undo->total == 3);
    check(state.undo->completed.size() == (point == Point::Recorded ? step : step - 1));
    check(state.undo->pending.empty() == (point == Point::Recorded));
    check(inspect(root / "linked").bytes == (done >= (remove_first ? 2u : 1u) ? "first" : "second"));
    check(fs::exists(root / "created.txt") == (done < (remove_first ? 1u : 2u)));
    check(inspect(todo).bytes == (done == 3 ? "original" : "changed"));

    if (change == UserChange::Completed) std::ofstream(first) << "new user work";
    if (change == UserChange::Replaced) {
        // A different file with identical text and mode is still the user's file.
        // 内容和权限相同的替代文件也属于用户。
        const auto replacement = root / "replacement";
        std::ofstream(replacement) << (remove_first ? "new" : "first");
        fs::permissions(replacement, remove_first ? fs::perms::owner_read | fs::perms::owner_write
                                                  : fs::status(first).permissions());
        fs::rename(replacement, first);
    }
    if (change == UserChange::Remaining) std::ofstream(todo) << "new user work";
    const bool user_owns_first = change == UserChange::Completed || change == UserChange::Replaced;
    const auto before_first = inspect(first), before_second = inspect(second), before_todo = inspect(todo);
    const auto unchanged = [&] {
        check(inspect(first) == before_first && inspect(second) == before_second && inspect(todo) == before_todo);
    };

    // Reopen the reduced archive in a fresh workspace so no original process handles can help.
    // 用新工作区重新加载缩减后的存档，避免依赖原进程的文件句柄。
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto reduced = history->recover_undo(store.load_checkpoints(state), *state.undo);
    store.checkpoint_update(state, state.name)->publish(reduced);
    state = store.open("test");
    check(!state.undo);
    history->restore(store.load_checkpoints(state));
    unchanged();
    if (change == UserChange::Remaining || (user_owns_first && point == Point::Published)) {
        refused(*history, 2);
        unchanged();
        return;
    }

    check(reduced.turns.size() == (done == 3 ? 1u : 2u));
    if (done < 3) {
        check(reduced.turns.back().id == 2 && reduced.turns.back().files.size() == 3 - done);
        const auto update = store.checkpoint_update(state, state.name);
        const auto result = history->undo(2, [&](std::string_view preview) {
            check((preview.find(first.filename().string()) == preview.npos) == (done >= 1));
            check((preview.find(second.filename().string()) == preview.npos) == (done >= 2));
            check(preview.find("todo") != preview.npos);
            return true;
        }, {}, [&](const UndoProgress& next) { update->record(next); });
        check(result.starts_with("Undid checkpoint #2"));
        update->publish(history->archive());
    } else {
        check(history->undo(2, never).find("Undid") == std::string::npos);
    }
    if (done >= 1) check(inspect(first) == before_first);
    if (done >= 2) check(inspect(second) == before_second);
    if (done == 3) check(inspect(todo) == before_todo);
    check(inspect(todo).bytes == "original");
    if (!remove_first || !user_owns_first) check(!fs::exists(root / "created.txt"));

    // Only an uninterrupted chain can authorize undoing the older linked checkpoint.
    // 仅在版本链连续时，才允许撤销更早的关联检查点。
    state = store.open("test");
    check(!state.undo);
    history->restore(store.load_checkpoints(state));
    if (!remove_first && user_owns_first) refused(*history, 1);
    else {
        check(history->undo(1, yes).starts_with("Undid checkpoint #1"));
        check(inspect(root / "linked").bytes == "user draft");
    }
    if (user_owns_first) check(inspect(first) == before_first);
}

enum class Selection { Middle, Sparse, SkipConflict, LateConflict };

void selective(Selection selection, Point point) {
    const test::TempDir temp("selective-undo");
    const auto root = temp.path / "workspace";
    fs::create_directory(root);
    const test::EnvVar mint_home("MINT_HOME", temp.path / "store");
    const SessionStore store(root, "loopback");
    prepare(root, store, true);
    const auto todo = root / "todo", linked = root / "linked", created = root / "created.txt";
    const bool middle = selection == Selection::Middle;
    const bool late = selection == Selection::LateConflict;
    const bool skip = late || selection == Selection::SkipConflict;
    if (skip && !late) std::ofstream(linked) << "user change";
    const auto original_todo = inspect(todo), original_created = inspect(created);
    auto original_linked = inspect(linked);
    if (late) original_linked.bytes = "user change";

    // The immutable file order is [todo, linked, created.txt]. Neither selection is a reverse prefix.
    // 原始顺序固定为 [todo, linked, created.txt]，两种选择都不能按从末尾连续撤销来恢复。
    UndoOptions options;
    if (skip) options.skip_conflicts = true;
    else if (middle) options.paths = {"linked"};
    else options.paths = {"todo", "created.txt"};
    auto slots = middle ? std::vector<std::size_t>{1} : std::vector<std::size_t>{2, 0};
    if (late) slots = {2, 1, 0};
    interrupt(root, store, point, slots.size(), options, late);
    auto state = store.open("test");
    check(state.undo && state.undo->checkpoint == 2 && state.undo->total == 3);
    check(state.undo->slots == slots);
    if (late) check(state.undo->completed.at(1).kind == UndoReceipt::Kind::Skipped);
    const bool pending = point == Point::Prepared;
    if (middle) {
        check(inspect(todo) == original_todo && inspect(created) == original_created);
        check(inspect(linked).bytes == (pending ? "second" : "first"));
    } else {
        check(inspect(linked) == original_linked && !fs::exists(created));
        check(inspect(todo).bytes == (pending ? "changed" : "original"));
        std::ofstream(created) << "user recreation";
    }
    const auto kept = inspect(created);
    const auto restored = inspect(middle ? linked : todo);
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto reduced = history->recover_undo(store.load_checkpoints(state), *state.undo);
    const auto& remaining = reduced.turns.at(1).files;
    std::vector<std::string> paths;
    for (const auto& file : remaining) paths.push_back(file.path);
    std::vector<std::string> expected;
    if (middle || pending) expected.push_back("todo");
    if (!middle || pending) expected.push_back("linked");
    if (middle) expected.push_back("created.txt");
    check(paths == expected);
    store.checkpoint_update(state, state.name)->publish(reduced);
    state = store.open("test");
    check(!state.undo);
    history->restore(store.load_checkpoints(state));
    check(inspect(created) == kept && inspect(middle ? linked : todo) == restored);
    if (pending) {
        // Resume only the unfinished request. Recreated paths must stay outside the next approval.
        // 只继续尚未完成的请求，用户重建的路径不能再次进入审批。
        if (!middle && !skip) options.paths = {"todo"};
        const auto update = store.checkpoint_update(state, state.name);
        history->undo(2, [&](std::string_view preview) {
            check(preview.find("created.txt") == preview.npos);
            check(preview.find(middle ? "linked" : "todo") != preview.npos);
            return true;
        }, {}, [&](const UndoProgress& progress) { update->record(progress); }, options);
        update->publish(history->archive());
    }
    check(inspect(created) == kept);
    if (middle) {
        check(inspect(todo) == original_todo && inspect(linked).bytes == "first");
    } else {
        check(inspect(linked) == original_linked && inspect(todo).bytes == "original");
    }
    if (skip) {
        refused(*history, 2);
        check(history->archive().turns.back().files.at(0).path == "linked");
        check(inspect(linked) == original_linked && inspect(created) == kept);
        return;
    }
    history->undo(2, yes);
    check(history->undo(1, yes).starts_with("Undid checkpoint #1"));
    check(inspect(linked).bytes == "user draft" && inspect(todo).bytes == "original");
    if (!middle) check(inspect(created) == kept);
}

void cross_checkpoint(Point point, bool overlap) {
    const test::TempDir temp("cross-checkpoint-undo");
    const auto root = temp.path / "workspace";
    fs::create_directory(root);
    const test::EnvVar mint_home("MINT_HOME", temp.path / "store");
    const SessionStore store(root, "loopback");
    std::vector<EditRequest> newer{{"later", std::nullopt, "mint"}};
    if (overlap) newer.push_back({"todo", "changed", "third"});
    prepare(root, store, true, newer);
    const auto todo = root / "todo", linked = root / "linked", created = root / "created.txt";
    std::ofstream(root / "later") << "user edit";
    const auto later = inspect(root / "later"), original_todo = inspect(todo);

    // Stop at the last eligible file in #2. The newer #3 may still own todo.
    // 在检查点 #2 最后一个可撤销文件处中断，较新的 #3 可能仍持有 todo。
    const UndoOptions options{{}, overlap};
    interrupt(root, store, point, overlap ? 2 : 3, options);
    auto state = store.open("test");
    check(state.undo && state.undo->checkpoint == 2 && state.undo->total == 3);
    check(!fs::exists(created) && inspect(root / "later") == later);
    std::ofstream(created) << "user recreation";
    const bool changed = overlap && point == Point::Recorded;
    if (changed) std::ofstream(linked) << "user after undo";
    const auto kept = inspect(created), restored = inspect(linked), stopped = inspect(todo);
    const bool pending = point == Point::Prepared;
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto reduced = history->recover_undo(store.load_checkpoints(state), *state.undo);
    check(reduced.next_id == 4 && reduced.turns.size() == (overlap || pending ? 3u : 2u));
    check(reduced.turns.front().id == 1 && reduced.turns.back().id == 3);
    check(reduced.turns.back().files.size() == newer.size());
    if (overlap || pending) {
        const auto& middle = reduced.turns.at(1);
        check(middle.id == 2 && middle.files.size() == (overlap && pending ? 2u : 1u));
        check(middle.files.front().path == "todo");
        if (overlap && pending) check(middle.files.back().path == "linked");
    }
    store.checkpoint_update(state, state.name)->publish(reduced);
    state = store.open("test");
    check(!state.undo);
    history->restore(store.load_checkpoints(state));
    check(inspect(linked) == restored && inspect(todo) == stopped);
    if (pending) {
        const auto update = store.checkpoint_update(state, state.name);
        history->undo(2, [&](std::string_view preview) {
            check(preview.find("created.txt") == preview.npos);
            return true;
        }, {}, [&](const UndoProgress& next) { update->record(next); }, options);
        update->publish(history->archive());
    }
    if (overlap) {
        history->undo(2, never, {}, {}, options);
        check(inspect(todo) == original_todo);
    } else check(inspect(todo).bytes == "original");

    // A receipt can transfer the restored version to #1, never a later user's version.
    // 回执只能将恢复时的版本传给 #1，不能绑定用户后来写入的版本。
    if (changed) {
        refused(*history, 1);
        check(inspect(linked) == restored);
    } else {
        check(inspect(linked).bytes == "first");
        check(history->undo(1, yes).starts_with("Undid checkpoint #1"));
        check(inspect(linked).bytes == "user draft");
    }
    check(inspect(created) == kept && inspect(root / "later") == later);
}

void hunk_undo(Point point) {
    const test::TempDir temp("hunk-undo");
    const auto root = temp.path / "workspace";
    fs::create_directory(root);
    const test::EnvVar mint_home("MINT_HOME", temp.path / "store");
    const SessionStore store(root, "loopback");
    const auto note = root / "note.txt";
    const std::string first = "original one\n", changed = "mint one\n";
    const std::string middle = "context A\ncontext B\ncontext C\n";
    const std::string tail = "last line\nuser addition\n";
    {
        std::ofstream(note) << first << middle << "original two\nlast line\n";
        Workspace workspace(root);
        const auto history = workspace.enable_checkpoints();
        history->begin_turn();
        workspace.apply({"marker", std::nullopt, "earlier"}, yes);
        history->finish_turn();
        history->begin_turn();
        workspace.apply({"note.txt", "original one", "mint one"}, yes);
        workspace.apply({"note.txt", "original two", "mint two"}, yes);
        history->finish_turn();
        auto state = store.open("test", true);
        state.session.remember("question", "answer");
        store.checkpoint_update(state, state.name)->publish(history->archive());
    }
    const auto marker = inspect(root / "marker");
    const auto published = inspect(note);
    std::ofstream(note, std::ios::app) << "user addition\n";
    check(inspect(note).inode == published.inode);
    UndoOptions options;
    options.paths = {"note.txt"};
    options.hunks = std::vector<std::size_t>{1};
    interrupt(root, store, point, 1, options);
    auto state = store.open("test");
    check(state.undo && state.undo->checkpoint == 2 && state.undo->hunks == std::vector<std::size_t>{1});
    const bool pending = point == Point::Prepared;
    check(inspect(note).bytes == (pending ? changed : first) + middle + "mint two\n" + tail);
    // Reintroducing Mint's exact text after a durable undo makes it a user edit.
    // 撤销回执落盘后，即使用户重新输入的内容与 Mint 完全相同，也要保留。
    if (point == Point::Recorded) std::ofstream(note) << changed << middle << "mint two\n" << tail;
    const auto stopped = inspect(note);
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto reduced = history->recover_undo(store.load_checkpoints(state), *state.undo);
    store.checkpoint_update(state, state.name)->publish(reduced);
    state = store.open("test");
    check(!state.undo);
    history->restore(store.load_checkpoints(state));
    check(inspect(note) == stopped);
    const auto diff = history->diff(2, options.paths);
    check((diff.find("Hunk #1") != diff.npos) == pending);
    check(diff.find("Hunk #2") != diff.npos && diff.find("user addition") == diff.npos);

    // A new approval can only finish outstanding hunks, even if an old one matches again.
    // 即使已撤销的变更块再次匹配，重新批准也只能处理剩余变更块。
    options.hunks->clear();
    const auto update = store.checkpoint_update(state, state.name);
    history->undo(2, yes, {}, [&](const UndoProgress& progress) { update->record(progress); }, options);
    update->publish(history->archive());
    check(inspect(note).bytes == (point == Point::Recorded ? changed : first) + middle + "original two\n" + tail);
    const auto result = store.load_checkpoints(store.open("test"));
    check(result.turns.size() == 1 && result.turns.front().id == 1 && inspect(root / "marker") == marker);
}

} // namespace（匿名命名空间）

int main() {
    for (const auto point : {Point::Prepared, Point::Published, Point::Recorded}) {
        hunk_undo(point);
        cross_checkpoint(point, false);
        cross_checkpoint(point, true);
    }
    for (const auto selection : {Selection::Middle, Selection::Sparse, Selection::SkipConflict, Selection::LateConflict})
        for (const auto point : {Point::Prepared, Point::Published, Point::Recorded}) selective(selection, point);
    for (const bool remove_first : {false, true}) {
        for (const auto point : {Point::Prepared, Point::Published, Point::Recorded}) {
            scenario(remove_first, point, 1);
            scenario(remove_first, point, 2);
        }
        scenario(remove_first, Point::Published, 3);
        scenario(remove_first, Point::Recorded, 3);
        scenario(remove_first, Point::Recorded, 1, UserChange::Completed);
        scenario(remove_first, Point::Recorded, 1, UserChange::Replaced);
        scenario(remove_first, Point::Recorded, 1, UserChange::Remaining);
        scenario(remove_first, Point::Published, 1, UserChange::Completed);
        scenario(remove_first, Point::Published, 1, UserChange::Replaced);
    }
}
#else
// Crash-recovery undo tests rely on POSIX fork(), SIGKILL, and inode stat().
// 崩溃恢复撤销测试依赖 POSIX 的 fork()、SIGKILL 与 inode stat()。
int main() { return 0; }
#endif

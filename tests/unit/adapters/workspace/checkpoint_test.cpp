#include "core/cancellation.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <cstdio>
#include <stdexcept>

namespace fs = std::filesystem;

namespace {
using namespace mint;
using mint::test::check;
using mint::test::read_bytes;
using mint::test::write_file;

constexpr auto yes = [](std::string_view) { return true; };
constexpr auto never = [](std::string_view) -> bool { throw std::logic_error("Unexpected approval"); };

void conflicts(const fs::path& root) {
    const auto file = root / "work/note";
    const auto other = root / "unrelated";
    fs::create_directories(file.parent_path());
    write_file(other, "user");
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto stage = [&] {
        history->clear();
        write_file(file, "draft");
        static_cast<void>(workspace.read_file("work/note"));
        history->begin_turn();
        workspace.apply({"work/note", "draft", "edited"}, yes);
        history->finish_turn();
    };
    const auto conflict = [&] {
        test::expect_error([&] { history->undo(0, never); });
        check(history->diff().find("+edited") != std::string::npos);
        check(read_bytes(other) == "user");
    };

    stage();
    fs::rename(file, root / "old");
    write_file(file, "edited");
    conflict();
    check(read_bytes(file) == "edited" && read_bytes(root / "old") == "edited");
#ifndef _WIN32
    stage();
    fs::permissions(file, fs::perms::owner_all);
    conflict();
#endif
    stage();
    fs::create_hard_link(file, root / "hard");
    conflict();
    fs::remove(root / "hard");
    stage();
    fs::remove(file);
    conflict();
#ifndef _WIN32
    fs::create_symlink(other, file);
    conflict();
    fs::remove(file);
    stage();
    fs::rename(file.parent_path(), root / "moved");
    fs::create_directory_symlink(root / "moved", file.parent_path());
    conflict();
    check(read_bytes(root / "moved/note") == "edited");
#endif
}

// Keep only the durable intent to model a restart between publication and its receipt.
// 只保留持久化的写入意图，模拟发布后、记录回执前进程重启。
struct InterruptedJournal final : EditJournal {
    InterruptedTurn turn;
    bool published = false;
    void prepare(const ArchivedEdit& edit, std::size_t slot, std::size_t commands) override {
        check(slot == 0 && commands == 0 && turn.pending.path.empty());
        turn.pending = edit;
    }
    void applied(std::string version) override {
        published = !version.empty() && version != turn.pending.version;
        throw std::runtime_error("Simulated lost publication receipt");
    }
};

void recover_publication(const fs::path& root, bool create, bool replaced) {
    fs::create_directory(root);
    const auto file = root / u8"中文 空格.txt";
    const std::string before = "draft\r\n第二行\r\n", after = "edited\r\n第二行\r\n";
    if (!create) write_file(file, before);
    InterruptedJournal journal;
    {
        Workspace workspace(root);
        const auto history = workspace.enable_checkpoints();
        history->begin_turn(&journal);
        if (create) workspace.apply({"中文 空格.txt", std::nullopt, after}, yes);
        else workspace.apply({"中文 空格.txt", "draft", "edited"}, yes);
    }
    check(journal.published && read_bytes(file) == after && journal.turn.pending.path == "中文 空格.txt");
    if (replaced) {
        fs::rename(file, root / "previous");
        write_file(file, after);
    }

    const auto history = Workspace(root).enable_checkpoints();
    const auto archived = history->recover({}, journal.turn);
    history->restore(archived);
    check(!history->empty() && history->diff().find("中文 空格.txt") != std::string::npos);
    if (replaced) {
        test::expect_error([&] { history->undo(0, never); });
        check(read_bytes(file) == after);
        return;
    }
    check(history->undo(0, [](std::string_view) { return false; }).starts_with("Undo declined"));
    check(read_bytes(file) == after);

    // Lose the undo receipt too. A fresh process must retire the operation without replaying it.
    // 同样丢失撤销回执。新进程应核销已完成的操作，不能再次执行。
    UndoProgress pending;
    history->undo(0, yes, {}, [&](const UndoProgress& progress) {
        if (progress.pending.empty()) throw std::runtime_error("Simulated lost undo receipt");
        pending = progress;
    });
    check(!pending.pending.empty());
    const auto resumed = Workspace(root).enable_checkpoints();
    resumed->restore(resumed->recover_undo(archived, pending));
    check(resumed->empty() && (create ? !fs::exists(file) : read_bytes(file) == before));
}

void intervening_changes(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto note = root / "note";
    write_file(note, "first\n");
    history->begin_turn();
    workspace.apply({"note", "first", "second"}, yes);
    write_file(note, "second\nnew user line\n");
    test::expect_error([&] { workspace.apply({"./note", "second", "third"}, never); });
    history->finish_turn();
    check(history->diff().find("user") == std::string::npos);

    // Undo the next turn to the user's new baseline. The original checkpoint must remain blocked.
    // 下一轮只能撤回到用户的新基线，更早的检查点仍然必须拒绝撤销。
    static_cast<void>(workspace.read_file("note"));
    history->begin_turn();
    workspace.apply({"note", "second", "third"}, yes);
    history->finish_turn();
    history->undo(0, yes);
    check(read_bytes(note) == "second\nnew user line\n");
    test::expect_error([&] { history->undo(0, never); });

    // A replacement with identical bytes between turns also breaks the chain.
    // 轮次之间替换为字节相同的另一份文件也必须中断连续撤销。
    history->clear();
    history->begin_turn();
    workspace.apply({"new", std::nullopt, "owned"}, yes);
    history->finish_turn();
    fs::remove(root / "new");
    write_file(root / "new", "owned");
    history->begin_turn();
    workspace.apply({"new", "owned", "later"}, yes);
    history->finish_turn();
    history->undo(0, yes);
    test::expect_error([&] { history->undo(0, never); });
    check(read_bytes(root / "new") == "owned");
}

void independent_paths(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    check(CheckpointArchive::paths_overlap("a/b", "a") && CheckpointArchive::paths_overlap("a", "a/b"));
    check(!CheckpointArchive::paths_overlap("a", "ab") && !CheckpointArchive::paths_overlap("a/b", "a/c"));

    history->begin_turn();
    workspace.apply({"shared", std::nullopt, "first"}, yes);
    workspace.apply({"shared-copy", std::nullopt, "independent"}, yes);
    history->finish_turn();
    // The next edit starts from a user's replacement with identical contents, breaking the link.
    // 下一次修改从用户替换的同内容文件开始，版本链已断开。
    fs::remove(root / "shared");
    write_file(root / "shared", "first");
    history->begin_turn();
    workspace.apply({"shared", "first", "second"}, yes);
    history->finish_turn();
    history->begin_turn();
    workspace.apply({"unrelated", std::nullopt, "newest"}, yes);
    history->finish_turn();
    write_file(root / "unrelated", "later user edit");

    const auto before = history->archive();
    check(!before.turns.at(1).files.front().linked);
    test::expect_error([&] { history->recover_undo(before, {1, 2, {{UndoReceipt::Kind::Removed}}, {}, {0}, 2}); });
    test::expect_error([&] { history->recover_undo(before, {1, 2, {}, {UndoIntent::Kind::Remove}, {0}, 2}); });
    test::expect_error([&] { history->undo(1, never); });
    check(history->undo(1, yes, {}, {}, {{}, true}).find("newer checkpoint #2") != std::string::npos);
    check(!fs::exists(root / "shared-copy") && read_bytes(root / "shared") == "second");
    check(history->undo(2, yes).starts_with("Undid checkpoint #2"));
    check(history->undo(2, never).starts_with("Checkpoint unavailable"));
    test::expect_error([&] { history->undo(1, never); });
    history->restore(history->archive());
    test::expect_error([&] { history->undo(1, never); });
    check(read_bytes(root / "shared") == "first" && read_bytes(root / "unrelated") == "later user edit");
}

void stacked(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto copy = workspace;
    history->begin_turn();
    copy.apply({"empty", std::nullopt, ""}, yes);
    copy.apply({"./empty", "", "one"}, yes);
    history->finish_turn();
    check(history->diff().find("--- /dev/null\n+++ b/empty") != std::string::npos);
    auto archive = history->archive();
    archive.turns.at(0).files.at(0).path = "../outside";
    test::expect_error([&] { history->restore(archive); });
    check(history->diff().find("+++ b/empty") != std::string::npos);
    history->begin_turn();
    copy.apply({"empty", "one", "two"}, yes);
    copy.apply({"empty", "two", "one"}, yes);
    check(history->finish_turn().empty());
    check(history->undo(0, yes).starts_with("Undid checkpoint #1"));
    check(!fs::exists(root / "empty"));

    write_file(root / "existing", "");
    history->begin_turn();
    copy.apply({"existing", "", "filled"}, yes);
    copy.apply({"blank", std::nullopt, ""}, yes);
    history->finish_turn();
    check(history->undo(0, yes).starts_with("Undid"));
    check(read_bytes(root / "existing").empty() && !fs::exists(root / "blank"));
}

void interruption(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto protect = [&](std::string_view) {
        try {
            history->clear();
        } catch (const std::logic_error&) {
            return true;
        }
        throw std::logic_error("Reentrant mutation during approval");
    };
    history->begin_turn();
    workspace.apply({"a", std::nullopt, "a"}, protect);
    workspace.apply({"b", std::nullopt, "b"}, yes);
    history->finish_turn();
    test::expect_error([&] { history->undo(0, {}, {}); });
    test::expect_error([&] { history->undo(0, never, [] { return true; }); });
    check(read_bytes(root / "a") == "a" && read_bytes(root / "b") == "b");

    // Simulate a late interruption and verify a retry leaves the user's newly recreated file alone.
    // 模拟撤销期间中断，重试不能碰用户随后重新创建的文件。
    const auto result = history->undo(0, protect, [&] { return !fs::exists(root / "b"); });
    check(result.find("Restored 1/2") != result.npos && read_bytes(root / "a") == "a");
    check(history->diff().find("+++ b/b") == result.npos);
    write_file(root / "b", "user");
    history->undo(0, yes);
    check(!fs::exists(root / "a") && read_bytes(root / "b") == "user");
}

void progress_failure(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto draft = root / "draft";
    const auto created = root / "created";
    write_file(draft, "before");
    history->begin_turn();
    workspace.apply({"draft", "before", "after"}, yes);
    workspace.apply({"created", std::nullopt, "new"}, yes);
    history->finish_turn();
    const auto failure = [](const UndoProgress&) { throw std::runtime_error("Progress write failed"); };
    check(history->undo(0, yes, {}, failure).find("Restored 0/2") != std::string::npos);
    check(read_bytes(draft) == "after" && read_bytes(created) == "new");

    // A receipt failure occurs after publication. A retry must leave the recreated path alone.
    // 完成回执写入失败时，文件变动已发生。重试时必须跳过用户重新创建的路径。
    const auto result = history->undo(0, yes, {}, [&](const UndoProgress& step) {
        if (step.pending.empty()) failure(step);
    });
    check(result.find("Restored 1/2") != result.npos && !fs::exists(created) && read_bytes(draft) == "after");
    write_file(created, "user");
    check(history->undo(0, yes).starts_with("Undid"));
    check(read_bytes(draft) == "before" && read_bytes(created) == "user");
}

void limits(const fs::path& root) {
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    for (int i = 1; i <= 13; ++i) {
        if (i == 13) {
            history->begin_turn();
            workspace.apply({"x12", "new", "temporary"}, yes);
            workspace.apply({"x12", "temporary", "new"}, yes);
            check(history->finish_turn().empty());
            const auto archive = history->archive();
            check(archive.turns.size() == 12 && archive.turns.front().id == 1 && archive.next_id == 13);
            history->restore(archive);
            check(history->list().find("changed") == std::string::npos);
        }
        history->begin_turn();
        workspace.apply({"x" + std::to_string(i), std::nullopt, "new"}, yes);
        const auto report = history->finish_turn();
        check(report.starts_with("Expired") == (i == 13));
    }
    check(history->diff(1).find("unavailable") != std::string::npos);
    check(history->diff(2).find("+++ b/x2") != std::string::npos);
    history->begin_turn();
    for (int i = 1; i <= 32; ++i)
        workspace.apply({"y" + std::to_string(i), std::nullopt, "y"}, yes);
    test::expect_error([&] { workspace.apply({"overflow", std::nullopt, "extra"}, never); });
    check(history->finish_turn().find("32 files") != std::string::npos);
    history->begin_turn();
    workspace.apply({"y1", "y", "temporary"}, yes);
    workspace.apply({"y1", "temporary", "y"}, yes);
    check(history->finish_turn().empty() && history->archive().turns.front().files.size() == 32);
    history->undo(0, yes);
    check(!fs::exists(root / "overflow") && !fs::exists(root / "y1") && fs::exists(root / "x1"));
    check(history->list().starts_with("No checkpoints"));
}

} // namespace（匿名命名空间）

int main() try {
    const mint::test::TempDir temp("checkpoints");
    mint::Workspace workspace(temp.path);
    const auto history = workspace.enable_checkpoints();
    history->begin_turn();
    check(history->finish_turn().empty());
    check(history->diff().starts_with("No checkpoints"));
    check(history->undo(0, never).starts_with("No checkpoints"));
    conflicts(temp.path);
    recover_publication(temp.path / "edit", false, false);
    recover_publication(temp.path / "create", true, false);
    recover_publication(temp.path / "replace-edit", false, true);
    recover_publication(temp.path / "replace-create", true, true);
    intervening_changes(temp.path);
    fs::create_directory(temp.path / "independent");
    independent_paths(temp.path / "independent");
    stacked(temp.path);
    interruption(temp.path);
    progress_failure(temp.path);
    limits(temp.path);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}

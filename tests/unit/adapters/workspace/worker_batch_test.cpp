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
using mint::test::expect_error;
using mint::test::read_bytes;
using mint::test::write_file;

constexpr auto yes = [](const EditApproval&) { return true; };
constexpr auto never = [](const EditApproval&) -> bool { throw std::logic_error("Unexpected approval"); };
constexpr auto no_verify = [] { throw std::logic_error("Unexpected verification"); };

struct Fixture {
    test::TempDir temp{"worker-batch"};
    Workspace project{temp.path};
    fs::path note = temp.path / u8"中文 note";
    fs::path added = temp.path / "new";
    WorkerFile change, create;
    Fixture() {
        write_file(note, "dirty\r\nprivate\r\n");
        change = project.worker_file("./中文 note", false);
        check(change.path == "中文 note" && change.before == change.after);
        change.after = "merged\r\nprivate\r\n";
        create = project.worker_file("new", true);
        create.after = "created\n";
    }
    void unchanged() const { check(!fs::exists(added) && read_bytes(note) == change.before); }
    void published() const { check(read_bytes(added) == create.after && read_bytes(note) == change.after); }
};

void publish_and_undo() {
    Fixture f;
    const auto history = f.project.enable_checkpoints();
    history->begin_turn();
    int approvals = 0, checks = 0;
    f.project.publish_workers({f.change, f.create}, [&](const EditApproval& item) {
        f.unchanged();
        check(item.create == (approvals++ == 1));
        check(item.preview.find("private") == item.preview.npos);
        check(item.preview.find(item.create ? "+created" : "+merged") != item.preview.npos);
        return true;
    }, [&] {
        f.published();
        try {
            history->clear();
        } catch (const std::logic_error&) {
            ++checks;
        }
    });
    check(approvals == 2 && checks == 1);
    check(history->finish_turn().find("2 files") != std::string::npos);
    const auto archive = history->archive();
    archive.validate();
    check(archive.turns.size() == 1 && archive.turns.front().files.size() == 2);
    history->restore(archive);
    history->undo(0, [](std::string_view) { return true; });
    f.unchanged();
}

void reject_before_publication() {
    Fixture f;
    auto& ws = f.project;
    for (const auto* path : {"../outside", ".git/config", "missing/child", ".env"})
        expect_error([&] { ws.worker_file(path, true); });
    expect_error([&] { ws.publish_workers({f.change, f.change}, never, no_verify); });
    auto forged = f.create;
    forged.path = "other";
    expect_error([&] { ws.publish_workers({f.change, forged}, never, no_verify); });
    auto unsafe = f.create;
    unsafe.after = "bad\x1b[2J";
    expect_error([&] { ws.publish_workers({f.change, unsafe}, never, no_verify); });
    auto oversized = f.create;
    oversized.after.assign(401, '\n');
    expect_error([&] { ws.publish_workers({f.change, oversized}, never, no_verify); });
    int approvals = 0;
    expect_error([&] {
        ws.publish_workers({f.change, f.create}, [&](const EditApproval&) {
            f.unchanged();
            return ++approvals < 2;
        }, no_verify);
    });
    check(approvals == 2);
    f.unchanged();

    // A new inode with identical bytes is still a conflict, even when changed in the last prompt.
    // 即使是在最后一次审批时替换成内容相同的新文件，也应判定冲突。
    const auto replaced = f.temp.path / "previous";
    const auto failure = expect_error([&] {
        ws.publish_workers({f.create, f.change}, [&](const EditApproval& item) {
            if (!item.create) {
                fs::rename(f.note, replaced);
                write_file(f.note, f.change.before);
            }
            return true;
        }, no_verify);
    });
    check(failure.find("conflict") != failure.npos);
    f.unchanged();
    expect_error([&] { ws.publish_workers({f.create, f.change}, never, no_verify); });
    fs::create_directory(f.temp.path / "dir");
    auto inside = ws.worker_file("dir/new", true);
    inside.after = "text";
    fs::rename(f.temp.path / "dir", f.temp.path / "old_dir");
    fs::create_directory(f.temp.path / "dir");
    expect_error([&] { ws.publish_workers({inside}, never, no_verify); });
    check(!fs::exists(f.temp.path / "dir/new"));
}

void rollback() {
    Fixture f;
    auto& ws = f.project;
    const auto history = ws.enable_checkpoints();
    history->begin_turn();
    ws.apply({"中文 note", "dirty", "prior"}, yes);
    history->finish_turn();
    const auto prior = ws.worker_file("中文 note", false);
    auto edit = prior;
    edit.after = f.change.after;
    history->begin_turn();
    const auto error = expect_error([&] {
        ws.publish_workers({edit, f.create}, yes, [&] {
            f.published();
            throw std::runtime_error("failed acceptance");
        });
    });
    check(error == "failed acceptance" && read_bytes(f.note) == prior.before && !fs::exists(f.added));
    check(history->finish_turn().empty());
    history->undo(0, [](std::string_view) { return true; });
    f.unchanged();

    history->begin_turn();
    edit = ws.worker_file("中文 note", false);
    edit.after = f.change.after;
    bool cancelled = false;
    try {
        ws.publish_workers({f.create, edit}, yes, no_verify, [&] { return fs::exists(f.added); });
    } catch (const Cancelled&) {
        cancelled = true;
    }
    check(cancelled && history->finish_turn().empty() && history->empty());
    f.unchanged();
}

void rollback_conflict() {
    Fixture f;
    const auto history = f.project.enable_checkpoints();
    history->begin_turn();
    const auto error = expect_error([&] {
        f.project.publish_workers({f.create, f.change}, yes, [&] {
            f.published();
            write_file(f.note, "another writer");
        });
    });
    check(error.find("rollback conflict") != error.npos && error.find(f.change.path) != error.npos);
    check(history->finish_turn().find("1 file") != std::string::npos);
    expect_error([&] { history->undo(0, [](std::string_view) -> bool { throw std::logic_error("Unsafe undo"); }); });
    check(!fs::exists(f.added) && read_bytes(f.note) == "another writer");
}

struct TestJournal final : EditJournal {
    std::size_t applied_count = 0;
    void prepare(const ArchivedEdit& edit, std::size_t slot, std::size_t commands) override {
        check(!edit.version.empty() && slot == applied_count && commands == 0);
        if (slot) throw std::runtime_error("journal stopped");
    }
    void applied(std::string version) override {
        check(!version.empty());
        ++applied_count;
    }
};

void journal_failure() {
    Fixture f;
    const auto history = f.project.enable_checkpoints();
    TestJournal journal;
    history->begin_turn(&journal);
    const auto error = expect_error([&] {
        f.project.publish_workers({f.change, f.create}, yes, no_verify);
    });
    check(error == "journal stopped" && journal.applied_count == 1);
    check(history->finish_turn().empty() && history->empty());
    f.unchanged();
}

} // namespace（匿名命名空间）

int main() try {
    publish_and_undo();
    reject_before_publication();
    rollback();
    rollback_conflict();
    journal_failure();
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}

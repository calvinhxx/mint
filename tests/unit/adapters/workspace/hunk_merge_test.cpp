#include "editing/hunk_merge.h"
#include "core/cancellation.h"
#include "checkpoints/checkpoint_hunks.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/temp_dir.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace mint;
using Ids = std::vector<std::size_t>;

using mint::test::check;

void large_file() {
    std::string before, after;
    for (int i = 0; i < 16; ++i) {
        const auto n = std::to_string(i) + "\n";
        before += "label" + n + "old" + n;
        after += "label" + n + "new" + n;
    }
    const auto tail = std::string((4 << 20) - before.size() - 12, 'x') + "\n";
    before += tail;
    after += tail;
    const auto batch = plan_hunk_undo(before, after, {}, "extra\n" + after, {});
    check(batch.selected.size() == 16 && batch.skipped.empty() && batch.result == "extra\n" + before);
    const auto insertion = "start\n" + std::string(300, '\n') + "keep\nnew\nend\n";
    const std::string original = "start\nkeep\nold\nend\n";
    check(checkpoint_hunks(original, insertion, false).blocks.size() == 1);
    check(checkpoint_hunks(original, insertion).blocks.size() == 2);
    check(checkpoint_hunks(insertion, original).blocks.size() == 2);
    check(plan_hunk_undo(original, insertion, {}, insertion, {1}).result == "start\nkeep\nnew\nend\n");
    check(projected_text(original, insertion, {1}, false) == original);
}

void merging() {
    const auto apply = [](auto before, auto after, auto live) {
        return plan_hunk_undo(before, after, {}, live, {});
    };
    const auto inserted = apply("a\nb\n", "a\nmint\nb\n", "top\na\nmint\nb\nend\n");
    check(inserted.complete && inserted.result == "top\na\nb\nend\n");
    const auto deleted = apply("a\nlost\nb\n", "a\nb\n", "top\na\nb\nend\n");
    check(deleted.complete && deleted.result == "top\na\nlost\nb\nend\n");
    const auto gap = apply("a\nlost\nb\n", "a\nb\n", "a\nuser\nb\n");
    check(gap.selected.empty() && gap.result == "a\nuser\nb\n");
    const auto mixed = apply("a\nb\nold\nc\nd\n", "a\nb\nmint\nc\nd\n", "b\nmint\nc\nuser\n");
    check(mixed.complete && mixed.result == "b\nold\nc\nuser\n");
    check(apply("old\n", "mint\n", "mint\nuser\n").result == "old\nuser\n");
    check(apply("old", "mint\n", "mint\nuser\n").selected.empty());
    check(apply("old\n", "mint\n", "user-mint\n").selected.empty());
    check(apply("old\n", "mint\nextra\n", "mint\nuser\nextra\n").selected.empty());
    check(apply("a\nold\nb\n", "a\nmint\nb\n", "a\nmint\nb\nmint\n").selected.empty());
    check(apply("a\nold\nb\n", "a\nmint\nb\n", "a\nuser\nb\nmint\nb\n").selected.empty());
    check(apply("a\nold\nb\n", "a\nmint\nb\n", "a\nmint\nuser\nb\n").result == "a\nold\nuser\nb\n");
    check(apply("", "added", "added").result.empty());
    check(apply("deleted", "", "").result == "deleted");
    check(apply("deleted", "", "user").selected.empty());
    const auto crlf = apply("旧\r\nb\r\nc", "新\r\nb\r\nc", "新\r\nb\r\n用户");
    check(crlf.result == "旧\r\nb\r\n用户");

    // Stable IDs must work in any order across insertions, deletions and replacements.
    // 插入、删除和替换混合时，按任意顺序撤销都应保留稳定编号。
    const std::string before = "a\nremoved\nb\nc\nold\nd\n";
    const std::string after = "a\nb\ninserted\nc\nnew\nd\n";
    Ids order{1, 2, 3};
    do {
        Ids done;
        auto text = "prefix\n" + after;
        for (const auto id : order) {
            const auto next = plan_hunk_undo(before, after, done, text, {id});
            check(next.selected == Ids{id});
            done.push_back(id);
            std::ranges::sort(done);
            text = next.result;
            check(text == "prefix\n" + projected_text(before, after, done));
        }
        check(text == "prefix\n" + before);
    } while (std::next_permutation(order.begin(), order.end()));
    test::expect_error([&] { plan_hunk_undo(before, after, {}, after, {0}); });
    test::expect_error([&] { plan_hunk_undo(before, after, {}, after, {1, 4}); });
    test::expect_error([&] { plan_hunk_undo(before, after, {}, after, {1, 1}); });
    test::expect_error([&] { plan_hunk_undo(before, after, {1}, after, {1}); });
}

#ifndef _WIN32
void workspace_cases(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    const auto file = root / "note";
    const auto bytes = [&] {
        std::ifstream in(file);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto yes = [](std::string_view) { return true; };
    const auto never = [](std::string_view) -> bool { throw std::logic_error("Unexpected prompt"); };
    const UndoOptions first{{"note"}, false, Ids{1}}, all{{"note"}, false, Ids{}};
    const auto start = [&] {
        history->clear();
        std::ofstream(file) << "draft\nseparator\nold\n";
        static_cast<void>(workspace.read_file("note"));
        history->begin_turn();
        workspace.apply({"note", "draft", "first"}, yes);
        workspace.apply({"note", "old", "last"}, yes);
        history->finish_turn();
    };
    start();
    history->undo(1, yes, {}, {}, first);
    check(bytes() == "draft\nseparator\nlast\n");
    history->begin_turn();
    workspace.apply({"note", "last", "latest"}, yes);
    history->finish_turn();
    history->restore(history->archive());
    history->undo(1, never, {}, {}, all);
    check(bytes() == "draft\nseparator\nlatest\n");
    history->undo(2, yes);
    history->restore(history->archive());
    history->undo(1, yes);
    check(history->empty() && bytes() == "draft\nseparator\nold\n");

    for (const bool resume : {false, true}) {
        start();
        const auto archived = history->archive();
        fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(5));
        if (resume) {
            history->restore(archived);
#ifndef __APPLE__
            if (archived.turns.front().files.front().version.starts_with("posix1:")) {
                // Without a birth time, a newly opened inode may have been reused.
                // 缺少创建时间时，重新打开的 inode 可能已被复用。
                history->undo(1, never, {}, {}, first);
                check(bytes() == "first\nseparator\nlast\n");
                continue;
            }
#endif
        }
        history->undo(1, yes, {}, {}, first);
        check(bytes() == "draft\nseparator\nlast\n");
    }
    start();
    bool prepared = false;
    try {
        history->undo(1, yes, [&] { return prepared; }, [&](const auto&) { prepared = true; }, first);
        check(false);
    } catch (const Cancelled&) {}
    check(prepared && bytes() == "first\nseparator\nlast\n");
    const auto report = history->undo(1, yes, {}, [&](const UndoProgress& intent) {
        check(!intent.pending.empty());
        std::ofstream(file, std::ios::app) << "late edit\n";
    }, first);
    check(report.find("stopped") != report.npos && bytes() == "first\nseparator\nlast\nlate edit\n");
    check(history->archive().turns.back().files.front().undone.empty());
    history->undo(1, yes, {}, {}, all);
    check(history->empty() && bytes() == "draft\nseparator\nold\nlate edit\n");

    start();
    const auto saved = history->archive();
    fs::permissions(file, fs::perms::owner_all);
    history->undo(1, never, {}, {}, first);
    std::ofstream(root / "other") << "first\nseparator\nlast\nchanged\n";
    fs::rename(root / "other", file);
    history->restore(saved);
    history->undo(1, never, {}, {}, all);
    check(bytes() == "first\nseparator\nlast\nchanged\n");
    history->begin_turn();
    workspace.apply({"newfile", std::nullopt, "mint"}, yes);
    history->finish_turn();
    history->undo(2, never, {}, {}, {{"newfile"}, false, Ids{}});
    check(fs::exists(root / "newfile"));
}
#endif

} // namespace（匿名命名空间）

int main() {
    large_file();
    merging();
#ifndef _WIN32
    const mint::test::TempDir temp("hunks");
    workspace_cases(temp.path);
#endif
}

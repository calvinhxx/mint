#include "checkpoints/checkpoint_archive.h"
#include "support/check.h"

using mint::test::check;

int main() {
    using namespace mint;
    CheckpointArchive archive;
    archive.turns = {{4, 0, {ArchivedEdit{}, ArchivedEdit{}}}, {8, 0, {ArchivedEdit{}}}};
    auto& files = archive.turns.front().files;
    files[0].undone = {1, 3};
    UndoProgress progress{.checkpoint = 4, .total = 2, .slots = {1}, .newer = 1, .hunks = {1, 3}};
    const auto pending = archive.recovered_undo(progress);
    check(pending.checkpoint == 4 && pending.total == 2 && pending.remaining == 2);
    check(pending.selective && pending.hunks == 2 && !pending.hunks_applied);

    // The other file may have the same IDs. Only the targeted file determines completion.
    // 其他文件可能有相同编号，只有目标文件决定撤销是否已完成。
    files[1].undone = {1};
    check(!archive.recovered_undo(progress).hunks_applied);
    files[1].undone = {1, 2, 3};
    check(archive.recovered_undo(progress).hunks_applied);
    files.pop_back();
    const auto removed = archive.recovered_undo(progress);
    check(removed.remaining == 1 && removed.hunks_applied);
    archive.turns.erase(archive.turns.begin());
    const auto done = archive.recovered_undo(progress);
    check(done.remaining == 0 && done.hunks_applied);
    const auto whole = archive.recovered_undo({.checkpoint = 8, .total = 1});
    check(!whole.selective && !whole.hunks_applied && whole.remaining == 1);

    const auto intent_rm = UndoIntent::parse("remove");
    check(intent_rm.kind == UndoIntent::Kind::Remove && intent_rm.format() == "remove");
    const auto intent_rs = UndoIntent::parse("restore:tok1");
    check(intent_rs.kind == UndoIntent::Kind::Restore && intent_rs.token == "tok1" && intent_rs.format() == "restore:tok1");
    const auto intent_hk = UndoIntent::parse("hunks:tok2");
    check(intent_hk.kind == UndoIntent::Kind::PatchHunks && intent_hk.token == "tok2" && intent_hk.format() == "hunks:tok2");
    check(UndoIntent::parse("").empty());
    mint::test::expect_error([] { static_cast<void>(UndoIntent::parse("restore:")); });
    mint::test::expect_error([] { static_cast<void>(UndoIntent::parse("bogus")); });

    const auto rc_done = UndoReceipt::parse("restored:v1");
    check(rc_done.kind == UndoReceipt::Kind::Restored && rc_done.version == "v1" && rc_done.format() == "restored:v1");
    const auto rc_hk = UndoReceipt::parse("hunks-done:v2");
    check(rc_hk.kind == UndoReceipt::Kind::PatchedHunks && rc_hk.version == "v2" && rc_hk.format() == "hunks-done:v2");
    check(UndoReceipt::parse("removed").format() == "removed");
    check(UndoReceipt::parse("skipped").format() == "skipped");
    check(UndoReceipt::parse("unverified").format() == "unverified");
    mint::test::expect_error([] { static_cast<void>(UndoReceipt::parse("hunks-done:")); });
    mint::test::expect_error([] { static_cast<void>(UndoReceipt::parse("unknown")); });
}

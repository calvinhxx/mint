#include "session/model_preferences.h"
#include "session/prompt_history.h"
#include "session/session_store.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

namespace {
using mint::test::check;
using mint::test::expect_error;

void task_leases() {
    const mint::test::TempDir project("task-lease");
    const mint::test::EnvVar mint_home("MINT_HOME", project.path / "state");
    const mint::SessionStore store(project.path, "local");
    const mint::SessionStore peer(project.path, "local");
    const mint::SessionStore offline(project.path, "");
    auto state = store.open("work", true);
    const auto stale = peer.open("work", true);
    mint::PausedTask task;
    task.question = "Investigate";
    task.durable = true;
    state.session.pause(task);
    {
        const auto lease = store.acquire_task(state);
        check(lease != nullptr);
        check(expect_error([&] { peer.acquire_task(stale); }).find("active") != std::string::npos);
        store.save_progress(state);
        // A fresh reader sees the same revision but cannot restart the live task or delete its index.
        // 即使另一读取者拿到最新版本，也不能重启正在执行的任务或删除其索引。
        auto live = peer.open("work");
        check(live.revision == state.revision);
        check(expect_error([&] { peer.acquire_task(live); }).find("active") != std::string::npos);
        check(expect_error([&] { peer.remove("work"); }).find("active") != std::string::npos);
        check(offline.inspect("work").revision == state.revision);
        const auto other = peer.acquire_task(peer.open("other", true));
        store.save_progress(state);
        check(other && offline.inspect("work").revision == 2);
    }
    // A failed revision check must release its lease so a fresh snapshot can take over.
    // 版本复核失败后必须释放任务锁，让最新快照接管执行。
    check(expect_error([&] { peer.acquire_task(stale); }).find("changed") != std::string::npos);
    auto inspected = offline.inspect("work");
    expect_error([&] { store.acquire_task(inspected); });
    auto lease = peer.acquire_task(peer.open("work"));
    check(lease != nullptr);
    lease.reset();
    check(peer.remove("work"));
}

void durable_tasks() {
    namespace fs = std::filesystem;
    const mint::test::TempDir project("durable");
    const auto home = project.path / "state";
    const mint::test::EnvVar mint_home("MINT_HOME", home);
    const mint::SessionStore store(project.path, "local");
    const mint::SessionStore offline(project.path, "");
    expect_error([&] { offline.inspect("missing"); });
    check(!fs::exists(home));
    auto state = store.open("work", true);
    expect_error([&] { store.save_progress(state); });
    mint::PausedTask task;
    task.question = "Review the implementation";
    state.session.pause(task);
    expect_error([&] { store.save_progress(state); });
    store.save(state, state.name);
    auto old = store.open(state.name);
    check(old.revision == 1 && !old.session.paused()->durable && old.session.paused()->workers.empty());

    task.durable = true;
    state.session.pause(task);
    store.save_progress(state);
    auto stale = store.open(state.name);
    check(stale.revision == 2 && stale.session.paused()->durable && stale.session.paused()->workers.empty());
    state.session.remember("plan this", "proposal");
    state.session.await_approval(true);
    task.proposal = state.session.proposal_key(0);
    task.workers = {{"review", "审阅实现", "completed", "Reviewed.\n", {}, 1, 2, 3},
                    {"followup", "Check tests", "running", "", {"review"}, 2, 1, 0}};
    task.actions = {123, 456};
    state.session.pause(task);
    store.save_progress(state);
    check(state.revision == 3 && state.session.awaiting_approval());
    expect_error([&] { store.save_progress(stale); });
    auto restored = store.open(state.name);
    auto undoing = restored;
    undoing.undo.emplace();
    expect_error([&] { store.save_progress(undoing); });
    check(!restored.session.awaiting_approval() && restored.session.paused()->proposal == task.proposal);
    check(restored.session.paused()->workers == task.workers && restored.session.paused()->actions == task.actions);
    auto later = restored;
    later.session.remember("new question", "another proposal");
    later.session.await_approval(true);
    store.save(later, "later");
    check(store.open("later").session.awaiting_approval());
    check(store.remove("later"));
    expect_error([&] { offline.open(state.name); });
    auto inspected = offline.inspect(state.name);
    check(inspected.revision == 3 && inspected.session.paused()->workers == task.workers);
    expect_error([&] { offline.save(inspected, "copy"); });
    expect_error([&] { store.save_progress(inspected); });
    expect_error([&] { store.edit_journal(inspected); });
    expect_error([&] { store.checkpoint_update(inspected, "copy"); });

    // Reject invalid progress before publishing, as well as invalid snapshots read from disk.
    // 发布前拒绝无效进度，读取磁盘上的无效快照时也必须拒绝。
    auto bad = restored;
    task.plan_only = true;
    bad.session.pause(task);
    expect_error([&] { store.save_progress(bad); });
    task.plan_only = false;
    task.workers.front().report.clear();
    bad.session.pause(task);
    expect_error([&] { store.save_progress(bad); });
    store.check_current(restored);
    fs::path index;
    for (const auto& entry : fs::recursive_directory_iterator(home))
        if (entry.path().extension() == ".json") index = entry.path();
    const auto bytes = mint::test::read_bytes(index);
    const auto corrupt = [&](std::string_view before, std::string_view after) {
        auto broken = bytes;
        const auto pos = broken.find(before);
        check(pos != broken.npos);
        broken.replace(pos, before.size(), after);
        mint::test::write_file(index, broken);
        expect_error([&] { store.open("work"); });
    };
    corrupt(R"("durable":true)", R"("durable":false)");
    corrupt(R"("durable":true)", R"("durable":false,"durable":true)");
    corrupt(R"("attempts":1)", R"("attempts":0,"attempts":1)");
    corrupt(R"("workers":)", R"("unknown":)");
    corrupt(R"("status":"completed")", R"("status":"failed")");
    corrupt(R"("attempts":1)", R"("attempts":-1)");
    corrupt(R"("calls":3)", R"("calls":18446744073709551615)");
    corrupt(R"("profile_key":0)", R"("profile_key":-1)");
    corrupt(R"("profile_key":0)", R"("profile_key":42)");
    corrupt(R"("agent":"")", R"("agent":"bad name")");
    corrupt(R"("requests":2)", R"("requests":2,"extra":1)");
    corrupt(R"("depends_on":["review"])", R"("depends_on":["followup"])");
    corrupt(R"("depends_on":["review"])", R"("depends_on":[false])");
    mint::test::write_file(index, bytes);

    // Saving a running task must preserve both the archive and an in-flight journal generation.
    // 保存运行中任务时，必须同时保留已有存档和进行中的日志版本。
    store.checkpoint_update(restored, "work")->publish({2, {{1, 0, {{"note", true, "", "v1", "id"}}}}});
    auto journal = store.edit_journal(restored);
    journal->prepare({"note", false, "v1", "v2", "staged"}, 0, 1);
    auto before = store.open("work");
    store.save_progress(restored);
    expect_error([&] { store.save_progress(before); });
    check(offline.inspect("work").has_interrupted_edits());
    check(store.load_checkpoints(restored).turns.front().files.front().after == "v1");
    journal->applied("version");
    store.save_progress(restored);
    journal.reset();
    auto current = store.open("work");
    const auto turn = store.load_interrupted(current);
    check(turn.applied.size() == 1 && turn.applied.front().after == "v2" && turn.commands == 1);
    check(current.session.paused()->workers == restored.session.paused()->workers);
    store.checkpoint_update(current, "work")->publish({2, {}});
    current.session.discard_pause();
    store.save(current, "work");
    check(!store.open("work").session.paused());
}

void model_efforts(const std::filesystem::path& home) {
    using mint::load_model_effort;
    using mint::remember_model_effort;
    const auto file = home / "model-efforts.json";
    const auto contents = [&] {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    check(!load_model_effort("openai", "A"));
    check(!std::filesystem::exists(file));
    remember_model_effort("openai", "A", "high");
    remember_model_effort("google", "A", "low");
    remember_model_effort("openai", "a", "off");
    remember_model_effort("compat", "local:latest", "medium");
    check(load_model_effort("openai", "A") == "high");
    remember_model_effort("openai", "A", "default");
    check(load_model_effort("openai", "A") == "default");
    check(load_model_effort("openai", "a") == "off");
    check(load_model_effort("google", "A") == "low");
    check(load_model_effort("compat", "local:latest") == "medium");
    check(!load_model_effort("compat:local", "latest"));
    expect_error([&] { remember_model_effort("google", "", "low"); });
    expect_error([&] { remember_model_effort("compat:local", "latest", "high"); });
    expect_error([&] { remember_model_effort("openai", "A", "invalid"); });
    check(load_model_effort("openai", "A") == "default");

    // Re-selecting the same value preserves the file. Invalid input must not be overwritten.
    // 再次选择相同值时保留原文件，文件无效时也不得覆盖。
    const std::string original = R"({ "openai:A" : "high" })";
    std::ofstream(file, std::ios::binary) << original;
    remember_model_effort("openai", "A", "high");
    check(contents() == original);
    for (const auto* invalid : {"{", "[]", R"({"openai:A":"future"})", R"({"openai:A":true})",
                                R"({"openai:A":"high","openai:A":"low"})", R"({"openai:A":{"extra":0}})",
                                R"({"openai:A":"high","unqualified":"low"})"}) {
        std::ofstream(file, std::ios::binary) << invalid;
        check(!load_model_effort("openai", "A"));
        expect_error([&] { remember_model_effort("google", "B", "low"); });
        check(contents() == invalid);
    }
#ifndef _WIN32
    const auto target = home / "effort-target";
    std::ofstream(target, std::ios::binary) << original;
    std::filesystem::remove(file);
    std::filesystem::create_symlink(target, file);
    check(!load_model_effort("openai", "A"));
    expect_error([&] { remember_model_effort("openai", "A", "low"); });
    check(std::filesystem::is_symlink(file) && contents() == original);
#endif
}

void earlier_undo(const mint::SessionStore& store) {
    using mint::UndoIntent;
    using mint::UndoProgress;
    using mint::UndoReceipt;
    const UndoIntent rm{UndoIntent::Kind::Remove};
    const UndoReceipt removed{UndoReceipt::Kind::Removed};
    const mint::CheckpointArchive groups{5, {
        {1, 0, {{"shared", true, "", "one", "a"}, {"safe", true, "", "two", "b"}}},
        {3, 0, {{"shared", false, "one", "three", "c", true}}},
        {4, 0, {{"another", true, "", "four", "d"}, {"latest", true, "", "five", "e"}}}
    }};
    auto state = store.open("earlier", true);
    store.checkpoint_update(state, state.name)->publish(groups);
    const auto update = store.checkpoint_update(state, state.name);
    const auto revision = state.revision;
    // IDs can have gaps. An old record with a changed ID must not target a same-sized earlier group.
    // 编号可能不连续。仅改动旧日志中的编号，不能将其指向文件数量相同的较早检查点。
    expect_error([&] { update->record({1, 2, {}, rm}); });
    expect_error([&] { update->record({1, 2, {}, rm, {1}, 1}); });
    expect_error([&] { update->record({4, 2, {}, rm, {1}, 2}); });
    expect_error([&] { update->record({1, 2, {}, rm, {0}, 2}); });
    check(state.revision == revision && !state.undo);
    update->record({1, 2, {}, rm, {1}, 2});
    expect_error([&] { update->record({1, 2, {removed}, {}, {1}, 1}); });
    update->record({1, 2, {removed}, {}, {1}, 2});
    // A valid first operation cannot authorize a second operation on a path held by #3.
    // 首项合法并不代表下一项可以操作仍由检查点 #3 占用的路径。
    expect_error([&] { update->record({1, 2, {removed}, rm, {1, 0}, 2}); });
    const auto saved = store.open(state.name);
    check(saved.undo == state.undo && saved.undo->newer == 2 && saved.revision == revision + 2);
    expect_error([&] { UndoProgress{1, 2, {removed, removed}, {}, {1, 0}, 2}.validate_against(groups.undo_target(2)); });
}

void checkpoints(const mint::SessionStore& store, const std::filesystem::path& home) {
    namespace fs = std::filesystem;
    const auto archives = [&] {
        std::vector<fs::path> paths;
        for (const auto& entry : fs::recursive_directory_iterator(home))
            if (entry.path().extension() == ".checkpoints") paths.push_back(entry.path());
        return paths;
    };
    auto state = store.open("files", true);
    state.session.remember("edit this", "updated");
    state.session.link_checkpoint(1);
    state.session.remember("follow up", "explained");
    const mint::CheckpointArchive first{2, {{1, 0, {{"note", false, "private", "new", "saved", false}}}}};
    store.checkpoint_update(state, state.name)->publish(first);
    check(state.revision == 1 && archives().size() == 1 && state.has_checkpoints());
    const auto original = archives().front();
    const auto old = store.open(state.name);
    check(old.session.checkpoint(0) == 1 && old.session.checkpoint(1) == 0);
    check(store.load_checkpoints(old).turns.at(0).files.at(0).before == "private");
    store.save(state, state.name);
    check(state.has_checkpoints() && old.has_checkpoints() && archives().front() == original);
    auto stale = old;
    expect_error([&] { store.checkpoint_update(stale, stale.name); });

    // A failed JSON publication must leave the original generation intact.
    // 聊天 JSON 发布失败时，原有检查点必须保持完整。
    auto too_big = state;
    too_big.session.remember("extra", std::string(4 * 1024 * 1024, 's'));
    expect_error([&] { store.checkpoint_update(too_big, too_big.name)->publish({3, {}}); });
    check(archives().size() == 1 && archives().front() == original);
    store.check_current(state);
    check(store.load_checkpoints(state).next_id == 2);

    // Saving a copy must isolate subsequent undos and reject an archive from another name.
    // 另存会话后撤销互不影响，也不能加载其他会话的同名文件快照。
    auto copy = state;
    store.save(copy, "copy");
    const auto paths = archives();
    check(paths.size() == 2 && copy.has_checkpoints() && state.has_checkpoints());
    const auto other = paths[0] == original ? paths[1] : paths[0];
    check(store.load_checkpoints(copy).next_id == 2);
    // A copied snapshot keeps the link to its own archive after rewinding a later exchange.
    // 会话副本回退后续轮次时，保留指向自身存档的检查点关联。
    copy.session.rewind(1);
    store.save(copy, "copy");
    check(store.open("copy").session.checkpoint(0) == 1);
    check(store.open("files").session.history().size() == 4);
    fs::copy_file(original, other, fs::copy_options::overwrite_existing);
    expect_error([&] { store.load_checkpoints(copy); });
    store.checkpoint_update(state, state.name)->publish({2, {}});
    check(!fs::exists(original) && store.load_checkpoints(state).turns.empty());
    check(fs::exists(other));

    // Leave unrelated data at a superseded path untouched.
    // 已过期的存档路径上若出现其他内容，清理时必须保留。
    std::ofstream(other, std::ios::binary) << "unrelated data";
    expect_error([&] { store.load_checkpoints(copy); });
    store.checkpoint_update(copy, copy.name)->publish(first);
    std::ifstream preserved(other, std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(preserved), {}) == "unrelated data");

    // Reject skipped operations, mixed journals and out-of-order receipts without advancing the revision.
    // 拒绝跳步、混入编辑日志或乱序回执，且不改变会话版本。
    auto undo = store.open("undo", true);
    const mint::CheckpointArchive created{2, {{1, 0, {{"new", true, "", "new", "id", false}}}}};
    const auto existing = archives();
    store.checkpoint_update(undo, undo.name)->publish(created);
    fs::path replaced;
    for (const auto& path : archives())
        if (std::ranges::find(existing, path) == existing.end()) replaced = path;
    check(!replaced.empty());
    const mint::UndoIntent rm{mint::UndoIntent::Kind::Remove};
    const mint::UndoReceipt removed{mint::UndoReceipt::Kind::Removed};
    const mint::UndoReceipt skipped{mint::UndoReceipt::Kind::Skipped};
    const auto original_revision = undo.revision;
    {
        const auto pending = store.checkpoint_update(undo, undo.name);
        const auto before = archives();
        pending->record({1, 1, {}, rm});
        check(pending->abandon_intent() && !undo.undo && archives() == before && !store.open("undo").undo);
    }
    check(undo.revision == original_revision + 2);
    {
        const auto skip = store.checkpoint_update(undo, undo.name);
        const auto before = archives();
        skip->record({1, 1, {}, rm, {0}});
        skip->record({1, 1, {skipped}, {}, {0}});
        check(skip->abandon_intent() && !undo.undo && archives() == before);
    }
    const auto after_cancel = undo.revision;
    const auto update = store.checkpoint_update(undo, undo.name);
    expect_error([&] { update->record({1, 1, {removed}, {}}); });
    expect_error([&] { update->record({1, 1, {}, {mint::UndoIntent::Kind::Restore, "unexpected"}}); });
    check(undo.revision == after_cancel && !undo.undo);
    update->record({1, 1, {}, rm});
    expect_error([&] { store.edit_journal(undo); });
    expect_error([&] { store.save(undo, "copy-while-undoing"); });
    expect_error([&] { update->record({1, 1, {}, rm}); });
    expect_error([&] { update->record({1, 1, {removed}, {}, {0}}); });
    expect_error([&] { update->record({1, 1, {{mint::UndoReceipt::Kind::Restored, "unexpected"}}, {}}); });
    check(undo.revision == after_cancel + 1 && store.open("undo").undo == undo.undo);
    update->record({1, 1, {removed}, {}});
    expect_error([&] { update->record({1, 1, {removed}, {}}); });
    check(undo.revision == after_cancel + 2);
    // Never clean up a replacement that appeared after the original archive was verified.
    // 旧存档通过校验后若被替换，不能清理后来放入的文件。
    fs::remove(replaced);
    std::ofstream(replaced, std::ios::binary) << "keep this";
    update->publish({2, {}});
    check(fs::file_size(replaced) == 9);
    check(!store.open("undo").undo);

    // The selection cannot change a previously journaled index or add the same path twice.
    // 不允许更改已登记的文件下标或重复选择同一路径。
    const mint::UndoProgress first_done{2, 4, {removed}, {}, {2}};
    const mint::UndoProgress second_pending{2, 4, {removed}, rm, {2, 0}};
    second_pending.validate_next(&first_done);
    expect_error([&] { mint::UndoProgress{2, 4, {removed}, rm, {3, 0}}.validate_next(&first_done); });
    expect_error([&] { mint::UndoProgress{2, 4, {removed}, rm, {2, 2}}.validate_next(&first_done); });
    expect_error([&] { mint::UndoProgress{2, 4, {removed}, rm}.validate_next(&first_done); });
    expect_error([&] { mint::UndoProgress{2, 4, {removed, removed}, {}, {2, 1}}.validate_next(&second_pending); });
}
} // namespace（匿名命名空间）

int main() {
    task_leases();
    durable_tasks();
    const mint::test::TempDir temp("session-store");
    // Keep the file store entirely inside this test process's temporary home.
    // 文件存储仅使用当前测试进程的临时目录。
    const auto home = temp.path / "state";
    const mint::test::EnvVar mint_home("MINT_HOME", home);
    model_efforts(home);
    const mint::SessionStore store(temp.path, "local/");
    checkpoints(store, home);
    earlier_undo(store);
    auto named = store.open("fixed-id", true);
    named.session.remember("question", "answer");
    named.title = "修复链接与缓存";
    store.save(named, named.name);
    const auto titled = store.open(named.name);
    check(titled.name == "fixed-id" && titled.title == named.title && titled.revision == 1);
    const auto choices = store.recent_entries();
    check(std::ranges::find(choices, std::pair{named.name, named.title}) != choices.end());
    check(store.recent_entries(0).empty() && store.recent(1).at(0) == store.recent_entries(1).at(0).first);
    check(store.list().find("title=" + named.title) != std::string::npos);
    check(mint::SessionStore(temp.path, "other").recent_entries().empty());
    for (const auto& bad : std::vector<std::string>{" ", "\n", "a\tb", "\x1b", "\xff", std::string(161, 'x')}) {
        named.title = bad;
        expect_error([&] { store.save(named, named.name); });
        check(store.open(named.name).title == titled.title && named.revision == 1);
    }
    named.title.clear();
    store.save(named, named.name);
    check(store.open(named.name).title.empty());
    check(store.remove(named.name));
    auto fences = store.open("fences", true);
    fences.session.remember("~~~\ncode\n~~~", "~~~\ncode\n~~~");
    fences.session.remember("next", "latest");
    fences.session.archive(1);
    check(fences.session.summary().empty());
    store.save(fences, "fences");
    check(store.open("fences").session.summary().exchanges() == 1);
    auto state = store.open("review", true);
    check(state.revision == 0);
    expect_error([&] { store.save(state, "review"); });
    state.session.remember("question", "answer");
    store.save(state, "review");
    auto stale = mint::SessionStore(temp.path, "local").open("review");
    check(stale.revision == 1 && stale.session.history().size() == 2 && stale.session.summary().empty());
    state.session.remember("follow up", "updated");
    store.save(state, "review");
    check(state.revision == 2);
    expect_error([&] { store.check_current(stale); });
    expect_error([&] { store.save(stale, "review"); });
    expect_error([&] { mint::SessionStore(temp.path, "other").open("review"); });
    check(store.open("review").session.history().back().content == "updated");

    // Reloading a summary must neither lose attribution nor count the recent exchanges twice.
    // 恢复摘要时保留摘录来源，避免把近期问答重复计入摘要。
    auto rolling = store.open("rolling", true);
    rolling.session.remember("约束：禁止修改 src/main.cpp。", "决定：只调整会话加载器。");
    for (std::size_t i = 0; i < 15; ++i)
        rolling.session.remember("Question " + std::to_string(i), "Answer " + std::to_string(i));
    rolling.session.archive(1);
    store.save(rolling, "rolling");
    auto resumed = store.open("rolling");
    const auto& entries = rolling.session.summary().entries();
    const auto& restored = resumed.session.summary().entries();
    check(!entries.empty() && entries.size() == restored.size());
    check(resumed.session.summary().exchanges() == 1);
    check(resumed.session.summary().semantic().empty() && !resumed.session.summary().semantic_through());
    check(resumed.session.history().size() == 30);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        check(entries[i].exchange == restored[i].exchange && entries[i].user == restored[i].user &&
              entries[i].text == restored[i].text);
    }
    const std::string memo = "不要修改 src/main.cpp。\nKeep the \"loader\" isolated.";
    auto annotated = resumed.session.summary();
    annotated.set_semantic(memo, 1);
    resumed.session.set_summary(std::move(annotated));
    resumed.session.remember("Follow up", "Done");
    resumed.session.archive(1);
    store.save(resumed, "rolling");
    const auto loaded = store.open("rolling").session.summary();
    check(loaded.exchanges() == 2 && loaded.semantic_through() == 1 && loaded.semantic() == memo);
    check(loaded.render() == resumed.session.summary().render());

    // Fenced content can leave the extractor with no lines, while the model still has a valid note.
    // 代码块可能没有可摘录的行，模型仍可提供有效摘要。
    resumed.session.set_summary(mint::ConversationSummary::restore(2, {}, memo, 2));
    store.save(resumed, "rolling");
    const auto generated = store.open("rolling").session.summary();
    check(!generated.empty() && generated.entries().empty() && generated.semantic() == memo);
    check(generated.semantic_through() == 2);
    resumed.session.set_summary({});
    store.save(resumed, "rolling");
    auto cleared = store.open("rolling");
    check(cleared.session.summary().empty() && cleared.session.history().back().content == "Done");

    // Provenance (forked_from) and safe session removal including linked checkpoint archive.
    // 来源信息（forked_from）及包含关联检查点存档的安全删除。
    auto branch = store.open("branch", true);
    branch.session.remember("forked q", "forked a");
    branch.forked_from = "rolling@r4";
    store.checkpoint_update(branch, "branch")->publish({2, {{1, 0, {{"f", true, "", "x", "id", false}}}}});
    const auto reloaded = store.open("branch");
    check(reloaded.forked_from == "rolling@r4");

    // Verify persistent prompt history escapes multiline text, filters secrets, and ignores symlinks.
    // 验证持久化提示历史可转义多行文本、过滤敏感内容并拒绝符号链接。
    mint::save_prompt_history({"first line\nsecond line", "OPENAI_API_KEY=secret", "sk-12345", "/exit", "final\\path"});
    const auto hist = mint::load_prompt_history();
    check(hist.size() == 2 && hist[0] == "first line\nsecond line" && hist[1] == "final\\path");
#ifndef _WIN32
    const auto hist_file = home / "history";
    std::filesystem::remove(hist_file);
    std::filesystem::create_symlink(home / "target", hist_file);
    check(mint::load_prompt_history().empty());
    mint::save_prompt_history({"blocked"});
    check(!std::filesystem::exists(home / "target"));
#endif
    check(store.list().find("forked_from=rolling@r4") != std::string::npos);
    check(store.remove("branch"));
    check(!store.remove("branch"));
    expect_error([&] { store.open("branch"); });

    // Removing a session owned by another endpoint must also delete its checkpoint archive.
    // 删除属于其他端点的会话时，必须一并清理其关联的检查点存档。
    auto foreign = mint::SessionStore(temp.path, "other-endpoint");
    auto foreign_state = foreign.open("foreign-cp", true);
    foreign_state.session.remember("q", "a");
    foreign.checkpoint_update(foreign_state, "foreign-cp")->publish({2, {{1, 0, {{"f", true, "", "x", "id", false}}}}});
    std::size_t archives_before = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(home / "sessions")) {
        if (entry.path().extension() == ".checkpoints") ++archives_before;
    }
    check(archives_before >= 1);
    check(store.remove("foreign-cp"));
    std::size_t archives_after = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(home / "sessions")) {
        if (entry.path().extension() == ".checkpoints") ++archives_after;
    }
    check(archives_after + 1 == archives_before);
}

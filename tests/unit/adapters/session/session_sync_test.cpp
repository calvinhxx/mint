#include "platform/publication.h"
#include "runtime/agent_runtime.h"
#include "session/session_store.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#ifndef _WIN32
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace mint;
namespace fs = std::filesystem;

using mint::test::check;

struct Offline final : Provider {
    Offline() : Provider({"local", "local", {}}) {}
    std::string_view protocol() const override { return "local"; }
    void preflight() const override {}
    ContextReport take_context() override { return {}; }
    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        budget.reserve(100);
        budget.settle({100, 0, 10}, true);
        if (!turn.steps.empty()) return {"unexpected follow-up", {}, {}};
        return {"", {{"first", "edit", {}}, {"second", "edit", {}}}, {}};
    }
};

int fail_on = 0;
std::string linked;
bool temporary_present = false;

void progress_failure() {
    test::TempDir dir("progress-sync");
    const test::EnvVar mint_home("MINT_HOME", dir.path / "state");
    const SessionStore store(dir.path, "local");
    auto state = store.open("work", true);
    PausedTask task;
    task.question = "Resume investigation";
    task.durable = true;
    state.session.pause(task);
    store.save_progress(state);
    const auto initial = state.revision;
    task.workers = {{"review", "Inspect project", "completed", "Reviewed", {}, 1, 1, 1}};
    state.session.pause(task);
    // A failed directory sync after rename leaves the new generation visible. Do not continue on it.
    // 重命名后目录同步失败时，新版本已经可见，但不能直接在此版本上继续执行。
    fail_on = 1;
    test::expect_error([&] { store.save_progress(state); });
    check(!fail_on && state.requires_resume && state.revision == initial + 1);
    test::expect_error([&] { store.save_progress(state); });
    auto fresh = store.open("work");
    check(fresh.revision == state.revision && fresh.session.paused()->workers == task.workers);
    store.save_progress(fresh);
    check(!fresh.requires_resume && fresh.revision == initial + 2);
}

void edit_failure(int step, bool multi = false) {
    test::TempDir dir("edit-sync");
    const test::EnvVar mint_home("MINT_HOME", dir.path / "state");
    const auto path = dir.path / "note";
    std::ofstream(path) << "old\n";
    Workspace workspace(dir.path);
    const auto history = workspace.enable_checkpoints();
    auto store = std::make_unique<SessionStore>(dir.path, "local");
    const auto* disk = store.get();
    ToolRegistry tools;
    int attempts = 0;
    tools.add_write({"edit", "Edit", {}}, [&](const auto&, const auto& cancelled) {
        ++attempts;
        const auto yes = [](std::string_view) { return true; };
        if (multi) return workspace.apply_edits({"note", {{"old", "new"}}}, yes, cancelled);
        return workspace.apply({"note", "old", "new"}, yes, cancelled);
    });
    AgentRuntime runtime(std::move(tools), ModelRouter(std::make_unique<Offline>(), nullptr, {}, 8192), {},
                         std::move(store), {}, {}, history);
    runtime.open("work", true);
    // Fail the session index before or after the edit, or the workspace sync in between.
    // 模拟编辑前后会话索引同步失败，或两者之间工作区同步失败。
    fail_on = step;
    bool tool_uncertain = false;
    const auto result = runtime.ask("edit", {}, {.tool_finished = [&](auto, const auto&, const ToolResult& tool) {
        tool_uncertain = tool.failed && tool.publication_uncertain;
    }});
    check(result.status == TurnStatus::Failed && result.session == "work");
    check(!fail_on && attempts == 1 && runtime.run_usage().budget.requests == 1);
    const auto fresh = disk->open("work");
    if (step == 3) {
        check(tool_uncertain && result.publication_uncertain && !result.requires_resume);
        check(result.saved_revision == fresh.revision && result.checkpoint_id == 1);
        check(!runtime.open("work") && !history->empty());
    } else {
        check(result.requires_resume && runtime.state().requires_resume && !result.saved_revision);
        check(fresh.revision == runtime.state().revision && fresh.has_interrupted_edits());
        check(runtime.open("work") && history->empty() == (step == 2));
    }
    std::string text;
    std::getline(std::ifstream(path), text);
    check(text == (step == 2 ? "old" : "new"));
}

void failure(bool hunk, int step) {
    test::TempDir dir("session-sync");
    const test::EnvVar mint_home("MINT_HOME", dir.path / "state");
    const auto path = dir.path / "note";
    std::ofstream(path) << "old\n";
    Workspace workspace(dir.path);
    const auto history = workspace.enable_checkpoints();
    const auto yes = [](std::string_view) { return true; };
    history->begin_turn();
    workspace.apply({"note", "old", "new"}, yes);
    history->finish_turn();
    auto store = std::make_unique<SessionStore>(dir.path, "local");
    const auto* disk = store.get();
    AgentRuntime runtime({}, ModelRouter(std::make_unique<Offline>(), nullptr, {}, 8192), {},
                         std::move(store), {}, {}, history);
    runtime.save("work");

    // Directory sync order is intent, workspace, receipt, archive, session index.
    // 目录同步顺序依次为撤销意图、工作区、回执、存档、会话索引。
    fail_on = step;
    UndoOptions options{{"note"}};
    if (hunk) options.hunks.emplace();
    const auto report = runtime.undo(0, yes, {}, options);
    const auto fresh = disk->open("work");
    check(!fail_on && runtime.state().requires_resume && report.find("/resume work") != report.npos);
    check(runtime.state().revision == fresh.revision && runtime.state().undo == fresh.undo);
    check(fresh.undo.has_value() == (step != 5));
    check(runtime.ask("blocked").status == TurnStatus::Failed && !runtime.run_usage().budget.requests);
    check(runtime.state().requires_resume && runtime.state().name == "work");
    const auto read = [&] { std::string text; std::getline(std::ifstream(path), text); return text; };
    check(read() == (step == 1 ? "new" : "old"));
    std::ofstream(path) << "user\n";
    check(runtime.open("work") == (step != 5));
    check(!runtime.state().requires_resume && !runtime.state().undo);
    check(history->empty() == (step != 1) && read() == "user");
    check(!temporary_present);
}

} // namespace（匿名命名空间）

// Link this executable against a deterministic POSIX publication backend, leaving production unchanged.
// 此测试程序链接可控的 POSIX 发布后端，生产实现保持不变。
namespace mint::platform {
Publication publish_exclusive(int fd, const char* temporary, const char* target) noexcept {
    if (::linkat(fd, temporary, fd, target, 0)) return Publication::Failed;
    linked = temporary;
    return Publication::Linked;
}

bool sync_descriptor(int fd) noexcept {
    struct stat st{};
    if (::fstat(fd, &st)) return false;
    if (S_ISDIR(st.st_mode)) {
        if (!linked.empty()) {
            if (::fstatat(fd, linked.c_str(), &st, 0) == 0) temporary_present = true;
            linked.clear();
        }
        if (fail_on && !--fail_on) return false;
    }
    return ::fsync(fd) == 0;
}
} // namespace mint::platform（命名空间结束）

int main() {
    progress_failure();
    edit_failure(2);
    edit_failure(3);
    edit_failure(3, true);
    edit_failure(4);
    for (bool hunk : {true, false})
        for (int step : {1, 3, 5}) failure(hunk, step);
}
#else
// Deterministic sync failure injection overrides POSIX publish_exclusive/sync_descriptor.
// 确定性同步失败注入会重写 POSIX 专属的 publish_exclusive/sync_descriptor。
int main() { return 0; }
#endif

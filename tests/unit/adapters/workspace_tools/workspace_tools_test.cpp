#include "core/cancellation.h"
#include "workspace_tools/workspace_tools.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#if __has_include("agent/agent.h") || __has_include("runtime/agent_runtime.h")
#error "Workspace tools must be usable without the agent loop"
#endif

#include <array>
#include <chrono>
#include <future>
#include <thread>
#include <set>
#include <stdexcept>
#include <string>

int main() {
    using namespace mint;
    using mint::test::check;

    // Every server gets exactly one slot. Failures propagate after all started callbacks return.
    // 每个服务仅初始化一次，错误在所有已启动的回调结束后传播。
    std::array<int, ToolRegistry::parallel_limit * 2 + 1> calls{};
    initialize_tool_servers(calls.size(), {}, [&](std::size_t i, const auto&) { ++calls.at(i); });
    for (const auto count : calls) check(count == 1);
    std::promise<void> started;
    auto ready = started.get_future();
    bool stopped = false;
    const auto failure = test::expect_error([&] {
        initialize_tool_servers(2, {}, [&](std::size_t i, const auto& cancel) {
            if (!i) {
                check(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
                throw std::runtime_error("connection refused");
            }
            started.set_value();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!cancel() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            stopped = cancel();
        });
    });
    check(failure == "connection refused" && stopped);

    const mint::test::TempDir temp("workspace-tools");
    const auto tools = workspace_tools(Workspace(temp.path));
    std::set<std::string> names;
    for (const auto& tool : tools.describe()) {
        check(tool.access == ToolAccess::ReadOnly && tool.reusable && tool.parallel && tool.delegatable);
        names.insert(tool.name);
    }
    check(names == std::set<std::string>{"list_files", "find_files", "read_file", "search"});
    check(tools.execute({"id", "create_file", {{"path", "new"}, {"content", "no"}}}).failed);
    check(!std::filesystem::exists(temp.path / "new"));
    Workspace workspace(temp.path);
    const auto approve = [](std::string_view) { return true; };
    const auto unavailable = [&](WorkspaceApprovals grants) {
        test::expect_error([&] { workspace_instructions(grants); });
        test::expect_error([&] { workspace_tools(workspace, grants); });
    };
    const auto available = Workspace::capabilities();
    if (!available.shell) unavailable({{}, approve});
    if (!available.edit) unavailable({approve, {}});
    else {
        bool asked = false;
        WorkspaceApprovals refuse;
        refuse.edit = [&](const EditApproval& request) {
            check(request.create && request.path == "中文 空格.txt" && request.preview.find("+draft") != request.preview.npos);
            asked = true;
            return false;
        };
        const auto denied = workspace_tools(workspace, refuse).execute(
            {"deny", "create_file", {{"path", "中文 空格.txt"}, {"content", "draft"}}});
        check(asked && denied.failed && !std::filesystem::exists(temp.path / u8"中文 空格.txt"));

        // Older copies held by registered tools must see activation on the original workspace.
        // 在原始工作区启用检查点后，已注册工具持有的旧副本也必须可见。
        const auto writers = workspace_tools(workspace, {approve, {}});
        const auto history = workspace.enable_checkpoints();
        history->begin_turn();
        check(!writers.execute({"write", "create_file", {{"path", "late"}, {"content", "ok"}}}).failed);
        history->finish_turn();
        check(history->diff().find("+ok") != std::string::npos);
        history->undo(0, approve);
        check(!std::filesystem::exists(temp.path / "late"));

        // Post-edit hook appends diagnostics and swallows non-cancel errors.
        // 编辑后钩子附加诊断信息并吞掉非取消异常。
        WorkspaceApprovals with_diag;
        with_diag.edit = approve;
        with_diag.after_edit = [](std::string_view rel, const std::function<bool()>&) {
            return std::string("[LSP diagnostics]\n1:1 [error] bad " + std::string(rel) + "\n");
        };
        const auto diag_tools = workspace_tools(workspace, with_diag);
        history->begin_turn();
        const auto created = diag_tools.execute({"c1", "create_file", {{"path", "diag.txt"}, {"content", "hi\n"}}});
        check(!created.failed && created.output.find("[LSP diagnostics]") != std::string::npos &&
              created.output.find("bad diag.txt") != std::string::npos);
        with_diag.after_edit = [](std::string_view, const std::function<bool()>&) -> std::string {
            throw std::runtime_error("lsp crashed");
        };
        const auto resilient_tools = workspace_tools(workspace, with_diag);
        const auto edited = resilient_tools.execute(
            {"e1", "edit_file", {{"path", "diag.txt"}, {"old_text", "hi"}, {"new_text", "bye"}}});
        check(!edited.failed);
        history->finish_turn();
        check(test::read_bytes(temp.path / "diag.txt") == "bye\n");
        history->restore(history->archive());
        check(history->undo(0, approve).starts_with("Undid") && !std::filesystem::exists(temp.path / "diag.txt"));

        // Verify search output_mode, create_parents, delete_file, and move_file tools.
        // 验证 search 输出模式、create_parents、delete_file 与 move_file 工具。
        const auto edit_tools = workspace_tools(workspace, {approve, {}});
        std::set<std::string> edit_names;
        for (const auto& spec : edit_tools.describe()) edit_names.insert(spec.name);
        check(edit_names.contains("delete_file") && edit_names.contains("move_file"));
        history->begin_turn();
        check(!edit_tools.execute({"cp", "create_file",
                                   {{"path", "deep/sub/item.txt"}, {"content", "needle\nneedle\n"},
                                    {"create_parents", true}}}).failed);
        history->finish_turn();
        const auto files_res = edit_tools.execute(
            {"sf", "search", {{"path", "."}, {"pattern", "needle"}, {"output_mode", "files_with_matches"}}});
        check(!files_res.failed && files_res.output == "deep/sub/item.txt\n");
        const auto count_res = edit_tools.execute(
            {"sc", "search", {{"path", "."}, {"pattern", "needle"}, {"output_mode", "count"}}});
        check(!count_res.failed && count_res.output == "deep/sub/item.txt: 2\n");
        check(edit_tools.execute(
            {"sb", "search", {{"path", "."}, {"pattern", "needle"}, {"output_mode", "invalid"}}}).failed);
        const auto mv_res = edit_tools.execute(
            {"mv", "move_file", {{"from", "deep/sub/item.txt"}, {"to", "moved/item.txt"}, {"create_parents", true}}});
        check(!mv_res.failed && !std::filesystem::exists(temp.path / "deep/sub/item.txt") &&
              std::filesystem::exists(temp.path / "moved/item.txt"));
        const auto del_res = edit_tools.execute({"rm", "delete_file", {{"path", "moved/item.txt"}}});
        check(!del_res.failed && !std::filesystem::exists(temp.path / "moved/item.txt"));

        // Worker drafts exclude delete_file/move_file and reject create_parents=true.
        // 子代理草稿工具集不包含 delete_file/move_file，且拒绝 create_parents=true。
        auto worker_factory = worker_edits(workspace, approve);
        auto drafts = worker_factory();
        const auto draft_tools = drafts->open(1);
        std::set<std::string> draft_names;
        for (const auto& spec : draft_tools.describe()) draft_names.insert(spec.name);
        check(!draft_names.contains("delete_file") && !draft_names.contains("move_file"));
        check(draft_tools.execute({"dcp", "create_file",
                                   {{"path", "x/y/z.txt"}, {"content", "no"}, {"create_parents", true}}}).failed);
    }

    if (available.shell) {
        std::string streamed;
        WorkspaceApprovals cmd_grants;
        cmd_grants.command = approve;
        cmd_grants.on_command_output = [&](std::string_view chunk) { streamed.append(chunk); };
        const auto cmd_tools = workspace_tools(workspace, cmd_grants);
        std::set<std::string> cmd_names;
        for (const auto& spec : cmd_tools.describe()) cmd_names.insert(spec.name);
        for (const auto* required : {"run_command", "read_spill", "start_job", "list_jobs", "read_job", "stop_job"}) {
            check(cmd_names.contains(required), required);
        }
        std::filesystem::create_directory(temp.path / "sub_cmd");
#ifndef _WIN32
        const auto run_res = cmd_tools.execute(
            {"rc", "run_command", {{"command", "pwd -P\nprintf stream"}, {"cwd", "sub_cmd"}, {"timeout_seconds", 300}}});
        check(!run_res.failed && streamed.find("stream") != std::string::npos,
              "run_command failed cwd or streaming check");
#endif
        check(!cmd_tools.execute({"lj", "list_jobs", {}}).failed);
    }

    // Opt-in web_fetch is non-delegatable and blocks private/local/non-HTTPS URLs by default.
    // 可选的 web_fetch 不可委派，默认拦截私网、本地与非 HTTPS 地址。
    WorkspaceApprovals web_grants;
    web_grants.web = true;
    if (!web_fetch_available()) unavailable(web_grants);
    else {
        const auto web_tools = workspace_tools(workspace, web_grants);
        const auto web_specs = web_tools.describe();
        bool found_web = false;
        for (const auto& spec : web_specs) {
            if (spec.name == "web_fetch") {
                found_web = true;
                check(spec.access == ToolAccess::ReadOnly && !spec.delegatable && spec.parallel);
            }
        }
        check(found_web);
        WorkspaceApprovals gated;
        int prompts = 0;
        gated.approve_web = [&](const std::string& url) {
            ++prompts;
            check(url == "https://example.org/data");
            return false;
        };
        const auto gated_tools = workspace_tools(workspace, gated);
        for (const auto& spec : gated_tools.describe()) {
            if (spec.name == "web_fetch") check(!spec.parallel && !spec.delegatable);
            else check(spec.parallel);
        }
        check(workspace_instructions(web_grants).find("web_fetch") != std::string::npos);
        for (const auto* blocked_url : {
                 "http://example.com/",
                 "http://127.0.0.1:8080/",
                 "https://127.0.0.1/",
                 "https://10.0.0.1/",
                 "https://172.16.0.1/",
                 "https://192.168.1.1/",
                 "https://169.254.169.254/latest/meta-data/",
                 "https://[::1]/",
                 "https://localhost/",
                 "https://0x7f000001/",
                 "https://2130706433/",
                 "https://user:pass@example.com/",
                 "file:///etc/passwd",
             }) {
            const auto res = web_tools.execute({"w", "web_fetch", {{"url", blocked_url}}});
            check(res.failed, blocked_url);
            check(gated_tools.execute({"w", "web_fetch", {{"url", blocked_url}}}).failed);
        }
        check(prompts == 0);
        const auto denied = gated_tools.execute({"w", "web_fetch", {{"url", "https://example.org/data"}}});
        check(prompts == 1 && denied.failed && denied.output.find("declined") != std::string::npos);
    }
    for (const auto& name : names) {
        ToolCall call{"workspace", name, {{"path", ".."}}};
        if (name == "search") call.arguments["pattern"] = "x";
        // The second check is inside the workspace, before it rejects the path.
        // 第二次检查发生在工作区内部，早于对非法路径的拒绝。
        int polls = 0;
        try {
            tools.execute(call, nullptr, [&] { return ++polls == 2; });
            throw std::logic_error("Workspace tool ignored cancellation");
        } catch (const Cancelled&) {}
    }
}

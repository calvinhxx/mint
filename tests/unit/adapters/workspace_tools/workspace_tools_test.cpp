#include "core/cancellation.h"
#include "workspace_tools/workspace_tools.h"
#include "support/check.h"
#include "support/temp_dir.h"

#if __has_include("agent/agent.h") || __has_include("runtime/agent_runtime.h")
#error "Workspace tools must be usable without the agent loop"
#endif

#include <set>
#include <stdexcept>
#include <string>

int main() {
    using namespace mint;
    using mint::test::check;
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

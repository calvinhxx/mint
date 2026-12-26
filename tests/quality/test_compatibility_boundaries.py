"""Exercise boundary rules with small independent source samples.
用独立的小段源码验证边界检查规则。
"""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tools.quality import check_compatibility_boundaries as checker


class CompatibilityTest(unittest.TestCase):
    def test_module_ownership(self):
        self.assertEqual(list(checker.violations("engine/mcp/bad.cpp", "int x;")),
                         [(1, "module: mcp does not belong in engine")])
        self.assertEqual(list(checker.violations("core/flat.cpp", "int x;")),
                         [(1, "module: put core under engine, adapters or infra")])
        self.assertFalse(list(checker.violations("adapters/mcp/mcp_client.cpp", '#include "core/text.h"')))

    def test_forbidden(self):
        for path, source, rule in (
            ("cli/input/prompt.cpp", '#include "../commands/checkpoint_args.h"', "dependency"),
            ("cli/include/cli/conversation.h", '#include "protocol/request.h"', "dependency"),
            ("cli/serve.cpp", "#include <nlohmann/json.hpp>", "json"),
            ("adapters/protocol/include/protocol/request.h", "#include <nlohmann/json.hpp>", "json"),
            ("adapters/protocol/request.cpp", '#include "runtime/agent_runtime.h"', "dependency"),
            ("cli/output/trace.cpp", '#include "cli/conversation.h"', "dependency"),
            ("cli/input/model_picker.cpp", '#include <runtime/agent_runtime.h>', "dependency"),
            ("cli/output/catalog.cpp", '#include "input/model_picker.h"', "dependency"),
            ("cli/output/catalog.cpp", '#include "inference/model_router.h"', "dependency"),
            ("cli/commands/dispatch.cpp", '#include "terminal/terminal_input.h"', "dependency"),
            ("cli/include/cli/display.h", '#include "output/status_text.h"', "dependency"),
            ("app/application.cpp", '#include "../cli/input/model_picker.h"', "dependency"),
            ("app/workspace_host.cpp", '#include "mcp/mcp_client.h"', "dependency"),
            ("adapters/providers/catalog/model_pricing.cpp", '#include "config/budget_config.h"', "dependency"),
            ("adapters/providers/catalog/model_pricing.cpp", '#include <config/budget_config.h>', "dependency"),
            ("adapters/providers/config/routes.h", '#include "../catalog/models_dev.h"', "dependency"),
            ("adapters/providers/openai/openai.cpp", '#include "openai_chat/chat_stream.h"', "dependency"),
            ("adapters/providers/common/usage.cpp", '#include "../anthropic/anthropic.h"', "dependency"),
            ("adapters/providers/google/gemini.cpp", '#include "openai/openai.h"', "dependency"),
            ("adapters/providers/include/providers/model_registry.h", '#include "config/routes.h"', "dependency"),
            ("adapters/workspace/process/command.cpp", '#include "editing/edit_history.h"', "dependency"),
            ("adapters/workspace/files/paths.cpp", '#include "../process/shell_process.h"', "dependency"),
            ("adapters/workspace/context/skills.cpp", '#include <editing/edit_history.h>', "dependency"),
            ("adapters/workspace/process/shell_process.cpp", "#include <spawn.h>", "native-header"),
            ("engine/agent/subagent.cpp", '#include "inference/model_router.h"', "dependency"),
            ("engine/inference/model_router.cpp", '#include "agent/task_board.h"', "dependency"),
            ("engine/tools/tool_schema.cpp", '#include "agent/agent.h"', "dependency"),
            ("engine/checkpoints/undo_progress.cpp", '#include "runtime/result.h"', "dependency"),
            ("engine/session_api/include/session_api/session_repository.h", '#include "runtime/agent_runtime.h"', "dependency"),
            ("app/main.cpp", '#include "lsp/lsp_client.h"', "dependency"),
            ("cli/commands/model_commands.cpp", '#include "providers/model_registry.h"', "dependency"),
            ("cli/commands/session_commands.cpp", '#include "session/session_store.h"', "dependency"),
            ("app/permissions.cpp", 'std::getenv("MINT_SHELL_SANDBOX");', "config"),
            ("adapters/settings/include/settings/runtime_config.h", "#include <nlohmann/json.hpp>", "json"),
            ("cli/commands/dispatch.cpp", '#include "settings/settings.h"', "dependency"),
            ("adapters/settings/include/settings/settings.h", "#include <nlohmann/json.hpp>", "json"),
            ("engine/runtime/monitor.cpp", '#include "../../adapters/providers/model_registry.h"', "dependency"),
            ("engine/core/text.cpp", '#include "../../../src/infra/platform/paths.h"', "dependency"),
            ("infra/stdio/command.cpp", '#include "mcp/mcp_client.h"', "dependency"),
            ("infra/stdio/command.cpp", '#include "platform/child_process.h"', "dependency"),
            ("infra/stdio/process_stub.cpp", '#include "core/cancellation.h"', "dependency"),
            ("infra/stdio/process_posix.cpp", '#include "core/session.h"', "dependency"),
            ("infra/stdio/process_posix.cpp", '#include "platform/publication.h"', "dependency"),
            ("infra/stdio/process_windows.cpp", '#include "platform/publication.h"', "dependency"),
            ("infra/stdio/process_windows.cpp", '#include <windows.h>', "native-header"),
            ("infra/transport/event_stream.cpp", '#include "transport/http.h"', "dependency"),
            ("infra/transport/http/include/transport/http.h", '#include "../../transfer.h"', "dependency"),
            ("adapters/providers/common/http_provider.cpp", '#include "../../../infra/transport/http/transfer.h"', "dependency"),
            ("infra/transport/http/include/transport/http.h", '#include <curl/curl.h>', "curl"),
            ("infra/logging/options.cpp", '#include <spdlog/spdlog.h>', "spdlog"),
            ("infra/logging/log.cpp", '#include "platform/paths.h"', "dependency"),
            ("adapters/mcp/mcp_stdio.cpp", "#include <poll.h>", "native-header"),
            ("adapters/lsp/lsp_stdio.cpp", "#include <spawn.h>", "native-header"),
            ("adapters/mcp/include/mcp/mcp_client.h", '#include "stdio/process.h"', "dependency"),
            ("adapters/workspace/include/workspace/edit.h", "#ifdef MINT_NO_EDIT", "feature"),
            ("engine/agent/new.cpp", "# if defined(\\\n_WIN32)", "platform"),
            ("engine/agent/new.cpp", "# if defined(\\\r\n_WIN32)", "platform"),
            ("cli/prompt.cpp", "#elif defined(__APPLE__)", "platform"),
            ("app/main.cpp", '#include "Windows.h"', "native-header"),
            ("adapters/providers/common/api_auth.cpp", "#include <Security/Security.h>", "native-header"),
            ("cli/input_editor.h", "#include /**/ <sys/ioctl.h>", "native-header"),
            ("cli/picker_view.cpp", "auto value = ::isatty(0);", "native-call"),
            ("adapters/workspace/editing/edit.cpp", "renameat2(0, a, 0, b, 0);", "native-call"),
            ("adapters/workspace/editing/edit_history.cpp", "CreateFileW(path);", "native-call"),
            ("cli/prompt.cpp", '#include "terminal/console_backend.h"', "terminal"),
            ("engine/agent/backend.cpp", "#ifdef MINT_NO_SHELL", "feature"),
            ("engine/runtime/include/runtime/event.h", '#include "providers/model_registry.h"', "dependency"),
            ("engine/core/utility.h", '#include "../cli/include/cli/console.h"', "dependency"),
            ("engine/core/utility.h", '#include "../../src/cli/include/cli/console.h"', "dependency"),
            ("infra/platform/paths.cpp", '#include "core/text.h"', "dependency"),
            ("engine/core/session.cpp", '#include "checkpoints/checkpoints.h"', "dependency"),
            ("adapters/workspace/editing/edit.cpp", '#include "tools/tool_registry.h"', "dependency"),
            ("adapters/workspace/workspace.cpp", '#include "workspace_tools/workspace_tools.h"', "dependency"),
            ("adapters/workspace_tools/registry.cpp", '#include "agent/agent_config.h"', "dependency"),
            ("adapters/providers/include/providers/user.h", '#include "core/session.h"', "dependency"),
            ("adapters/session/include/session/store.h", '#include "checkpoints/checkpoint_archive.h"', "dependency"),
            ("cli/include/cli/display.h", '#include "session_api/session_repository.h"', "dependency"),
            ("cli/output/catalog.cpp", 'std::getenv("MINT_PRICE_PER_MTOK");', "config"),
            ("engine/inference/model_router.cpp", 'std::getenv("OPENAI_MODEL");', "config"),
            ("engine/checkpoints/undo_progress.cpp", '#include "session/session_store.h"', "dependency"),
            ("cli/terminal/terminal_posix.cpp", '#include "../input_editor.h"', "terminal"),
            ("cli/terminal/console_backend.h", '#include "cli/conversation.h"', "terminal"),
            ("cli/terminal/terminal_input.cpp", '#include "model_picker.h"', "terminal"),
            ("cli/terminal/terminal_input.cpp", '#include "diagnostics.h"', "terminal"),
            ("adapters/providers/include/providers/api.h", '#include "transport/http.h"', "dependency"),
            ("adapters/providers/include/providers/model.h", "#include <nlohmann/json.hpp>", "json"),
            ("engine/agent/agent.cpp", "#include <nlohmann/json_fwd.hpp>", "json"),
            ("adapters/providers/model.cpp", "#include <curl/curl.h>", "curl"),
            ("infra/transport/event_stream.cpp", "#if LIBCURL_VERSION_NUM > 0", "curl"),
            ("adapters/session/session_store.cpp", '::getenv("HOME");', "path"),
            ("adapters/providers/catalog/model_registry.cpp", '_wgetenv(L"MINT_MODELS_DEV");', "path"),
            ("app/main.cpp", "#include <spdlog/spdlog.h>", "spdlog"),
            ("infra/logging/include/logging/log.h", "#include <spdlog/spdlog.h>", "spdlog"),
            ("engine/runtime/agent_runtime.cpp", '#include "logging/log.h"', "dependency"),
            ("cli/include/cli/display.h", '#include "logging/log.h"', "dependency"),
            ("infra/logging/log.cpp", 'std::getenv("SPDLOG_FILE");', "path"),
            ("adapters/mcp/include/mcp/mcp_client.h", "#include <nlohmann/json.hpp>", "json"),
            ("adapters/mcp/mcp_client.cpp", "#include <unistd.h>", "native-header"),
            ("adapters/lsp/include/lsp/lsp_client.h", "#include <nlohmann/json.hpp>", "json"),
            ("adapters/lsp/lsp_client.cpp", "#include <unistd.h>", "native-header"),
        ):
            with self.subTest(path=path, source=source):
                found = list(checker.violations(path, "\n" + source))
                self.assertTrue(any(n == 2 and text.startswith(rule + ":") for n, text in found), found)

    def test_allowed(self):
        for path, source in (
            ("app/main.cpp", '#ifdef _WIN32\n#include "cli/cli_options.h"'),
            ("cli/terminal/console_windows.cpp", "#include <windows.h>\nGetConsoleMode(handle, &m);"),
            ("cli/terminal/terminal_posix.cpp", '#include "terminal_input.h"\n#include <termios.h>'),
            ("cli/build_info.h.in", "#if defined(__aarch64__) || defined(_M_ARM64)"),
            ("adapters/workspace/process/command.cpp", "#ifdef MINT_NO_SHELL"),
            ("infra/platform/paths.cpp", '#ifdef _WIN32\n::_wgetenv(L"USERPROFILE");'),
            ("adapters/providers/common/api.cpp", '#include "transport/http.h"\n#include <nlohmann/json.hpp>'),
            ("infra/transport/http/transfer.h", "#include <curl/curl.h>"),
            ("infra/transport/http/transfer.cpp", '#include "core/cancellation.h"\n#if LIBCURL_VERSION_NUM'),
            ("infra/logging/options.cpp", '#include "platform/paths.h"'),
            ("cli/prompt.cpp", 'std::getenv("NO_COLOR");'),
            ("engine/runtime/agent_runtime.cpp", '#include "session_api/session_repository.h"'),
            ("infra/logging/log.cpp",
             '#include <spdlog/logger.h>\n#ifdef _WIN32\n#include <spdlog/sinks/msvc_sink.h>\n#endif'),
            ("app/main.cpp", '#include "logging/log.h"'),
            ("cli/commands/model_commands.cpp", '#include "input/model_picker.h"'),
            ("cli/input/picker_view.cpp", '#include "terminal/terminal_input.h"\n#include "output/catalog.h"'),
            ("cli/output/trace.cpp", '#include "runtime/execution_trace.h"'),
            ("cli/serve.cpp", '#include "protocol/request.h"'),
            ("cli/include/cli/json_events.h", '#include "protocol/events.h"'),
            ("adapters/protocol/include/protocol/events.h", '#include "runtime/result.h"'),
            ("adapters/protocol/events.cpp", '#include "core/text.h"'),
            ("adapters/protocol/request.cpp", "#include <nlohmann/json.hpp>"),
            ("cli/output/catalog.cpp", '#include "inference/usage.h"'),
            ("adapters/mcp/mcp_client.cpp", '#include "tools/tool_registry.h"\n#include <nlohmann/json.hpp>'),
            ("infra/stdio/process_posix.cpp", '#include <poll.h>\n#include "platform/child_process.h"'),
            ("infra/stdio/process_windows.cpp", '#include "platform/windows_process.h"'),
            ("infra/platform/process/windows_process.cpp", "#include <windows.h>\nCreateProcessW();"),
            ("adapters/workspace/process/shell_process_windows.cpp", '#include "platform/windows_process.h"'),
            ("infra/platform/process/child_process_posix.cpp", "#include <spawn.h>\n#ifdef MINT_HAS_SPAWN_CLOSEFROM"),
            ("adapters/providers/openai_chat/chat_completions.cpp", '#include "common/usage.h"'),
            ("adapters/providers/provider_config.cpp", '#include "catalog/model_discovery.h"\n#include "config/routes.h"'),
            ("adapters/workspace/editing/edit.cpp", '#include "files/text_file.h"'),
            ("adapters/workspace/editing/edit_file_windows.cpp", '#include <windows.h>\nCreateFileW(path);'),
            ("app/tools.cpp", '#include "mcp/mcp_client.h"'),
            ("app/permissions.cpp", '#include "settings/settings.h"'),
            ("adapters/providers/include/providers/model_registry.h", '#include "settings/user_config.h"'),
            ("adapters/settings/env_config.cpp", 'std::getenv("MINT_MAX_STEPS");'),
            ("adapters/settings/settings.cpp", '#include "platform/paths.h"\n#include <nlohmann/json.hpp>'),
            ("app/tools.h", '#include "agent/agent_config.h"'),
            ("adapters/workspace_tools/tools.cpp", '#include "tools/tool_registry.h"'),
            ("adapters/providers/config/routes.cpp", 'std::getenv("MINT_PROVIDER");'),
            ("adapters/lsp/lsp_client.cpp", '#include "tools/tool_registry.h"\n#include <nlohmann/json.hpp>'),
            ("adapters/lsp/lsp_stdio.h", '#include "stdio/process.h"'),
            ("app/tools.cpp", '#include "lsp/lsp_client.h"'),
        ):
            with self.subTest(path=path):
                self.assertEqual(list(checker.violations(path, source)), [])

    def test_comments_and_literals(self):
        source = '''// #include <unistd.h>
/* #ifdef _WIN32
#include "platform/paths.h" */
auto s = u8R"code(
#include <windows.h>
GetConsoleMode(handle, &mode);
)code";
auto t = "tcsetattr() //";
# include "cli/console.h"
'''
        found = list(checker.violations("engine/core/probe.cpp", source))
        self.assertEqual([n for n, _ in found], [9])

    def test_untracked_template_and_empty_tree(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            command = [sys.executable, "-B", checker.__file__, "--project-root", folder]
            self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
            file = root / "src" / "engine" / "core" / "new.h.in"
            file.parent.mkdir(parents=True)
            file.write_text("\n#ifdef __linux__\n", encoding="utf-8")
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("src/engine/core/new.h.in:2: platform:", result.stderr)

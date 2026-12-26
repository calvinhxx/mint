"""Check Mint's C++ portability boundaries without running a compiler.
检查 Mint 的 C++ 跨平台边界，无需运行编译器。
"""

from __future__ import annotations

import argparse
from pathlib import Path
import posixpath
import re
import subprocess
import sys


# Groups organize files. Dependency rules use stable C++ include prefixes.
# 目录按职责分组，依赖规则使用稳定的 C++ 头文件前缀。
GROUPS = {
    "engine": {"core", "checkpoints", "session_api", "tools", "agent", "inference", "runtime"},
    "adapters": {"workspace", "workspace_tools", "providers", "session", "mcp", "lsp", "protocol", "settings"},
    "infra": {"platform", "logging", "transport", "stdio"},
}
PUBLIC = {
    "core": set(),
    "checkpoints": set(),
    "session_api": {"core", "checkpoints"},
    "tools": {"core"},
    "agent": {"core", "tools"},
    "inference": {"core"},
    "runtime": {"agent", "inference", "checkpoints", "session_api"},
    "workspace": {"core", "checkpoints"},
    "workspace_tools": {"tools", "workspace"},
    "app": set(),
    "stdio": set(),
    "platform": set(),
    "logging": set(),
    "transport": set(),
    "providers": {"inference", "settings"},
    "settings": set(),
    "session": {"session_api"},
    "mcp": {"tools"},
    "lsp": {"tools"},
    "protocol": {"core", "runtime"},
    "cli": {"core", "inference", "runtime", "protocol"},
}
PRIVATE = {
    "app": {"agent", "cli", "logging", "providers", "session", "workspace", "workspace_tools", "mcp", "lsp", "runtime", "settings"},
    "runtime": {"core"},
    "checkpoints": {"core"},
    "mcp": {"core", "stdio", "transport"},
    "lsp": {"core", "stdio"},
    "workspace": {"platform"},
    "workspace_tools": {"core", "transport"},
    "session": {"core", "checkpoints", "platform"},
    "providers": {"core", "platform", "transport"},
    "settings": {"core", "platform"},
    "cli": {"agent", "checkpoints", "session_api", "logging"},
}
# Only these infrastructure files use another Mint module. List headers to keep the contracts narrow.
# 仅这些基础设施文件使用其他 Mint 模块，按头文件列出依赖以限制接口范围。
INFRA_IMPORTS = {
    "logging/options.cpp": {"platform/paths.h"},
    "stdio/process_posix.cpp": {"core/cancellation.h", "platform/child_process.h"},
    "stdio/process_windows.cpp": {"core/cancellation.h", "platform/windows_process.h"},
    "transport/http/http.cpp": {"core/cancellation.h"},
    "transport/http/transfer.cpp": {"core/cancellation.h"},
}
# Only private subdirectories are listed. Top-level files compose their implementations.
# 仅列出私有子目录，模块顶层文件负责组装具体实现。
INTERNALS = {
    "cli": {
        "commands": {"input", "output"}, "input": {"terminal", "output"},
        "output": set(), "terminal": set(),
    },
    "providers": {
        "common": set(), "catalog": {"common"}, "config": {"common"},
        "openai": {"common"}, "openai_chat": {"common"}, "anthropic": {"common"}, "google": {"common"},
    },
    "workspace": {
        "files": set(), "context": {"files"}, "editing": {"files"}, "process": {"files"},
    },
}
NATIVE = {
    "transport/http/windows_proxy.cpp",
    "platform/keychain_macos.cpp",
    "platform/keychain_windows.cpp", "platform/keychain_linux.cpp",
    "platform/desktop_windows.cpp", "platform/desktop_posix.cpp",
    "platform/process/windows_process.cpp", "workspace/process/shell_process_windows.cpp",
    "platform/publication.cpp", "platform/process/child_process_posix.cpp", "platform/process/pipe_posix.cpp",
    "cli/terminal/console_posix.cpp", "cli/terminal/console_windows.cpp",
    "cli/terminal/terminal_posix.cpp", "cli/terminal/terminal_windows.cpp",
    "cli/terminal/turn_input_windows.cpp",
    "workspace/process/shell_process.cpp", "workspace/process/sandbox_linux.cpp",
    "workspace/editing/edit_file.cpp", "workspace/editing/edit_file_windows.cpp",
    "workspace/context/project_instructions.cpp",
    "providers/catalog/models_dev_cache.cpp", "session/session_file.cpp",
    "stdio/process_posix.cpp",
}
# The entry point, argv type and opaque lock handle need platform types, not native API headers.
# 入口、命令行参数类型和不透明锁句柄只需区分平台类型，无需引入原生 API 头文件。
ABI = {"app/main.cpp", "cli/include/cli/cli_options.h", "cli/include/cli/console.h", "session/session_file.h",
       "platform/include/platform/publication.h", "workspace/process/shell_process.h", "logging/log.cpp"}
NATIVE_HEADER = re.compile(
    r"(?:sys/|mach/|mach-o/|corefoundation/|security/|darwin/|linux/|"
    r"(?:windows|winbase|winsock2?|wincon|processthreadsapi|consoleapi|io|direct|process|"
    r"unistd|fcntl|termios|poll|spawn|dirent|pthread|dlfcn|syscall)\.h$)"
)
PLATFORM = re.compile(
    r"\b(?:_?WIN(?:32|64)|WINVER|_WIN32_WINNT|_MSC_VER|__MINGW\w*|_M_\w+|_POSIX_\w+|"
    r"__?(?:APPLE|MACH|ANDROID|linux|unix|GLIBC|FreeBSD|GNUC|clang|aarch64|arm|i386|x86_64)\w*|linux|unix)\b"
)
NATIVE_CALL = re.compile(
    r"\b(?:_?isatty|tc(?:getattr|setattr|flush)|ioctl|posix_spawn\w*|fork|execve|renameatx_np|renameat2|"
    r"GetStdHandle|SetStdHandle|(?:Get|Set)ConsoleMode|(?:Read|Write)Console\w*|CreateFile[AW]?|"
    r"(?:Get|Set)EnvironmentVariable[AW]?|CreateProcess[AW]?)\s*\("
)
# Mask comments and literals separately so quoted includes survive but sample code does not.
# 分开遮蔽注释和字面量，保留带引号的头文件路径，忽略示例代码。
TOKEN = re.compile(
    r'(?P<comment>//[^\n]*|/\*.*?\*/)|R"(?P<tag>[^\s()\\]{0,16})\(.*?\)(?P=tag)"'
    r"""|"(?:\\.|[^"\\\n])*"|(?<!\w)'(?:\\.|[^'\\\n])*'""", re.DOTALL
)
DIRECTIVE = re.compile(r"^\s*#\s*(include|import|if|ifdef|ifndef|elif|elifdef|elifndef)\b")
HEADER = re.compile(r'\s*[<"]([^>"]+)[>"]')
SUFFIXES = (".cpp", ".cxx", ".cc", ".c", ".h", ".hpp", ".hh", ".hxx", ".inc", ".inl", ".ipp", ".mm")


def source_lines(source: str):
    source = source.replace("\r\n", "\n")
    origins, pieces = [], []
    continued = False
    for number, line in enumerate(source.splitlines(keepends=True), 1):
        if not continued:
            origins.append(number)
        continued = line.endswith("\\\n")
        pieces.append(line[:-2] if continued else line)
    logical = "".join(pieces)

    def blank(match):
        return re.sub(r"[^\n]", " ", match[0])

    code = TOKEN.sub(blank, logical)
    headers = TOKEN.sub(lambda m: blank(m) if m["comment"] else m[0], logical)
    return zip(origins, code.split("\n"), headers.split("\n"))


def module_path(path: str) -> str:
    group, _, rest = path.partition("/")
    return rest if group in GROUPS else path


def include_error(path: str, header: str, quoted: bool = False) -> str | None:
    physical = path
    path = module_path(path)
    module = path.split("/")[0]
    public = "/include/" in path
    name = posixpath.normpath(header.replace("\\", "/")).lower()
    if name.startswith("../"):
        name = posixpath.normpath(posixpath.join(posixpath.dirname(physical), name))
    if "/src/" in name:
        name = name.split("/src/", 1)[1]
    elif name.startswith("src/"):
        name = name[4:]
    name = module_path(name)
    target = name.split("/")[0]

    if module in INTERNALS:
        parts = INTERNALS[module]
        source = path.partition("/")[2].partition("/")[0]
        dependency = name.partition("/")[2].partition("/")[0] if target == module else target
        if dependency in parts and (public or (source in parts and dependency != source
                                              and dependency not in parts[source])):
            return f"dependency: {module}/{source} cannot include private {dependency} headers"
        if module == "cli" and source in {"input", "output"} and name in {
                "cli/conversation.h", "cli/invocation.h", "runtime/agent_runtime.h", "inference/model_router.h"}:
            return f"dependency: cli/{source} must not drive conversations or inference"
    if module == "cli" and public and target == "protocol" and name != "protocol/events.h":
        return "dependency: keep the server request parser out of public CLI headers"
    if module == "protocol" and target in {"core", "runtime"} and name not in {
            "core/agent_profile.h", "core/text.h", "core/tool.h", "runtime/event.h", "runtime/result.h"}:
        return "dependency: the protocol adapter consumes data, not a live runtime"
    if module == "app":
        if target == "cli" and name.partition("/")[2].partition("/")[0] in INTERNALS["cli"]:
            return "dependency: app must use public CLI headers"
        if target in {"mcp", "lsp"} and path != "app/tools.cpp":
            return "dependency: connect external tool clients in app/tools.cpp"
    if name in {"transport/http/transfer.h", "http/transfer.h"} or (module == "transport" and name == "transfer.h"):
        if path not in {"transport/http/http.cpp", "transport/http/transfer.cpp"}:
            return "dependency: only HTTP implementation files may use the private curl backend"
    if module == "transport" and not path.startswith("transport/http/") and name.startswith(("http/", "transport/http")):
        return "dependency: keep the event stream parser standalone"
    if name == "spawn.h" and path != "platform/process/child_process_posix.cpp":
        return "native-header: keep spawn setup in the platform adapter"
    if NATIVE_HEADER.match(name) and path not in NATIVE:
        return "native-header: move the system header to its native backend"
    if target == "curl" and path != "transport/http/transfer.h":
        return "curl: keep libcurl private to the HTTP adapter"
    if target == "nlohmann" and (public or module not in {"providers", "session", "mcp", "lsp", "protocol", "settings"}):
        return "json: keep JSON private to provider, session, MCP, LSP, protocol and settings implementations"
    if target == "spdlog" and path != "logging/log.cpp":
        return "spdlog: keep spdlog private to the logging backend"
    terminal = path.startswith("cli/terminal/")
    if not terminal and name != "terminal/terminal_input.h" and (
            name.startswith(("terminal/", "cli/terminal/")) or name == "console_backend.h"):
        return "terminal: consume the console or input interface instead of a private backend"
    if terminal and quoted and target != "core" and name not in {
            "cli/console.h", "terminal_input.h", "console_backend.h"}:
        return "terminal: a terminal adapter cannot depend on its consumers"
    if target in PUBLIC and target != module:
        if module in GROUPS["infra"]:
            if name not in INFRA_IMPORTS.get(path, ()):
                return f"dependency: {path} cannot include {name}"
            return None
        visible = PUBLIC[module]
        if not public:
            visible = visible | PRIVATE.get(module, set())
        if path == "app/main.cpp":
            visible = {"cli", "logging"}
        if target not in visible:
            return f"dependency: {module} cannot include {target} here"
    return None


def violations(path: str, source: str):
    physical = path
    group = physical.split("/")[0]
    path = module_path(physical)
    module = path.split("/")[0]
    if group in GROUPS and module not in GROUPS[group]:
        yield 1, f"module: {module} does not belong in {group}"
        return
    if group not in GROUPS and group not in {"app", "cli"}:
        yield 1, f"module: put {module} under engine, adapters or infra"
        return
    if module not in PUBLIC:
        yield 1, "module: declare the module's dependencies in the compatibility checker"
        return
    for line, code, literals in source_lines(source):
        directive = DIRECTIVE.match(code)
        if directive and directive[1] in {"include", "import"}:
            header = HEADER.match(literals, directive.end())
            if header:
                quoted = literals[directive.end():].lstrip().startswith('"')
                error = include_error(physical, header[1], quoted)
                if error:
                    yield line, f"{error} ({header[1]})"
            continue
        if directive:
            if re.search(r"\bMINT_(?:NO_SHELL|NO_EDIT|HAS_SPAWN_CLOSEFROM)\b", code):
                if "/include/" in path or (module != "workspace" and path != "platform/process/child_process_posix.cpp"):
                    yield line, "feature: keep process feature switches inside the owning implementation"
            for macro in PLATFORM.findall(code):
                if path in NATIVE or path in {"platform/paths.cpp", "cli/build_info.h.in"}:
                    continue
                if path in ABI and macro == "_WIN32":
                    continue
                yield line, f"platform: move {macro} to the owning backend"
            if "LIBCURL_VERSION" in code and path != "transport/http/transfer.cpp":
                yield line, "curl: keep libcurl version checks in the HTTP adapter"
        if path not in NATIVE and NATIVE_CALL.search(code):
            yield line, "native-call: use the platform or terminal adapter"
        if path != "platform/paths.cpp":
            for call in re.finditer(r'\b(?:getenv|_wgetenv)\s*\(', code):
                argument = literals[call.end():]
                if re.match(r'\s*L?"(?:MINT_HOME|HOME|USERPROFILE|MINT_MODELS_DEV|SPDLOG_FILE)"', argument):
                    yield line, "path: use platform::mint_home or platform::environment_path"
                elif (module == "cli" or group == "engine") and re.match(r'\s*L?"(?:MINT|OPENAI|ANTHROPIC)_', argument):
                    yield line, "config: consume resolved settings from the host or provider"
                elif module == "app":
                    yield line, "config: read environment variables in the settings module instead of app"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--self-test", action="store_true", help="Run the checker regression tests first")
    args = parser.parse_args()
    if args.self_test:
        subprocess.run([sys.executable, "-B", "-m", "unittest", "discover", "-s", "tests/quality",
                        "-p", "test_compatibility_boundaries.py"], cwd=Path(__file__).resolve().parents[2], check=True)
    root = args.project_root / "src"
    endings = SUFFIXES + tuple(suffix + ".in" for suffix in SUFFIXES)
    files = sorted(p for p in root.rglob("*") if p.is_file() and p.name.lower().endswith(endings))
    if not files:
        parser.error(f"no C++ files found in {root}")
    count = 0
    for file in files:
        path = file.relative_to(root).as_posix()
        for line, error in violations(path, file.read_text(encoding="utf-8-sig")):
            print(f"src/{path}:{line}: {error}", file=sys.stderr)
            count += 1
    print(f"Checked {len(files)} C++ source files, headers and templates. Violations: {count}")
    return int(count != 0)


if __name__ == "__main__":
    sys.exit(main())

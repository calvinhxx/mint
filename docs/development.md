# Building, embedding and testing Mint

[Quick start](../README.md) · [Architecture](architecture.md) · [Runtime API](runtime.md)

## Build the CLI

Presets in [CMakePresets.json](../CMakePresets.json) require C++20, CMake 3.25+, and a bootstrapped [vcpkg](https://learn.microsoft.com/en-us/vcpkg/get_started/get-started) checkout with `VCPKG_ROOT` set. Run from the repository root (Apple Silicon macOS example):

```sh
cmake --preset vcpkg-osx-release
cmake --build --preset vcpkg-osx-release --parallel
ctest --preset vcpkg-osx-release
export PATH="$PWD/build/vcpkg-osx-release:$PATH"
mint --version
```

| Release preset | arm64 | x64 |
| --- | --- | --- |
| macOS | `vcpkg-osx-release` | `vcpkg-osx-x64-release` |
| Linux | `vcpkg-linux-arm64-release` | `vcpkg-linux-release` |
| Windows | `vcpkg-windows-arm64-release` | `vcpkg-windows-release` |

Drop `-release` for Debug builds. Visual Studio builds place `mint.exe` under `build/<preset>/Release/`. All tests run against local mock servers and need no API keys.

## Install and package the CLI

Standalone CLI builds provide [install and CPack rules](../cmake/MintPackage.cmake). The core preset and embedded builds leave installation to their host. Use a dedicated, writable prefix for Mint. In the examples below, substitute your platform's build directory.

```sh
build=build/vcpkg-osx-release
prefix="$HOME/.local/opt/mint"
cmake --install "$build" --config Release --prefix "$prefix"
"$prefix/bin/mint" --version
export PATH="$prefix/bin:$PATH"
```

In PowerShell, use a per-user prefix and keep the executable and DLLs together.

```powershell
$build = "build/vcpkg-windows-release"
$prefix = Join-Path $env:LOCALAPPDATA "Programs/Mint"
cmake --install $build --config Release --prefix $prefix
& "$prefix/bin/mint.exe" --version
$env:Path = "$prefix/bin;$env:Path"
```

Under the default install layout, `bin/` contains the CLI, `share/doc/mint/` contains the README and Markdown guides, and `share/licenses/mint/` contains the project license and discovered vcpkg notices. Unix presets use the system libcurl. Windows packages include app-local runtime DLLs and may require the Microsoft Visual C++ runtime. For builds with custom dependencies, check the included third-party notices before redistribution.

### Upgrade and rollback

Close running Mint processes. Keep the previous build or an intact copy of its entire install directory. Test the new package first, then repeat `cmake --install` with the new build directory and the same prefix. Check `--version` and `--help` before using live sessions. Installation replaces managed files and does not remove obsolete dependencies or change your shell profile. Keep configuration and sessions outside that prefix. Back up `MINT_HOME` separately before moving between versions with different session formats.

To roll back, point your PATH at the saved copy's `bin` directory. To return to the original path, move the failed installation aside and restore the complete backup or reinstall the previous build into the now-empty prefix. This preserves the matching executable, DLLs and documentation. Neither reinstall nor rollback migrates existing sessions.

### Offline archive checks

The [package checker](../tools/ci/check_package.py) performs an installation and a simulated same-prefix upgrade in a temporary directory, checks unrelated-file preservation, builds a CPack archive, verifies its SHA256 checksum and runs the extracted CLI with an isolated home. It only uses `--version` and `--help`. Use the default install layout and run it on the target platform.

```sh
python3 -B tools/ci/check_package.py build/vcpkg-osx-release --require-vcpkg-notices
```

For packaging alone, run `cpack --config build/vcpkg-osx-release/CPackConfig.cmake -C Release`. Both paths place artifacts under the build directory's `packages/`. The archive name includes the version, OS and target architecture. Windows and macOS use ZIP. Linux uses tar.gz. Each archive has a neighboring `.sha256` file.

```sh
cd build/vcpkg-osx-release/packages
shasum -a 256 -c mint-*.zip.sha256
```

On Linux use `sha256sum -c` with the sidecar. On Windows compare `Get-FileHash -Algorithm SHA256` for the ZIP against the digest in the sidecar. Verify the source of both files independently. These packages are unsigned.

## Build the core

Direct configuration or `add_subdirectory` embedding in [CMakeLists.txt](../CMakeLists.txt) requires C++20 and CMake 3.20. To build only the Release libraries without the CLI, vcpkg, credentials, or network access, run:

```sh
cmake --preset core
cmake --build --preset core --parallel
ctest --preset core
ctest --preset core -R embedded_runtime -V
```

`core` builds Release libraries without the CLI or optional adapters, so it needs no vcpkg, credentials, or network access. The [runtime host](../tests/embedding/runtime.cpp) runs two simulated inferences and a `project_name` tool, then prints `Mint`; `ctest --preset core -R embedded_backend -V` exercises a [host-supplied investigation](../tests/embedding/backend.cpp). Swap `core` for `core-sanitize` on macOS or Linux to build with ASan and UBSan.

## Embedding and optional adapters

Link `mint_runtime` for full conversations, [events](runtime.md#runtime-events), and budgets, or `mint_agent` for the bare loop with your own session state. Mint leaves the parent project's toolchain and test settings alone. For example, to enable disk sessions in an existing `my_assistant` target:

```cmake
set(MINT_BUILD_SESSION ON)
add_subdirectory(path/to/mint mint-build EXCLUDE_FROM_ALL)
target_link_libraries(my_assistant PRIVATE mint_runtime mint_session)
```

Standalone builds turn on the CLI and all adapters by default. With `MINT_BUILD_CLI=OFF`, each adapter below defaults to off and can be toggled on its own (for example, `cmake --preset core -B build/session -DMINT_BUILD_SESSION=ON && cmake --build build/session --config Release --parallel`).

| Option | Target | Additional dependencies |
| --- | --- | --- |
| `MINT_BUILD_PROVIDERS` | `mint_providers`, `mint_settings` | nlohmann_json and libcurl |
| `MINT_BUILD_SESSION` | `mint_session` | nlohmann_json |
| `MINT_BUILD_MCP` | `mint_mcp` | nlohmann_json, libcurl and the shared `mint_stdio` library |
| `MINT_BUILD_LSP` | `mint_lsp` | nlohmann_json and the shared `mint_stdio` library |

HTTP-enabled builds include [web fetching](../src/adapters/workspace_tools/web_fetch.cpp). The core build uses a stub and does not require libcurl. CLI builds link `mint_protocol` for JSONL events and requests. See the [C++ migration notes](workspace.md#c-integration-changes) for settings and approval callbacks.

Base libraries cover the engine, workspace, platform helpers, and event stream parser. Link `mint_workspace` for direct file operations or `mint_workspace_tools` for agent-ready tool registration. Every library exports its own `include/` directory (so you just link the target and write `#include "runtime/agent_runtime.h"`), and [embedding tests](../tests/embedding) verify that private headers stay hidden.

Keep these boundaries in C++ host code:

| Task | Host code |
| --- | --- |
| Configure models | Pass defaults once to `ModelRegistry registry(defaults)`, then call `registry.configure(options, catalog)`. |
| Register workspace tools | Call `workspace_tools(workspace, approvals)`. Set `config.instructions = workspace_instructions(approvals)` and choose `config.planning` explicitly. |
| Read usage and routes | Use `TurnBudget::snapshot()`, `role_snapshot(subagent)`, `child_snapshot(second)`, `summary_snapshot()`, and `limits()` for accounting. `ModelRouter::routes()` returns model, protocol, and pricing data; [CLI formatters](../src/cli/include/cli/display.h) only render them. |
| Host the CLI | Pass [undo and job callbacks](../src/app/workspace_host.cpp) only for allowed actions, and bind job approval and sandbox policy when building the host. |

## Dependency selection

1. [MintOptions.cmake](../cmake/MintOptions.cmake) picks adapters and derives JSON, HTTP, and logging requirements before `project()` loads the toolchain.
2. [MintVcpkg.cmake](../cmake/MintVcpkg.cmake) computes features for [vcpkg.json](../vcpkg.json) while keeping explicit additions; the manifest pins the registry baseline and maps features to platform packages.
3. The [root CMake file](../CMakeLists.txt) resolves dependencies after compiler detection. Parent projects can pre-provide `Threads::Threads`, `nlohmann_json::nlohmann_json`, `CURL::libcurl`, or `spdlog::spdlog` to control their versions and flags. [src/CMakeLists.txt](../src/CMakeLists.txt) orders library targets.
4. [MintTargets.cmake](../cmake/MintTargets.cmake) scopes warnings and Release size flags (including IPO when supported) to Mint targets, leaving test binaries at toolchain defaults.

The `vcpkg-*` presets read `VCPKG_ROOT` explicitly. Standalone builds with optional adapters can also discover it automatically, or you can pass `-DMINT_AUTO_VCPKG=OFF` to use already-installed packages (use a fresh build directory when switching toolchains).

[MintCurl.cmake](../cmake/MintCurl.cmake) uses system libcurl on macOS and Linux. On Linux, install HTTPS-enabled development headers for libcurl 7.63+ (e.g. `libcurl4-openssl-dev` on Debian/Ubuntu). Windows pulls curl from vcpkg. An explicitly bundled macOS build requires HTTPS and Apple SecTrust:

```sh
cmake --preset vcpkg-osx-release -B build/bundled -DVCPKG_MANIFEST_FEATURES=bundled-curl
cmake --build build/bundled --parallel
```

## Build identity and platform support

[CMakeLists.txt](../CMakeLists.txt) sets the product version and, in standalone CLI builds, checks that `vcpkg.json` has a matching `version-string`. It writes a private header from [build_info.h.in](../src/cli/build_info.h.in) so `mint --version`, `mint -V`, and `/version` all print the same version and compiled target architecture before initializing providers or sessions. Packagers can pass `-DMINT_BUILD_REVISION=<commit>` to embed a Git revision (empty by default locally). Session schemas, save revisions, and provider API versions are tracked separately.

[MintFeatures.cmake](../cmake/MintFeatures.cmake) decides which workspace capabilities are compiled in. Unavailable options are omitted from `--help` and rejected before provider setup. Compiled edit and shell tools still require their launch flags and follow the selected permission policy. On Linux, CMake probes for `posix_spawn_file_actions_addclosefrom_np` to pick the descriptor cleanup path.

## Tests

[Unit tests](../tests/unit/CMakeLists.txt) mirror `src/`. Register a test with `mint_unit(module name)` to link its library and derive its directory and label; pass `INTERNALS` only when a test needs private headers. [Test helpers](../tests/unit/support) cover release-safe checks with source locations, expected errors, scoped env overrides, temp dirs, and binary I/O. Model doubles and module-specific checks stay inside the tests that use them.

[CLI integration tests](../tests/integration/CMakeLists.txt) are grouped by scenario (for instance, `context` covers both one-shot runs and interactive compaction). Register `group/name_test.py` with `mint_integration(group name)`: CTest uses `name` as the test name and `group` as a label, so keep both stable when moving files. CTest passes the binary path and Python working directory.

- [Loopback helpers](../tests/integration/support/loopback.py) set up a temp workspace and local HTTP servers. [CLI helpers](../tests/integration/support/cli.py) isolate the environment and assert the binary consumes exactly the scripted replies (empty script means zero requests).
- [Terminal helpers](../tests/integration/support/terminal.py) keep the pseudo-terminal open past process cleanup so tests can inspect final output and terminal state. Each test manages its own approval, cancellation, and crash timing.
- Keep scenario-specific fixtures (like [checkpoint approvals](../tests/integration/checkpoints/fixtures.py) and [context fixtures](../tests/integration/context/fixtures.py)) in their own folders. [Embedding tests](../tests/embedding/register.cmake) validate C++ hosts separately from the CLI.

```sh
ctest --preset vcpkg-osx-release -L unit -L engine
ctest --preset vcpkg-osx-release -L integration -L checkpoints
ctest --preset vcpkg-osx-release -L integration -L context
```

Repeated `-L` flags intersect labels, and a module label such as `workspace` spans both unit and integration tests. Platform-dependent tests reuse the same feature checks as the code they cover.

To exercise a WSL2 mount, keep the build and test home on the Linux filesystem. Point `MINT_TEST_WORKSPACE_PARENT` at an existing writable directory on the mounted drive. The checkpoint test creates a disposable subdirectory there. It checks CRLF preservation, Unicode paths, undo after restart and refusal to overwrite an external replacement with identical contents.

```sh
MINT_TEST_WORKSPACE_PARENT=/mnt/d/work ctest --preset vcpkg-linux-release -R '^checkpoint_resume$'
```

### Where to add coverage

| Change | Unit tests | End-to-end checks |
| --- | --- | --- |
| Agent, tool scheduling or runtime events | [Engine](../tests/unit/engine) | [Agent](../tests/integration/agent), [embedding](../tests/embedding) |
| Pricing, protocols or context | [Inference](../tests/unit/engine/inference), [providers](../tests/unit/adapters/providers) | [Models](../tests/integration/models), [providers](../tests/integration/providers), [context](../tests/integration/context) |
| Terminal, streaming or logging | [CLI](../tests/unit/cli), [infrastructure](../tests/unit/infra) | [CLI](../tests/integration/cli), [streaming](../tests/integration/providers) |
| File access, approvals, shell or extensions | [Adapters](../tests/unit/adapters) | [Workspace](../tests/integration/workspace), [servers](../tests/integration/servers) |
| Session persistence or undo | [Checkpoints](../tests/unit/engine/checkpoints), [journal and codec](../tests/unit/adapters/session) | [Sessions](../tests/integration/session), [checkpoints](../tests/integration/checkpoints) |

## Compatibility checks and CI

```sh
python3 -B tools/quality/check_compatibility_boundaries.py --self-test
python3 -B -m unittest discover -s tests/quality -v
cmake -P tests/quality/build_options.cmake
```

The [boundary checker](../tools/quality/check_compatibility_boundaries.py) scans every C++ file, header, and template under `src/` (including untracked files) for forbidden includes, native calls, platform guards, and direct reads of Mint or provider env vars inside the engine and CLI. Update the [rule tests](../tests/quality/test_compatibility_boundaries.py) with both passing and failing cases whenever you change the [module map](architecture.md#module-map).

The [CI workflow](../.github/workflows/ci.yml) runs on pushes to `main` and `feat/0.1.x`, pull requests and manual dispatches. It runs source checks and [component selection tests](../tests/quality/build_options.cmake) ahead of the build matrix. Matrix jobs reuse the same [presets](../CMakePresets.json) you run locally. Desktop jobs bootstrap vcpkg at the pinned baseline and pass the commit in `MINT_BUILD_REVISION`. Core jobs skip package installation. Every model call in CI uses local fixtures.

After tests pass, each desktop Release job checks the package. Pushes and manual workflows retain the archive and checksum as a workflow artifact for 14 days. Pull requests verify the package locally on the runner. CI does not publish a release.

| Job | Configuration | Coverage specific to the job |
| --- | --- | --- |
| Linux x64 | `vcpkg-linux-release` | System libcurl, pseudo-terminal input, edit approvals and shell processes |
| Linux x64 without shell | `vcpkg-linux-no-shell` | Debug build, disabled command execution, retained editing and CLI tests |
| Linux embedded core | `core-linux-fallback` | Release hosts and the descriptor cleanup fallback with `MINT_HAS_SPAWN_CLOSEFROM=OFF` |
| Linux sanitized core | `core-sanitize` | AddressSanitizer and UndefinedBehaviorSanitizer with debug information |
| macOS arm64 | `vcpkg-osx-release` | System libcurl linkage, pseudo-terminal input, approvals and shell processes |
| Windows x64 | `vcpkg-windows-release` | MSVC, vcpkg curl, [console approvals](../tests/unit/cli/windows_console_test.cpp), [full-screen chat and turn controls](../tests/integration/cli/windows_tui_test.py), [file transactions](../tests/unit/adapters/workspace/edit_test.cpp), [PowerShell and Git](../tests/integration/workspace/windows_shell_test.py), [process lifetime](../tests/unit/adapters/workspace/process_windows_test.cpp), stdio MCP and LSP |

CTest emits a JUnit XML report, and [check_test_results.py](../tools/ci/check_test_results.py) verifies it against an independent list of required tests for each profile (rejecting skipped, failed, duplicate, missing, or unexpected entries). Update that list whenever you add a required test. `CI Gate` requires source checks and every matrix job to pass. To run the same check locally on macOS:

```sh
ctest --preset vcpkg-osx-release --output-junit mint-tests.xml
python3 -B tools/ci/check_test_results.py desktop build/vcpkg-osx-release/mint-tests.xml
```

Pass `no-shell` or `core` for those profiles. Building Mint and running C++ tests still works without Python, though CI requires Python and desktop jobs require `openssl` for the local TLS test.

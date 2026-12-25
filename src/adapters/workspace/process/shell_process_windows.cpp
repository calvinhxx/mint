#include "shell_process.h"
#include "workspace/workspace.h"
#include "core/cancellation.h"
#include "platform/windows_process.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include <windows.h>

namespace mint {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using platform::WindowsProcess;
using platform::WindowsStart;
using Clock = std::chrono::steady_clock;

struct ShellBinary {
    std::string path;
    bool pwsh7 = false;
};

std::string utf8_path(const fs::path& path) {
    const auto bytes = path.u8string();
    return {bytes.begin(), bytes.end()};
}

// Probe explicit absolute PATH directories once for PowerShell 7 before falling back to Windows PowerShell.
// 仅在 PATH 的显式绝对目录中探测一次 PowerShell 7，未找到则回退到 Windows PowerShell。
const ShellBinary& resolve_powershell() {
    static const ShellBinary cached = []() -> ShellBinary {
        const auto needed = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        if (needed > 0) {
            std::wstring path_env(needed, L'\0');
            const auto copied = GetEnvironmentVariableW(L"PATH", path_env.data(), needed);
            if (copied < needed) {
                path_env.resize(copied);
                std::wstring_view remaining(path_env);
                while (!remaining.empty()) {
                    const auto end = remaining.find(L';');
                    auto item = remaining.substr(0, end);
                    if (item.size() >= 2 && item.front() == L'"' && item.back() == L'"')
                        item = item.substr(1, item.size() - 2);
                    const fs::path folder(item);
                    std::error_code error;
                    if (folder.is_absolute() && fs::is_regular_file(folder / L"pwsh.exe", error) && !error)
                        return {utf8_path(folder / L"pwsh.exe"), true};
                    if (end == remaining.npos) break;
                    remaining.remove_prefix(end + 1);
                }
            }
        }
        wchar_t system[MAX_PATH];
        const auto length = GetSystemDirectoryW(system, MAX_PATH);
        if (!length || length >= MAX_PATH) throw std::runtime_error("Cannot locate the Windows system directory.");
        return {utf8_path(fs::path(system) / L"WindowsPowerShell\\v1.0\\powershell.exe"), false};
    }();
    return cached;
}

std::vector<std::string> powershell(const std::string& command, ShellSandbox sandbox) {
    if (sandbox != ShellSandbox::Off)
        throw std::runtime_error("Requested shell sandbox policy is unavailable on Windows.");
    if (command.empty() || command.find('\0') != command.npos) throw std::invalid_argument("Invalid command.");
    const auto& shell = resolve_powershell();
    // Preserve UTF-8 streams and native exit codes without mistaking 2>&1 NativeCommandError for exit 1.
    // 使用 UTF-8 流并保留原生退出码，避免将 2>&1 产生的 NativeCommandError 误判为退出码 1。
    std::string script =
        "$OutputEncoding = [Console]::InputEncoding = [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)\n";
    if (shell.pwsh7) script += "$PSNativeCommandUseErrorActionPreference = $false\n";
    script += "$global:LASTEXITCODE = 0\n";
    script += command;
    script += "\n$__mint_ok = $?\n"
              "$__mint_code = $LASTEXITCODE\n"
              "if ($__mint_code -ne 0) { exit $__mint_code }\n"
              "if (-not $__mint_ok) {\n"
              "  $__mint_err = if ($Error.Count -gt 0) { $Error[0] } else { $null }\n"
              "  if ($null -eq $__mint_err -or ($__mint_err.FullyQualifiedErrorId -ne 'NativeCommandError' "
              "-and $__mint_err.FullyQualifiedErrorId -ne 'NativeCommandErrorMessage')) { exit 1 }\n"
              "}";
    return {shell.path, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", std::move(script)};
}

std::vector<std::wstring> normalized_components(const fs::path& path, bool reject_parent) {
    std::vector<std::wstring> parts;
    for (const auto& part : path) {
        if (part.empty() || part == L".") continue;
        if (part == L"..") {
            if (reject_parent)
                throw std::invalid_argument("Working directory must stay inside the workspace.");
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(part.native());
    }
    return parts;
}

ProcessResult run_process(const std::vector<std::string>& args, const WindowsStart& start,
                          std::chrono::milliseconds timeout, const std::function<bool()>& cancelled,
                          std::size_t prefix = 0, std::string_view input = {},
                          const std::function<void(std::string_view)>& on_output = {}) {
    check_cancelled(cancelled);
    if (timeout <= 0ms) throw std::invalid_argument("Invalid process timeout.");
    const auto deadline = Clock::now() + timeout;
    WindowsProcess child(args, start);
    ProcessResult result, diagnostics;
    char bytes[ProcessResult::preview_bytes];
    const auto record_output = [&](std::string_view chunk) {
        result.capture(chunk, prefix, prefix != 0);
        if (on_output) on_output(chunk);
    };
    const auto capture = [&](bool error) {
        const auto n = child.read(bytes, sizeof bytes, error);
        if (n <= 0) return false;
        const std::string_view chunk(bytes, static_cast<std::size_t>(n));
        if (error) diagnostics.capture(chunk, 4096, true);
        else record_output(chunk);
        return true;
    };

    // Drain each stream per iteration using overlapped waits so full pipes cannot starve input or cancellation.
    // 每轮使用重叠 I/O 等待读取各输出流，防止写满的管道阻塞输入或取消检查。
    if (input.empty()) child.close_input();
    for (;;) {
        check_cancelled(cancelled);
        if (child.wait(0ms)) {
            result.exit_code = child.exit_code();
            break;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            result.timed_out = true;
            break;
        }
        bool progress = capture(false);
        if (start.capture_error && capture(true)) progress = true;
        if (!input.empty()) {
            const auto n = child.write_wait(input, progress ? 0ms : 5ms);
            if (n < 0) input = {};
            else if (n > 0) {
                input.remove_prefix(static_cast<std::size_t>(n));
                progress = true;
            }
            if (input.empty()) child.close_input();
        }
        if (!progress) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            const auto slice = std::clamp(remaining, 1ms, 25ms);
            const auto n = child.read_wait(bytes, sizeof bytes, slice, false);
            if (n > 0) {
                record_output({bytes, static_cast<std::size_t>(n)});
            } else if (n < 0) {
                // Stdout closed while child is still alive; wait briefly on the process handle.
                // 标准输出提前关闭但子进程仍在运行时，短暂等待进程句柄避免空转。
                child.wait(slice);
            }
        }
    }
    child.stop();
    while (capture(false)) check_cancelled(cancelled);
    if (start.capture_error) {
        while (capture(true)) check_cancelled(cancelled);
        result.diagnostics = std::move(diagnostics.output);
    }
    if (!prefix) result.finish_preview();
    return result;
}
} // namespace（匿名命名空间）

ShellSandboxInfo shell_sandbox_info() noexcept { return {false, "unavailable"}; }

std::string_view Workspace::shell_name() noexcept {
    try {
        return resolve_powershell().pwsh7 ? "PowerShell 7" : "Windows PowerShell";
    } catch (...) {
        return "Windows PowerShell";
    }
}

struct ShellDirectory::Directory {
    HANDLE handle;
    FILE_ID_INFO id{};

    explicit Directory(const fs::path& path) {
        if (!path.is_absolute() || path.native().find(L'\0') != std::wstring::npos)
            throw std::invalid_argument("Invalid working directory.");
        handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open working directory.");
        FILE_BASIC_INFO info{};
        if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &info, sizeof info) ||
            !(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof id)) {
            CloseHandle(handle);
            throw std::runtime_error("Cannot verify working directory.");
        }
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    ~Directory() { CloseHandle(handle); }
};

ShellDirectory::ShellDirectory(const fs::path& root)
    : root_(root), directory_(std::make_unique<Directory>(root)) {}
ShellDirectory::~ShellDirectory() = default;

void ShellDirectory::verify_directory() const {
    const Directory current(root_);
    const auto& id = directory_->id;
    if (id.VolumeSerialNumber != current.id.VolumeSerialNumber ||
        std::memcmp(&id.FileId, &current.id.FileId, sizeof id.FileId) != 0)
        throw std::runtime_error("Working directory changed during review.");
}

ProcessResult ShellDirectory::run(const std::string& command, std::chrono::milliseconds timeout,
                                  const std::function<bool()>& cancelled, ShellSandbox sandbox,
                                  const fs::path& cwd,
                                  const std::function<void(std::string_view)>& on_output) const {
    verify_directory();
    fs::path effective_cwd = root_;
    std::vector<std::unique_ptr<Directory>> pins;
    if (!cwd.empty()) {
        if (cwd.native().find(L'\0') != std::wstring::npos)
            throw std::invalid_argument("Invalid working directory.");
        std::vector<std::wstring> relative_parts;
        if (cwd.is_absolute()) {
            const auto root_parts = normalized_components(root_, false);
            const auto cwd_parts = normalized_components(cwd, true);
            if (cwd_parts.size() < root_parts.size())
                throw std::invalid_argument("Working directory must stay inside the workspace.");
            for (std::size_t i = 0; i < root_parts.size(); ++i) {
                if (CompareStringOrdinal(root_parts[i].c_str(), -1, cwd_parts[i].c_str(), -1, TRUE) != CSTR_EQUAL)
                    throw std::invalid_argument("Working directory must stay inside the workspace.");
            }
            relative_parts.assign(cwd_parts.begin() + static_cast<std::ptrdiff_t>(root_parts.size()), cwd_parts.end());
        } else {
            if (cwd.has_root_path())
                throw std::invalid_argument("Working directory must stay inside the workspace.");
            relative_parts = normalized_components(cwd, true);
        }
        // Pin every directory component inside root_ to block reparse-point escapes.
        // 固定工作区内每一级目录句柄，阻止通过重解析点逃逸出工作区。
        for (const auto& part : relative_parts) {
            effective_cwd /= part;
            pins.push_back(std::make_unique<Directory>(effective_cwd));
        }
    }
    return run_process(powershell(command, sandbox), {.directory = effective_cwd, .merge_error = true},
                       timeout, cancelled, 0, {}, on_output);
}

ProcessResult ShellDirectory::run_hook(const std::string& command, std::string_view input,
                                       std::chrono::milliseconds timeout, const std::function<bool()>& cancelled,
                                       ShellSandbox sandbox) const {
    verify_directory();
    return run_process(powershell(command, sandbox), {.directory = root_, .input = true, .merge_error = true},
                       timeout, cancelled, 4096, input);
}

ProcessResult ShellDirectory::run_git(const std::vector<std::string>& args, std::chrono::milliseconds timeout,
                                      std::size_t max_bytes, const std::function<bool()>& cancelled) const {
    verify_directory();
    std::vector<std::string> argv{"git.exe", "--no-pager", "-c", "core.fsmonitor=false",
                                  "-c", "core.untrackedCache=false", "-c", "diff.external=", "-c", "core.pager=cat"};
    argv.insert(argv.end(), args.begin(), args.end());
    return run_process(argv, {.directory = root_, .capture_error = true, .git = true}, timeout, cancelled, max_bytes);
}

std::unique_ptr<BackgroundProcess> ShellDirectory::spawn_background(const std::string& command,
                                                                    ShellSandbox sandbox) const {
    verify_directory();
    auto process = std::make_unique<WindowsProcess>(powershell(command, sandbox),
                                                   WindowsStart{.directory = root_, .merge_error = true});
    return std::make_unique<BackgroundProcess>(std::move(process));
}

BackgroundProcess::BackgroundProcess(std::unique_ptr<WindowsProcess> process)
    : process_(std::move(process)), reader_([this] { read_loop(); }) {}

BackgroundProcess::~BackgroundProcess() { finish_reader(); }

bool BackgroundProcess::running() const noexcept { return process_ != nullptr; }

void BackgroundProcess::read_loop() noexcept {
    try {
        char bytes[8192];
        for (;;) {
            const auto n = process_->read_wait(bytes, sizeof bytes, 100ms);
            if (n < 0) break;
            if (n > 0) {
                append({bytes, static_cast<std::size_t>(n)});
            } else if (stop_reader_.load(std::memory_order_acquire)) {
                // Drain any bytes that arrived before teardown interrupts the wait.
                // 退出前排空已经到达但尚未读取的剩余输出。
                while (const auto rest = process_->read(bytes, sizeof bytes)) {
                    if (rest < 0) break;
                    append({bytes, static_cast<std::size_t>(rest)});
                }
                break;
            }
        }
    } catch (...) {
        const std::lock_guard lock(output_mutex_);
        truncated_ = true;
    }
}

void BackgroundProcess::finish_reader() noexcept {
    if (!process_) return;
    stop_reader_.store(true, std::memory_order_release);
    process_->stop();
    if (reader_.joinable()) reader_.join();
    // Final single-threaded drain in case cancellation woke the reader before EOF.
    // 读取线程退出后执行一次单线程排空，避免取消事件早于剩余数据唤醒线程。
    try {
        char bytes[8192];
        while (const auto n = process_->read(bytes, sizeof bytes)) {
            if (n < 0) break;
            append({bytes, static_cast<std::size_t>(n)});
        }
    } catch (...) {
        const std::lock_guard lock(output_mutex_);
        truncated_ = true;
    }
    process_.reset();
}

void BackgroundProcess::poll() {
    if (!process_ || !process_->wait(0ms)) return;
    exit_code_ = process_->exit_code();
    finish_reader();
}

bool BackgroundProcess::stop() {
    poll();
    if (!process_) return false;
    exit_code_ = 1;
    finish_reader();
    return true;
}

} // namespace mint（命名空间结束）

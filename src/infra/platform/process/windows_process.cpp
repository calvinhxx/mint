#include "platform/windows_process.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>

#include <windows.h>

namespace mint::platform {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct Close {
    void operator()(HANDLE value) const noexcept { CloseHandle(value); }
};
using Handle = std::unique_ptr<void, Close>;

[[noreturn]] void fail(const char* operation) {
    const auto code = GetLastError();
    throw std::runtime_error(std::string(operation) + " (Windows error " + std::to_string(code) + ").");
}

std::wstring wide(std::string_view text) {
    if (text.empty()) return {};
    if (text.size() > 32767 || text.find('\0') != text.npos)
        throw std::invalid_argument("Invalid child process argument.");
    std::wstring result(text.size(), L'\0');
    const auto size = static_cast<int>(text.size());
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, result.data(), size);
    if (!n) fail("Invalid UTF-8 argument");
    result.resize(n);
    return result;
}

// Double backslashes only before a literal quote or the closing quote of a CRT argument.
// 仅在参数中的字面双引号以及结尾双引号前将反斜杠加倍。
void append_argument(std::wstring& line, std::wstring_view arg) {
    if (!line.empty()) line += L' ';
    line += L'"';
    std::size_t slashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        line.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        line += c;
        slashes = 0;
    }
    line.append(slashes * 2, L'\\');
    line += L'"';
}

std::wstring variable(const std::wstring& key) {
    const auto n = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (!n) return {};
    std::wstring value(n, L'\0');
    const auto copied = GetEnvironmentVariableW(key.c_str(), value.data(), n);
    if (copied >= n) throw std::runtime_error("Child environment changed during launch.");
    value.resize(copied);
    return value;
}

bool has_extension(const fs::path& path, const wchar_t* ext) {
    return _wcsicmp(path.extension().c_str(), ext) == 0;
}

bool is_cmd_shim(const fs::path& path) {
    return has_extension(path, L".cmd") || has_extension(path, L".bat");
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (auto& ch : out)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return out;
}

std::string_view trim_ascii(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

bool has_cmd_metacharacter(std::wstring_view text) {
    return text.find_first_of(L"\r\n\0&|<>^%!\"", 0, 11) != text.npos;
}

void reject_cmd_metacharacters(std::wstring_view text) {
    if (has_cmd_metacharacter(text))
        throw std::invalid_argument("Unsafe argument for Windows .cmd/.bat shim.");
}

fs::path system_directory() {
    wchar_t system[MAX_PATH];
    const auto length = GetSystemDirectoryW(system, MAX_PATH);
    if (!length || length >= MAX_PATH) throw std::runtime_error("Cannot locate the Windows system directory.");
    return fs::path(system);
}

fs::path executable(std::wstring name, bool allow_cmd_shim) {
    const fs::path path(name);
    std::vector<fs::path> candidates;
    if (path.has_extension()) {
        if (!has_extension(path, L".exe") && !(allow_cmd_shim && is_cmd_shim(path)))
            throw std::invalid_argument(allow_cmd_shim
                                            ? "Expected a Windows .exe, .cmd, or .bat file."
                                            : "Expected a Windows .exe file. Specify the interpreter for a script.");
        candidates.push_back(path);
    } else {
        candidates.push_back(fs::path(name + L".exe"));
        if (allow_cmd_shim) {
            candidates.push_back(fs::path(name + L".cmd"));
            candidates.push_back(fs::path(name + L".bat"));
        }
    }

    if (path.has_parent_path()) {
        std::error_code error;
        for (const auto& candidate : candidates) {
            const auto full = fs::absolute(candidate);
            if (fs::is_regular_file(full, error) && !error) return full;
            error.clear();
        }
        return fs::absolute(candidates.front());
    }

    // Search explicit absolute PATH entries only. Prefer .exe before .cmd/.bat and never run from cwd.
    // 仅搜索 PATH 中显式给出的绝对目录，优先匹配 .exe，其次 .cmd/.bat，绝不从当前目录隐式运行。
    const auto paths = variable(L"PATH");
    for (const auto& candidate : candidates) {
        std::wstring_view remaining(paths);
        while (!remaining.empty()) {
            const auto end = remaining.find(L';');
            auto item = remaining.substr(0, end);
            if (item.size() >= 2 && item.front() == L'"' && item.back() == L'"')
                item = item.substr(1, item.size() - 2);
            const fs::path folder(item);
            std::error_code error;
            if (folder.is_absolute() && fs::is_regular_file(folder / candidate, error) && !error)
                return folder / candidate;
            if (end == remaining.npos) break;
            remaining.remove_prefix(end + 1);
        }
    }
    throw std::runtime_error("Cannot locate child executable on PATH.");
}

struct UnwrappedShim {
    fs::path node_exe;
    fs::path script;
};

bool valid_node_module_script(std::string_view rel_lower, std::wstring_view wide_rel) {
    if (!rel_lower.starts_with("node_modules\\") && !rel_lower.starts_with("node_modules/")) return false;
    if (!rel_lower.ends_with(".js") && !rel_lower.ends_with(".mjs") && !rel_lower.ends_with(".cjs")) return false;
    if (wide_rel.find_first_of(L":*?\r\n\0&|<>^%!\"", 0, 14) != wide_rel.npos) return false;
    const fs::path rel(wide_rel);
    for (const auto& part : rel)
        if (part == L"..") return false;
    return true;
}

bool valid_node_invoker(std::string_view token_lower) {
    return token_lower == "\"%_prog%\"" || token_lower == "\"%dp0%\\node.exe\"" ||
           token_lower == "\"%~dp0\\node.exe\"" || token_lower == "\"%dp0%/node.exe\"" ||
           token_lower == "\"%~dp0/node.exe\"" || token_lower == "node" ||
           token_lower == "node.exe" || token_lower == "\"node\"" || token_lower == "\"node.exe\"";
}

// Unwrap standard npm .cmd/.bat shims to node.exe <script.js> so arbitrary arguments skip cmd.exe.
// 将标准 npm .cmd/.bat 包装脚本直接解包为 node.exe <script.js>，避免通过 cmd.exe 传递任意参数。
std::optional<UnwrappedShim> try_unwrap_npm_shim(const fs::path& shim) {
    std::ifstream in(shim, std::ios::binary);
    if (!in) return std::nullopt;
    std::string content(8193, '\0');
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    const auto read_size = static_cast<std::size_t>(in.gcount());
    if (read_size == 0 || read_size > 8192) return std::nullopt;
    content.resize(read_size);
    if (content.find('\0') != content.npos) return std::nullopt;

    const auto lower_all = ascii_lower(content);
    bool prog_ok = true;
    bool has_prog = false;
    std::size_t pos = 0;
    while (pos < lower_all.size()) {
        const auto nl = lower_all.find('\n', pos);
        const auto line = trim_ascii(std::string_view(lower_all).substr(pos, nl == lower_all.npos ? lower_all.npos : nl - pos));
        pos = nl == lower_all.npos ? lower_all.size() : nl + 1;
        if (line.starts_with("set \"_prog=") || line.starts_with("set _prog=")) {
            has_prog = true;
            if (line != "set \"_prog=%dp0%\\node.exe\"" && line != "set \"_prog=%~dp0\\node.exe\"" &&
                line != "set \"_prog=node\"" && line != "set \"_prog=node.exe\"" &&
                line != "set _prog=%dp0%\\node.exe" && line != "set _prog=%~dp0\\node.exe" &&
                line != "set _prog=node" && line != "set _prog=node.exe") {
                prog_ok = false;
                break;
            }
        }
    }
    if (!prog_ok) return std::nullopt;

    pos = 0;
    while (pos < content.size()) {
        const auto nl = content.find('\n', pos);
        const auto raw_line = trim_ascii(std::string_view(content).substr(pos, nl == content.npos ? content.npos : nl - pos));
        pos = nl == content.npos ? content.size() : nl + 1;
        if (raw_line.size() < 4 || !raw_line.ends_with("%*")) continue;
        auto before_args = raw_line.substr(0, raw_line.size() - 2);
        if (before_args.empty() || (before_args.back() != ' ' && before_args.back() != '\t')) continue;
        before_args = trim_ascii(before_args);
        if (before_args.size() < 2 || before_args.back() != '"') continue;
        const auto open_quote = before_args.rfind('"', before_args.size() - 2);
        if (open_quote == before_args.npos) continue;
        const auto target = before_args.substr(open_quote + 1, before_args.size() - open_quote - 2);
        const auto target_lower = ascii_lower(target);
        std::size_t prefix_len = 0;
        if (target_lower.starts_with("%dp0%\\") || target_lower.starts_with("%dp0%/")) prefix_len = 6;
        else if (target_lower.starts_with("%~dp0\\") || target_lower.starts_with("%~dp0/")) prefix_len = 7;
        else continue;

        auto prefix_cmd = trim_ascii(before_args.substr(0, open_quote));
        if (const auto amp = prefix_cmd.rfind('&'); amp != prefix_cmd.npos)
            prefix_cmd = trim_ascii(prefix_cmd.substr(amp + 1));
        const auto invoker_lower = ascii_lower(prefix_cmd);
        if (!valid_node_invoker(invoker_lower)) continue;
        if (invoker_lower == "\"%_prog%\"" && !has_prog) continue;

        const auto rel_utf8 = target.substr(prefix_len);
        const auto rel_lower = target_lower.substr(prefix_len);
        std::wstring wide_rel;
        try {
            wide_rel = wide(rel_utf8);
        } catch (...) {
            continue;
        }
        if (!valid_node_module_script(rel_lower, wide_rel)) continue;
        const fs::path script = shim.parent_path() / fs::path(wide_rel);
        std::error_code error;
        if (!fs::is_regular_file(script, error) || error) continue;

        const fs::path local_node = shim.parent_path() / L"node.exe";
        if (fs::is_regular_file(local_node, error) && !error) return UnwrappedShim{local_node, script};
        try {
            return UnwrappedShim{executable(L"node.exe", false), script};
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::wstring environment(const WindowsStart& options) {
    std::map<std::wstring, std::wstring> vars;
    const auto add = [&](std::wstring key) {
        if (key.empty() || key.find(L'=') != key.npos)
            throw std::invalid_argument("Invalid child environment key.");
        for (auto& ch : key)
            if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
        if (auto value = variable(key); !value.empty()) vars[key] = std::move(value);
    };
    for (const auto* name : {L"SYSTEMROOT", L"WINDIR", L"COMSPEC", L"PATH", L"PATHEXT", L"HOME", L"USERPROFILE",
                             L"HOMEDRIVE", L"HOMEPATH", L"TMP", L"TEMP", L"LANG", L"LC_ALL", L"LOCALAPPDATA",
                             L"APPDATA", L"PROGRAMDATA", L"PROGRAMFILES", L"PROGRAMFILES(X86)", L"PROGRAMW6432"})
        add(name);
    if (options.git) {
        vars[L"GIT_TERMINAL_PROMPT"] = L"0";
        vars[L"GIT_OPTIONAL_LOCKS"] = L"0";
    } else {
        for (const auto* name : {L"USERNAME", L"PROCESSOR_ARCHITECTURE", L"NUMBER_OF_PROCESSORS", L"VCPKG_ROOT",
                                 L"VIRTUAL_ENV", L"CONDA_PREFIX", L"PYTHONPATH", L"NODE_ENV", L"CARGO_HOME",
                                 L"RUSTUP_HOME", L"GOPATH", L"GOBIN", L"GOMODCACHE", L"CC", L"CXX", L"JAVA_HOME",
                                 L"INCLUDE", L"LIB", L"LIBPATH", L"VSINSTALLDIR", L"VCINSTALLDIR", L"WINDOWSSDKDIR",
                                 L"VCTOOLSINSTALLDIR", L"CMAKE_PREFIX_PATH", L"PKG_CONFIG_PATH", L"DOTNET_ROOT",
                                 L"HTTP_PROXY", L"HTTPS_PROXY", L"NO_PROXY"}) add(name);
    }
    for (const auto* name : options.extra_environment) add(wide(name));
    // Minimal CI environments can omit PATHEXT. PowerShell needs it to resolve names like cmake.
    // 精简的 CI 环境可能缺少 PATHEXT。PowerShell 需要它才能找到 cmake 等程序。
    vars.try_emplace(L"PATHEXT", L".EXE");
    std::wstring block;
    for (const auto& [name, value] : vars) {
        block += name + L"=" + value;
        block += L'\0';
    }
    block += L'\0';
    return block;
}

Handle null_device(DWORD access) {
    SECURITY_ATTRIBUTES attrs{sizeof attrs, nullptr, TRUE};
    HANDLE file = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &attrs, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) fail("Cannot open NUL");
    return Handle(file);
}

Handle make_event() {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) fail("Cannot create child I/O event");
    return Handle(event);
}

// Keep overlapped state in heap storage so pending requests never dangle across calls or cancellation.
// 将重叠 I/O 状态存放在堆内存中，确保异步请求在多次调用或取消时不会悬空。
struct PipeReader {
    Handle pipe;
    Handle event;
    OVERLAPPED ov{};
    std::array<char, 65536> buf{};
    std::size_t ready_pos = 0;
    std::size_t ready_len = 0;
    bool pending = false;
    bool eof = false;

    std::ptrdiff_t take_ready(char* dst, std::size_t size) noexcept {
        const auto take = std::min(size, ready_len - ready_pos);
        std::memcpy(dst, buf.data() + ready_pos, take);
        ready_pos += take;
        if (ready_pos == ready_len) ready_pos = ready_len = 0;
        return static_cast<std::ptrdiff_t>(take);
    }

    void cancel() noexcept {
        if (pending && pipe) {
            CancelIoEx(pipe.get(), &ov);
            DWORD count = 0;
            GetOverlappedResult(pipe.get(), &ov, &count, TRUE);
            pending = false;
        }
        ready_pos = ready_len = 0;
    }

    std::ptrdiff_t read(char* dst, std::size_t size) {
        if (!pipe) return -1;
        if (size == 0) return 0;
        if (ready_pos < ready_len) return take_ready(dst, size);
        if (eof) return -1;
        if (pending) {
            DWORD count = 0;
            if (GetOverlappedResult(pipe.get(), &ov, &count, FALSE)) {
                pending = false;
                if (!count) {
                    eof = true;
                    return -1;
                }
                ready_pos = 0;
                ready_len = count;
                return take_ready(dst, size);
            }
            const auto err = GetLastError();
            if (err == ERROR_IO_INCOMPLETE) return 0;
            pending = false;
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_OPERATION_ABORTED) {
                eof = true;
                return -1;
            }
            fail("Child pipe read failed");
        }
        ov = {};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        DWORD count = 0;
        if (ReadFile(pipe.get(), buf.data(), static_cast<DWORD>(buf.size()), &count, &ov)) {
            if (!count) {
                eof = true;
                return -1;
            }
            ready_pos = 0;
            ready_len = count;
            return take_ready(dst, size);
        }
        const auto err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            pending = true;
            return 0;
        }
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
            eof = true;
            return -1;
        }
        fail("Child pipe read failed");
    }

    std::ptrdiff_t read_wait(char* dst, std::size_t size, std::chrono::milliseconds timeout, HANDLE cancel_event) {
        if (!pipe) return -1;
        if (size == 0) return 0;
        if (ready_pos < ready_len) return take_ready(dst, size);
        if (eof) return -1;
        if (!pending) {
            ov = {};
            ov.hEvent = event.get();
            ResetEvent(event.get());
            DWORD count = 0;
            if (ReadFile(pipe.get(), buf.data(), static_cast<DWORD>(buf.size()), &count, &ov)) {
                if (!count) {
                    eof = true;
                    return -1;
                }
                ready_pos = 0;
                ready_len = count;
                return take_ready(dst, size);
            }
            const auto err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                eof = true;
                return -1;
            }
            if (err != ERROR_IO_PENDING) fail("Child pipe read failed");
            pending = true;
        }
        const auto ms = std::clamp(timeout, 0ms, std::chrono::milliseconds(INFINITE - 1));
        HANDLE handles[2]{event.get(), cancel_event};
        const auto status = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms.count()));
        if (status == WAIT_OBJECT_0) {
            pending = false;
            DWORD count = 0;
            if (GetOverlappedResult(pipe.get(), &ov, &count, TRUE)) {
                if (!count) {
                    eof = true;
                    return -1;
                }
                ready_pos = 0;
                ready_len = count;
                return take_ready(dst, size);
            }
            const auto err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_OPERATION_ABORTED) {
                eof = true;
                return -1;
            }
            fail("Child pipe read failed");
        }
        if (status == WAIT_FAILED) {
            cancel();
            fail("Cannot wait for child pipe read");
        }
        // Cancel pending I/O cleanly on timeout or interrupt before returning.
        // 超时或中断返回前显式取消异步读取并等待内核完成。
        CancelIoEx(pipe.get(), &ov);
        DWORD count = 0;
        const BOOL ok = GetOverlappedResult(pipe.get(), &ov, &count, TRUE);
        pending = false;
        if (ok) {
            if (!count) {
                eof = true;
                return -1;
            }
            ready_pos = 0;
            ready_len = count;
            return take_ready(dst, size);
        }
        const auto err = GetLastError();
        if (err == ERROR_OPERATION_ABORTED) {
            if (count > 0) {
                ready_pos = 0;
                ready_len = count;
                return take_ready(dst, size);
            }
            return 0;
        }
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
            eof = true;
            return -1;
        }
        fail("Child pipe read cancel failed");
    }
};

struct PipeWriter {
    Handle pipe;
    Handle event;
    OVERLAPPED ov{};
    std::array<char, 65536> buf{};
    bool pending = false;
    bool broken = false;
    bool close_after_write = false;

    void cancel() noexcept {
        if (pending && pipe) {
            CancelIoEx(pipe.get(), &ov);
            DWORD count = 0;
            GetOverlappedResult(pipe.get(), &ov, &count, TRUE);
            pending = false;
        }
    }

    bool poll_pending() {
        if (!pending) return pipe && !broken && !close_after_write;
        DWORD count = 0;
        if (GetOverlappedResult(pipe.get(), &ov, &count, FALSE)) {
            pending = false;
            if (close_after_write) pipe.reset();
            return pipe && !broken && !close_after_write;
        }
        const auto err = GetLastError();
        if (err == ERROR_IO_INCOMPLETE) return false;
        pending = false;
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_NO_DATA) {
            broken = true;
            if (close_after_write) pipe.reset();
            return false;
        }
        if (close_after_write) pipe.reset();
        fail("Child pipe write failed");
    }

    void close() noexcept {
        if (!pipe) return;
        close_after_write = true;
        if (!pending) {
            pipe.reset();
            return;
        }
        DWORD count = 0;
        if (GetOverlappedResult(pipe.get(), &ov, &count, FALSE) || GetLastError() != ERROR_IO_INCOMPLETE) {
            pending = false;
            pipe.reset();
        }
    }

    bool wait_pending(HANDLE cancel_event, Clock::time_point deadline) {
        if (!pending) return pipe && !broken && !close_after_write;
        const auto remaining = std::max(0ms, std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()));
        const auto ms = std::clamp(remaining, 0ms, std::chrono::milliseconds(INFINITE - 1));
        HANDLE handles[2]{event.get(), cancel_event};
        const auto status = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms.count()));
        if (status == WAIT_OBJECT_0) {
            pending = false;
            DWORD count = 0;
            const BOOL ok = GetOverlappedResult(pipe.get(), &ov, &count, TRUE);
            if (ok) {
                if (close_after_write) pipe.reset();
                return pipe && !broken && !close_after_write;
            }
            const auto err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_NO_DATA) {
                broken = true;
                if (close_after_write) pipe.reset();
                return false;
            }
            if (close_after_write) pipe.reset();
            fail("Child pipe write failed");
        }
        if (status == WAIT_FAILED) {
            cancel();
            fail("Cannot wait for child pipe write");
        }
        return false;
    }

    std::ptrdiff_t write(std::string_view bytes) {
        if (!pipe || broken || close_after_write) return -1;
        if (bytes.empty()) return 0;
        if (pending && !poll_pending()) return broken ? -1 : 0;
        const auto take = std::min(bytes.size(), buf.size());
        std::memcpy(buf.data(), bytes.data(), take);
        ov = {};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        DWORD count = 0;
        if (WriteFile(pipe.get(), buf.data(), static_cast<DWORD>(take), &count, &ov))
            return static_cast<std::ptrdiff_t>(count);
        const auto err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            pending = true;
            return static_cast<std::ptrdiff_t>(take);
        }
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_NO_DATA) {
            broken = true;
            return -1;
        }
        fail("Child pipe write failed");
    }

    std::ptrdiff_t write_wait(std::string_view bytes, std::chrono::milliseconds timeout, HANDLE cancel_event) {
        if (!pipe || broken || close_after_write) return -1;
        if (bytes.empty()) return 0;
        const auto deadline = Clock::now() + std::max(timeout, 0ms);
        if (pending && !wait_pending(cancel_event, deadline))
            return (!pipe || broken || close_after_write) ? -1 : 0;
        const auto take = std::min(bytes.size(), buf.size());
        std::memcpy(buf.data(), bytes.data(), take);
        ov = {};
        ov.hEvent = event.get();
        ResetEvent(event.get());
        DWORD count = 0;
        if (WriteFile(pipe.get(), buf.data(), static_cast<DWORD>(take), &count, &ov))
            return static_cast<std::ptrdiff_t>(count);
        const auto err = GetLastError();
        if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_NO_DATA) {
            broken = true;
            return -1;
        }
        if (err != ERROR_IO_PENDING) fail("Child pipe write failed");
        pending = true;
        const auto remaining = std::max(0ms, std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()));
        const auto ms = std::clamp(remaining, 0ms, std::chrono::milliseconds(INFINITE - 1));
        HANDLE handles[2]{event.get(), cancel_event};
        const auto status = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms.count()));
        if (status == WAIT_OBJECT_0) {
            pending = false;
            if (GetOverlappedResult(pipe.get(), &ov, &count, TRUE))
                return static_cast<std::ptrdiff_t>(count);
            const auto done_err = GetLastError();
            if (done_err == ERROR_BROKEN_PIPE || done_err == ERROR_PIPE_NOT_CONNECTED || done_err == ERROR_NO_DATA) {
                broken = true;
                return -1;
            }
            fail("Child pipe write failed");
        }
        if (status == WAIT_FAILED) {
            cancel();
            fail("Cannot wait for child pipe write");
        }
        // Cancel pending I/O cleanly on timeout or interrupt before returning.
        // 超时或中断返回前显式取消异步写入并等待内核完成。
        CancelIoEx(pipe.get(), &ov);
        count = 0;
        const BOOL ok = GetOverlappedResult(pipe.get(), &ov, &count, TRUE);
        pending = false;
        if (ok) return static_cast<std::ptrdiff_t>(count);
        const auto cancel_err = GetLastError();
        if (cancel_err == ERROR_OPERATION_ABORTED) return static_cast<std::ptrdiff_t>(count);
        if (cancel_err == ERROR_BROKEN_PIPE || cancel_err == ERROR_PIPE_NOT_CONNECTED || cancel_err == ERROR_NO_DATA) {
            broken = true;
            return -1;
        }
        fail("Child pipe write cancel failed");
    }
};

// The server end is local and overlapped. Only the child inherits the synchronous client end.
// 服务端仅限本机访问并使用重叠 I/O，只有子进程继承同步客户端句柄。
Handle pipe_end(Handle& parent_pipe, Handle& parent_event, bool input) {
    std::random_device random;
    const auto name = L"\\\\.\\pipe\\mint-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                      std::to_wstring(random()) + L"-" + std::to_wstring(random());
    const auto access = input ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND;
    const auto pipe = CreateNamedPipeW(name.c_str(), access | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) fail("Cannot create child pipe");
    parent_pipe.reset(pipe);
    parent_event = make_event();
    SECURITY_ATTRIBUTES attrs{sizeof attrs, nullptr, TRUE};
    const auto client = CreateFileW(name.c_str(), input ? GENERIC_READ : GENERIC_WRITE, 0, &attrs, OPEN_EXISTING,
                                    SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (client == INVALID_HANDLE_VALUE) fail("Cannot connect child pipe");
    return Handle(client);
}

struct Attributes {
    std::vector<unsigned char> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list;
    Attributes() {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
        storage.resize(bytes);
        list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 2, 0, &bytes)) fail("Cannot initialize child attributes");
    }
    ~Attributes() { DeleteProcThreadAttributeList(list); }
    void set(DWORD_PTR key, HANDLE* items, SIZE_T count) {
        if (!UpdateProcThreadAttribute(list, 0, key, items, count * sizeof(HANDLE), nullptr, nullptr))
            fail("Cannot isolate child process");
    }
};
} // namespace（匿名命名空间）

struct WindowsProcess::State {
    Handle job, process, cancel;
    PipeWriter input;
    PipeReader output, error;
};

WindowsProcess::WindowsProcess(const std::vector<std::string>& argv, const WindowsStart& options)
    : state_(std::make_unique<State>()) {
    if (argv.empty() || argv.front().empty() || (options.capture_error && options.merge_error) ||
        options.directory.native().find(L'\0') != std::wstring::npos)
        throw std::invalid_argument("Invalid child process options.");
    auto app = executable(wide(argv.front()), options.allow_cmd_shim);
    std::wstring line;
    if (options.allow_cmd_shim && is_cmd_shim(app)) {
        if (auto unwrapped = try_unwrap_npm_shim(app)) {
            app = std::move(unwrapped->node_exe);
            append_argument(line, app.native());
            append_argument(line, unwrapped->script.native());
            for (std::size_t i = 1; i < argv.size(); ++i) append_argument(line, wide(argv[i]));
        } else {
            // Invoke cmd.exe with /d /s /c and reject metacharacters to prevent injection.
            // 使用 cmd.exe /d /s /c 调用脚本并严格拒绝元字符，防止命令注入。
            const auto shim = app;
            reject_cmd_metacharacters(shim.native());
            app = system_directory() / L"cmd.exe";
            append_argument(line, app.native());
            line += L" /d /s /c \"\"";
            line += shim.native();
            line += L'"';
            for (std::size_t i = 1; i < argv.size(); ++i) {
                const auto arg = wide(argv[i]);
                reject_cmd_metacharacters(arg);
                line += L" \"";
                line += arg;
                line += L'"';
            }
            line += L'"';
        }
    } else {
        append_argument(line, app.native());
        for (std::size_t i = 1; i < argv.size(); ++i) append_argument(line, wide(argv[i]));
    }
    if (line.size() >= 32767) throw std::invalid_argument("Child command line is too long.");
    auto env = environment(options);
    auto& state = *state_;
    state.cancel = make_event();
    auto input = options.input ? pipe_end(state.input.pipe, state.input.event, true) : null_device(GENERIC_READ);
    auto output = pipe_end(state.output.pipe, state.output.event, false);
    Handle error;
    if (!options.merge_error)
        error = options.capture_error ? pipe_end(state.error.pipe, state.error.event, false) : null_device(GENERIC_WRITE);

    state.job.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!state.job || !SetInformationJobObject(state.job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits))
        fail("Cannot configure child job");

    // Assign the job atomically at creation. No child code can run before the lifetime limit applies.
    // 创建时原子加入作业对象，生命周期限制生效前不允许执行子进程代码。
    HANDLE allowed[]{input.get(), output.get(), error.get()};
    HANDLE job = state.job.get();
    Attributes attributes;
    attributes.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, allowed, error ? 3 : 2);
    attributes.set(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, 1);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.get();
    startup.StartupInfo.hStdOutput = output.get();
    startup.StartupInfo.hStdError = error ? error.get() : output.get();
    startup.lpAttributeList = attributes.list;
    PROCESS_INFORMATION process{};
    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW;
    if (!CreateProcessW(app.c_str(), line.data(), nullptr, nullptr, TRUE, flags, env.data(),
                        options.directory.empty() ? nullptr : options.directory.c_str(), &startup.StartupInfo, &process))
        fail("Cannot start child process");
    state.process.reset(process.hProcess);
    CloseHandle(process.hThread);
}

WindowsProcess::~WindowsProcess() {
    stop();
    if (!state_) return;
    // Cancel any leftover non-blocking overlapped operations before freeing state buffers.
    // 在释放状态缓冲区前，取消所有残留的非阻塞重叠 I/O 操作。
    state_->input.cancel();
    state_->output.cancel();
    state_->error.cancel();
}

std::ptrdiff_t WindowsProcess::read(char* buffer, std::size_t size, bool error) {
    auto& reader = error ? state_->error : state_->output;
    return reader.read(buffer, size);
}

std::ptrdiff_t WindowsProcess::write(std::string_view bytes) {
    return state_->input.write(bytes);
}

std::ptrdiff_t WindowsProcess::read_wait(char* buffer, std::size_t size, std::chrono::milliseconds timeout, bool error) {
    auto& reader = error ? state_->error : state_->output;
    return reader.read_wait(buffer, size, timeout, state_->cancel.get());
}

std::ptrdiff_t WindowsProcess::write_wait(std::string_view bytes, std::chrono::milliseconds timeout) {
    return state_->input.write_wait(bytes, timeout, state_->cancel.get());
}

void WindowsProcess::interrupt_io() noexcept {
    if (state_ && state_->cancel) SetEvent(state_->cancel.get());
}

void WindowsProcess::close_input() noexcept {
    if (state_) state_->input.close();
}

bool WindowsProcess::wait(std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + std::clamp(timeout, 0ms, std::chrono::milliseconds(INFINITE - 1));
    for (;;) {
        const auto remaining = std::max(0ms, std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now()));
        const auto ms = static_cast<DWORD>(std::clamp(remaining, 0ms, std::chrono::milliseconds(INFINITE - 1)).count());
        if (state_->input.close_after_write && state_->input.pending) {
            HANDLE handles[2]{state_->process.get(), state_->input.event.get()};
            const auto status = WaitForMultipleObjects(2, handles, FALSE, ms);
            if (status == WAIT_FAILED) fail("Cannot check child status");
            if (status == WAIT_OBJECT_0) return true;
            if (status == WAIT_OBJECT_0 + 1) {
                state_->input.poll_pending();
                continue;
            }
            return false;
        }
        const auto status = WaitForSingleObject(state_->process.get(), ms);
        if (status == WAIT_FAILED) fail("Cannot check child status");
        return status == WAIT_OBJECT_0;
    }
}

int WindowsProcess::exit_code() const {
    DWORD code = 0;
    if (!GetExitCodeProcess(state_->process.get(), &code)) fail("Cannot read child exit code");
    return static_cast<int>(code);
}

void WindowsProcess::stop() noexcept {
    if (!state_) return;
    if (state_->job) {
        TerminateJobObject(state_->job.get(), 1);
        state_->job.reset();
        WaitForSingleObject(state_->process.get(), 1000);
    }
    interrupt_io();
}
} // namespace mint::platform（命名空间结束）

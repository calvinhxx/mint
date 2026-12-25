#include "platform/desktop.h"
#include "platform/child_process.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace mint::platform {
namespace {

constexpr std::size_t max_editor_bytes = 1024u * 1024u;
constexpr std::size_t max_clipboard_bytes = 4u * 1024u * 1024u;

struct TempFileGuard {
    std::string path;
    ~TempFileGuard() {
        if (!path.empty()) ::unlink(path.c_str());
    }
};

struct FdGuard {
    int fd = -1;
    ~FdGuard() {
        if (fd >= 0) ::close(fd);
    }
};

struct ChildGuard {
    int pid = -1;
    ~ChildGuard() {
        if (pid > 0) stop_child_group(pid);
    }
};

bool non_empty_env(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0';
}

std::string find_executable(const char* name) {
    for (const char* dir : {"/usr/bin/", "/bin/", "/usr/local/bin/", "/opt/homebrew/bin/"}) {
        std::string candidate(dir);
        candidate += name;
        if (::access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    return {};
}

const char* find_default_editor() noexcept {
    for (const char* candidate : {"/usr/bin/vi", "/bin/vi", "/usr/bin/nano", "/bin/nano"}) {
        if (::access(candidate, X_OK) == 0) return candidate;
    }
    return nullptr;
}

// Split an editor command string into argv entries without invoking a shell.
// 在不调用 Shell 的前提下将编辑器命令字符串拆分为 argv 列表。
std::vector<std::string> split_command(std::string_view command) {
    std::vector<std::string> args;
    std::size_t pos = 0;
    while (pos < command.size()) {
        while (pos < command.size() && (command[pos] == ' ' || command[pos] == '\t')) ++pos;
        if (pos >= command.size()) break;
        std::string current;
        char quote = '\0';
        while (pos < command.size()) {
            const char ch = command[pos];
            if (ch == '\0') throw std::runtime_error("Invalid NUL character in editor command.");
            if (quote == '\0' && (ch == ' ' || ch == '\t')) break;
            if (quote == '\'') {
                if (ch == '\'') quote = '\0';
                else current.push_back(ch);
                ++pos;
                continue;
            }
            if (quote == '"') {
                if (ch == '"') {
                    quote = '\0';
                    ++pos;
                    continue;
                }
                if (ch == '\\' && pos + 1 < command.size()) {
                    const char next = command[pos + 1];
                    if (next == '"' || next == '\\' || next == '$' || next == '`') {
                        current.push_back(next);
                        pos += 2;
                        continue;
                    }
                }
                current.push_back(ch);
                ++pos;
                continue;
            }
            if (ch == '\'' || ch == '"') {
                quote = ch;
                ++pos;
                continue;
            }
            if (ch == '\\') {
                if (pos + 1 >= command.size())
                    throw std::runtime_error("Trailing escape in editor command.");
                current.push_back(command[pos + 1]);
                pos += 2;
                continue;
            }
            current.push_back(ch);
            ++pos;
        }
        if (quote != '\0') throw std::runtime_error("Unclosed quote in editor command.");
        args.push_back(std::move(current));
    }
    if (args.empty() || args.front().empty())
        throw std::runtime_error("Editor command is empty.");
    return args;
}

std::vector<std::string> resolve_editor_command() {
    for (const char* name : {"MINT_EDITOR", "VISUAL", "EDITOR"}) {
        const char* value = std::getenv(name);
        if (value && *value != '\0') return split_command(value);
    }
    if (const char* fallback = find_default_editor()) return {fallback};
    throw std::runtime_error("No external editor is configured or available.");
}

std::string create_temp_file(std::string_view initial_text) {
    std::string base = "/tmp";
    if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir && *tmpdir == '/') {
        base = tmpdir;
        while (base.size() > 1 && base.back() == '/') base.pop_back();
    }
    std::string tmpl = base + "/mint-prompt-XXXXXX";
    const int fd = ::mkstemp(tmpl.data());
    if (fd < 0) throw std::runtime_error("Cannot create temporary editor file.");
    FdGuard fd_guard{fd};
    if (::fchmod(fd, 0600) != 0) {
        ::unlink(tmpl.c_str());
        throw std::runtime_error("Cannot restrict temporary editor file permissions.");
    }
    std::size_t written = 0;
    while (written < initial_text.size()) {
        const auto n = ::write(fd, initial_text.data() + written, initial_text.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::unlink(tmpl.c_str());
            throw std::runtime_error("Cannot write temporary editor file.");
        }
        if (n == 0) {
            ::unlink(tmpl.c_str());
            throw std::runtime_error("Cannot write temporary editor file.");
        }
        written += static_cast<std::size_t>(n);
    }
    const int close_rc = ::close(fd);
    fd_guard.fd = -1;
    if (close_rc != 0) {
        ::unlink(tmpl.c_str());
        throw std::runtime_error("Cannot close temporary editor file.");
    }
    return tmpl;
}

std::string read_temp_file_bounded(const std::string& path) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) throw std::runtime_error("Cannot read temporary editor file.");
    FdGuard guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) throw std::runtime_error("Cannot inspect temporary editor file.");
    if (!S_ISREG(st.st_mode)) throw std::runtime_error("Temporary editor file is not a regular file.");
    if (st.st_size < 0 || static_cast<std::uintmax_t>(st.st_size) > max_editor_bytes)
        throw std::runtime_error("Edited text exceeds 1 MiB.");

    std::string out;
    out.reserve(static_cast<std::size_t>(st.st_size));
    char buffer[8192];
    for (;;) {
        const auto n = ::read(fd, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot read temporary editor file.");
        }
        if (n == 0) break;
        const auto chunk = static_cast<std::size_t>(n);
        if (out.size() > max_editor_bytes || chunk > max_editor_bytes - out.size())
            throw std::runtime_error("Edited text exceeds 1 MiB.");
        out.append(buffer, chunk);
    }
    return out;
}

std::vector<std::string> select_clipboard_command() {
    if (non_empty_env("WAYLAND_DISPLAY")) {
        if (auto tool = find_executable("wl-paste"); !tool.empty())
            return {std::move(tool), "--type", "image/png"};
    }
    if (non_empty_env("DISPLAY")) {
        if (auto tool = find_executable("xclip"); !tool.empty())
            return {std::move(tool), "-selection", "clipboard", "-t", "image/png", "-o"};
    }
    if (auto tool = find_executable("pngpaste"); !tool.empty())
        return {std::move(tool), "-"};
    return {};
}

std::string read_bounded_pipe(const Pipe& pipe, std::size_t max_bytes) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::string out;
    char buffer[8192];
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) throw std::runtime_error("Timed out reading clipboard image.");
        const auto timeout = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{pipe.reader, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot read clipboard image pipe.");
        }
        if (ready == 0) throw std::runtime_error("Timed out reading clipboard image.");
        const auto n = ::read(pipe.reader, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            throw std::runtime_error("Cannot read clipboard image pipe.");
        }
        if (n == 0) break;
        const auto chunk = static_cast<std::size_t>(n);
        if (out.size() > max_bytes || chunk > max_bytes - out.size())
            throw std::runtime_error("Clipboard image exceeds 4 MiB.");
        out.append(buffer, chunk);
    }
    return out;
}

} // namespace（匿名命名空间）

bool external_editor_available() noexcept {
    return non_empty_env("MINT_EDITOR") || non_empty_env("VISUAL") ||
           non_empty_env("EDITOR") || find_default_editor() != nullptr;
}

std::optional<std::string> launch_external_editor(std::string_view initial_text) {
    if (initial_text.size() > max_editor_bytes)
        throw std::runtime_error("Initial editor text exceeds 1 MiB.");
    auto argv = resolve_editor_command();
    TempFileGuard guard{create_temp_file(initial_text)};
    argv.push_back(guard.path);

    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (auto& arg : argv) args.push_back(arg.data());
    args.push_back(nullptr);

    // Fork and exec directly so the interactive editor inherits stdin, stdout, and stderr.
    // 直接使用 fork/execvp，让交互式编辑器继承标准输入、输出与错误流。
    const pid_t pid = ::fork();
    if (pid < 0) throw std::runtime_error("Cannot fork external editor process.");
    if (pid == 0) {
        ::execvp(args.front(), args.data());
        ::_exit(127);
    }

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) throw std::runtime_error("Failed waiting for external editor.");
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return std::nullopt;

    auto result = read_temp_file_bounded(guard.path);
    if (result.empty() && initial_text.empty()) return std::nullopt;
    return result;
}

bool clipboard_image_available() noexcept {
    try {
        return !select_clipboard_command().empty();
    } catch (...) {
        return false;
    }
}

ClipboardImage read_clipboard_image() {
    const auto argv = select_clipboard_command();
    if (argv.empty()) {
        throw std::runtime_error(
            "Clipboard image reading is unavailable (requires wl-paste, xclip, or pngpaste).");
    }
    Pipe from_child(Pipe::Direction::FromChild);
    const auto env = child_environment({"PATH", "HOME", "DISPLAY", "WAYLAND_DISPLAY",
                                        "XDG_RUNTIME_DIR", "XAUTHORITY", "LANG", "LC_ALL"});
    ChildGuard child{spawn_child(argv, env, ChildIO{.output = from_child.writer},
                                 "Could not launch clipboard image reader.")};
    from_child.close_writer();
    auto bytes = read_bounded_pipe(from_child, max_clipboard_bytes);
    from_child.close_reader();

    int status = 0;
    while (::waitpid(child.pid, &status, 0) < 0) {
        if (errno != EINTR) throw std::runtime_error("Failed waiting for clipboard image reader.");
    }
    child.pid = -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("Clipboard does not contain a readable PNG image.");
    if (bytes.empty()) throw std::runtime_error("Clipboard image is empty.");
    return ClipboardImage{"image/png", std::move(bytes)};
}

} // namespace mint::platform（命名空间结束）

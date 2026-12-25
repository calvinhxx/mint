#include "platform/keychain.h"
#include "platform/child_process.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace mint::platform {
namespace {

constexpr std::size_t max_key_bytes = 4096;
constexpr std::size_t max_read_bytes = max_key_bytes + 2; // Allow trailing CRLF before trimming.（允许裁剪前的末尾 CRLF。）
constexpr const char* service_label = "Mint CLI provider key";

struct ChildGuard {
    int pid = -1;
    ~ChildGuard() {
        if (pid > 0) stop_child_group(pid);
    }
};

const char* find_secret_tool() noexcept {
    for (const char* candidate : {"/usr/bin/secret-tool", "/bin/secret-tool"}) {
        if (::access(candidate, X_OK) == 0) return candidate;
    }
    return nullptr;
}

bool has_dbus_session() noexcept {
    const char* address = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    return address != nullptr && *address != '\0';
}

const char* require_secret_tool() {
    const char* tool = find_secret_tool();
    if (!tool || !has_dbus_session()) {
        throw std::runtime_error(
            "Linux Secret Service is unavailable (requires secret-tool and DBUS_SESSION_BUS_ADDRESS).");
    }
    return tool;
}

void validate_account(std::string_view account) {
    if (account.empty() || account.size() > 1024 || account.find('\0') != account.npos)
        throw std::runtime_error("Invalid Linux Secret Service account name.");
}

std::vector<std::string> secret_tool_environment() {
    return child_environment({"PATH", "HOME", "USER", "LANG", "LC_ALL",
                              "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR",
                              "GNOME_KEYRING_CONTROL", "DISPLAY"});
}

int wait_for_exit(ChildGuard& child) {
    int status = 0;
    while (::waitpid(child.pid, &status, 0) < 0) {
        if (errno != EINTR) throw std::runtime_error("Failed waiting for secret-tool.");
    }
    child.pid = -1;
    return status;
}

bool exited_zero(int status) noexcept {
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int remaining_ms(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

void write_all_pipe(const Pipe& pipe, std::string_view data) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::size_t written = 0;
    while (written < data.size()) {
        const auto timeout = remaining_ms(deadline);
        if (timeout == 0) throw std::runtime_error("Timed out sending provider key to secret-tool.");
        pollfd pfd{pipe.writer, POLLOUT, 0};
        const int ready = ::poll(&pfd, 1, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot write provider key to secret-tool.");
        }
        if (ready == 0) throw std::runtime_error("Timed out sending provider key to secret-tool.");
        const auto n = pipe.write(data.substr(written));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            throw std::runtime_error("Cannot write provider key to secret-tool.");
        }
        if (n == 0) throw std::runtime_error("secret-tool closed input prematurely.");
        written += static_cast<std::size_t>(n);
    }
}

std::string read_bounded_pipe(const Pipe& pipe) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    std::string out;
    char buffer[1024];
    for (;;) {
        const auto timeout = remaining_ms(deadline);
        if (timeout == 0) throw std::runtime_error("Timed out reading provider key from secret-tool.");
        pollfd pfd{pipe.reader, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot read provider key from secret-tool.");
        }
        if (ready == 0) throw std::runtime_error("Timed out reading provider key from secret-tool.");
        const auto n = ::read(pipe.reader, buffer, sizeof(buffer));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            throw std::runtime_error("Cannot read provider key from secret-tool.");
        }
        if (n == 0) break;
        const auto chunk = static_cast<std::size_t>(n);
        if (out.size() > max_read_bytes || chunk > max_read_bytes - out.size())
            throw std::runtime_error("Invalid Linux Secret Service item length.");
        out.append(buffer, chunk);
    }
    return out;
}

} // namespace（匿名命名空间）

bool keychain_available() noexcept {
    return find_secret_tool() != nullptr && has_dbus_session();
}

std::string_view keychain_backend_name() noexcept { return "Linux Secret Service"; }

void store_keychain_key(std::string_view account, std::string_view key) {
    if (key.empty() || key.size() > max_key_bytes)
        throw std::runtime_error("Invalid Linux Secret Service item length.");
    validate_account(account);
    const char* tool = require_secret_tool();
    // Pass the secret over stdin instead of argv so it never appears in process listings.
    // 通过标准输入而非命令行参数传递密钥，避免暴露在进程列表中。
    const std::vector<std::string> argv{
        tool, "store",
        std::string("--label=") + service_label,
        "service", service_label,
        "account", std::string(account),
    };
    Pipe to_child(Pipe::Direction::ToChild);
    ChildGuard child{spawn_child(argv, secret_tool_environment(), ChildIO{.input = to_child.reader},
                                 "Could not run secret-tool to save provider key.")};
    to_child.close_reader();
    write_all_pipe(to_child, key);
    to_child.close_writer();
    if (!exited_zero(wait_for_exit(child)))
        throw std::runtime_error("Could not save this provider key to Linux Secret Service.");
}

std::string read_keychain_key(std::string_view account) {
    validate_account(account);
    const char* tool = require_secret_tool();
    const std::vector<std::string> argv{
        tool, "lookup",
        "service", service_label,
        "account", std::string(account),
    };
    Pipe from_child(Pipe::Direction::FromChild);
    ChildGuard child{spawn_child(argv, secret_tool_environment(), ChildIO{.output = from_child.writer},
                                 "Could not run secret-tool to read provider key.")};
    from_child.close_writer();
    auto out = read_bounded_pipe(from_child);
    from_child.close_reader();
    if (!exited_zero(wait_for_exit(child))) {
        throw std::runtime_error(
            "Cannot read the Mint provider key from Linux Secret Service. Reconnect or use its environment variable.");
    }
    if (out.ends_with("\r\n")) out.resize(out.size() - 2);
    else if (out.ends_with('\n')) out.pop_back();
    if (out.empty() || out.size() > max_key_bytes)
        throw std::runtime_error("Invalid Linux Secret Service item length.");
    return out;
}

void delete_keychain_key(std::string_view account) {
    validate_account(account);
    const char* tool = require_secret_tool();
    const std::vector<std::string> argv{
        tool, "clear",
        "service", service_label,
        "account", std::string(account),
    };
    ChildGuard child{spawn_child(argv, secret_tool_environment(), ChildIO{},
                                 "Could not run secret-tool to delete provider key.")};
    if (!exited_zero(wait_for_exit(child)))
        throw std::runtime_error("Could not delete this provider key from Linux Secret Service.");
}

} // namespace mint::platform（命名空间结束）

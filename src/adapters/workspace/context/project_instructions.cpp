#include "workspace/project_instructions.h"
#include "core/text.h"
#include "files/paths.h"
#include "platform/paths.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <deque>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mint {
namespace {
namespace fs = std::filesystem;

[[noreturn]] void read_error() { throw std::runtime_error("Cannot read AGENTS.md."); }
[[noreturn]] void invalid_file() { throw std::runtime_error("AGENTS.md must be a regular file without links."); }
[[noreturn]] void too_large() { throw std::runtime_error("AGENTS.md exceeds 16 KiB."); }
[[noreturn]] void invalid_path() {
    throw std::invalid_argument("Invalid AGENTS.md target. Use a visible workspace path without links.");
}
[[noreturn]] void missing_path() { throw std::invalid_argument("AGENTS.md target path does not exist."); }

#ifdef _WIN32
using Handle = HANDLE;
const auto invalid = INVALID_HANDLE_VALUE;
void close_file(Handle handle) { CloseHandle(handle); }
Handle open_rules(const fs::path& path) {
    return CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}
#else
using Handle = int;
constexpr int invalid = -1;
void close_file(Handle handle) { ::close(handle); }
Handle open_rules(const fs::path& path, int directory = AT_FDCWD) {
    return ::openat(directory, path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
}
#endif

struct File {
    explicit File(Handle value) : handle(value) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { if (handle != invalid) close_file(handle); }
    Handle handle;
};

std::optional<std::string> read_rules(const File& file) {
    // Validate the opened handle before reading. Never follow a link or wait for a FIFO writer.
    // 读取前校验已打开的句柄，避免跟随链接或等待命名管道写入端。
#ifdef _WIN32
    if (file.handle == invalid) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return std::nullopt;
        read_error();
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file.handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(file.handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) ||
        info.nNumberOfLinks != 1) invalid_file();
    if (info.nFileSizeHigh || info.nFileSizeLow > max_project_instructions_bytes) too_large();
    const auto size = static_cast<std::size_t>(info.nFileSizeLow);
#else
    if (file.handle == invalid) {
        if (errno == ENOENT) return std::nullopt;
        if (errno == ELOOP) invalid_file();
        read_error();
    }
    struct stat info{};
    if (::fstat(file.handle, &info) != 0 || info.st_size < 0) read_error();
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1) invalid_file();
    if (!(info.st_mode & 0444)) read_error();
    if (static_cast<std::uintmax_t>(info.st_size) > max_project_instructions_bytes) too_large();
    const auto size = static_cast<std::size_t>(info.st_size);
#endif

    // One extra byte detects growth without admitting a truncated set of rules.
    // 多读一个字节检测文件增长，避免使用截断的规则。
    std::string bytes(size + 1, '\0');
    std::size_t count = 0;
    while (count < bytes.size()) {
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(file.handle, bytes.data() + count, static_cast<DWORD>(bytes.size() - count), &n, nullptr))
            read_error();
#else
        const auto n = ::read(file.handle, bytes.data() + count, bytes.size() - count);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) read_error();
#endif
        if (!n) break;
        count += static_cast<std::size_t>(n);
    }
    if (count != size) throw std::runtime_error("AGENTS.md changed while reading.");
    bytes.resize(size);
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0, 3);
    if (!is_text(bytes) || unsafe_display(bytes)) throw std::runtime_error("AGENTS.md must be safe UTF-8 text.");
    if (bytes.find_first_not_of(" \t\r\n") == bytes.npos) return std::string{};
    if (bytes.find('\r') != bytes.npos) return clean_output(bytes);
    return bytes;
}

struct DirRules {
    std::string filename = "AGENTS.md";
    std::optional<std::string> text;
};

std::optional<std::string> read_global_rules() {
    const auto home = platform::mint_home();
    if (!home || home->empty() || !home->is_absolute() ||
        home->native().find('\0') != fs::path::string_type::npos)
        return std::nullopt;
    return read_rules(File(open_rules(*home / "AGENTS.md")));
}

// Only descend into actual directories. A final regular file uses its parent's rules.
// 只进入真实目录。若目标是普通文件，则采用其父目录的规则。
using DirectoryId = std::pair<std::uint64_t, std::uint64_t>;
#ifdef _WIN32
using Root = fs::path;

class Cursor {
    fs::path path_;
    std::deque<File> held_;

    // Keep each ancestor open without write/delete sharing while resolving child names.
    // 解析子项名称期间持有各级祖先的句柄，不共享写入或删除权限。
    void pin() {
        const auto& file = held_.emplace_back(CreateFileW(
            path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        if (file.handle == invalid || !GetFileInformationByHandle(file.handle, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) invalid_path();
        identity = {info.dwVolumeSerialNumber,
                    (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
    }

public:
    DirectoryId identity{};
    explicit Cursor(const Root& root) : path_(root) { pin(); }

    bool descend(const fs::path& part, bool last, bool create) {
        if (part.native().find(L':') != std::wstring::npos || part.native().back() == L'.' ||
            part.native().back() == L' ') invalid_path();
        path_ /= part;
        const auto attributes = GetFileAttributesW(path_.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            if (GetLastError() != ERROR_FILE_NOT_FOUND) invalid_path();
            if (last && create) return false;
            missing_path();
        }
        if (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) invalid_path();
        if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (last) return false;
            invalid_path();
        }
        pin();
        return true;
    }

    DirRules read() const {
        if (auto agents = read_rules(File(open_rules(path_ / "AGENTS.md"))))
            return {"AGENTS.md", std::move(agents)};
        if (auto claude = read_rules(File(open_rules(path_ / "CLAUDE.md"))))
            return {"CLAUDE.md", std::move(claude)};
        return {"AGENTS.md", std::nullopt};
    }
};
#else
constexpr auto directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;

struct Root {
    explicit Root(const fs::path& path) : directory(::open(path.c_str(), directory_flags)) {
        if (directory.handle == invalid) invalid_path();
    }
    File directory;
};

class Cursor {
    int root_;
    File current_{invalid};
    int directory() const { return current_.handle == invalid ? root_ : current_.handle; }

public:
    DirectoryId identity{};
    explicit Cursor(const Root& root) : root_(root.directory.handle) {}

    bool descend(const fs::path& part, bool last, bool create) {
        struct stat info{};
        if (::fstatat(directory(), part.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT) invalid_path();
            if (last && create) return false;
            missing_path();
        }
        if (last && S_ISREG(info.st_mode)) return false;
        if (!S_ISDIR(info.st_mode)) invalid_path();
        // Pin the inspected directory and open the next component relative to this handle.
        // 固定已检查的目录，后续路径分量始终相对此句柄打开。
        File child(::openat(directory(), part.c_str(), directory_flags));
        struct stat opened{};
        if (child.handle == invalid || ::fstat(child.handle, &opened) != 0 ||
            info.st_dev != opened.st_dev || info.st_ino != opened.st_ino) invalid_path();
        std::swap(current_.handle, child.handle);
        identity = {static_cast<std::uint64_t>(opened.st_dev), static_cast<std::uint64_t>(opened.st_ino)};
        return true;
    }

    DirRules read() const {
        if (auto agents = read_rules(File(open_rules("AGENTS.md", directory()))))
            return {"AGENTS.md", std::move(agents)};
        if (auto claude = read_rules(File(open_rules("CLAUDE.md", directory()))))
            return {"CLAUDE.md", std::move(claude)};
        return {"AGENTS.md", std::nullopt};
    }
};
#endif

struct Snapshot {
    explicit Snapshot(const fs::path& path) : root(path) {}
    Root root;
    std::mutex mutex;
    bool global_loaded = false;
    std::optional<std::string> global_text;
    std::map<std::string, DirRules> files;
    std::map<std::pair<std::string, DirectoryId>, std::string> spellings;

    ProjectRules resolve(std::string_view relative, bool create) {
        if (relative.empty() || relative.size() > 4096 || !is_text(relative) || unsafe_display(relative) ||
            relative.find_first_of("\t\r\n") != relative.npos) invalid_path();
        const fs::path path(std::u8string(relative.begin(), relative.end()));
        if (path.has_root_path()) invalid_path();

        Cursor cursor(root);
        ProjectRules rules;
        std::size_t bytes = 0;
        {
            // Load ~/.mint/AGENTS.md once per snapshot ahead of project root instructions.
            // 每轮快照仅加载一次 ~/.mint/AGENTS.md，置于项目根目录规则之前。
            const std::lock_guard lock(mutex);
            if (!global_loaded) {
                global_loaded = true;
                global_text = read_global_rules();
            }
            if (global_text && !global_text->empty()) {
                bytes += global_text->size();
                if (bytes > max_project_context_bytes)
                    throw std::runtime_error("Combined AGENTS.md guidance exceeds 32 KiB.");
                rules.push_back({"~/.mint/AGENTS.md", *global_text});
            }
        }
        std::string prefix;
        const auto append = [&](const std::string& component) {
            // Share first observations across workers, including the absence of a file.
            // 各工作线程共用首次读取结果，包括文件缺失的情况。
            const std::lock_guard lock(mutex);
            // Keep one spelling of each directory on case-insensitive or normalizing filesystems.
            // 对忽略大小写或规范化文件名的文件系统，每个目录只保留一种拼写。
            if (!component.empty()) {
                if (cursor.identity.second)
                    prefix += spellings.try_emplace(std::pair{prefix, cursor.identity}, component).first->second;
                else prefix += component;
                prefix += '/';
            }
            auto it = files.find(prefix);
            if (it == files.end()) {
                try {
                    it = files.emplace(prefix, cursor.read()).first;
                } catch (const std::runtime_error& error) {
                    const auto name = prefix + "AGENTS.md";
                    if (name == "AGENTS.md") throw;
                    throw std::runtime_error(name + "  " + error.what());
                }
            }
            const auto& text = it->second.text;
            if (!text) return;
            bytes += text->size();
            if (bytes > max_project_context_bytes)
                throw std::runtime_error("Combined AGENTS.md guidance exceeds 32 KiB.");
            rules.push_back({prefix + it->second.filename, *text});
        };
        append({});
        std::size_t depth = 0;
        for (auto next = path.begin(); next != path.end();) {
            const auto part = *next++;
            if (part.empty() || part == ".") continue;
            if (part.has_root_path() || ++depth > 128) invalid_path();
            const bool last = next == path.end();
            const auto component = workspace_detail::utf8(part);
            if (component.starts_with('.') && !workspace_detail::allowed_dot_component(component, last))
                invalid_path();
            if (!cursor.descend(part, last, create)) break;
            append(component);
        }
        return rules;
    }
};

} // namespace（匿名命名空间）

std::optional<std::string> load_project_instructions(const std::filesystem::path& root) {
    if (root.native().find('\0') != fs::path::string_type::npos) read_error();
    return read_rules(File(open_rules(root / "AGENTS.md")));
}

ProjectResolver make_project_resolver(const std::filesystem::path& root) {
    if (root.empty() || root.native().find('\0') != fs::path::string_type::npos) invalid_path();
    return [snapshot = std::make_shared<Snapshot>(root)](std::string_view path, bool create) {
        return snapshot->resolve(path, create);
    };
}

} // namespace mint（命名空间结束）

#include "edit_file.h"
#include "files/paths.h"
#include "files/text_file.h"
#include "checkpoints/checkpoint_archive.h"
#include "core/cancellation.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

#include <windows.h>

namespace mint::edit_file {
namespace fs = std::filesystem;

// Store observations, not open file handles, across user prompts and session saves.
// 等待用户审批和保存会话时只保留观测值，不长期占用文件句柄。
struct Identity {
    fs::path relative;
    std::string parent;
    std::string file;
    std::uint64_t created = 0;
    std::uint64_t written = 0;
    std::uint64_t changed = 0;
    std::size_t size = 0;
    DWORD attributes = 0;
    bool operator==(const Identity&) const = default;
};

namespace {
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    ~Handle() { close(); }
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
    bool close() noexcept {
        return !*this || CloseHandle(std::exchange(value, INVALID_HANDLE_VALUE));
    }
};

template<class T>
T info(HANDLE handle, FILE_INFO_BY_HANDLE_CLASS type) {
    T result{};
    if (!GetFileInformationByHandleEx(handle, type, &result, sizeof result))
        throw std::runtime_error("Cannot inspect edit path");
    return result;
}

std::string file_id(HANDLE handle) {
    const auto id = info<FILE_ID_INFO>(handle, FileIdInfo);
    if (std::ranges::all_of(id.FileId.Identifier, [](auto byte) { return byte == 0; }))
        throw std::runtime_error("Edit path has no usable file ID");
    std::string result = std::to_string(id.VolumeSerialNumber) + "-";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : id.FileId.Identifier) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

bool valid_component(std::wstring_view part) {
    if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
        part.find_first_of(L"<>:\"/\\|?*") != part.npos ||
        std::ranges::any_of(part, [](wchar_t c) { return c < 32; })) return false;
    auto stem = part.substr(0, part.find(L'.'));
    while (stem.ends_with(L' ')) stem.remove_suffix(1);
    std::wstring name(stem);
    for (auto& c : name)
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    if (name == L"CON" || name == L"PRN" || name == L"AUX" || name == L"NUL" ||
        name == L"CONIN$" || name == L"CONOUT$") return false;
    return name.size() != 4 || (!name.starts_with(L"COM") && !name.starts_with(L"LPT")) ||
           std::wstring_view(L"0123456789¹²³").find(name.back()) == part.npos;
}

// A short name or different case must not select a second set of rules for the same file.
// 禁止通过短文件名或大小写别名让同一文件匹配另一套规则。
void check_spelling(const fs::path& path) {
    WIN32_FIND_DATAW entry{};
    const auto find = FindFirstFileW(path.c_str(), &entry);
    if (find == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot inspect edit path");
    FindClose(find);
    if (path.filename().native() != entry.cFileName)
        throw std::runtime_error("Use the exact workspace file name, including case.");
}

struct Target {
    fs::path path;
    std::string parent;
    std::vector<Handle> directories;

    void pin() {
        const auto& dir = directories.emplace_back(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!dir) throw std::runtime_error("Cannot open edit directory");
        const auto attrs = info<FILE_BASIC_INFO>(dir.value, FileBasicInfo).FileAttributes;
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Edit directories must not be links or junctions");
    }

    Target(const fs::path& root, const fs::path& relative) : path(root) {
        if (relative.has_root_path() || !relative.has_filename() ||
            !CheckpointArchive::valid_path(workspace_detail::utf8(relative)))
            throw std::runtime_error("Expected a workspace-relative file path");
        for (const auto& part : relative)
            if (!valid_component(part.native())) throw std::runtime_error("Invalid Windows edit path");
        pin();
        for (const auto& part : relative.parent_path()) {
            path /= part;
            pin();
            check_spelling(path);
        }
        parent = file_id(directories.back().value);
        path /= relative.filename();
    }
};

// Serialize cooperating publishers in this directory, without putting lock files in the project.
// 按目录串行处理 Mint 的并发发布，不在项目中生成锁文件。
struct DirectoryLock {
    Handle handle;
    explicit DirectoryLock(const std::string& parent)
        : handle(CreateMutexW(nullptr, FALSE, (L"Local\\MintEdit-" + std::wstring(parent.begin(), parent.end())).c_str())) {
        const auto status = handle ? WaitForSingleObject(handle.value, 50) : WAIT_FAILED;
        if (status != WAIT_OBJECT_0 && status != WAIT_ABANDONED)
            throw std::runtime_error("Cannot lock the edit directory");
    }
    ~DirectoryLock() { ReleaseMutex(handle.value); }
};

Identity inspect(HANDLE handle, const fs::path& relative, const std::string& parent) {
    const auto basic = info<FILE_BASIC_INFO>(handle, FileBasicInfo);
    const auto standard = info<FILE_STANDARD_INFO>(handle, FileStandardInfo);
    if (GetFileType(handle) != FILE_TYPE_DISK || standard.Directory || standard.DeletePending ||
        standard.NumberOfLinks != 1 || (basic.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)))
        throw std::runtime_error("Expected a regular file without links");
    if (basic.FileAttributes & FILE_ATTRIBUTE_READONLY)
        throw std::runtime_error("Cannot edit a read-only file");
    if (standard.EndOfFile.QuadPart < 0 ||
        static_cast<std::uint64_t>(standard.EndOfFile.QuadPart) > workspace_detail::max_file)
        throw std::runtime_error("File exceeds 4 MiB");
    return {relative, parent, file_id(handle), static_cast<std::uint64_t>(basic.CreationTime.QuadPart),
            static_cast<std::uint64_t>(basic.LastWriteTime.QuadPart), static_cast<std::uint64_t>(basic.ChangeTime.QuadPart),
            static_cast<std::size_t>(standard.EndOfFile.QuadPart), basic.FileAttributes};
}

std::string contents(HANDLE handle, std::size_t size) {
    std::string bytes(size + 1, '\0');
    DWORD n = 0;
    if (!ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr) || n != size)
        throw std::runtime_error("Cannot read stable edit target");
    bytes.resize(size);
    return bytes;
}

void missing(const fs::path& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND)
        throw std::runtime_error("File already exists or cannot be inspected");
}

Handle open_existing(const fs::path& path, DWORD access = GENERIC_READ, DWORD share = FILE_SHARE_READ) {
    Handle file(CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) throw std::runtime_error("Cannot open edit target. Check permissions and open programs.");
    check_spelling(path);
    return file;
}

Handle recheck(const Target& target, const Snapshot& expected, bool remove) {
    const auto& id = *expected.identity;
    if (id.file.empty()) {
        if (remove) throw std::runtime_error("Missing created file identity");
        missing(target.path);
        return Handle(INVALID_HANDLE_VALUE);
    }
    auto file = open_existing(target.path, GENERIC_READ | (remove ? DELETE : FILE_WRITE_DATA),
                              FILE_SHARE_READ | (remove ? 0 : FILE_SHARE_DELETE));
    if (inspect(file.value, id.relative, target.parent) != id || contents(file.value, id.size) != expected.bytes)
        throw std::runtime_error("Edit target changed after approval");
    return file;
}

void check_target(const Target& target, const fs::path& relative, const Snapshot& expected) {
    if (!expected.identity || expected.identity->relative != relative || expected.identity->parent != target.parent)
        throw std::runtime_error("Edit path differs from the approved path");
}

bool dispose(HANDLE handle) noexcept {
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof disposition) != 0;
}

// The old handle denies writes. Keep it open until the backup identity has been checked.
// 原句柄禁止写入，核对备份身份前保持其打开状态。
bool remove_if_same(const fs::path& path, const std::string& id, DWORD sharing = 0) noexcept {
    try {
        Handle file(CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, sharing, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        return file && file_id(file.value) == id && dispose(file.value) && file.close();
    } catch (...) {
        return false;
    }
}

fs::path sibling(const fs::path& parent, const wchar_t* suffix) {
    return parent / (L".mint-" + std::to_wstring(std::random_device{}()) + L"-" +
                     std::to_wstring(std::random_device{}()) + suffix);
}

struct Temporary {
    fs::path path;
    Handle writer;
    std::string id;
    bool published = false;

    explicit Temporary(const fs::path& parent)
        : path(sibling(parent, L".tmp")),
          writer(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_NORMAL, nullptr)) {
        if (!writer) throw std::runtime_error("Cannot create temporary file");
    }
    ~Temporary() {
        if (published) return;
        if (writer) {
            dispose(writer.value);
            return;
        }
        // Never remove a replacement at the temporary name.
        // 临时路径被替换时不删除新文件。
        remove_if_same(path, id);
    }
    void write(std::string_view bytes, const std::function<bool()>& cancelled) {
        id = file_id(writer.value);
        while (!bytes.empty()) {
            check_cancelled(cancelled);
            const auto length = static_cast<DWORD>(std::min(bytes.size(), workspace_detail::chunk_bytes));
            DWORD n = 0;
            if (!WriteFile(writer.value, bytes.data(), length, &n, nullptr) || !n)
                throw std::runtime_error("Cannot write temporary file");
            bytes.remove_prefix(n);
        }
        if (!FlushFileBuffers(writer.value) || !writer.close())
            throw std::runtime_error("Cannot finish temporary file");
    }
};

// ReplaceFile preserves the original creation time and ACL. The new file retains the staged file ID.
// ReplaceFile 保留原文件创建时间和访问控制列表，新文件沿用暂存文件的 ID。
std::string staged_token(const Identity& id) {
    return "staged-win1:" + id.parent + ":" + id.file + ":" + std::to_string(id.size) +
           ":" + std::to_string(id.written);
}

std::string stable_prefix(const Identity& id) {
    return "win1:" + id.parent + ":" + id.file + ":" + std::to_string(id.created) + ":" +
           std::to_string(id.attributes) + ":";
}
} // namespace（匿名命名空间）

Snapshot read(const fs::path& root, const fs::path& relative, bool create) {
    Target target(root, relative);
    if (create) {
        missing(target.path);
        return {{}, std::make_shared<Identity>(Identity{relative, target.parent, {}})};
    }
    const auto file = open_existing(target.path);
    auto id = std::make_shared<Identity>(inspect(file.value, relative, target.parent));
    auto bytes = contents(file.value, id->size);
    if (inspect(file.value, relative, target.parent) != *id)
        throw std::runtime_error("Edit target changed while reading");
    return {std::move(bytes), std::move(id)};
}

bool synced(const std::shared_ptr<const Identity>& id) { return id != nullptr; }

bool same_target(const Snapshot& a, const Snapshot& b) {
    return a.identity && b.identity && !a.identity->file.empty() && a.identity->file == b.identity->file;
}

bool same_name(const fs::path& a, const fs::path& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool same_absence(const Snapshot& a, const Snapshot& b) {
    return a.identity && b.identity && a.identity->file.empty() && *a.identity == *b.identity;
}

bool same_version(const Snapshot& a, const Snapshot& b) {
    return same_target(a, b) && *a.identity == *b.identity && a.bytes == b.bytes;
}

std::string version(const std::shared_ptr<const Identity>& id) {
    if (!id || id->file.empty()) return {};
    return stable_prefix(*id) + std::to_string(id->size) + ":" + std::to_string(id->written) +
           ":" + std::to_string(id->changed);
}

bool matches_version(std::string_view token, const std::shared_ptr<const Identity>& id) {
    return !token.empty() && token == version(id);
}

bool matches_staged(std::string_view token, const std::shared_ptr<const Identity>& id) {
    return id && !id->file.empty() && token == staged_token(*id);
}

bool matches_edited(std::string_view token, const std::shared_ptr<const Identity>& id, bool) {
    if (!id || id->file.empty()) return false;
    const auto prefix = stable_prefix(*id);
    if (!token.starts_with(prefix)) return false;
    token.remove_prefix(prefix.size());
    // Hunk undo permits changes to size and timestamps only. Validate all three original fields.
    // 按块撤销仅允许大小和时间戳发生变化，仍需校验三个原始字段的格式。
    for (int i = 0; i < 3; ++i) {
        std::uint64_t value = 0;
        const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
        if (error != std::errc{} || (i == 0 && value > workspace_detail::max_file)) return false;
        const auto length = static_cast<std::size_t>(end - token.data());
        if (token.substr(0, length) != std::to_string(value)) return false;
        token.remove_prefix(length);
        if (i < 2) {
            if (!token.starts_with(':')) return false;
            token.remove_prefix(1);
        }
    }
    return token.empty();
}

std::optional<unsigned> file_mode(const Snapshot&) noexcept {
    return std::nullopt;
}

std::shared_ptr<const Identity> commit(const fs::path& root, const fs::path& relative, const Snapshot& expected,
                                       std::string_view replacement, const std::function<bool()>& cancelled,
                                       const std::function<void(std::string_view)>& prepare,
                                       std::optional<unsigned>) {
    check_cancelled(cancelled);
    if (replacement.size() > workspace_detail::max_file) throw std::runtime_error("File exceeds 4 MiB");
    Target target(root, relative);
    check_target(target, relative, expected);
    const DirectoryLock lock(target.parent);
    Temporary temp(target.path.parent_path());
    temp.write(replacement, cancelled);
    auto staged = open_existing(temp.path);
    const auto identity = inspect(staged.value, relative, target.parent);
    if (identity.file != temp.id || contents(staged.value, identity.size) != replacement)
        throw std::runtime_error("Temporary file changed");
    const auto token = staged_token(identity);
    if (prepare) prepare(token);
    check_cancelled(cancelled);
    fs::path backup;
    if (!expected.identity->file.empty()) {
        backup = sibling(target.path.parent_path(), L".bak");
        missing(backup);
    }
    const auto current = recheck(target, expected, false);
    if (inspect(staged.value, relative, target.parent) != identity || !staged.close())
        throw std::runtime_error("Temporary file changed before publication");
    if (!current) {
        if (!MoveFileExW(temp.path.c_str(), target.path.c_str(), MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("Cannot create file without overwriting");
    } else if (!ReplaceFileW(target.path.c_str(), temp.path.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
        if (GetLastError() != ERROR_UNABLE_TO_MOVE_REPLACEMENT_2)
            throw std::runtime_error("Cannot replace edit target");
        // Windows moved the original to the backup. Retain both files for recovery.
        // Windows 已将原文件移到备份路径，保留新旧两个文件以供恢复。
        temp.published = true;
        return {};
    }
    temp.published = true;
    try {
        const auto live = read(root, relative, false);
        if (live.bytes != replacement || !matches_staged(token, live.identity)) return {};
        if (current && !remove_if_same(backup, expected.identity->file, FILE_SHARE_READ | FILE_SHARE_WRITE))
            return {};
        return live.identity;
    } catch (const std::runtime_error&) {}
    return {};
}

bool remove_created(const fs::path& root, const fs::path& relative, const Snapshot& expected,
                    const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    Target target(root, relative);
    check_target(target, relative, expected);
    const DirectoryLock lock(target.parent);
    auto file = recheck(target, expected, true);
    check_cancelled(cancelled);
    if (!dispose(file.value)) throw std::runtime_error("Cannot remove created file");
    return file.close() && GetFileAttributesW(target.path.c_str()) == INVALID_FILE_ATTRIBUTES &&
           GetLastError() == ERROR_FILE_NOT_FOUND;
}

} // namespace mint::edit_file（命名空间结束）

#include "session/prompt_history.h"
#include "core/text.h"
#include "platform/paths.h"
#include "session_file.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string_view>

namespace mint {
namespace {

namespace fs = std::filesystem;
constexpr std::size_t max_history_bytes = 256 * 1024;

bool contains_secret(std::string_view text) noexcept {
    return text.find("sk-") != text.npos || text.find("AIza") != text.npos ||
           text.find("Bearer ") != text.npos || text.find("API_KEY=") != text.npos;
}

bool should_skip(std::string_view entry) noexcept {
    const auto first = entry.find_first_not_of(" \t\r\n");
    if (first == entry.npos) return true;
    const auto last = entry.find_last_not_of(" \t\r\n");
    const auto trimmed = entry.substr(first, last - first + 1);
    if (trimmed == "/exit" || trimmed == "/quit" || trimmed.starts_with("/connect")) return true;
    if (entry.find('\r') != entry.npos || !is_text(entry) || unsafe_display(entry)) return true;
    return contains_secret(entry);
}

std::string escape_entry(std::string_view entry) {
    std::string out;
    out.reserve(entry.size());
    for (const char ch : entry) {
        if (ch == '\\') out += "\\\\";
        else if (ch == '\n') out += "\\n";
        else out.push_back(ch);
    }
    return out;
}

std::string unescape_entry(std::string_view line) {
    std::string out;
    out.reserve(line.size());
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            const char next = line[i + 1];
            if (next == '\\') {
                out.push_back('\\');
                ++i;
                continue;
            }
            if (next == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
        }
        out.push_back(line[i]);
    }
    return out;
}

std::optional<fs::path> history_path(bool create_dir) {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) return std::nullopt;
    if (create_dir) session_file::ensure_directory(*home);
    return *home / "history";
}

std::vector<std::string> read_history(const fs::path& path, std::size_t max_entries) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec == std::errc::no_such_file_or_directory) return {};
    if (ec || fs::is_symlink(status) || !fs::is_regular_file(status))
        throw std::runtime_error("Cannot read history.");
    const auto raw = session_file::read(path, max_history_bytes);
    std::vector<std::string> entries;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto nl = raw.find('\n', pos);
        auto line = std::string_view(raw).substr(pos, nl == raw.npos ? raw.size() - pos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!line.empty()) {
            auto entry = unescape_entry(line);
            if (!should_skip(entry) && (entries.empty() || entries.back() != entry))
                entries.push_back(std::move(entry));
        }
        if (nl == raw.npos) break;
        pos = nl + 1;
    }
    if (entries.size() > max_entries)
        entries.erase(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(entries.size() - max_entries));
    return entries;
}

void write_history(const fs::path& path, const std::vector<std::string>& entries, std::size_t max_entries) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return;
    if (!ec && fs::is_symlink(status)) return;
    const bool exists = !ec && fs::exists(status);
    if (exists && !fs::is_regular_file(status)) return;
    std::vector<std::string> encoded;
    std::size_t total_bytes = 0;
    for (auto it = entries.rbegin(); it != entries.rend() && encoded.size() < max_entries; ++it) {
        if (should_skip(*it)) continue;
        auto line = escape_entry(*it);
        if (!encoded.empty() && encoded.back() == line) continue;
        if (line.size() + 1 > max_history_bytes - total_bytes) break;
        total_bytes += line.size() + 1;
        encoded.push_back(std::move(line));
    }
    std::string payload;
    payload.reserve(total_bytes);
    for (auto it = encoded.rbegin(); it != encoded.rend(); ++it) {
        payload += *it;
        payload.push_back('\n');
    }
    session_file::replace(path, payload, !exists);
}

} // namespace（匿名命名空间）

std::vector<std::string> load_prompt_history(std::size_t max_entries) {
    try {
        if (const auto path = history_path(false); path && max_entries) return read_history(*path, max_entries);
    } catch (...) {}
    return {};
}

void append_prompt_history(const std::string& entry, std::size_t max_entries) {
    if (!max_entries || should_skip(entry) || escape_entry(entry).size() >= max_history_bytes) return;
    try {
        const auto path = history_path(true);
        if (!path) return;
        // Merge the new entry with the latest disk version while holding the publication lock.
        // 持有发布锁期间合并最新磁盘内容和本次输入，避免终端相互覆盖。
        const session_file::Lock lock(path->parent_path(), ".history.lock");
        auto entries = read_history(*path, max_entries);
        if (!entries.empty() && entries.back() == entry) return;
        entries.push_back(entry);
        write_history(*path, entries, max_entries);
    } catch (...) {}
}

void save_prompt_history(const std::vector<std::string>& entries, std::size_t max_entries) {
    if (!max_entries) return;
    try {
        const auto path = history_path(true);
        if (!path) return;
        const session_file::Lock lock(path->parent_path(), ".history.lock");
        write_history(*path, entries, max_entries);
    } catch (...) {
        // History persistence is best-effort and must never abort a session.
        // 历史持久化采用尽力而为策略，绝不能中断当前会话。
    }
}

} // namespace mint（命名空间结束）

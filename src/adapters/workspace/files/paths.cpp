#include "paths.h"
#include "workspace/workspace.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <iterator>
#include <set>
#include <stdexcept>
#include <vector>

namespace mint {
namespace fs = std::filesystem;
namespace workspace_detail {

std::string utf8(const fs::path& path) {
    const auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
}

bool build_directory(std::string name) {
    // The same directory may be reachable via different case spellings.
    // 大小写不同的路径可能指向同一目录。
    for (auto& c : name) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return name == "build" || name == "out" || name == "target" || name == "dist" ||
           name == "cmakefiles" || name == "node_modules" || name == "__pycache__" ||
           name == "venv" || name == "vcpkg_installed" ||
           name.starts_with("cmake-build-") || name.starts_with("build-");
}

bool visible(std::string_view name) {
    return !name.starts_with('.') && is_text(name) && name.find_first_of("\r\n") == name.npos;
}

// Use the iterator's cached type when available. Test links first so they are never followed.
// 优先复用目录迭代器缓存的类型。先检查符号链接，避免跟随链接。
fs::file_type entry_type(const fs::directory_entry& entry, std::error_code& error) {
    if (entry.is_symlink(error)) return fs::file_type::symlink;
    if (!error && entry.is_directory(error)) return fs::file_type::directory;
    if (!error && entry.is_regular_file(error)) return fs::file_type::regular;
    return fs::file_type::unknown;
}

} // namespace workspace_detail（命名空间结束）

using namespace workspace_detail;

fs::path Workspace::resolve(const std::string& relative, const std::function<bool()>& cancelled) const {
    check_cancelled(cancelled);
    if (relative.empty() || !is_text(relative) || relative.find_first_of("\r\n") != relative.npos)
        throw std::runtime_error("Invalid path");
    const fs::path path(std::u8string(relative.begin(), relative.end()));
    if (path.has_root_path()) throw std::runtime_error("Use a workspace-relative path");

    std::vector<fs::path> parts;
    for (const auto& part : path) {
        if (part.empty() || part == ".") continue;
        parts.push_back(part);
    }

    auto result = root_path();
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        check_cancelled(cancelled);
        if (part.has_root_path() || part == "..")
            throw std::runtime_error("Parent and hidden paths are not allowed");
        if (part.native().front() == '.') {
            const bool is_final = (i + 1 == parts.size());
            if (!allowed_dot_component(utf8(part), is_final))
                throw std::runtime_error("Parent and hidden paths are not allowed");
        }
        result /= part;
        if (fs::is_symlink(fs::symlink_status(result)))
            throw std::runtime_error("Symbolic links are not allowed");
    }
    return result;
}

std::string Workspace::list_files(const std::string& relative, const std::function<bool()>& cancelled) const {
    constexpr std::size_t max_entries = 100;
    // Directory order varies. Keep only the first names in lexicographic order.
    // 目录遍历顺序不固定，只保留按字典序排在最前面的名称。
    std::set<std::string> names;
    bool truncated = false;
    for (const auto& entry : fs::directory_iterator(resolve(relative, cancelled))) {
        check_cancelled(cancelled);
        auto name = utf8(entry.path().filename());
        if (!visible(name)) continue;
        std::error_code error;
        const auto type = entry_type(entry, error);
        if (error) {
            truncated = true;
            continue;
        }
        if (type == fs::file_type::directory) name += '/';
        else if (type != fs::file_type::regular) continue;
        if (names.size() == max_entries) {
            truncated = true;
            if (name >= *names.rbegin()) continue;
            names.erase(std::prev(names.end()));
        }
        names.insert(std::move(name));
    }
    std::string result;
    for (const auto& name : names) result += name + '\n';
    if (truncated) result += "[listing truncated]\n";
    return result;
}

} // namespace mint（命名空间结束）

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace mint::edit_file {

struct Identity;
struct Snapshot {
    std::string bytes;
    std::shared_ptr<const Identity> identity;
};

Snapshot read(const std::filesystem::path& root, const std::filesystem::path& relative, bool create);
bool synced(const std::shared_ptr<const Identity>& identity);
bool same_target(const Snapshot& left, const Snapshot& right);
bool same_version(const Snapshot& left, const Snapshot& right);
bool same_absence(const Snapshot& left, const Snapshot& right);
bool same_name(const std::filesystem::path& left, const std::filesystem::path& right);
// A persisted version must be nonempty and checked alongside the path and exact bytes.
// 持久化版本必须非空，且需同时核对路径和完整文件内容。
std::string version(const std::shared_ptr<const Identity>& identity);
bool matches_version(std::string_view recorded_version, const std::shared_ptr<const Identity>& current);
// Allow in-place content edits for hunk matching only. Commit still requires the exact reviewed snapshot.
// 仅在匹配变更块时允许原地修改内容。提交仍须与已审核的快照完全一致。
// Set retained_identity only while holding the original or exactly reverified inode open.
// 只有仍持有原始或经过完整版本复核的文件句柄时，才可设置 retained_identity。
bool matches_edited(std::string_view recorded_version, const std::shared_ptr<const Identity>& current,
                    bool retained_identity = false);
// Use only for a pending publication, alongside exact bytes. Completed writes require the full version.
// 仅结合完整字节核对尚未确认发布的文件。已完成的写入仍须核对完整版本。
bool matches_staged(std::string_view token, const std::shared_ptr<const Identity>& identity);
// Return the POSIX permission bits for an existing file snapshot, if applicable.
// 在适用时返回已有文件快照的 POSIX 权限位。
std::optional<unsigned> file_mode(const Snapshot& snapshot) noexcept;
// The optional callback must persist the staging token or throw before publication.
// 可选回调必须在发布前持久化暂存标识，失败时抛出异常。
std::shared_ptr<const Identity> commit(const std::filesystem::path& root, const std::filesystem::path& relative,
                                      const Snapshot& expected, std::string_view replacement,
                                      const std::function<bool()>& cancelled,
                                      const std::function<void(std::string_view)>& prepare = {},
                                      std::optional<unsigned> create_mode = std::nullopt);
bool remove_created(const std::filesystem::path& root, const std::filesystem::path& relative,
                    const Snapshot& expected, const std::function<bool()>& cancelled);

} // namespace mint::edit_file（命名空间结束）

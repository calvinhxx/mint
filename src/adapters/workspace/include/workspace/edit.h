#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct EditRequest {
    std::string path;
    // An absent match creates a new file. An empty match requires an existing empty file.
    // 未提供匹配文本时新建文件。空匹配文本只适用于已有的空文件。
    std::optional<std::string_view> old_text;
    std::string_view new_text;
    bool replace_all = false;
    bool create_parents = false;
};

struct EditHunk {
    std::string old_text;
    std::string new_text;
    bool replace_all = false;
};

struct MultiEditRequest {
    std::string path;
    std::vector<EditHunk> edits;
};

struct EditPlan {
    std::string contents;
    std::string preview;
    std::size_t replacements = 1;
};

struct EditApproval {
    std::string_view path;
    std::string_view preview;
    bool create;
    // Populated for move_file so permission rules check both source and destination.
    // 为 move_file 填充源路径，使权限规则同时校验源和目标路径。
    std::string_view source_path{};

    // Existing preview-only hosts can still accept a string_view.
    // 旧版仅使用预览文本的宿主仍能接收 string_view。
    operator std::string_view() const noexcept { return preview; }
};

using ApproveEdit = std::function<bool(const EditApproval&)>;

EditPlan plan_edit(const EditRequest& request, std::string_view original);
EditPlan plan_multi_edit(const MultiEditRequest& request, std::string_view original);

} // namespace mint（命名空间结束）

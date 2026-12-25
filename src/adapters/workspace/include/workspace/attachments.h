#pragma once

#include "core/model.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mint {

constexpr std::size_t max_attachments = 4;
constexpr std::size_t max_attachment_bytes = 4 * 1024 * 1024;

// Load a validated image or PDF attachment without following symbolic links.
// 加载并校验图片或 PDF 附件，不跟随符号链接。
Attachment load_attachment(const std::filesystem::path& path);
// Read and validate an image directly from the OS clipboard.
// 直接从系统剪贴板读取并校验图片附件。
Attachment load_clipboard_attachment();
// Edit prompt text in the user's configured external editor with UTF-8 and size checks.
// 在用户配置的外部编辑器中编辑提示文本，并校验 UTF-8 与大小上限。
std::optional<std::string> edit_prompt_in_editor(std::string_view initial_text);

} // namespace mint（命名空间结束）

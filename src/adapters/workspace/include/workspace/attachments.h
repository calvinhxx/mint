#pragma once

#include "core/model.h"

#include <cstddef>
#include <filesystem>

namespace mint {

constexpr std::size_t max_attachments = 4;
constexpr std::size_t max_attachment_bytes = 4 * 1024 * 1024;

// Load a validated image or PDF attachment without following symbolic links.
// 加载并校验图片或 PDF 附件，不跟随符号链接。
Attachment load_attachment(const std::filesystem::path& path);

} // namespace mint（命名空间结束）

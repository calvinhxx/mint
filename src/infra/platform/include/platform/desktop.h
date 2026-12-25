#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace mint::platform {

struct ClipboardImage {
    std::string mime_type;
    std::string bytes;
};

// Probe whether launching an external text editor is supported in this environment.
// 探测当前环境是否支持启动外部文本编辑器。
bool external_editor_available() noexcept;
// Open initial_text in the configured editor; return std::nullopt if cancelled or unchanged empty.
// 在配置的编辑器中打开 initial_text；取消时返回 std::nullopt。
std::optional<std::string> launch_external_editor(std::string_view initial_text);

// Probe whether reading an image from the OS clipboard is supported.
// 探测当前环境是否支持从系统剪贴板读取图片。
bool clipboard_image_available() noexcept;
ClipboardImage read_clipboard_image();

} // namespace mint::platform（命名空间结束）

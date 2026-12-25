#include "platform/desktop.h"

#include <stdexcept>

namespace mint::platform {

bool external_editor_available() noexcept { return false; }

std::optional<std::string> launch_external_editor(std::string_view) {
    throw std::runtime_error("External editor is unavailable in this build.");
}

bool clipboard_image_available() noexcept { return false; }

ClipboardImage read_clipboard_image() {
    throw std::runtime_error("Clipboard image reading is unavailable in this build.");
}

} // namespace mint::platform（命名空间结束）

#include "workspace/attachments.h"
#include "core/text.h"
#include "platform/desktop.h"
#include "platform/publication.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_editor_prompt_bytes = 1024u * 1024u;

std::string lower_extension(const fs::path& path) {
    auto ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return ext;
}

bool starts_with_bytes(std::string_view data, std::string_view prefix) noexcept {
    return data.size() >= prefix.size() && data.substr(0, prefix.size()) == prefix;
}

std::string validate_mime(const fs::path& path, std::string_view bytes) {
    const auto ext = lower_extension(path);
    if (ext == ".png") {
        constexpr std::string_view magic{"\x89PNG\r\n\x1a\n", 8};
        if (starts_with_bytes(bytes, magic)) return "image/png";
        throw std::runtime_error("Attachment extension .png does not match PNG file signature.");
    }
    if (ext == ".jpg" || ext == ".jpeg") {
        constexpr std::string_view magic{"\xff\xd8\xff", 3};
        if (starts_with_bytes(bytes, magic)) return "image/jpeg";
        throw std::runtime_error("Attachment extension " + ext + " does not match JPEG file signature.");
    }
    if (ext == ".webp") {
        if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" && bytes.substr(8, 4) == "WEBP")
            return "image/webp";
        throw std::runtime_error("Attachment extension .webp does not match WebP file signature.");
    }
    if (ext == ".gif") {
        if (starts_with_bytes(bytes, "GIF87a") || starts_with_bytes(bytes, "GIF89a"))
            return "image/gif";
        throw std::runtime_error("Attachment extension .gif does not match GIF file signature.");
    }
    if (ext == ".pdf") {
        if (starts_with_bytes(bytes, "%PDF-")) return "application/pdf";
        throw std::runtime_error("Attachment extension .pdf does not match PDF file signature.");
    }
    throw std::runtime_error("Unsupported attachment type. Use .png, .jpg, .jpeg, .webp, .gif or .pdf.");
}

struct ImageSignature {
    const char* ext;
    const char* mime;
};

ImageSignature detect_clipboard_image_type(std::string_view bytes) {
    constexpr std::string_view png_magic{"\x89PNG\r\n\x1a\n", 8};
    constexpr std::string_view jpeg_magic{"\xff\xd8\xff", 3};
    if (starts_with_bytes(bytes, png_magic)) return {".png", "image/png"};
    if (starts_with_bytes(bytes, jpeg_magic)) return {".jpg", "image/jpeg"};
    if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" && bytes.substr(8, 4) == "WEBP")
        return {".webp", "image/webp"};
    if (starts_with_bytes(bytes, "GIF87a") || starts_with_bytes(bytes, "GIF89a"))
        return {".gif", "image/gif"};
    throw std::runtime_error("Clipboard data is not a supported image (PNG, JPEG, WebP or GIF).");
}

} // namespace（匿名命名空间）

Attachment load_attachment(const fs::path& path) {
    const auto read = platform::read_regular_file(path, max_attachment_bytes);
    switch (read.status) {
    case platform::ReadFileStatus::Ok: break;
    case platform::ReadFileStatus::NotFound:
        throw std::runtime_error("Attachment file not found.");
    case platform::ReadFileStatus::NotRegular:
        throw std::runtime_error("Attachment must be a regular file without symbolic links.");
    case platform::ReadFileStatus::TooLarge:
        throw std::runtime_error("Attachment must be non-empty and at most 4 MiB.");
    case platform::ReadFileStatus::Failed:
        throw std::runtime_error("Cannot read attachment file.");
    }
    if (read.content.empty())
        throw std::runtime_error("Attachment must be non-empty and at most 4 MiB.");
    const auto& bytes = read.content;

    const auto u8_name = path.filename().generic_u8string();
    std::string name(u8_name.begin(), u8_name.end());
    if (name.empty() || !is_text(name) || unsafe_display(name))
        name = "attachment" + lower_extension(path);

    auto mime = validate_mime(path, bytes);
    return Attachment{
        .filename = std::move(name),
        .mime_type = std::move(mime),
        .base64_data = base64_encode(bytes),
        .raw_bytes = bytes.size(),
    };
}

Attachment load_clipboard_attachment() {
    auto image = platform::read_clipboard_image();
    if (image.bytes.empty() || image.bytes.size() > max_attachment_bytes)
        throw std::runtime_error("Clipboard attachment must be non-empty and at most 4 MiB.");
    const auto detected = detect_clipboard_image_type(image.bytes);
    return Attachment{
        .filename = std::string("clipboard") + detected.ext,
        .mime_type = detected.mime,
        .base64_data = base64_encode(image.bytes),
        .raw_bytes = image.bytes.size(),
    };
}

std::optional<std::string> edit_prompt_in_editor(std::string_view initial_text) {
    if (initial_text.size() > max_editor_prompt_bytes)
        throw std::runtime_error("Prompt text exceeds 1 MiB.");
    auto edited = platform::launch_external_editor(initial_text);
    if (!edited) return std::nullopt;
    if (edited->size() > max_editor_prompt_bytes)
        throw std::runtime_error("Edited prompt text exceeds 1 MiB.");
    if (!is_text(*edited))
        throw std::runtime_error("Edited prompt must be valid UTF-8 text without control characters.");
    // Normalize CRLF line endings while rejecting stray carriage returns.
    // 规范化 CRLF 换行符，同时拒绝孤立的回车符。
    std::string normalized;
    normalized.reserve(edited->size());
    for (std::size_t i = 0; i < edited->size(); ++i) {
        const char ch = (*edited)[i];
        if (ch == '\r') {
            if (i + 1 < edited->size() && (*edited)[i + 1] == '\n') {
                normalized.push_back('\n');
                ++i;
            } else {
                throw std::runtime_error("Edited prompt contains an unexpected carriage return.");
            }
        } else {
            normalized.push_back(ch);
        }
    }
    if (unsafe_display(normalized))
        throw std::runtime_error("Edited prompt contains unsafe control characters.");
    return normalized;
}

} // namespace mint（命名空间结束）

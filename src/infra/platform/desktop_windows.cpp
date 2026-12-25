#include "platform/desktop.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint::platform {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t max_editor_bytes = 1024u * 1024u;
constexpr std::size_t max_clipboard_bytes = 4u * 1024u * 1024u;
constexpr std::uint32_t max_image_dimension = 8192u;
constexpr std::uint64_t max_raw_dib_bytes = 64u * 1024u * 1024u;
constexpr std::size_t max_deflate_block_bytes = 65535u;
constexpr std::string_view png_signature{"\x89PNG\r\n\x1a\n", 8};

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept {
        if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};

using OwnedHandle = std::unique_ptr<void, HandleCloser>;

struct TempFileGuard {
    fs::path path;
    ~TempFileGuard() {
        if (!path.empty()) DeleteFileW(path.c_str());
    }
};

struct ClipboardGuard {
    ~ClipboardGuard() { CloseClipboard(); }
};

struct GlobalLockGuard {
    HANDLE handle;
    ~GlobalLockGuard() {
        if (handle) GlobalUnlock(handle);
    }
};

[[noreturn]] void fail_win32(const char* message) {
    const auto code = GetLastError();
    throw std::runtime_error(std::string(message) + " (Windows error " + std::to_string(code) + ").");
}

std::wstring get_env(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring value(needed, L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, value.data(), needed);
    if (copied == 0 || copied >= needed) return {};
    value.resize(copied);
    return value;
}

// Parse a Windows command line without invoking cmd.exe.
// 按 Windows 参数规则拆分命令行，不经过 cmd.exe。
std::vector<std::wstring> parse_command_line(std::wstring_view line) {
    std::vector<std::wstring> args;
    std::size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && (line[pos] == L' ' || line[pos] == L'\t')) ++pos;
        if (pos >= line.size()) break;
        std::wstring current;
        bool in_quotes = false;
        while (pos < line.size()) {
            const wchar_t ch = line[pos];
            if (!in_quotes && (ch == L' ' || ch == L'\t')) break;
            if (ch == L'\\') {
                std::size_t slashes = 0;
                while (pos < line.size() && line[pos] == L'\\') {
                    ++slashes;
                    ++pos;
                }
                if (pos < line.size() && line[pos] == L'"') {
                    // Only backslashes immediately preceding a quote escape it.
                    // 仅紧邻双引号的反斜杠参与转义。
                    current.append(slashes / 2, L'\\');
                    if (slashes % 2 == 1) {
                        current.push_back(L'"');
                    } else {
                        in_quotes = !in_quotes;
                    }
                    ++pos;
                } else {
                    current.append(slashes, L'\\');
                }
                continue;
            }
            if (ch == L'"') {
                in_quotes = !in_quotes;
                ++pos;
                continue;
            }
            if (ch == L'\0') throw std::runtime_error("Invalid NUL character in editor command.");
            current.push_back(ch);
            ++pos;
        }
        if (in_quotes) throw std::runtime_error("Unclosed quote in editor command.");
        args.push_back(std::move(current));
    }
    if (args.empty() || args.front().empty())
        throw std::runtime_error("Editor command is empty.");
    return args;
}

void append_argument(std::wstring& line, std::wstring_view arg) {
    if (!line.empty()) line.push_back(L' ');
    line.push_back(L'"');
    std::size_t slashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        line.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        line.push_back(ch);
        slashes = 0;
    }
    line.append(slashes * 2, L'\\');
    line.push_back(L'"');
}

std::vector<std::wstring> resolve_editor_command() {
    for (const wchar_t* name : {L"MINT_EDITOR", L"VISUAL", L"EDITOR"}) {
        const auto value = get_env(name);
        if (!value.empty()) return parse_command_line(value);
    }
    return {L"notepad.exe"};
}

fs::path create_temp_markdown_file(std::string_view initial_text) {
    wchar_t temp_dir[MAX_PATH + 1]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (len == 0 || len >= std::size(temp_dir)) fail_win32("Cannot locate Windows temp directory");
    const fs::path dir(std::wstring_view(temp_dir, len));
    std::random_device random;
    const auto pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto path = dir / (L"mint-prompt-" + std::to_wstring(pid) + L"-" +
                                 std::to_wstring(random()) + L"-" + std::to_wstring(random()) + L".md");
        const HANDLE raw = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) continue;
            fail_win32("Cannot create temporary editor file");
        }
        const OwnedHandle file(raw);
        std::size_t written = 0;
        while (written < initial_text.size()) {
            const auto remaining = initial_text.size() - written;
            const auto chunk = static_cast<DWORD>(
                std::min<std::size_t>(remaining, static_cast<std::size_t>(MAXDWORD)));
            DWORD count = 0;
            if (!WriteFile(file.get(), initial_text.data() + written, chunk, &count, nullptr) || count == 0) {
                const DWORD err = GetLastError();
                DeleteFileW(path.c_str());
                throw std::runtime_error("Cannot write temporary editor file (Windows error " +
                                         std::to_string(err) + ").");
            }
            written += count;
        }
        if (!FlushFileBuffers(file.get())) {
            const DWORD err = GetLastError();
            DeleteFileW(path.c_str());
            throw std::runtime_error("Cannot flush temporary editor file (Windows error " +
                                     std::to_string(err) + ").");
        }
        return path;
    }
    throw std::runtime_error("Could not allocate a unique temporary editor file.");
}

std::string read_temp_file_bounded(const fs::path& path) {
    const HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) fail_win32("Cannot read temporary editor file");
    const OwnedHandle file(raw);
    if (GetFileType(file.get()) != FILE_TYPE_DISK)
        throw std::runtime_error("Temporary editor file is not a regular file.");
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.get(), &info))
        fail_win32("Cannot inspect temporary editor file");
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        throw std::runtime_error("Temporary editor file must not be a symbolic link or directory.");
    const std::uint64_t size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
                               static_cast<std::uint64_t>(info.nFileSizeLow);
    if (size > max_editor_bytes)
        throw std::runtime_error("Edited text exceeds 1 MiB.");
    std::string result;
    result.reserve(static_cast<std::size_t>(size));
    char buffer[8192];
    for (;;) {
        DWORD count = 0;
        if (!ReadFile(file.get(), buffer, static_cast<DWORD>(sizeof(buffer)), &count, nullptr))
            fail_win32("Cannot read temporary editor file");
        if (count == 0) break;
        const auto chunk = static_cast<std::size_t>(count);
        if (result.size() > max_editor_bytes || chunk > max_editor_bytes - result.size())
            throw std::runtime_error("Edited text exceeds 1 MiB.");
        result.append(buffer, chunk);
    }
    return result;
}

void append_be32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>(value & 0xffu));
}

void append_le16(std::string& out, std::uint16_t value) {
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
}

std::uint32_t crc32_update(std::uint32_t crc, const unsigned char* data, std::size_t length) noexcept {
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
        }
    }
    return crc;
}

std::uint32_t adler32(const unsigned char* data, std::size_t length) noexcept {
    constexpr std::uint32_t mod = 65521u;
    std::uint32_t s1 = 1u;
    std::uint32_t s2 = 0u;
    for (std::size_t i = 0; i < length; ++i) {
        s1 += data[i];
        if (s1 >= mod) s1 -= mod;
        s2 += s1;
        if (s2 >= mod) s2 -= mod;
    }
    return (s2 << 16) | s1;
}

void append_png_chunk(std::string& out, std::string_view type, std::string_view payload) {
    if (type.size() != 4 || payload.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
        throw std::runtime_error("Invalid PNG chunk.");
    append_be32(out, static_cast<std::uint32_t>(payload.size()));
    out.append(type);
    out.append(payload);
    std::uint32_t crc = 0xffffffffu;
    crc = crc32_update(crc, reinterpret_cast<const unsigned char*>(type.data()), type.size());
    if (!payload.empty()) {
        crc = crc32_update(crc, reinterpret_cast<const unsigned char*>(payload.data()), payload.size());
    }
    append_be32(out, ~crc);
}

// Trim trailing heap rounding bytes from clipboard PNG buffers using chunk framing.
// 按 PNG 数据块边界裁剪剪贴板缓冲末尾可能存在的堆对齐填充字节。
std::size_t find_png_end(const unsigned char* data, std::size_t size) noexcept {
    if (size < png_signature.size() ||
        std::memcmp(data, png_signature.data(), png_signature.size()) != 0) {
        return 0;
    }
    std::size_t pos = png_signature.size();
    while (pos + 12 <= size) {
        const std::uint32_t length =
            (static_cast<std::uint32_t>(data[pos]) << 24) |
            (static_cast<std::uint32_t>(data[pos + 1]) << 16) |
            (static_cast<std::uint32_t>(data[pos + 2]) << 8) |
            static_cast<std::uint32_t>(data[pos + 3]);
        if (length > size - pos - 12) return 0;
        const bool is_iend = std::memcmp(data + pos + 4, "IEND", 4) == 0;
        pos += 12 + static_cast<std::size_t>(length);
        if (is_iend) return length == 0 ? pos : 0;
    }
    return 0;
}

std::string encode_dib_to_png(const unsigned char* data, std::size_t size) {
    if (size < sizeof(BITMAPINFOHEADER))
        throw std::runtime_error("Clipboard DIB header is truncated.");
    BITMAPINFOHEADER bih{};
    std::memcpy(&bih, data, sizeof(bih));
    if (bih.biSize < sizeof(BITMAPINFOHEADER) || bih.biSize > size)
        throw std::runtime_error("Clipboard DIB header size is invalid.");
    if (bih.biPlanes != 1 || bih.biCompression != BI_RGB ||
        (bih.biBitCount != 24 && bih.biBitCount != 32)) {
        throw std::runtime_error("Clipboard DIB format is unsupported (expected 24-bit or 32-bit BI_RGB).");
    }
    if (bih.biWidth <= 0 || static_cast<std::uint32_t>(bih.biWidth) > max_image_dimension ||
        bih.biHeight == 0) {
        throw std::runtime_error("Clipboard image dimensions are invalid or exceed limits.");
    }
    const bool top_down = bih.biHeight < 0;
    const std::int64_t abs_height = top_down
        ? -static_cast<std::int64_t>(bih.biHeight)
        : static_cast<std::int64_t>(bih.biHeight);
    if (abs_height <= 0 || static_cast<std::uint64_t>(abs_height) > max_image_dimension)
        throw std::runtime_error("Clipboard image dimensions exceed limits.");

    const std::uint32_t width = static_cast<std::uint32_t>(bih.biWidth);
    const std::uint32_t height = static_cast<std::uint32_t>(abs_height);
    if (bih.biClrUsed > 256)
        throw std::runtime_error("Clipboard DIB color table is invalid.");
    const std::uint64_t palette_bytes = static_cast<std::uint64_t>(bih.biClrUsed) * 4u;
    const std::uint64_t src_stride =
        ((static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(bih.biBitCount) + 31u) / 32u) * 4u;
    const std::uint64_t raw_bytes = src_stride * static_cast<std::uint64_t>(height);
    if (raw_bytes == 0 || raw_bytes > max_raw_dib_bytes)
        throw std::runtime_error("Clipboard image exceeds 64 MiB raw pixel limit.");
    const std::uint64_t pixel_offset = static_cast<std::uint64_t>(bih.biSize) + palette_bytes;
    if (pixel_offset > size || raw_bytes > size - pixel_offset)
        throw std::runtime_error("Clipboard DIB pixel buffer is truncated.");

    // Emit 24-bit RGB scanlines because Windows 32-bit BI_RGB leaves the 4th byte unused.
    // Windows 32 位 BI_RGB 的第 4 字节为保留位，因此统一输出 24 位 RGB 扫描行。
    const std::uint64_t row_bytes = 1u + static_cast<std::uint64_t>(width) * 3u;
    const std::uint64_t scanline_bytes = row_bytes * static_cast<std::uint64_t>(height);
    const std::uint64_t deflate_blocks =
        (scanline_bytes + max_deflate_block_bytes - 1u) / max_deflate_block_bytes;
    // Signature (8) + IHDR chunk (25) + IDAT overhead (12) + zlib header/adler (6) + block headers (5*n) + IEND (12).
    // 签名(8) + IHDR(25) + IDAT 开销(12) + zlib 头尾(6) + 存储块头(5*n) + IEND(12)。
    const std::uint64_t estimated_png = 63u + deflate_blocks * 5u + scanline_bytes;
    if (estimated_png > max_clipboard_bytes)
        throw std::runtime_error("Clipboard image exceeds 4 MiB after PNG encoding.");

    std::string raw_scanlines;
    raw_scanlines.resize(static_cast<std::size_t>(scanline_bytes));
    const unsigned char* pixels = data + static_cast<std::size_t>(pixel_offset);
    const std::size_t bytes_per_pixel = bih.biBitCount == 32 ? 4u : 3u;
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t src_y = top_down ? y : (height - 1u - y);
        const unsigned char* src_row = pixels + static_cast<std::size_t>(src_y) * static_cast<std::size_t>(src_stride);
        unsigned char* dst_row =
            reinterpret_cast<unsigned char*>(raw_scanlines.data()) + static_cast<std::size_t>(y) * static_cast<std::size_t>(row_bytes);
        dst_row[0] = 0; // Filter type 0 (None).（过滤类型 0：无。）
        unsigned char* dst = dst_row + 1;
        for (std::uint32_t x = 0; x < width; ++x) {
            const unsigned char* px = src_row + static_cast<std::size_t>(x) * bytes_per_pixel;
            dst[0] = px[2]; // R
            dst[1] = px[1]; // G
            dst[2] = px[0]; // B
            dst += 3;
        }
    }

    // Wrap raw scanlines in a valid zlib stream using uncompressed stored DEFLATE blocks.
    // 使用未压缩的 stored DEFLATE 块将原始扫描行封装为合法的 zlib 流。
    std::string zlib;
    zlib.reserve(static_cast<std::size_t>(6u + deflate_blocks * 5u + scanline_bytes));
    zlib.push_back(static_cast<char>(0x78));
    zlib.push_back(static_cast<char>(0x01));
    std::size_t offset = 0;
    while (offset < raw_scanlines.size()) {
        const std::size_t chunk = std::min(max_deflate_block_bytes, raw_scanlines.size() - offset);
        const bool is_last = (offset + chunk == raw_scanlines.size());
        zlib.push_back(static_cast<char>(is_last ? 0x01 : 0x00));
        const auto len16 = static_cast<std::uint16_t>(chunk);
        append_le16(zlib, len16);
        append_le16(zlib, static_cast<std::uint16_t>(~len16));
        zlib.append(raw_scanlines.data() + offset, chunk);
        offset += chunk;
    }
    append_be32(zlib, adler32(reinterpret_cast<const unsigned char*>(raw_scanlines.data()), raw_scanlines.size()));

    std::string ihdr;
    ihdr.reserve(13);
    append_be32(ihdr, width);
    append_be32(ihdr, height);
    ihdr.push_back(8); // Bit depth 8.（位深 8。）
    ihdr.push_back(2); // Color type 2 (RGB).（颜色类型 2：RGB。）
    ihdr.push_back(0); // Compression method 0.（压缩方法 0。）
    ihdr.push_back(0); // Filter method 0.（过滤方法 0。）
    ihdr.push_back(0); // No interlacing.（无隔行。）

    std::string png;
    png.reserve(static_cast<std::size_t>(estimated_png));
    png.append(png_signature);
    append_png_chunk(png, "IHDR", ihdr);
    append_png_chunk(png, "IDAT", zlib);
    append_png_chunk(png, "IEND", {});
    if (png.size() > max_clipboard_bytes)
        throw std::runtime_error("Clipboard image exceeds 4 MiB after PNG encoding.");
    return png;
}

} // namespace（匿名命名空间）

bool external_editor_available() noexcept { return true; }

std::optional<std::string> launch_external_editor(std::string_view initial_text) {
    if (initial_text.size() > max_editor_bytes)
        throw std::runtime_error("Initial editor text exceeds 1 MiB.");
    auto args = resolve_editor_command();
    TempFileGuard guard{create_temp_markdown_file(initial_text)};

    std::wstring command_line;
    for (const auto& arg : args) append_argument(command_line, arg);
    append_argument(command_line, guard.path.native());
    if (command_line.size() >= 32767)
        throw std::runtime_error("Editor command line is too long.");

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, 0,
                        nullptr, nullptr, &startup, &process)) {
        fail_win32("Cannot launch external editor");
    }
    const OwnedHandle process_handle(process.hProcess);
    CloseHandle(process.hThread);
    if (WaitForSingleObject(process_handle.get(), INFINITE) == WAIT_FAILED)
        fail_win32("Failed waiting for external editor");
    DWORD exit_code = 1;
    if (!GetExitCodeProcess(process_handle.get(), &exit_code))
        fail_win32("Cannot query external editor exit code");
    if (exit_code != 0) return std::nullopt;

    auto result = read_temp_file_bounded(guard.path);
    if (result.empty() && initial_text.empty()) return std::nullopt;
    return result;
}

bool clipboard_image_available() noexcept { return true; }

ClipboardImage read_clipboard_image() {
    if (!OpenClipboard(nullptr)) fail_win32("Cannot open Windows clipboard");
    const ClipboardGuard clipboard;

    const UINT png_format = RegisterClipboardFormatW(L"PNG");
    if (png_format != 0 && IsClipboardFormatAvailable(png_format)) {
        if (HANDLE handle = GetClipboardData(png_format)) {
            const SIZE_T size = GlobalSize(handle);
            if (size == 0 || size > max_clipboard_bytes)
                throw std::runtime_error("Clipboard PNG image must be non-empty and at most 4 MiB.");
            const void* locked = GlobalLock(handle);
            if (!locked) throw std::runtime_error("Cannot lock clipboard PNG data.");
            const GlobalLockGuard unlock{handle};
            const auto* bytes = static_cast<const unsigned char*>(locked);
            const std::size_t png_len = find_png_end(bytes, static_cast<std::size_t>(size));
            if (png_len == 0)
                throw std::runtime_error("Clipboard PNG data is malformed.");
            return ClipboardImage{"image/png", std::string(reinterpret_cast<const char*>(bytes), png_len)};
        }
    }

    if (IsClipboardFormatAvailable(CF_DIB)) {
        if (HANDLE handle = GetClipboardData(CF_DIB)) {
            const SIZE_T size = GlobalSize(handle);
            if (size < sizeof(BITMAPINFOHEADER) || size > max_raw_dib_bytes + 4096u)
                throw std::runtime_error("Clipboard DIB image size is invalid or exceeds limits.");
            const void* locked = GlobalLock(handle);
            if (!locked) throw std::runtime_error("Cannot lock clipboard DIB data.");
            const GlobalLockGuard unlock{handle};
            auto png = encode_dib_to_png(static_cast<const unsigned char*>(locked), static_cast<std::size_t>(size));
            return ClipboardImage{"image/png", std::move(png)};
        }
    }

    throw std::runtime_error("Clipboard does not contain an image.");
}

} // namespace mint::platform（命名空间结束）

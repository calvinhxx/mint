#include "platform/paths.h"

#include <cstdlib>

namespace mint::platform {
namespace fs = std::filesystem;

std::optional<fs::path> environment_path(const std::string& name) {
    // Reject non-ASCII names and embedded NULs before calling OS environment APIs.
    // 调用系统环境变量接口前，拒绝非 ASCII 名称和内嵌 NUL 字节。
    for (const char c : name) {
        if (static_cast<unsigned char>(c) >= 0x80 || c == '\0') return std::nullopt;
    }
#ifdef _WIN32
    const std::wstring wide(name.begin(), name.end());
    const auto* value = ::_wgetenv(wide.c_str());
#else
    const auto* value = std::getenv(name.c_str());
#endif
    if (!value) return std::nullopt;
    return fs::path(value);
}

std::optional<fs::path> mint_home() {
    if (auto custom = environment_path("MINT_HOME")) return custom;
#ifdef _WIN32
    const auto user = environment_path("USERPROFILE");
#else
    const auto user = environment_path("HOME");
#endif
    if (!user || user->empty()) return std::nullopt;
    return *user / ".mint";
}

} // namespace mint::platform（命名空间结束）

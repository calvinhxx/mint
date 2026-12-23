#pragma once

#include <cstdint>
#include <string_view>

namespace mint {

// 64-bit FNV-1a for stable identifiers and accidental corruption checks, not security.
// 64 位 FNV-1a 哈希，仅用于稳定标识符和意外损坏检测，不用于安全校验。
inline constexpr std::uint64_t fnv1a_64(std::string_view bytes) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char c : bytes) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

} // namespace mint（命名空间结束）

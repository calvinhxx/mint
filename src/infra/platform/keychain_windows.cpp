#include "platform/keychain.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint::platform {
namespace {

constexpr std::size_t max_key_bytes = 4096;
constexpr std::wstring_view target_prefix = L"Mint CLI provider key:";
constexpr DWORD user_key_flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;

std::wstring utf8_to_wide(std::string_view text) {
    if (text.empty() || text.size() > 1024 || text.find('\0') != text.npos)
        throw std::runtime_error("Invalid Credential Manager account name.");
    const auto input_len = static_cast<int>(text.size());
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), input_len, nullptr, 0);
    if (needed <= 0) throw std::runtime_error("Invalid UTF-8 in Credential Manager account name.");
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), input_len, wide.data(), needed) != needed)
        throw std::runtime_error("Cannot convert Credential Manager account name to UTF-16.");
    return wide;
}

struct CredDeleter {
    void operator()(PCREDENTIALW cred) const noexcept {
        if (cred) CredFree(cred);
    }
};

using OwnedCredential = std::unique_ptr<CREDENTIALW, CredDeleter>;

std::wstring target_name(const std::wstring& user) {
    std::wstring target;
    target.reserve(target_prefix.size() + user.size());
    target.append(target_prefix);
    target.append(user);
    return target;
}

} // namespace（匿名命名空间）

bool keychain_available() noexcept { return true; }

std::string_view keychain_backend_name() noexcept { return "Windows Credential Manager"; }

bool has_user_environment_key(std::string_view name) {
    DWORD bytes = 0;
    return RegGetValueW(HKEY_CURRENT_USER, L"Environment", utf8_to_wide(name).c_str(), user_key_flags,
                        nullptr, nullptr, &bytes) == ERROR_SUCCESS &&
           bytes > sizeof(wchar_t) && bytes <= (max_key_bytes + 1) * sizeof(wchar_t);
}

std::string read_user_environment_key(std::string_view name) {
    // Bound the read independently of the earlier probe. Never expand references to other variables.
    // 读取时单独限制长度，不依赖之前的探测结果，也不展开对其他变量的引用。
    struct Secret {
        wchar_t text[max_key_bytes + 1]{};
        ~Secret() { SecureZeroMemory(text, sizeof(text)); }
    } buffer;
    DWORD bytes = sizeof(buffer.text);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Environment", utf8_to_wide(name).c_str(), user_key_flags,
                     nullptr, buffer.text, &bytes) != ERROR_SUCCESS || bytes <= sizeof(wchar_t) ||
        bytes % sizeof(wchar_t) || buffer.text[bytes / sizeof(wchar_t) - 1] != L'\0')
        throw std::runtime_error("Cannot read " + std::string(name) + " from the Windows user environment.");
    const std::wstring_view value(buffer.text, bytes / sizeof(wchar_t) - 1);
    std::string key;
    key.reserve(value.size());
    for (const auto ch : value) {
        if (ch < 0x21 || ch > 0x7e || ch == L'%' || ch == L'"' || ch == L'\'')
            throw std::runtime_error("Expected a single literal API key in " + std::string(name) + ".");
        key.push_back(static_cast<char>(ch));
    }
    return key;
}

void store_keychain_key(std::string_view account, std::string_view key) {
    if (key.empty() || key.size() > max_key_bytes)
        throw std::runtime_error("Invalid Credential Manager item length.");
    auto user = utf8_to_wide(account);
    auto target = target_name(user);
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target.data();
    cred.CredentialBlobSize = static_cast<DWORD>(key.size());
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(key.data()));
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = user.data();
    if (!CredWriteW(&cred, 0)) {
        const auto error = GetLastError();
        throw std::runtime_error("Could not save this provider key to Windows Credential Manager (Windows error " +
                                 std::to_string(error) + ").");
    }
}

std::string read_keychain_key(std::string_view account) {
    auto user = utf8_to_wide(account);
    auto target = target_name(user);
    PCREDENTIALW raw = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &raw)) {
        throw std::runtime_error(
            "Cannot read the Mint provider key from Windows Credential Manager. Reconnect or use its environment variable.");
    }
    const OwnedCredential cred(raw);
    if (!cred->CredentialBlob || cred->CredentialBlobSize < 1 || cred->CredentialBlobSize > max_key_bytes)
        throw std::runtime_error("Invalid Credential Manager item length.");
    return {reinterpret_cast<const char*>(cred->CredentialBlob), static_cast<std::size_t>(cred->CredentialBlobSize)};
}

void delete_keychain_key(std::string_view account) {
    auto user = utf8_to_wide(account);
    auto target = target_name(user);
    if (!CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0)) {
        const auto error = GetLastError();
        // Treat missing credentials as success so deletion stays idempotent.
        // 将凭据不存在视为成功，保证删除操作幂等。
        if (error != ERROR_NOT_FOUND) {
            throw std::runtime_error(
                "Could not delete this provider key from Windows Credential Manager (Windows error " +
                std::to_string(error) + ").");
        }
    }
}

} // namespace mint::platform（命名空间结束）

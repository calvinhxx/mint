#include "platform/keychain.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <memory>
#include <stdexcept>
#include <type_traits>

namespace mint::platform {
namespace {

template<class T>
auto owned(T value) {
    if (!value) throw std::runtime_error("Could not prepare a Keychain request.");
    return std::unique_ptr<std::remove_pointer_t<T>, decltype(&CFRelease)>(value, CFRelease);
}

auto dictionary() {
    return owned(CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
}

auto item(std::string_view account) {
    auto query = dictionary();
    auto name = owned(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(account.data()),
                                               static_cast<CFIndex>(account.size()), kCFStringEncodingUTF8, false));
    CFDictionarySetValue(query.get(), kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(query.get(), kSecAttrService, CFSTR("Mint CLI provider key"));
    CFDictionarySetValue(query.get(), kSecAttrAccount, name.get());
    return query;
}

} // namespace（匿名命名空间）

bool keychain_available() noexcept { return true; }

std::string_view keychain_backend_name() noexcept { return "macOS Keychain"; }

void store_keychain_key(std::string_view account, std::string_view key) {
    auto query = item(account);
    auto bytes = owned(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(key.data()),
                                   static_cast<CFIndex>(key.size())));
    auto fields = dictionary();
    CFDictionarySetValue(fields.get(), kSecValueData, bytes.get());
    auto status = SecItemUpdate(query.get(), fields.get());
    if (status == errSecItemNotFound) {
        CFDictionarySetValue(query.get(), kSecValueData, bytes.get());
        status = SecItemAdd(query.get(), nullptr);
    }
    if (status != errSecSuccess) throw std::runtime_error("Could not save this provider key to Keychain.");
}

std::string read_keychain_key(std::string_view account) {
    auto query = item(account);
    CFDictionarySetValue(query.get(), kSecReturnData, kCFBooleanTrue);
    CFDictionarySetValue(query.get(), kSecMatchLimit, kSecMatchLimitOne);
    CFTypeRef result = nullptr;
    if (SecItemCopyMatching(query.get(), &result) != errSecSuccess)
        throw std::runtime_error("Cannot read the Mint provider key. Reconnect or use its environment variable.");
    const auto data = owned(result);
    if (CFGetTypeID(data.get()) != CFDataGetTypeID()) throw std::runtime_error("Invalid Keychain item.");
    const auto bytes = static_cast<CFDataRef>(data.get());
    const auto length = CFDataGetLength(bytes);
    if (length < 1 || length > 4096) throw std::runtime_error("Invalid Keychain item length.");
    return {reinterpret_cast<const char*>(CFDataGetBytePtr(bytes)), static_cast<std::size_t>(length)};
}

void delete_keychain_key(std::string_view account) {
    auto query = item(account);
    const auto status = SecItemDelete(query.get());
    // Treat missing items as success so deletion stays idempotent.
    // 将条目不存在视为成功，保证删除操作幂等。
    if (status != errSecSuccess && status != errSecItemNotFound)
        throw std::runtime_error("Could not delete this provider key from Keychain.");
}

} // namespace mint::platform（命名空间结束）

#include "platform/keychain.h"
#include "support/check.h"

#if defined(_WIN32) && !defined(MINT_TEST_KEYCHAIN_STUB)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cstdio>
#include <exception>
#include <string>

int main() try {
    using mint::platform::delete_keychain_key;
    using mint::platform::keychain_available;
    using mint::platform::keychain_backend_name;
    using mint::platform::read_keychain_key;
    using mint::platform::store_keychain_key;
    using mint::test::check;
    using mint::test::expect_error;

    check(!keychain_backend_name().empty(), "Keychain backend name must be non-empty");

#if defined(_WIN32) && !defined(MINT_TEST_KEYCHAIN_STUB)
    check(keychain_available(), "Windows Credential Manager should be available");
    const std::string account = "MINT_UNIT_TEST_KEY_" + std::to_string(GetCurrentProcessId());
    struct CleanupGuard {
        std::string account;
        ~CleanupGuard() {
            // Always remove the temporary test credential even if an assertion fails.
            // 即使断言失败，也确保清理临时的测试凭据。
            try {
                delete_keychain_key(account);
            } catch (...) {
            }
        }
    } cleanup{account};

    store_keychain_key(account, "sk-test-value-1");
    check(read_keychain_key(account) == "sk-test-value-1", "Initial keychain roundtrip mismatch");

    store_keychain_key(account, "sk-test-value-2");
    check(read_keychain_key(account) == "sk-test-value-2", "Overwritten keychain roundtrip mismatch");

    delete_keychain_key(account);
    delete_keychain_key(account); // Deleting an absent entry must succeed.（删除不存在的条目必须保持幂等。）
    expect_error([&] { static_cast<void>(read_keychain_key(account)); });

    expect_error([&] { store_keychain_key(account, ""); });
    expect_error([&] { store_keychain_key(account, std::string(4097, 'x')); });
#else
#ifdef MINT_TEST_KEYCHAIN_STUB
    check(!keychain_available() && keychain_backend_name() == "unavailable");
#endif
    if (!keychain_available()) {
        expect_error([&] { store_keychain_key("MINT_UNIT_TEST_KEY", "sk-test-value"); });
        expect_error([&] { static_cast<void>(read_keychain_key("MINT_UNIT_TEST_KEY")); });
        expect_error([&] { delete_keychain_key("MINT_UNIT_TEST_KEY"); });
    }
#endif
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}

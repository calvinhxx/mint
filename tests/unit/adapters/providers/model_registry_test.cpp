#include "providers/model_registry.h"
#include "common/api.h"
#include "config/routes.h"
#include "core/cancellation.h"
#include "catalog/models_dev.h"
#include "catalog/models_dev_cache.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace mint;
constexpr auto sample = R"({
  "other":{"models":{"extra":{"cost":{"input":1,"output":2}}}},
  "openai":{"id":"openai","env":["ignored"],"models":{
    "new":{"id":"new","tool_call":true,"reasoning":true,"modalities":{"input":["text","image"]},
           "limit":{"input":10000,"output":150,"context":12000},"cost":{"input":1,"output":2},
           "provider":{"url":"ignored","headers":{"x-test":"ignored"}}},
    "mismatch":{"id":"different"},
    "gpt-5.4":{"tool_call":true,"limit":{"output":170},"cost":{"input":2.5,"output":15,
      "tiers":[{"input":5,"output":22.5,"tier":{"type":"context","size":272000}}]}},
    "gpt-4.1":{"cost":{"input":2,"output":8}},
    "gpt-4.1-2025-04-14":{"cost":{"input":-1,"output":8}},
    "bad id":{"tool_call":true},
    "metadata-only":{"tool_call":false,"cost":{"input":0,"output":0}}
  }},
  "google":{"models":{
    "new":{"tool_call":true,"limit":{"input":50000,"output":256},"cost":{"input":2,"cache_read":0.2,"output":12,
           "context_over_200k":{"input":4,"cache_read":0.4,"output":18}}},
    "media":{"tool_call":true,"modalities":{"output":["text","image"]},"cost":{"input":1,"output":1}},
    "bad-tier":{"cost":{"input":1,"output":5,"context_over_300k":{"input":2,"output":10}}}
  }},
  "anthropic":{"models":{"new":{"id":"new","cost":{"input":5,"output":25},
                                 "limit":{"context":8000,"input":6000,"output":100}}}}
})";

using mint::test::check;

void session_key_scope() {
    // Use fake in-memory keys. Never read or modify the user's stored credentials.
    // 仅使用内存中的模拟密钥，不读取或修改用户保存的凭据。
    const test::EnvVar endpoint("OPENAI_BASE_URL", openai_base);
    const test::EnvVar key("OPENAI_API_KEY");
    const test::EnvVar child_base("MINT_SUBAGENT_BASE_URL", "https://other.invalid/v1");
    const test::EnvVar child_key("MINT_SUBAGENT_API_KEY");
    const test::EnvVar rate("MINT_PRICE_PER_MTOK");
    const test::EnvVar child_rate("MINT_SUBAGENT_PRICE_PER_MTOK");
    const ModelChoice choice{"openai", "gpt-5.4-mini"};
    const UserConfig defaults;
    auto route = routes::primary_route(choice, defaults);
    check(route.key.official_provider == "openai");
    auto keys = std::make_shared<SessionKeys>();
    route.key.session = keys;
    keys->values.emplace("OPENAI_API_KEY", "session-placeholder");
    check(api_key(route.key) == "session-placeholder" && !route.key.can_import());
    // Existing key sources must follow changes without reading an actual credential.
    // 已创建的密钥来源应同步反映开关变化，测试期间不读取真实凭据。
    const auto existing = route.key;
    keys->keychain_providers = {"openai"};
    check(existing.uses_keychain() && !existing.can_import());
    key.set("override-placeholder");
    check(!existing.uses_keychain() && api_key(existing) == "override-placeholder");
    key.set();
    auto enrolled = route.key;
    enrolled.keychain = true;
    keys->keychain_providers.clear();
    check(!enrolled.uses_keychain() && api_key(enrolled) == "session-placeholder");
    auto child = routes::child_route(choice, defaults, route);
    check(child.key.official_provider.empty() && !child.key.session);
    check(test::expect_error([&] { api_key(child.key); }).find("MINT_SUBAGENT_API_KEY") != std::string::npos);
    key.set("explicit-placeholder");
    check(api_key(route.key) == "explicit-placeholder" && !route.key.can_import());
    key.set();
    endpoint.set("https://gateway.invalid/v1");
    auto gateway = routes::primary_route(choice, defaults);
    gateway.key.session = keys;
    check(gateway.key.official_provider.empty() && !gateway.key.can_import());
    check(test::expect_error([&] { api_key(gateway.key); }) == "Set OPENAI_API_KEY for this provider.");
}

void reasoning_routes(const ModelRegistry& registry) {
    using enum ReasoningEffort;
    const test::EnvVar endpoint("OPENAI_BASE_URL", openai_base);
    const test::EnvVar rate("MINT_PRICE_PER_MTOK", "1,0.1,2");
    ModelOptions options;
    options.primary = {"openai", "gpt-5.4-mini"};
    const auto initial = registry.configure(options).primary().reasoning_profile;
    check(initial.known && initial.allows(XHigh) && !initial.allows(Max));

    ModelCatalog catalog{"openai", openai_base, {{"gpt-5.4-mini", {}, {}}}};
    auto& caps = catalog.entries.front().capabilities;
    caps.effort_options = ReasoningProfile{true, {Low, High}, High};
    const auto restricted = registry.configure(options, &catalog).primary().reasoning_profile;
    check(restricted.recommended == High && restricted.allows(High) && !restricted.allows(XHigh));
    caps.reasoning = false;
    check(registry.configure(options, &catalog).primary().reasoning_profile.levels.empty());
    catalog.base_url = "https://other.invalid/v1";
    check(registry.configure(options, &catalog).primary().reasoning_profile.allows(XHigh));
}

void window_limits(const ModelRegistry& registry) {
    const test::EnvVar endpoint("OPENAI_BASE_URL", openai_base);
    const test::EnvVar rate("MINT_PRICE_PER_MTOK", "1,0.1,2");
    const test::EnvVar window("MINT_CONTEXT_TOKENS");
    ModelOptions options;
    options.primary = {"openai", "new"};
    const auto standard = registry.configure(options).primary().window;
    check(standard.context == 12000 && standard.input == 10000 && standard.output == 150);

    // The same model ID on a different provider has an independent window.
    // 不同服务商即使使用相同模型标识，上下文窗口也独立解析。
    const test::EnvVar child_endpoint("MINT_SUBAGENT_BASE_URL", anthropic_base);
    const test::EnvVar child_rate("MINT_SUBAGENT_PRICE_PER_MTOK", "1,0.1,2");
    auto delegated = options;
    delegated.delegation = true;
    delegated.children[0] = {"anthropic", "new"};
    const auto routes = registry.configure(delegated);
    check(routes.child() && routes.child()->window.context == 8000 &&
          routes.child()->window.input == 6000 && routes.child()->window.output == 100);

    // Account limits and local overrides only tighten the limits of their matching routes.
    // 账号限制和本地覆盖只能收紧对应路由的上限。
    ModelCatalog catalog{"openai", openai_base, {{"new", {}, {}}}};
    auto& caps = catalog.entries.front().capabilities;
    caps.context_tokens = 9000;
    caps.max_input_tokens = 8000;
    caps.max_output_tokens = 512;
    window.set("32000");
    const auto account = registry.configure(options, &catalog).primary().window;
    check(account.context == 9000 && account.input == 8000 && account.output == 150);
    window.set("4096");
    check(registry.configure(options, &catalog).primary().window.context == 4096);
    endpoint.set("https://gateway.invalid/v1");
    const auto fallback = registry.configure(options, &catalog).primary().window;
    check(fallback.context == 4096 && fallback.input == 0 && fallback.output == 0);
    window.set();
    check(registry.configure(options, &catalog).primary().window.context == 0);
}

void unpriced_fallback(const ModelRegistry& registry) {
    const test::EnvVar endpoint("OPENAI_BASE_URL", openai_base);
    const test::EnvVar rate("MINT_PRICE_PER_MTOK");
    const test::EnvVar allow_unpriced("MINT_ALLOW_UNPRICED");
    const test::EnvVar run_usd("MINT_RUN_USD");
    const test::EnvVar turn_usd("MINT_TURN_USD");
    ModelOptions options;
    options.primary = {"openai", "unknown-unpriced-model"};

    // Fail closed by default unless MINT_ALLOW_UNPRICED=1 is explicitly opted in.
    // 默认按故障闭锁拒绝未知价格模型，除非显式设置 MINT_ALLOW_UNPRICED=1。
    check(test::expect_error([&] { static_cast<void>(registry.configure(options)); })
              .find("MINT_PRICE_PER_MTOK") != std::string::npos);

    // With MINT_ALLOW_UNPRICED=1 and no explicit USD caps, fall back to token-only limits.
    // 设置 MINT_ALLOW_UNPRICED=1 且无显式美元上限时，回退到仅按 token 上限运行。
    allow_unpriced.set("1");
    const auto router = registry.configure(options);
    check(router.primary().price.unpriced() &&
          router.primary().price_source == "unpriced (token limits only)");

    run_usd.set("1.00");
    check(test::expect_error([&] { static_cast<void>(registry.configure(options)); })
              .find("MINT_PRICE_PER_MTOK") != std::string::npos);
    run_usd.set();
    turn_usd.set("0.50");
    check(test::expect_error([&] { static_cast<void>(registry.configure(options)); })
              .find("MINT_PRICE_PER_MTOK") != std::string::npos);
}
} // namespace（匿名命名空间）

int main() {
    session_key_scope();
    {
        // Exercise route selection only. Tests never open a user Keychain.
        // 只测试路由选择，测试不打开用户的钥匙串。
        const test::EnvVar endpoint("GEMINI_BASE_URL", google_base);
        const test::EnvVar key("GEMINI_API_KEY");
        const test::EnvVar child_base("MINT_SUBAGENT_BASE_URL", "https://example.invalid/v1");
        const ModelChoice choice{"google", "gemini-test"};
        UserConfig defaults;
        check(!routes::primary_endpoint(choice, defaults).key.uses_keychain());
        defaults.keychain_providers = {"google"};
        const auto parent = routes::primary_route(choice, defaults);
        check(parent.key.uses_keychain());
        check(!routes::child_route(choice, defaults, parent).key.uses_keychain());
        key.set("local-placeholder");
        check(!parent.key.uses_keychain());
        key.set();
        endpoint.set("https://example.invalid/v1");
        check(!routes::primary_endpoint(choice, defaults).key.uses_keychain());
    }
    std::string saved;
    const auto parsed = parse_models_dev(sample, &saved);
    check(parsed.count == 9 && saved.find("ignored") == saved.npos && saved.find("extra") == saved.npos);
    check(parse_models_dev(saved).count == parsed.count);
    auto legacy = parsed;
    legacy.providers.erase("google");
    check(legacy.valid_download(nullptr) && legacy.valid_download(&legacy));
    check(parsed.valid_download(&legacy) && !legacy.valid_download(&parsed));
    auto incomplete = parsed;
    incomplete.providers.at("google").erase("new");
    check(!incomplete.valid_download(&parsed));
    legacy.providers.erase("anthropic");
    check(!legacy.valid_download(nullptr));
    try {
        parse_models_dev(sample, nullptr, [] { return true; });
        throw std::logic_error("Ignored model parsing cancellation");
    } catch (const Cancelled&) {}

    const test::TempDir temp("registry");
    const auto file = temp.path / "public.json";
    models_dev_cache::write(file, saved);
    const test::EnvVar home("MINT_HOME", temp.path);
    const test::EnvVar catalog_path("MINT_MODELS_DEV", file);
    ModelRegistry registry;
    {
        const test::EnvVar endpoint("OPENAI_BASE_URL", openai_base);
        const test::EnvVar price("MINT_PRICE_PER_MTOK");
        const auto local = registry.local_catalog({"openai", {}});
        check(local.local_only && local.provider == "openai");
        check(std::ranges::count(local.entries, "gpt-5.4-mini", &CatalogEntry::id) == 1);
        check(std::ranges::count(local.entries, "new", &CatalogEntry::id) == 1);
        check(std::ranges::count(local.entries, "metadata-only", &CatalogEntry::id) == 0);
        check(std::ranges::count(local.entries, "claude-sonnet-5-5", &CatalogEntry::id) == 0);
        endpoint.set("https://custom.invalid/v1");
        check(registry.local_catalog({"openai", {}}).entries.empty());
    }
    reasoning_routes(registry);
    window_limits(registry);
    unpriced_fallback(registry);
    CatalogEntry dated{"gpt-5.4-2026-03-05", {}, {}};
    dated.capabilities.max_output_tokens = 130;
    registry.enrich("openai", openai_base, dated);
    check(dated.id == "gpt-5.4-2026-03-05" && dated.price_source() == "Models.dev via gpt-5.4");
    check(dated.capabilities.tools == ToolSupport::Supported && dated.capabilities.max_output_tokens == 130);
    check(dated.price && dated.price->long_threshold == 272000 && dated.price->long_input_multiplier == 2);
    for (const auto* id : {"gpt-5.4-2026-03-06", "gpt-4.1-2025-04-14", "gpt-5.4-2026-03-05-test"}) {
        CatalogEntry unknown{id, {}, {}};
        registry.enrich("openai", openai_base, unknown);
        check(!unknown.price && unknown.price_source().empty());
    }
    CatalogEntry model{"new", {}, {}};
    registry.enrich("openai", openai_base, model);
    const auto& caps = model.capabilities;
    check(model.price_source() == "Models.dev" && model.price && model.price->input == 1000 && model.price->cached == 1000);
    check(caps.tools == ToolSupport::Supported && caps.image_input == true && caps.reasoning == true);
    check(caps.max_input_tokens == 10000 && caps.max_output_tokens == 150 && caps.context_tokens == 12000);

    // Public metadata can tighten limits but cannot undo account restrictions or change a local price.
    // 公开元数据可以收紧上限，但不能解除账号限制或修改本地价格。
    CatalogEntry restricted{"new", {}, Price{500, 20, 900}};
    restricted.capabilities.tools = ToolSupport::Unsupported;
    restricted.capabilities.max_output_tokens = 64;
    registry.enrich("openai", openai_base, restricted);
    check(restricted.price_source(true).empty() && restricted.price->input == 500);
    check(restricted.capabilities.tools == ToolSupport::Unsupported && restricted.capabilities.max_output_tokens == 64);
    CatalogEntry unavailable{"metadata-only", {}, {}};
    registry.enrich("openai", openai_base, unavailable);
    check(!unavailable.price && !unavailable.capabilities.incompatibility().empty());
    CatalogEntry other{"new", {}, {}};
    registry.enrich("openai-compatible", openai_base, other);
    registry.enrich("anthropic", openai_base, other);
    check(!other.price && other.capabilities.tools == ToolSupport::Unknown);
    registry.enrich("anthropic", anthropic_base, other);
    check(other.price && other.price->input == 5000);

    CatalogEntry google{"new", {}, {}};
    registry.enrich("google", anthropic_base, google);
    check(!google.price && google.capabilities.tools == ToolSupport::Unknown);
    registry.enrich("google", google_base, google);
    check(google.price && google.price->input == 2000 && google.price->long_threshold == 200000);
    check(google.capabilities.max_output_tokens == 256 && google.capabilities.tools == ToolSupport::Supported);
    CatalogEntry media{"media", {}, {}};
    registry.enrich("google", google_base, media);
    check(!media.capabilities.incompatibility().empty());
    CatalogEntry invalid_tier{"bad-tier", {}, {}};
    registry.enrich("google", google_base, invalid_tier);
    check(!invalid_tier.price);

    // Enriched rates go through Mint's normal reservation and settlement path.
    // 补充的费率同样经过 Mint 的预算预留和结算流程。
    TurnBudget budget({.price = *model.price});
    check(budget.reserve(100, caps.max_output_tokens) == 150);
    check(budget.snapshot().reserved.nano_usd == 400000);
    budget.settle({100, 40, 50}, true);
    check(budget.snapshot().nano_usd == 200000 && !budget.snapshot().unconfirmed);

    models_dev_cache::write(file, "invalid");
    try {
        registry.sync();
        throw std::logic_error("Accepted a corrupt replacement");
    } catch (const std::runtime_error&) {}
    CatalogEntry retained{"new", {}, {}};
    registry.enrich("openai", openai_base, retained);
    check(retained.price && retained.price->input == 1000);
}

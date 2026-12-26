#include "model_controller.h"
#include "cli/console.h"
#include "cli/display.h"
#include "core/cancellation.h"
#include "inference/model_catalog.h"
#include "runtime/agent_runtime.h"
#include "cli/diagnostics.h"
#include "input/model_picker.h"
#include "output/catalog.h"
#include "output/status_text.h"
#include "slash_commands.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace mint {
using console::print;

namespace {
std::string active_provider(const std::vector<ProviderStatus>& providers, const ModelChoice& active) {
    const auto it = std::ranges::find(providers, true, &ProviderStatus::current);
    return it == providers.end() ? active.provider.value_or("") : it->name;
}

std::string label(const ProviderStatus& provider) {
    auto text = provider.name + "  " + (provider.name == "anthropic" ? "Claude " : "") + provider.protocol;
    if (provider.current) text += "  * current";
    if (provider.custom_endpoint) text += "  custom endpoint";
    if (provider.keychain) text += "  Keychain";
    return text;
}

std::optional<std::string> pick_provider(const std::vector<ProviderStatus>& providers,
                                         const std::vector<std::string>& favorites,
                                         const std::vector<std::string>& recent) {
    std::vector<std::string> labels, choices;
    std::size_t initial = 0;
    for (const auto& provider : providers) {
        if (!provider.current && !provider.issue.empty() && !provider.user_key_available) continue;
        if (provider.current) initial = choices.size();
        choices.push_back(provider.name + ":");
        labels.push_back(label(provider) + (provider.user_key_available ? "  Windows key available" :
                                            provider.issue.empty() ? "" : "  not configured"));
    }
    // Keep single-provider picking one step unless explicit favorites are configured.
    // 没有收藏时保留单一服务的一步选择体验。
    if (choices.size() < 2 && favorites.empty()) return std::string{};
    const auto append = [&](const auto& ids, const char* tag) {
        for (const auto& id : ids) {
            const auto vendor = std::ranges::find(providers, id.substr(0, id.find(':')), &ProviderStatus::name);
            if (vendor == providers.end() || !vendor->issue.empty()) continue;
            if (std::ranges::find(choices, id) != choices.end()) continue;
            labels.push_back(id + tag);
            choices.push_back(id);
        }
    };
    append(favorites, "  favorite");
    append(recent, "  recent");
    if (choices.size() < 2) return std::string{};
    const auto selected = console::choose_menu("Provider", labels, initial, "New provider starts a fresh chat");
    if (!selected) return {};
    return choices[*selected];
}

void remember(std::vector<std::string>& recent, const std::string& provider, const std::string& model) {
    if (provider.empty()) return;
    auto qualified = provider + ":" + model;
    std::erase(recent, qualified);
    recent.insert(recent.begin(), std::move(qualified));
    if (recent.size() > 6) recent.pop_back();
}
} // namespace（匿名命名空间）

void ModelController::load_preferences() {
    favorite_models_ = registry_.favorite_models();
    if (host_.preferences.load_recent_models) recent_models_ = host_.preferences.load_recent_models();
    // Keep provider choice explicit even if exactly one other service is configured.
    // 即使只配置了另一家服务商，也要由用户明确选择。
    const auto vendors = registry_.providers(models_.primary);
    const auto active = std::ranges::find(vendors, true, &ProviderStatus::current);
    if (active == vendors.end() || active->issue.empty()) return;
    std::string choices;
    for (const auto& vendor : vendors)
        if (!vendor.current && vendor.issue.empty()) choices += "  /model " + vendor.name + ":";
    if (active->user_key_available) print(stderr, active->issue + "\n");
    else print(stderr, "Check " + active->name + " setup with /connect " + active->name + ".\n");
    if (!choices.empty()) print(stderr, "Configured alternatives" + choices + "\n");
}

std::string ModelController::current_provider() const {
    return active_provider(registry_.providers(models_.primary), models_.primary);
}

void ModelController::providers_command(std::string_view argument, bool setup) {
    if (!setup && !argument.empty()) throw std::runtime_error("Use /providers without arguments.");
    const auto providers = registry_.providers(models_.primary);
    print(stderr, "Providers  (local configuration only, no network check)\n");
    if (setup) {
        const auto [provider, action] = split_command(argument);
        const auto name = provider.empty() ? active_provider(providers, models_.primary) : std::string(provider);
        const auto item = std::ranges::find(providers, name, &ProviderStatus::name);
        if (item == providers.end() || (!action.empty() && action != "keychain" && action != "env"))
            throw std::runtime_error("Use /connect PROVIDER. See /providers for names. Never paste keys here.");
        if (action == "env") {
            if (!console::is_terminal(stdin) || !console::is_terminal(stderr))
                throw std::runtime_error("Loading a Windows user key requires an interactive terminal.");
            if (!item->user_key_available || !registry_.import_user_key(name))
                throw std::runtime_error("No Windows user key to load for this route. Check /connect " + name + ".");
            print(stderr, "Loaded the Windows user key for " + name +
                          " for this Mint run only. Browse with /model " + name + ":\n");
            return;
        }
        if (action == "keychain") {
            if (!item->keychain_supported || !host_.preferences.store_provider_key || !host_.preferences.change_model_preference)
                throw std::runtime_error("System credential store requires an official OpenAI, Anthropic or Google endpoint.");
            const auto store_name = host_.preferences.keychain_name.empty()
                                        ? std::string("system credential store")
                                        : host_.preferences.keychain_name;
            const auto saved = console::read_secret("Save or replace the " + name +
                " API key in " + store_name + " (hidden, Enter cancels)> ", [&](std::string_view secret) {
                    host_.preferences.store_provider_key(name, secret);
                });
            if (!saved) {
                print(stderr, "Keychain setup cancelled.\n");
                return;
            }
            print(stderr, "Key saved to " + store_name + ".\n");
            set_keychain_provider(name, true);
            host_.preferences.change_model_preference("keychain", name, {});
            print(stderr, "Key enabled for this session and future launches. Environment variables take precedence.\n");
            return;
        }
        print(stderr, label(*item) + "  " + (item->issue.empty() ? "configured" : item->issue) + "\n" +
                      item->setup + "\nSet variables in your shell and restart Mint. Never paste keys here.\n"
                      "Browse with /model " + name + ": or start with mint --provider " + name + ".\n");
        if (item->keychain_supported)
            print(stderr, "For protected local storage use /connect " + name + " keychain (hidden prompt).\n");
        return;
    }
    for (const auto& item : providers) {
        const auto entry = catalogs_.find(item.name);
        const auto probe = last_probe_.find(item.name);
        std::string status = item.issue.empty() ? "configured" : item.issue;
        if (entry != catalogs_.end() && entry->second.data) {
            const auto& cache = entry->second;
            const bool stale = cache.failed || std::chrono::steady_clock::now() >= cache.expires;
            status += "  catalog=" + std::to_string(cache.data->entries.size()) + (stale ? " (stale)" : " (cached)");
        } else if (entry != catalogs_.end() && entry->second.failed) status += "  catalog=failed";
        else status += "  catalog=unchecked";
        status += "  HEAD=" + (probe == last_probe_.end() ? std::string("unchecked") : probe->second);
        print(stderr, "  " + label(item) + "  " + status + "\n");
    }
    print(stderr, "Catalog and HEAD results do not verify inference access.\n");
    print(stderr, "Setup with /connect PROVIDER. Pick with /model or /model PROVIDER:NAME.\n"
                  "A different provider starts a fresh chat.\n");
}

std::shared_ptr<const ModelCatalog> ModelController::load_catalog(const std::string& provider, bool refresh) {
    using Clock = std::chrono::steady_clock;
    auto& cache = catalogs_[provider];
    if (!refresh && cache.data && Clock::now() < cache.expires) {
        print(stderr, "Cached model list. Use /models refresh " + provider + " to update.\n");
        return cache.data;
    }
    console::TurnInterrupt guard;
    print(stderr, "Fetching provider models… Ctrl+C to cancel.\n");
    auto choice = models_.primary;
    if (!provider.empty()) choice = {provider, {}};
    try {
        auto next = registry_.discover(choice, refresh, console::TurnInterrupt::cancelled);
        check_cancelled(console::TurnInterrupt::cancelled);
        cache.data = std::make_shared<ModelCatalog>(std::move(next));
        cache.failed = false;
        cache.expires = Clock::now() + std::chrono::minutes(5);
        return cache.data;
    } catch (const Cancelled&) {
        throw;
    } catch (const CatalogConnectionError& error) {
        cache.failed = true;
        print(stderr, std::string("Model discovery failed. ") + error.what() + "\n");
        print(stderr, "Check the active endpoint with /doctor network. Retry with /models refresh " + provider + ".\n");
        if (std::getenv("WSL_DISTRO_NAME")) print(stderr, wsl_proxy_hint);
        if (!cache.data) {
            // Local suggestions are transient. The next picker should try the account again.
            // 本地候选项只在本次显示，下次打开选择器时重新查询账号。
            auto local = registry_.local_catalog(choice);
            if (!local.entries.empty()) return std::make_shared<ModelCatalog>(std::move(local));
        }
    } catch (const std::runtime_error& error) {
        cache.failed = true;
        print(stderr, std::string("Model discovery failed. ") + error.what() + "\n");
    }
    if (cache.data) print(stderr, "Showing the last successful model list. It may be out of date.\n");
    return cache.data;
}

ModelController::SwitchResult ModelController::models_command(std::string_view argument) {
    if (argument == "favorites" || argument == "recent") {
        const auto favorites = argument == "favorites";
        const auto choices = favorites ? favorite_models_ : recent_models_;
        if (choices.empty()) {
            print(stderr, favorites ? "Use /models favorite or add PROVIDER:MODEL entries to favorite_models in config.json.\n"
                                    : "No recent model selections.\n");
            return SwitchResult::Unchanged;
        }
        const auto index = console::choose_menu(favorites ? "Favorite" : "Recent", choices, 0,
                                               "New provider starts a fresh chat");
        return index ? model_command(choices[*index], true) : SwitchResult::Unchanged;
    }
    const auto providers = registry_.providers(models_.primary);
    const auto current = active_provider(providers, models_.primary);
    if (argument == "favorite" || argument == "unfavorite" || argument == "default") {
        if (current.empty() || !host_.preferences.change_model_preference)
            throw std::runtime_error("Model preferences are unavailable on this host.");
        const auto& id = runtime_.models().primary().model;
        favorite_models_ = host_.preferences.change_model_preference(argument, current, id);
        if (argument == "default")
            print(stderr, "Saved default " + current + ":" + id +
                          ". Future launches use it unless overridden by flags or the environment.\n");
        else print(stderr, (argument == "favorite" ? "Favorited " : "Unfavorited ") + current + ":" + id + ".\n");
        return SwitchResult::Unchanged;
    }
    if (argument.empty()) {
        if (!current.empty()) print(stderr, "Provider  " + current + "\n");
        print(stderr, format_models(runtime_.models().routes()) +
                      "Use /model to pick, /providers to check configuration or /models list [PROVIDER] for a catalog.\n");
        return SwitchResult::Unchanged;
    }
    const auto [action, name] = split_command(argument);
    if (action != "list" && action != "refresh")
        throw std::runtime_error("Use /models, /models list [PROVIDER] or /models refresh [PROVIDER].");
    if (!name.empty() && std::ranges::find(providers, name, &ProviderStatus::name) == providers.end())
        throw std::runtime_error("Unknown provider. Use /providers to see available providers.");
    if (const auto catalog = load_catalog(name.empty() ? current : std::string(name), action == "refresh"))
        print(stderr, format_catalog(*catalog));
    return SwitchResult::Unchanged;
}

ModelController::SwitchResult ModelController::model_command(std::string_view argument, bool from_picker) {
    bool keep_chat = false;
    if (const auto [first, rest] = split_command(argument); first == "--keep-chat") {
        keep_chat = true;
        argument = rest;
    }
    const auto providers = registry_.providers(models_.primary);
    const auto active = active_provider(providers, models_.primary);
    std::string provider = active;
    const auto unchanged = [] {
        print(stderr, "Model unchanged.\n");
        return SwitchResult::Unchanged;
    };
    std::optional<std::string> selection;
    if (argument.empty()) {
        from_picker = true;
        selection = pick_provider(providers, favorite_models_, recent_models_);
        if (!selection) return unchanged();
        argument = *selection;
    }
    if (const auto colon = argument.find(':'); colon != argument.npos &&
        std::ranges::find(providers, argument.substr(0, colon), &ProviderStatus::name) != providers.end()) {
        // Parse a route only before opening the model picker. Provider-supplied IDs stay opaque.
        // 仅在打开模型选择器前解析服务商前缀，服务商返回的模型标识按原样使用。
        provider = argument.substr(0, colon);
        argument.remove_prefix(colon + 1);
    }
    from_picker = from_picker || argument.empty();
    const auto selected_provider = std::ranges::find(providers, provider, &ProviderStatus::name);
    if (argument.empty() && selected_provider != providers.end() && selected_provider->user_key_available) {
        print(stderr, selected_provider->issue + "\n");
        return SwitchResult::Unchanged;
    }
    const bool switching = provider != active;
    const auto& current = runtime_.models().primary().model;
    const auto catalog = argument.empty() ? load_catalog(provider, false) : catalogs_[provider].data;
    if (switching && argument.empty() && !keep_chat)
        print(stderr, "Selecting a " + provider + " model starts a fresh chat. No previous messages are shared.\n");
    auto name = argument.empty() ? pick_model(catalog.get(), switching ? std::string{} : current) : std::string(argument);
    const bool same = !switching && name == current;
    if (name.empty() || (same && !catalog && !from_picker)) return unchanged();

    // Resolve inherited and pinned workers before replacing any active service.
    // 替换当前服务之前先解析继承和固定的子代理配置。
    auto next = models_;
    if (!provider.empty()) next.primary.provider = provider;
    next.primary.model = std::move(name);
    auto router = registry_.configure(next, catalog.get());
    const auto& target = router.primary();
    const auto& profile = target.reasoning_profile;
    auto level = same && profile.allows(effort_) ? effort_ : preferred_effort(provider, target);
    // Commit the route and its effort together, only after the final confirmation.
    // 在最后一步确认后再一起应用路由和推理强度。
    const bool prompt = from_picker && profile.known && !profile.levels.empty();
    if (prompt) {
        const auto selected = choose_effort(target, level);
        if (!selected) return unchanged();
        level = *selected;
    }
    auto recent = recent_models_;
    const auto previous_id = active.empty() ? std::string{} : active + ":" + current;
    remember(recent, active, current);
    remember(recent, provider, *next.primary.model);
    if (switching) {
        if (!host_.sessions.new_session_store) throw std::runtime_error("Provider switching is unavailable on this host.");
        auto storage = host_.sessions.new_session_store(router.session_scope());
        if (keep_chat) runtime_.switch_provider_preserving_chat(std::move(router), std::move(storage));
        else runtime_.start_provider_chat(std::move(router), std::move(storage));
    } else {
        runtime_.replace_models(std::move(router));
    }
    models_ = std::move(next);
    effort_ = level;
    if (prompt) remember_effort(provider, level);
    recent_models_ = std::move(recent);
    if (host_.preferences.remember_models && !recent_models_.empty()) {
        try {
            recent_models_ = host_.preferences.remember_models(previous_id, recent_models_.front());
        } catch (const std::exception&) {
            print(stderr, "Recent selections are available in memory only.\n");
        }
    }
    if (switching) {
        print(stderr, keep_chat ? "Provider switched to " + provider +
                                      ". Chat history kept.\n"
                                : "Provider switched to " + provider + ". Fresh chat.\n");
    } else {
        print(stderr, same ? "Model settings refreshed.\n" : "Model switched. Chat kept.\n");
    }
    print(stderr, format_models(runtime_.models().routes()));
    report_effort();
    if (runtime_.models().primary().fixed_price) print(stderr, fixed_price_notice);
    if (!switching) return SwitchResult::Unchanged;
    return keep_chat ? SwitchResult::KeptChat : SwitchResult::FreshChat;
}

void ModelController::doctor_command(std::string_view argument) {
    if (!argument.empty() && argument != "network")
        throw std::runtime_error("Use /doctor or /doctor network.");
    const bool network = !argument.empty();
    console::TurnInterrupt guard;
    print(stderr, cli_diagnostics());
    if (host_.workspace.shell_diagnostics) print(stderr, host_.workspace.shell_diagnostics());
    if (network) print(stderr, "Checking the main endpoint with HEAD. No API key or prompt sent.\n");
    const auto result = registry_.diagnose(runtime_.models(), network, console::TurnInterrupt::cancelled);
    if (result.endpoint_reached) {
        const auto provider = active_provider(registry_.providers(models_.primary), models_.primary);
        last_probe_[provider] = *result.endpoint_reached ? "reached" : "failed";
    }
    print(stderr, format_models(runtime_.models().routes()) + result.report);
    if (!network) print(stderr, "Offline only. Run /doctor network to check connectivity.\n");
}

} // namespace mint（命名空间结束）

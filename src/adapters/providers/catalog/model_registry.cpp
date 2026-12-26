#include "providers/model_registry.h"
#include "common/api.h"
#include "common/api_auth.h"
#include "core/cancellation.h"
#include "model_capabilities.h"
#include "models_dev.h"
#include "models_dev_cache.h"
#include "platform/paths.h"
#include "transport/http.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {
std::string summary(const ModelsDevSnapshot& snapshot, const char* source) {
    return "Models.dev · " + std::to_string(snapshot.count) + " public records · " + source;
}

void fill_limits(std::optional<std::uint64_t>& target, std::optional<std::uint64_t> source) {
    if (source && (!target || *source < *target)) target = source;
}
} // namespace（匿名命名空间）

ModelRegistry::ModelRegistry(UserConfig defaults)
    : defaults_(std::move(defaults)), session_keys_(std::make_shared<SessionKeys>()) {
    session_keys_->keychain_providers = defaults_.keychain_providers;
    const auto setting = platform::environment_path("MINT_MODELS_DEV").value_or(std::filesystem::path{});
    disabled_ = setting == "off";
    if (disabled_) {
        status_ = "Models.dev disabled.";
        return;
    }
    if (!setting.empty() && setting != "auto") {
        if (!setting.is_absolute())
            throw std::runtime_error("MINT_MODELS_DEV expects auto, off or an absolute JSON file path.");
        local_file_ = setting;
    }
    // Startup and direct selection are offline. Only explicit catalog operations may fetch metadata.
    // 启动和按名称切换只读本地数据，仅显式目录操作可以获取远端元数据。
    read_metadata(false);
}

bool ModelRegistry::read_metadata(bool fresh_only) {
    const bool local = !local_file_.empty();
    try {
        const auto cached = models_dev_cache::read(local ? local_file_ : models_dev_cache::default_path());
        if (!cached && local) throw std::runtime_error("Missing local Models.dev file.");
        if (!cached || (fresh_only && !cached->fresh)) return false;
        snapshot_ = std::make_shared<ModelsDevSnapshot>(parse_models_dev(cached->body));
        stale_ = !local && !cached->fresh;
        status_ = summary(*snapshot_, local ? "local file" : stale_ ? "stale cache" : "cached");
        return true;
    } catch (const std::runtime_error&) {
        if (local) throw std::runtime_error("Cannot load the local MINT_MODELS_DEV file.");
        if (!fresh_only) status_ = "Models.dev cache unavailable. Using local defaults.";
        return false;
    }
}

void ModelRegistry::sync(const std::function<bool()>& cancelled) {
    check_cancelled(cancelled);
    if (disabled_) throw std::runtime_error("Models.dev disabled by MINT_MODELS_DEV.");
    if (!local_file_.empty()) {
        read_metadata(false);
        return;
    }
    const auto response = HttpClient::get_public_json("https://models.dev", "/api.json", cancelled);
    if (response.status != 200)
        throw std::runtime_error("Models.dev download failed (HTTP " + std::to_string(response.status) + ").");
    std::string compact;
    auto next = std::make_shared<ModelsDevSnapshot>(parse_models_dev(response.body, &compact, cancelled));
    if (!next->valid_download(snapshot_.get())) throw std::runtime_error("Incomplete Models.dev provider rates.");
    check_cancelled(cancelled);
    snapshot_ = std::move(next);
    stale_ = false;
    status_ = summary(*snapshot_, "updated");
    try {
        models_dev_cache::write(models_dev_cache::default_path(), compact);
    } catch (const std::runtime_error&) {
        status_ = summary(*snapshot_, "in memory only, cache write failed");
        throw std::runtime_error(status_);
    }
}

void ModelRegistry::update(bool force, const std::function<bool()>& cancelled) {
    if (disabled_) return;
    try {
        // Another Mint process may have refreshed the public snapshot while this chat was open.
        // 对话期间其他 Mint 进程可能已更新公开快照。
        if (!force && (!local_file_.empty() || read_metadata(true))) return;
        sync(cancelled);
    } catch (const Cancelled&) {
        throw;
    } catch (const std::runtime_error& error) {
        status_ = std::string(error.what()) + (snapshot_ ? " Keeping available metadata." : " Using local defaults.");
    }
}

void ModelRegistry::enrich(std::string_view provider, std::string_view base, CatalogEntry& entry) const {
    if (!snapshot_ || !((provider == "openai" && base == openai_base) ||
                        (provider == "anthropic" && base == anthropic_base) ||
                        (provider == "google" && base == google_base))) return;
    const auto vendor = snapshot_->providers.find(provider);
    if (vendor == snapshot_->providers.end()) return;
    auto model = vendor->second.find(entry.id);
    // A record with invalid rates must remain unpriced, even if a family rate exists.
    // 若精确记录含无效费率，即使存在基础模型费率也应保持价格未知。
    if (model == vendor->second.end() && provider == "openai") {
        const auto family = openai_snapshot_base(entry.id);
        if (!family.empty()) model = vendor->second.find(family);
    }
    if (model == vendor->second.end()) return;
    const auto& metadata = model->second;
    if (!entry.price && metadata.price) {
        entry.price = metadata.price;
        entry.price_origin = "Models.dev";
        if (entry.id != metadata.id) entry.price_origin += " via " + metadata.id;
    }
    auto& caps = entry.capabilities;
    const auto& extra = metadata.capabilities;
    if (caps.other_api.empty()) caps.other_api = extra.other_api;
    if (caps.tools == ToolSupport::Unknown) caps.tools = extra.tools;
    fill_limits(caps.max_input_tokens, extra.max_input_tokens);
    fill_limits(caps.max_output_tokens, extra.max_output_tokens);
    fill_limits(caps.context_tokens, extra.context_tokens);
    if (!caps.reasoning) caps.reasoning = extra.reasoning;
    if (!caps.image_input) caps.image_input = extra.image_input;
}

} // namespace mint（命名空间结束）

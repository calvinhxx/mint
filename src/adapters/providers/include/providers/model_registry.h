#pragma once

#include "inference/model_router.h"
#include "providers/model_catalog.h"
#include "providers/user_config.h"

#include <filesystem>
#include <memory>

namespace mint {

struct ModelsDevSnapshot;
struct SessionKeys;

// The registry enriches provider IDs. It never turns a public entry into an account entitlement.
// 注册表只补充服务商返回的模型信息，不把公开目录条目视为账号授权。
class ModelRegistry final : public ModelService {
public:
    // Pin user settings across discovery and model switches. Public metadata can refresh independently.
    // 发现和切换模型时沿用启动配置，公开模型元数据可以独立刷新。
    explicit ModelRegistry(UserConfig defaults = load_user_config());
    std::vector<ProviderStatus> providers(const ModelChoice& active) const override;
    bool import_user_key(std::string_view name) override;
    void set_keychain_provider(std::string_view provider, bool enabled) override;
    std::vector<std::string> favorite_models() const override { return defaults_.favorite_models; }
    ModelCatalog local_catalog(const ModelChoice& choice) const override;
    ModelCatalog discover(const ModelChoice& choice, bool refresh = false,
                          const std::function<bool()>& cancelled = {}) override;
    ModelRouter configure(const ModelOptions& options, const ModelCatalog* catalog = nullptr) const override;
    ModelDiagnostics diagnose(const ModelRouter& models, bool network,
                              const std::function<bool()>& cancelled) const override;
    void sync(const std::function<bool()>& cancelled = {});
    const std::string& status() const { return status_; }
    bool can_download() const { return !disabled_ && local_file_.empty(); }
    bool stale() const { return stale_; }
    void enrich(std::string_view provider, std::string_view base, CatalogEntry& entry) const;

private:
    bool read_metadata(bool fresh_only);
    void update(bool force, const std::function<bool()>& cancelled);
    UserConfig defaults_;
    std::shared_ptr<SessionKeys> session_keys_;
    std::filesystem::path local_file_;
    std::shared_ptr<const ModelsDevSnapshot> snapshot_;
    std::string status_;
    bool disabled_ = false;
    bool stale_ = false;
};

} // namespace mint（命名空间结束）

#pragma once

#include "core/reasoning.h"
#include "inference/budget.h"
#include "inference/model_options.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

enum class ToolSupport { Unknown, Supported, Unsupported };

struct ModelCapabilities {
    ToolSupport tools = ToolSupport::Unknown;
    std::optional<std::uint64_t> max_input_tokens;
    std::optional<std::uint64_t> max_output_tokens;
    std::optional<std::uint64_t> context_tokens;
    std::optional<bool> reasoning;
    std::optional<bool> image_input;
    // Other APIs may support tools but cannot run through this agent's text protocol.
    // 其他接口即使支持工具，也无法通过当前代理的文本协议运行。
    std::string_view other_api{};
    // Discovery narrows provider-advertised levels to the controls available on this route.
    // 模型发现会根据当前路由限制服务商声明的可用档位。
    std::optional<ReasoningProfile> effort_options{};
    std::string_view incompatibility() const;
};

struct CatalogEntry {
    std::string id;
    ModelCapabilities capabilities;
    std::optional<Price> price;
    std::string price_origin{};
    std::string price_source(bool stale = false) const;
};

// A complete snapshot for a single provider and endpoint. No credentials are retained.
// 单一服务商和端点的完整快照，不保留身份凭据。
struct ModelCatalog {
    std::string provider;
    std::string base_url;
    std::vector<CatalogEntry> entries;
    std::string metadata_status{};
    bool fixed_price = false;
    bool local_only = false;
};

// A transport failure permits local suggestions. Authentication and malformed replies stay separate.
// 传输失败时可以给出本地候选项，认证失败和格式异常仍需单独处理。
struct CatalogConnectionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ModelDiagnostics {
    bool ok = true;
    std::string report;
    std::optional<bool> endpoint_reached{};
};

// Local discovery readiness. Never expose a credential, URL or inferred account entitlement here.
// 本地目录查询配置状态。不得暴露密钥、地址，也不推断账户权限。
struct ProviderStatus {
    std::string name;
    std::string protocol;
    bool current = false;
    bool custom_endpoint = false;
    std::string issue{};
    std::string setup{};
    bool keychain = false;
    bool keychain_supported = false;
    bool user_key_available = false;
};

class ModelRouter;

// Hosts supply the model operations. Consumers only need snapshots and the chosen routes.
// 宿主提供模型操作，调用方只需了解目录快照和选定的路由。
class ModelService {
public:
    virtual ~ModelService() = default;
    virtual std::vector<ProviderStatus> providers(const ModelChoice&) const { return {}; }
    virtual bool import_user_key(std::string_view) { return false; }
    // Enable or disable system credential store lookup for an official provider without restarting.
    // 无需重启进程，即时启用或关闭指定官方服务商的系统凭据存储查找。
    virtual void set_keychain_provider(std::string_view, bool) {}
    virtual std::vector<std::string> favorite_models() const { return {}; }
    virtual ModelCatalog local_catalog(const ModelChoice&) const { return {}; }
    virtual ModelCatalog discover(const ModelChoice& choice, bool refresh,
                                  const std::function<bool()>& cancelled) = 0;
    virtual ModelRouter configure(const ModelOptions& options, const ModelCatalog* catalog) const = 0;
    virtual ModelDiagnostics diagnose(const ModelRouter& models, bool network,
                                      const std::function<bool()>& cancelled) const = 0;
};

} // namespace mint（命名空间结束）

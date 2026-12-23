#include "providers/provider_config.h"
#include "providers/model_registry.h"
#include "transport/http.h"
#include "core/cancellation.h"

#include <stdexcept>

namespace mint {

ModelDiagnostics ModelRegistry::diagnose(const ModelRouter& models, bool network,
                                         const std::function<bool()>& cancelled) const {
    auto result = diagnose_models(models, network, cancelled);
    if (!result.ok) {
        // Diagnose the selected route. Alternatives are local hints, never implicit switches.
        // 诊断当前路由。其他本地配置仅用于提示，绝不自动切换。
        const auto protocol = models.routes().front().protocol;
        for (const auto& option : providers({})) {
            if (!option.issue.empty() || option.protocol == protocol) continue;
            result.report += "Configured locally  " + option.name + " (" + option.protocol +
                             ")  Try mint --provider " + option.name + " --doctor or /model " + option.name + ":\n";
        }
    }
    result.report += "Model access  unverified (no inference call).\n";
    return result;
}

ModelDiagnostics diagnose_models(const ModelRouter& models, bool network, const std::function<bool()>& cancelled) {
    ModelDiagnostics result;
    try {
        models.preflight();
        result.report += "Local check passed. Endpoints and required key settings are configured.\n";
    } catch (const Cancelled&) {
        throw;
    } catch (const std::runtime_error& error) {
        result.ok = false;
        result.report += std::string("Local check failed. ") + error.what() + "\n";
    }
    // Probe only the primary endpoint, even when a missing key prevents inference.
    // 仅探测主端点，缺少推理所需的密钥时也能检查连通性。
    try {
        result.report += "Main endpoint  " + HttpClient::diagnose(models.primary().base_url, network, cancelled) + "\n";
        if (network) result.endpoint_reached = true;
    } catch (const Cancelled&) {
        throw;
    } catch (const std::runtime_error& error) {
        result.ok = false;
        if (network) result.endpoint_reached = false;
        result.report += std::string("Main endpoint  ") + error.what() + "\n";
    }
    return result;
}

} // namespace mint（命名空间结束）

#pragma once

#include "cli/host.h"
#include "inference/model_catalog.h"
#include "inference/model_options.h"

#include <chrono>
#include <map>
#include <memory>
#include <utility>

namespace mint {

class AgentRuntime;
struct ModelProfile;

// Own model selection and catalog state separately from drafts and session views.
// 将模型选择、目录缓存与草稿及会话视图分开管理。
class ModelController {
public:
    ModelController(AgentRuntime& runtime, ModelService& registry, ModelOptions options, const WorkspaceHost& host);

    enum class SwitchResult { Unchanged, FreshChat, KeptChat };

    void load_preferences();
    std::string current_provider() const;
    // Signal whether the provider changed into a fresh chat or carried history across providers.
    // 返回结果表示服务商未变更、切换为新会话，还是跨服务商保留了当前对话历史。
    SwitchResult model_command(std::string_view argument, bool from_picker = false);
    void set_initial_effort(ReasoningEffort effort);
    void reasoning_command(std::string_view argument);
    ReasoningEffort effort() const noexcept { return effort_; }
    std::string model_label() const;
    SwitchResult models_command(std::string_view argument);
    void providers_command(std::string_view argument, bool setup);
    void set_keychain_provider(std::string_view provider, bool enabled) {
        registry_.set_keychain_provider(provider, enabled);
        catalogs_.erase(std::string(provider));
        last_probe_.erase(std::string(provider));
    }
    void doctor_command(std::string_view argument);

private:
    std::shared_ptr<const ModelCatalog> load_catalog(const std::string& provider, bool refresh);
    ReasoningEffort preferred_effort(const std::string& provider, const ModelProfile& model) const;
    static std::optional<ReasoningEffort> choose_effort(const ModelProfile& model, ReasoningEffort initial);
    void remember_effort(const std::string& provider, ReasoningEffort effort);
    void report_effort() const;
    AgentRuntime& runtime_;
    const WorkspaceHost& host_;
    ModelService& registry_;
    ModelOptions models_;
    ReasoningEffort effort_ = ReasoningEffort::Default;
    std::map<std::pair<std::string, std::string>, ReasoningEffort> efforts_;
    struct CachedCatalog {
        std::shared_ptr<const ModelCatalog> data;
        std::chrono::steady_clock::time_point expires{};
        bool failed = false;
    };
    std::map<std::string, CachedCatalog> catalogs_;
    std::vector<std::string> recent_models_;
    std::vector<std::string> favorite_models_;
    std::map<std::string, std::string> last_probe_;
};

} // namespace mint（命名空间结束）

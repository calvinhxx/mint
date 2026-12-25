#include "model_controller.h"
#include "cli/console.h"
#include "runtime/agent_runtime.h"

#include <stdexcept>
#include <string>

namespace mint {
namespace {
using Effort = ReasoningEffort;

std::string_view description(Effort effort) {
    switch (effort) {
    case Effort::Default: return "Use model default";
    case Effort::Off: return "Disable reasoning";
    case Effort::Minimal: return "Quick responses";
    case Effort::Low: return "Simple tasks";
    case Effort::Medium: return "Everyday coding";
    case Effort::High: return "Complex problems";
    case Effort::XHigh: return "Deeper analysis";
    case Effort::Max: return "Most intensive reasoning";
    }
    return {};
}

std::string choices(const ReasoningProfile& profile) {
    std::string text = "default";
    for (const auto level : profile.levels) text += ", " + std::string(reasoning_effort_name(level));
    return text;
}

void require_supported(const ModelProfile& model, Effort effort) {
    if (model.reasoning_profile.allows(effort)) return;
    throw std::runtime_error("Reasoning effort '" + std::string(reasoning_effort_name(effort)) +
                             "' is unavailable for " + model.model + ". Choose " + choices(model.reasoning_profile) + ".");
}
} // namespace（匿名命名空间）

ModelController::ModelController(AgentRuntime& runtime, ModelService& registry, ModelOptions options,
                                 const WorkspaceHost& host)
    : runtime_(runtime), host_(host), registry_(registry), models_(std::move(options)) {
    const auto provider = host_.preferences.load_model_effort ? current_provider() : std::string{};
    effort_ = preferred_effort(provider, runtime_.models().primary());
}

void ModelController::set_initial_effort(Effort effort) {
    require_supported(runtime_.models().primary(), effort);
    effort_ = effort;
}

ReasoningEffort ModelController::preferred_effort(const std::string& provider, const ModelProfile& model) const {
    const auto found = efforts_.find({provider, model.model});
    std::optional<Effort> preferred;
    if (found != efforts_.end()) preferred = found->second;
    else if (host_.preferences.load_model_effort && !provider.empty()) preferred = host_.preferences.load_model_effort(provider, model.model);
    const auto level = preferred.value_or(host_.preferences.default_reasoning_effort);
    return model.reasoning_profile.allows(level) ? level : Effort::Default;
}

std::optional<ReasoningEffort> ModelController::choose_effort(const ModelProfile& model, Effort initial) {
    const auto& profile = model.reasoning_profile;
    std::vector<Effort> levels{Effort::Default};
    levels.insert(levels.end(), profile.levels.begin(), profile.levels.end());
    std::vector<std::string> rows;
    std::size_t cursor = 0;
    for (const auto level : levels) {
        std::string row(reasoning_effort_name(level));
        row.resize(10, ' ');
        row += description(level);
        if (level == initial) {
            cursor = rows.size();
            row += "  *";
        }
        rows.push_back(std::move(row));
    }
    std::string hint = "Model default";
    if (profile.recommended) hint += "  " + std::string(reasoning_effort_name(*profile.recommended));
    else hint = "Default leaves the effort unset";
    if (!profile.known) hint = "Unverified levels. The provider may reject an override.";
    const auto index = console::choose_menu("reasoning effort   " + model.model, rows, cursor, hint);
    if (!index) return {};
    return levels[*index];
}

void ModelController::remember_effort(const std::string& provider, Effort effort) {
    const auto& model = runtime_.models().primary().model;
    efforts_[{provider, model}] = effort;
    if (provider.empty() || !host_.preferences.remember_model_effort) return;
    try {
        host_.preferences.remember_model_effort(provider, model, effort);
    } catch (const std::exception&) {
        console::print(stderr, "Could not save reasoning preference. This choice applies in memory only.\n");
    }
}

std::string ModelController::model_label() const {
    const auto& model = runtime_.models().primary();
    const auto& profile = model.reasoning_profile;
    if (profile.known && profile.levels.empty()) return model.model;
    auto text = model.model + " · " + std::string(reasoning_effort_name(effort_));
    if (effort_ == Effort::Default && profile.recommended)
        text += " (" + std::string(reasoning_effort_name(*profile.recommended)) + ")";
    return text;
}

void ModelController::report_effort() const {
    const auto& profile = runtime_.models().primary().reasoning_profile;
    std::string text = "Reasoning effort: " + std::string(reasoning_effort_name(effort_)) + ".";
    if (profile.known && profile.levels.empty()) text += " This model has no adjustable reasoning level.";
    else if (!profile.known) text += " Levels unverified. Use /reasoning to override.";
    else if (effort_ == Effort::Default && profile.recommended)
        text += " Model default: " + std::string(reasoning_effort_name(*profile.recommended)) + ".";
    console::print(stderr, text + "\n");
}

void ModelController::reasoning_command(std::string_view argument) {
    const auto& model = runtime_.models().primary();
    const auto& profile = model.reasoning_profile;
    if (argument == "show" || (argument.empty() && profile.levels.empty())) {
        report_effort();
        return;
    }
    std::optional<Effort> selected;
    if (argument.empty()) {
        selected = choose_effort(model, effort_);
        if (!selected) {
            console::print(stderr, "Reasoning effort unchanged.\n");
            return;
        }
    } else {
        selected = parse_reasoning_effort(argument);
        if (!selected) throw std::runtime_error("Use /reasoning with " + choices(profile) + " or show.");
        require_supported(model, *selected);
    }
    effort_ = *selected;
    remember_effort(current_provider(), effort_);
    report_effort();
}

} // namespace mint（命名空间结束）

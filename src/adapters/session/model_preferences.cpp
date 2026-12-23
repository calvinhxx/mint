#include "session/model_preferences.h"
#include "session_file.h"
#include "core/model.h"
#include "core/text.h"
#include "platform/paths.h"
#include "platform/publication.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::size_t max_model_settings_bytes = 64 * 1024;

fs::path model_home() {
    const auto home = platform::mint_home();
    if (!home || !home->is_absolute()) throw std::runtime_error("Set an absolute MINT_HOME for model preferences.");
    session_file::ensure_directory(*home);
    return *home;
}

std::optional<std::string> read_optional(const fs::path& path) {
    // Accept the same non-secret configuration files as load_user_config, including mode 0644.
    // 接受与 load_user_config 一致的非机密配置文件，包括权限为 0644 的普通文件。
    auto result = platform::read_regular_file(path, max_model_settings_bytes);
    if (result.status == platform::ReadFileStatus::NotFound) return {};
    if (result.status != platform::ReadFileStatus::Ok)
        throw std::runtime_error("Expected a regular model settings file without symbolic links.");
    return std::move(result.content);
}

bool valid_qualified_id(std::string_view id) {
    const auto sep = id.find(':');
    return sep != id.npos && sep != 0 && sep + 1 < id.size() && id.size() <= 512 &&
           id.find_first_of(" \t\r\n") == id.npos && is_text(id) && !unsafe_display(id);
}

std::string effort_key(std::string_view provider, std::string_view model) {
    auto id = std::string(provider) + ":" + std::string(model);
    if (provider.find(':') != provider.npos || !valid_qualified_id(id))
        throw std::runtime_error("Invalid model name for reasoning preference.");
    return id;
}

Json decode_efforts(const std::optional<std::string>& raw) {
    if (!raw) return Json::object();
    // Refuse ambiguous or unrecognized data before any update can overwrite it.
    // 遇到含义不明确或无法识别的数据时拒绝更新，避免覆盖原文件。
    std::size_t keys = 0;
    auto data = Json::parse(*raw, [&](int depth, Json::parse_event_t event, Json&) {
        if (depth > 1) throw std::runtime_error("Invalid model reasoning preferences.");
        if (event == Json::parse_event_t::key) ++keys;
        return true;
    }, false);
    if (!data.is_object() || data.size() != keys)
        throw std::runtime_error("Invalid model reasoning preferences.");
    for (const auto& [id, level] : data.items()) {
        if (!valid_qualified_id(id) || !level.is_string() ||
            !parse_reasoning_effort(level.get_ref<const std::string&>()))
            throw std::runtime_error("Invalid model reasoning preference.");
    }
    return data;
}

std::vector<std::string> decode_recent(const std::optional<std::string>& raw) {
    if (!raw) return {};
    auto data = Json::parse(*raw, [](int depth, Json::parse_event_t, Json&) {
        if (depth > 2) throw std::runtime_error("Invalid recent model data.");
        return true;
    }, false);
    if (!data.is_array() || data.size() > 6) throw std::runtime_error("Invalid recent model data.");
    std::vector<std::string> recent;
    for (const auto& item : data) {
        if (!item.is_string()) throw std::runtime_error("Invalid recent model name.");
        auto id = item.get<std::string>();
        if (!valid_qualified_id(id)) throw std::runtime_error("Invalid recent model name.");
        recent.push_back(std::move(id));
    }
    return recent;
}
} // namespace（匿名命名空间）

void update_model_config(const std::function<std::string(std::string_view)>& change) {
    const auto home = model_home();
    const session_file::Lock lock(home, ".config.lock");
    const auto path = home / "config.json";
    const auto before = read_optional(path);
    const auto after = change(before.value_or("{}"));
    if (read_optional(path) != before)
        throw std::runtime_error("config.json changed while updating preferences. Please retry.");
    if (after != before) session_file::replace(path, after, !before);
}

std::vector<std::string> recent_model_ids() {
    try {
        if (const auto home = platform::mint_home(); home && home->is_absolute())
            return decode_recent(read_optional(*home / "recent-models.json"));
    } catch (const std::runtime_error&) {
        // Optional history must not block a chat.
        // 可选的历史记录不能阻碍启动对话。
    }
    return {};
}

std::vector<std::string> remember_model_ids(const std::string& previous, const std::string& current) {
    const auto home = model_home();
    const session_file::Lock lock(home, ".recent-models.lock");
    const auto path = home / "recent-models.json";
    const auto before = read_optional(path);
    auto recent = decode_recent(before);
    for (const auto* id : {&previous, &current}) {
        if (id->empty()) continue;
        std::erase(recent, *id);
        recent.insert(recent.begin(), *id);
    }
    if (recent.size() > 6) recent.resize(6);
    const auto bytes = Json(recent).dump() + "\n";
    if (before != bytes) session_file::replace(path, bytes, !before);
    return recent;
}

std::optional<std::string> load_model_effort(std::string_view provider, std::string_view model) {
    try {
        const auto home = platform::mint_home();
        if (!home || !home->is_absolute()) return {};
        const auto data = decode_efforts(read_optional(*home / "model-efforts.json"));
        const auto found = data.find(effort_key(provider, model));
        if (found != data.end()) return found->get<std::string>();
    } catch (const std::runtime_error&) {
        // Like recent models, this history is optional.
        // 与近期模型记录一样，这份历史记录不是必需的。
    }
    return {};
}

void remember_model_effort(std::string_view provider, std::string_view model, std::string_view level) {
    const auto id = effort_key(provider, model);
    if (!parse_reasoning_effort(level)) throw std::runtime_error("Invalid model reasoning preference.");
    const auto home = model_home();
    const session_file::Lock lock(home, ".model-efforts.lock");
    const auto path = home / "model-efforts.json";
    const auto before = read_optional(path);
    auto data = decode_efforts(before);
    if (const auto found = data.find(id); found != data.end() && found->get_ref<const std::string&>() == level) return;
    data[id] = std::string(level);
    const auto bytes = data.dump() + "\n";
    if (bytes.size() > max_model_settings_bytes) throw std::runtime_error("Model preferences exceed 64 KiB.");
    if (read_optional(path) != before) throw std::runtime_error("Model preferences changed. Please retry.");
    session_file::replace(path, bytes, !before);
}

} // namespace mint（命名空间结束）

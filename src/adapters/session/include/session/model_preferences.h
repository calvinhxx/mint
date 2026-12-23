#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Providers validate configuration. Storage owns locking and atomic publication.
// 服务商适配器负责配置校验，存储层负责加锁和原子发布。
void update_model_config(const std::function<std::string(std::string_view)>& change);
std::vector<std::string> recent_model_ids();
std::vector<std::string> remember_model_ids(const std::string& previous, const std::string& current);

// An explicit default is distinct from a model with no saved preference.
// 显式选择默认值与尚未保存偏好的模型有区别。
std::optional<std::string> load_model_effort(std::string_view provider, std::string_view model);
void remember_model_effort(std::string_view provider, std::string_view model, std::string_view level);

} // namespace mint（命名空间结束）

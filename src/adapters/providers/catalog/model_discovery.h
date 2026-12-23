#pragma once

#include "common/api_auth.h"
#include "inference/model_catalog.h"

namespace mint {

std::vector<CatalogEntry> fetch_models(Api api, const std::string& base, const KeySource& key_variable,
                                       bool anonymous, const std::function<bool()>& cancelled);

} // namespace mint（命名空间结束）

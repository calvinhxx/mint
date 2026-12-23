#pragma once

#include "inference/model_catalog.h"

namespace mint {

ModelCatalog discover_models(const ModelChoice& choice, const std::function<bool()>& cancelled = {});

} // namespace mint（命名空间结束）

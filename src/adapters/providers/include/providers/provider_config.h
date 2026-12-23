#pragma once

#include "inference/model_catalog.h"
#include "inference/model_router.h"
#include "providers/user_config.h"

#include <functional>

namespace mint {

ModelRouter configured_models(const ModelOptions& options, const ModelCatalog* catalog = nullptr);
ModelDiagnostics diagnose_models(const ModelRouter& models, bool network,
                                 const std::function<bool()>& cancelled = {});
} // namespace mint（命名空间结束）

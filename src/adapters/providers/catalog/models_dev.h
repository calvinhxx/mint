#pragma once

#include "inference/model_catalog.h"

#include <map>
#include <string_view>

namespace mint {

struct ModelsDevSnapshot {
    using Models = std::map<std::string, CatalogEntry, std::less<>>;
    std::map<std::string, Models, std::less<>> providers;
    std::size_t count = 0;

    bool valid_download(const ModelsDevSnapshot* previous) const;
};

ModelsDevSnapshot parse_models_dev(std::string_view body, std::string* compact = nullptr,
                                   const std::function<bool()>& cancelled = {});

} // namespace mint（命名空间结束）

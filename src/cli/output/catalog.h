#pragma once

#include <string>
#include <vector>

namespace mint {
struct CatalogEntry;
struct ModelCatalog;

inline constexpr auto rate_legend = "Estimated USD per million tokens (input,cached,output,write)\n";
inline constexpr auto fixed_price_notice =
    "Fixed rates apply across main models. Check MINT_PRICE_PER_MTOK or price_per_mtok in config.json.\n";

// Listing and selection borrow the same entries in provider order.
// 列表和选择器按服务商返回的顺序引用同一组模型条目。
struct ModelSections {
    using Entries = std::vector<const CatalogEntry*>;
    Entries selectable;
    Entries missing;
    Entries incompatible;

    explicit ModelSections(const ModelCatalog& catalog);
    std::string summary(const ModelCatalog& catalog) const;
};

std::string describe_entry(const CatalogEntry& entry, bool compact = false);

} // namespace mint（命名空间结束）

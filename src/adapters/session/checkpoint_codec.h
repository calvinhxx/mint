#pragma once

#include "checkpoints/checkpoint_archive.h"

#include <string>
#include <string_view>

namespace mint::checkpoint_codec {

inline constexpr std::size_t max_size = CheckpointArchive::max_bytes + 128 * 1024;
inline constexpr std::size_t max_edit_size = 2 * CheckpointArchive::max_file + 32 * 1024;

std::string encode(const CheckpointArchive& archive, std::string_view scope);
std::string_view checked_payload(std::string_view bytes, std::string_view scope);
CheckpointArchive decode(std::string_view bytes, std::string_view scope);
std::string encode_edit(const ArchivedEdit& edit, std::string_view scope);
std::string_view checked_edit_payload(std::string_view bytes, std::string_view scope);
ArchivedEdit decode_edit(std::string_view bytes, std::string_view scope);

} // namespace mint::checkpoint_codec（命名空间结束）

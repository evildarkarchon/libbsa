#pragma once

#include "formats/ba2/ba2_dx10_writer.hpp"
#include "formats/ba2/ba2_profile.hpp"

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace libbsa::formats::ba2 {

/// Ensures the writer has a temporary snapshot directory for add-time DDS
/// ownership.
result<void> ba2_dx10_ensure_snapshot_directory(std::filesystem::path& snapshot_dir_path);

/// Builds a BA2 DX10 writer entry by loading, validating, and snapshotting DDS
/// source bytes. Snapshot files intentionally outlive the source path so
/// add_file owns later write input.
result<ba2_dx10_writer_entry> ba2_dx10_build_writer_entry_snapshot(
    std::string_view archive_path, std::string_view dds_host_path, const ba2_profile& profile,
    const std::filesystem::path& snapshot_dir, std::size_t entry_index);

}  // namespace libbsa::formats::ba2

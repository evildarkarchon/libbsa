#pragma once

#include "formats/ba2/ba2_dx10_prepare.hpp"

#include <libbsa/writer.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace libbsa::formats::ba2 {

/// Validates and publishes one BA2 DX10 archive through a Finalization Workspace.
///
/// Existing add-time DDS snapshots remain the source of truth during indexed
/// preparation. Returns the first validation, snapshot, format, compression,
/// serialization, or publication error.
result<void> write_ba2_dx10_archive(ba2_dx10_target target, const ba2_dx10_writer_options& options,
                                    std::span<const ba2_dx10_writer_entry> entries,
                                    std::string_view output_host_path, std::uint32_t worker_count);

}  // namespace libbsa::formats::ba2

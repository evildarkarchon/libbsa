#pragma once

#include <detail/host_file.hpp>

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <vector>

namespace libbsa::formats::bsa {

/// Materialized metadata and Archive Entry Catalog produced by the TES3 BSA parser.
struct materialized_tes3_archive {
    archive_metadata metadata;
    std::vector<entry_metadata> entries;
};

/// Materializes TES3 tables and entries while borrowing the opening's Host File Observation.
/// Preserves header, hash, and payload validation order and retains no observation ownership.
result<materialized_tes3_archive> materialize_tes3_bsa_archive(
    const detail::host_file_observation& observation);

}  // namespace libbsa::formats::bsa

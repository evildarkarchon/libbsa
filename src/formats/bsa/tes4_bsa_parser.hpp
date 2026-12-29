#pragma once

#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/host_file.hpp>

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <vector>

namespace libbsa::formats::bsa {

/// Materialized metadata and Archive Entry Catalog produced by the TES4 BSA parser.
struct materialized_tes4_archive {
    archive_metadata metadata;
    std::vector<entry_metadata> entries;
};

/// Materializes TES4 tables, payload prefixes, and entries from one borrowed Host File Observation.
/// The profile must come from that observation; validation precedence is preserved
/// and no observation ownership escapes with the resulting Archive Entry Catalog.
result<materialized_tes4_archive> materialize_tes4_bsa_archive(
    const detail::host_file_observation& observation, const tes4_bsa_profile& profile);

}  // namespace libbsa::formats::bsa

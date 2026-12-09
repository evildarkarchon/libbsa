#pragma once

#include "formats/bsa/bsa_archive_opening.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/host_file.hpp>

namespace libbsa::formats::bsa {

/// Materializes TES4 tables, payload prefixes, and entries from one borrowed Host File Observation.
/// The profile must come from that observation; validation precedence is preserved
/// and no observation ownership escapes with the resulting Archive Entry Catalog.
result<opened_bsa_archive> materialize_tes4_bsa_archive(
    const detail::host_file_observation& observation, const tes4_bsa_profile& profile);

}  // namespace libbsa::formats::bsa

#pragma once

#include "formats/bsa/bsa_archive_opening.hpp"

#include <detail/host_file.hpp>

namespace libbsa::formats::bsa {

/// Materializes TES3 tables and entries while borrowing the opening's Host File Observation.
/// Preserves header, hash, and payload validation order and retains no observation ownership.
result<opened_bsa_archive> materialize_tes3_bsa_archive(
    const detail::host_file_observation& observation);

}  // namespace libbsa::formats::bsa

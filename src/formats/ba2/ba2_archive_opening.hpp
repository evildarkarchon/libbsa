#pragma once

#include "formats/ba2/ba2_subtype.hpp"

#include <detail/host_file.hpp>

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <vector>

namespace libbsa::formats::ba2 {

/// Normalized metadata result produced for every supported BA2 subtype.
struct opened_ba2_archive {
    archive_metadata metadata;
    std::vector<entry_metadata> entries;
    ba2_subtype subtype;
};

/// Materializes one BA2 archive from an already-established Host File Observation.
///
/// Taking `observation` by value guarantees the Host File Observation ends and
/// releases its native handle before the result escapes. The authoritative fixed
/// header is also released before returning.
result<opened_ba2_archive> open_ba2_archive(detail::host_file_observation observation);

}  // namespace libbsa::formats::ba2

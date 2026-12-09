#pragma once

#include "formats/ba2/ba2_subtype.hpp"

#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>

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

/// Opens and materializes one BA2 archive through a single Host File Observation.
///
/// The observation permits concurrent readers while denying writer and delete
/// sharing until all metadata and entries have been materialized. The native
/// handle and authoritative fixed header are released before the result escapes.
result<opened_ba2_archive> open_ba2_archive(const detail::host_file_path& host_path);

}  // namespace libbsa::formats::ba2

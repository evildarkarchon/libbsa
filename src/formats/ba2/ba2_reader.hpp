#pragma once

#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <vector>

namespace libbsa::formats::ba2 {

/// Normalized metadata and bound payload extractor produced for every supported BA2 subtype.
struct opened_ba2_archive {
    using payload_extractor = result<void> (*)(const detail::host_file_path& host_path,
                                               const entry_metadata& entry, payload_sink& sink);

    archive_metadata metadata;
    std::vector<entry_metadata> entries;
    payload_extractor extract{nullptr};
};

/// Materializes one BA2 archive from an already-established Host File Observation.
///
/// Taking `observation` by value guarantees the Host File Observation ends and
/// releases its native handle before the result escapes. The authoritative fixed
/// header is also released before returning. The returned `extract` callback is
/// bound to the archive's GNRL or DX10 payload extractor and establishes a fresh
/// Host File Observation when invoked.
result<opened_ba2_archive> open_ba2_archive(detail::host_file_observation observation);

}  // namespace libbsa::formats::ba2

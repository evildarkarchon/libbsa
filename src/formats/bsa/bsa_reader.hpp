#pragma once

#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <vector>

namespace libbsa::formats::bsa {

/// Materialized metadata, Archive Entry Catalog, and bound payload extractor
/// for one supported BSA archive.
struct opened_bsa_archive {
    using payload_extractor = result<void> (*)(const detail::host_file_path& host_path,
                                               const entry_metadata& entry, payload_sink& sink);

    archive_metadata metadata;
    std::vector<entry_metadata> entries;
    /// Bound by open_bsa_archive to the TES3 or TES4 extraction route; never null.
    payload_extractor extract{nullptr};
};

/// Resolves and materializes one TES3 or TES4-family BSA from an open Host File Observation.
///
/// The observation is taken by value so its native handle is always released
/// before this call returns on success or failure; later extraction observes
/// the host path anew. Returns format/unsupported errors for archive defects
/// and io_error for host read failures.
result<opened_bsa_archive> open_bsa_archive(detail::host_file_observation observation);

}  // namespace libbsa::formats::bsa

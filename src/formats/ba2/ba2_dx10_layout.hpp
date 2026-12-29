#pragma once

#include "formats/ba2/ba2_archive_serialization.hpp"
#include "formats/ba2/ba2_dx10_prepare.hpp"

#include <vector>

namespace libbsa::formats::ba2 {

/// Moves prepared DX10 entries into a format-owned placement plan.
///
/// Canonical entry and entry-local chunk order select the first compatible
/// payload representative. Fingerprints narrow candidates only when
/// deduplication is enabled; exact Stored Payload equality authorizes sharing.
///
/// Sharing additionally requires that the two chunks' records agree on raw size,
/// packed size and compression method. DX10 supplies those family-owned facts
/// through constrained Payload Placement, which retains facts beside accepted
/// unique candidates and compares accepted facts first with offered facts second.
/// The rule narrows candidates before exact Stored Payload equality authorizes a
/// share; facts are not part of the bucketing key and are never exposed in the
/// released plan (ADR-0001).
result<ba2_dx10_placement_plan> ba2_dx10_plan_placements(
    std::vector<ba2_dx10_prepared_entry> entries, const ba2_profile& profile,
    bool deduplicate_payloads);

}  // namespace libbsa::formats::ba2

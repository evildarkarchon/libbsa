#pragma once

#include "formats/ba2/ba2_archive_serialization.hpp"
#include "formats/ba2/ba2_gnrl_prepare.hpp"

#include <vector>

namespace libbsa::formats::ba2 {

/// Moves prepared GNRL Stored Payloads into a format-owned placement plan.
///
/// Deduplication requests fingerprints only when enabled and treats them as
/// candidate keys. Shared placement always requires exact Stored Payload
/// equality.
result<ba2_gnrl_placement_plan> ba2_gnrl_plan_placements(
    std::vector<ba2_gnrl_prepared_entry> entries, const ba2_profile& profile,
    bool deduplicate_payloads);

}  // namespace libbsa::formats::ba2

#pragma once

/// Shared Catch2 helpers for byte-vector allocation failure tests.
///
/// Header-only because `impossible_byte_vector_size` invokes Catch2's `SKIP`
/// macro inside an active test body.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <limits>
#include <vector>

namespace libbsa::tests {

/// Returns a byte count guaranteed to exceed `std::vector<std::byte>::max_size()`.
///
/// Skips the current Catch2 test if the standard library reports
/// `std::numeric_limits<std::size_t>::max()` as `max_size()`, leaving no
/// representable overflow count.
inline std::size_t impossible_byte_vector_size() {
    const auto max_size = std::vector<std::byte>{}.max_size();
    if (max_size == (std::numeric_limits<std::size_t>::max)()) {
        SKIP("byte vector max_size cannot be overflowed on this standard library");
    }
    return max_size + 1U;
}

}  // namespace libbsa::tests

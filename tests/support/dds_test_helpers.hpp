#pragma once

/// Shared Catch2 assertion helpers for DDS source subresource comparisons.
///
/// Header-only because every helper here invokes Catch2 assertion macros inside
/// an active test body.

#include <catch2/catch_test_macros.hpp>

#include "texture/directxtex_analyzer.hpp"

#include <cstddef>
#include <span>

namespace libbsa::tests {

/// Asserts that two analyzed DDS subresource lists match in length, indices,
/// non-empty payload presence, and byte contents.
///
/// @param actual Subresources analyzed from the extracted or produced DDS.
/// @param expected Non-empty reference subresources analyzed from the source DDS.
inline void require_subresources_match(
    std::span<const libbsa::texture::dds_source_subresource> actual,
    std::span<const libbsa::texture::dds_source_subresource> expected) {
    REQUIRE_FALSE(expected.empty());
    REQUIRE(actual.size() == expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        INFO("subresource index: " << index);
        CHECK(actual[index].array_index == expected[index].array_index);
        CHECK(actual[index].face_index == expected[index].face_index);
        CHECK(actual[index].mip == expected[index].mip);
        CHECK_FALSE(actual[index].bytes.empty());
        CHECK(actual[index].bytes == expected[index].bytes);
    }
}

}  // namespace libbsa::tests

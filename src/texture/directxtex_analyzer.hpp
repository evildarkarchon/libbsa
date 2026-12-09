#pragma once

#include <libbsa/archive.hpp>
#include <libbsa/result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace libbsa::texture {

/// Loads DDS metadata through the private texture analyzer boundary.
///
/// The returned value is immediately translated into libbsa-owned texture
/// metadata so internal callers and future writer phases do not pass
/// third-party metadata objects across module seams. Cubemap `array_size` is
/// translated from DirectXTex's face count to logical cubemap count (dividing
/// by 6), and incomplete cubemaps return `format_error`. Non-2D dimensions and
/// DXGI formats outside the BA2 DX10 writer set remain accepted for callers
/// such as TES4 BSA texture validation.
result<texture_metadata> analyze_dds_metadata(std::span<const std::byte> dds_bytes);

/// Copied image bytes for one validated DDS source subresource.
///
/// The indices are libbsa-owned identities used by later writer planning so
/// third-party image pointers and platform metadata never escape this private
/// texture boundary.
struct dds_source_subresource {
    std::uint32_t array_index;
    std::uint32_t face_index;
    std::uint32_t mip;
    std::vector<std::byte> bytes;
};

/// Validated DDS source metadata and copied subresources captured for BA2 DX10
/// writer add-time state.
///
/// `metadata` holds the translated libbsa texture metadata, while
/// `subresources` copies validated image memory so later source-file mutations
/// cannot affect archive output planning.
struct dds_source_analysis {
    texture_metadata metadata;
    std::vector<dds_source_subresource> subresources;
};

/// Loads and snapshots DDS source bytes through the private texture-analysis
/// boundary.
///
/// Returns `format_error` when the bytes are malformed or use a texture format
/// outside the locked BA2 DX10 writer source set.
result<dds_source_analysis> analyze_dds_source(std::span<const std::byte> dds_bytes);

}  // namespace libbsa::texture

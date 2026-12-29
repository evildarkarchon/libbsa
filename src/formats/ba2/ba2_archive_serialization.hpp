#pragma once

#include "formats/ba2/ba2_profile.hpp"

#include <detail/stored_payload.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace libbsa::formats::ba2 {

/// Stores the version-gated raw fields emitted in a BA2 fixed header.
///
/// The defaults mirror xEdit/BSArchPro's Starfield writer initialization:
/// Unknown1/Unknown2 are 1/0, and version 3 selects raw LZ4 blocks with method 3.
struct ba2_stored_header_fields {
    std::uint32_t starfield_unknown1{1U};
    std::uint32_t starfield_unknown2{0U};
    std::uint32_t starfield_compression_method{3U};
};

/// Owns one unique BA2 Stored Payload at its format-assigned archive location.
struct ba2_payload_placement {
    std::uint64_t offset{};
    detail::stored_payload payload;
};

/// Retains GNRL record metadata and a reference to its physical payload placement.
struct ba2_gnrl_placed_record {
    std::string archive_path_original;
    std::array<std::byte, 4> extension{};
    std::uint32_t name_hash{};
    std::uint32_t directory_hash{};
    std::uint32_t record_flags{};
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    std::size_t payload_index{};
};

/// Owns GNRL records, unique Stored Payloads in physical order, and archive geometry.
///
/// Record payload indices refer to placements selected by exact Stored Payload
/// equality. A zero-length placement takes the payload cursor as it stands when
/// the record is placed and does not advance it, so it may share an offset with
/// whichever placement follows it — or with the filename table when no payload
/// follows.
struct ba2_gnrl_placement_plan {
    std::vector<ba2_gnrl_placed_record> records;
    std::vector<ba2_payload_placement> payloads;
    std::uint64_t filename_table_offset{};
};

/// Retains one DX10 chunk's wire geometry and stable physical payload reference.
struct ba2_dx10_placed_chunk {
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    std::uint16_t start_mip{};
    std::uint16_t end_mip{};
    std::size_t payload_index{};
};

/// Owns one ordered DX10 record and its entry-local placed chunk geometry.
struct ba2_dx10_placed_record {
    std::string archive_path_original;
    std::array<std::byte, 4> extension{};
    std::uint32_t name_hash{};
    std::uint32_t directory_hash{};
    std::uint8_t unknown_tex{};
    std::uint8_t chunk_count{};
    std::uint16_t height{};
    std::uint16_t width{};
    std::uint8_t mip_count{};
    std::uint8_t dxgi_format{};
    std::uint16_t cube_maps_raw{};
    std::vector<ba2_dx10_placed_chunk> chunks;
};

/// Owns DX10 records, unique Stored Payloads in emission order, and archive geometry.
///
/// Chunk payload indices remain stable for the plan lifetime. The plan is the
/// sole authority for sharing and assigned offsets; profile and stored header
/// options remain separate writer inputs.
struct ba2_dx10_placement_plan {
    std::vector<ba2_dx10_placed_record> records;
    std::vector<ba2_payload_placement> payloads;
    std::uint64_t filename_table_offset{};
};

/// Serializes a finalized GNRL Placement Plan to the supplied host output path.
///
/// The plan remains authoritative for record order, payload placement and
/// filename-table geometry. The function validates the typed profile before
/// creating or truncating the output.
result<void> serialize_ba2_archive(const ba2_profile& profile,
                                   const ba2_stored_header_fields& stored_header_fields,
                                   const ba2_gnrl_placement_plan& plan,
                                   const std::filesystem::path& output_path);

/// Serializes a finalized DX10 Placement Plan to the supplied host output path.
///
/// The plan remains authoritative for texture order, chunk geometry, payload
/// placement and filename-table geometry. The function validates the typed
/// profile before creating or truncating the output.
result<void> serialize_ba2_archive(const ba2_profile& profile,
                                   const ba2_stored_header_fields& stored_header_fields,
                                   const ba2_dx10_placement_plan& plan,
                                   const std::filesystem::path& output_path);

}  // namespace libbsa::formats::ba2

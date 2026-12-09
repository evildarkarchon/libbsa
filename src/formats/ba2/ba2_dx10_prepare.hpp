#pragma once

#include "formats/ba2/ba2_profile.hpp"

#include <detail/compression_router.hpp>
#include <detail/stored_payload.hpp>

#include <libbsa/archive.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace libbsa::formats::ba2 {

struct ba2_dx10_subresource_snapshot {
    std::uint32_t array_index{};
    std::uint32_t face_index{};
    std::uint32_t mip{};
    std::uint64_t size{};
    std::filesystem::path snapshot_path;
};

struct ba2_dx10_writer_entry {
    std::string archive_path_original;
    std::string archive_path_canonical;
    texture_metadata metadata;
    std::vector<ba2_dx10_subresource_snapshot> subresources;
};

/// Retains one prepared DX10 chunk's decode facts and move-only Stored Payload.
///
/// The Stored Payload owns the exact post-compression bytes. Archive placement
/// and sharing belong exclusively to the later BA2 DX10 Placement Plan.
struct ba2_dx10_prepared_chunk {
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    std::uint16_t start_mip{};
    std::uint16_t end_mip{};
    detail::compression_method compression{};
    detail::stored_payload payload;
};

struct ba2_dx10_prepared_entry {
    std::string archive_path_original;
    std::string archive_path_canonical;
    std::array<std::byte, 4> extension{};
    std::uint32_t name_hash{};
    std::uint32_t directory_hash{};
    std::uint8_t unknown_tex{0};
    std::uint8_t chunk_count{};
    std::uint16_t height{};
    std::uint16_t width{};
    std::uint8_t mip_count{};
    std::uint8_t dxgi_format{};
    std::uint16_t cube_maps_raw{};
    std::vector<ba2_dx10_prepared_chunk> chunks;
};

/// Move-only RAII owner of add-time BA2 DX10 subresource snapshots and their
/// temporary snapshot directory.
///
/// The temporary snapshot directory (`libbsa-dx10-snapshot-<128-bit hex>`) is
/// lazily reserved under `std::filesystem::temp_directory_path()` only after
/// profile validation, BA2 Record Identity path resolution, DDS Host File
/// Observation and analysis, and BA2 Profile format validation succeed.
/// Destruction and `clear()` remove the directory best-effort alongside staged
/// entries.
class ba2_dx10_snapshot_store {
   public:
    ba2_dx10_snapshot_store() noexcept = default;
    ~ba2_dx10_snapshot_store() noexcept;

    ba2_dx10_snapshot_store(const ba2_dx10_snapshot_store&) = delete;
    ba2_dx10_snapshot_store& operator=(const ba2_dx10_snapshot_store&) = delete;

    ba2_dx10_snapshot_store(ba2_dx10_snapshot_store&& other) noexcept;
    ba2_dx10_snapshot_store& operator=(ba2_dx10_snapshot_store&& other) noexcept;

    /// Loads, validates, and snapshots DDS source bytes into writer-owned
    /// subresource files so add_file owns later write input even if the source
    /// file changes or disappears.
    result<void> stage_file(std::string_view archive_path, std::string_view dds_host_path,
                            const ba2_profile& profile);

    /// Returns staged BA2 DX10 writer entries in add order.
    [[nodiscard]] std::span<const ba2_dx10_writer_entry> entries() const noexcept;

    /// Removes the owned snapshot directory best-effort and clears staged
    /// entries without changing the primary result that triggered cleanup.
    void clear() noexcept;

   private:
    std::filesystem::path snapshot_dir_;
    std::vector<ba2_dx10_writer_entry> entries_;
    std::size_t next_entry_index_{0U};
};

/// Validates BA2 DX10 writer entries before chunk preparation.
result<void> ba2_dx10_validate_entries(const ba2_profile& profile,
                                       std::span<const ba2_dx10_writer_entry> entries);

/// Prepares BA2 DX10 entries by planning chunks, compressing payloads, hashing
/// names, and sorting records.
result<std::vector<ba2_dx10_prepared_entry>> ba2_dx10_prepare_entries(
    const ba2_profile& profile, std::uint32_t max_decoded_chunk_bytes,
    std::span<const ba2_dx10_writer_entry> entries, std::uint32_t worker_count);

}  // namespace libbsa::formats::ba2

#include "formats/ba2/ba2_dx10_prepare.hpp"

#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_record_identity.hpp"
#include "texture/dds_layout.hpp"
#include "texture/directxtex_analyzer.hpp"

#include <detail/byte_vector.hpp>
#include <detail/host_file.hpp>
#include <detail/parallel_work.hpp>

// BCrypt depends on Windows base types; keep both headers private and prevent
// min/max macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa::formats::ba2 {

namespace {

constexpr detail::host_file_context ba2_dx10_dds_source_context{
    "BA2 DX10 writer failed to open DDS source", "BA2 DX10 writer failed to inspect DDS source",
    "BA2 DX10 writer failed while reading DDS source",
    "BA2 DX10 DDS source changed during analysis", "BA2 DX10 DDS source"};

constexpr detail::host_file_context ba2_dx10_snapshot_source_context{
    "BA2 DX10 writer failed to open snapshot temp file",
    "BA2 DX10 writer failed to inspect snapshot temp file",
    "BA2 DX10 writer failed while reading snapshot temp file",
    "BA2 DX10 writer failed while reading snapshot temp file", "BA2 DX10 snapshot temp file"};

constexpr std::size_t snapshot_random_suffix_bytes = 16U;

result<std::vector<std::byte>> read_dds_file(std::string_view dds_host_path) {
    auto source_path = detail::resolve_host_file_path(dds_host_path);
    if (!source_path) {
        return source_path.error();
    }
    auto observation =
        detail::host_file_observation::open(source_path.value(), ba2_dx10_dds_source_context);
    if (!observation) {
        return observation.error();
    }
    return observation.value().read();
}

/// Generates a 128-bit lowercase hex suffix using the Windows system-preferred
/// RNG. Returns `io_error` if Windows cannot provide fresh cryptographic
/// randomness for a candidate.
result<std::string> make_snapshot_random_suffix() {
    std::array<std::byte, snapshot_random_suffix_bytes> random_bytes{};
    const auto status =
        BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(random_bytes.data()),
                        static_cast<ULONG>(random_bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
        return error{error_code::io_error,
                     "BA2 DX10 writer failed to generate snapshot temp directory name"};
    }

    constexpr char hex_digits[] = "0123456789abcdef";
    std::string suffix;
    suffix.resize(random_bytes.size() * 2U);
    for (std::size_t index = 0; index < random_bytes.size(); ++index) {
        const auto value = static_cast<unsigned char>(random_bytes[index]);
        suffix[index * 2U] = hex_digits[(value >> 4U) & 0x0FU];
        suffix[index * 2U + 1U] = hex_digits[value & 0x0FU];
    }
    return suffix;
}

result<std::filesystem::path> make_unique_snapshot_directory() {
    std::error_code fs_error;
    const auto root = std::filesystem::temp_directory_path(fs_error);
    if (fs_error) {
        return error{error_code::io_error, "BA2 DX10 writer failed to locate snapshot temp root"};
    }

    for (std::uint32_t attempt = 0; attempt < 1024U; ++attempt) {
        auto suffix = make_snapshot_random_suffix();
        if (!suffix) {
            return suffix.error();
        }
        const auto candidate = root / ("libbsa-dx10-snapshot-" + suffix.value());
        fs_error.clear();
        // Directory creation remains the atomic reservation boundary; existing
        // paths are collisions.
        if (std::filesystem::create_directory(candidate, fs_error)) {
            return candidate;
        }
        if (fs_error) {
            return error{error_code::io_error,
                         "BA2 DX10 writer failed to reserve snapshot temp directory"};
        }
    }
    return error{error_code::io_error, "BA2 DX10 writer exhausted snapshot temp directory names"};
}

result<void> write_snapshot_file(const std::filesystem::path& snapshot_path,
                                 std::span<const std::byte> bytes) {
    std::ofstream output{snapshot_path, std::ios::binary | std::ios::trunc};
    if (!output) {
        return error{error_code::io_error, "BA2 DX10 writer failed to create snapshot temp file"};
    }
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    output.flush();
    if (!output) {
        output.close();
        std::error_code fs_error;
        std::filesystem::remove(snapshot_path, fs_error);
        return error{error_code::io_error,
                     "BA2 DX10 writer failed while writing snapshot temp file"};
    }
    return {};
}

result<std::uint32_t> checked_u32(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        return error{error_code::format_error, std::string{description} + " exceeds UInt32 range"};
    }
    return static_cast<std::uint32_t>(value);
}

result<std::uint16_t> checked_u16(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::uint16_t>::max()) {
        return error{error_code::format_error, std::string{description} + " exceeds UInt16 range"};
    }
    return static_cast<std::uint16_t>(value);
}

result<std::uint8_t> checked_u8(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::uint8_t>::max()) {
        return error{error_code::format_error, std::string{description} + " exceeds UInt8 range"};
    }
    return static_cast<std::uint8_t>(value);
}

result<std::size_t> checked_size_t(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::size_t>::max()) {
        return error{error_code::format_error,
                     std::string{description} + " exceeds platform size range"};
    }
    return static_cast<std::size_t>(value);
}

result<void> append_snapshot_bytes(std::vector<std::byte>& bytes,
                                   const ba2_dx10_subresource_snapshot& snapshot) {
    auto observation = detail::host_file_observation::open_native(snapshot.snapshot_path,
                                                                  ba2_dx10_snapshot_source_context);
    if (!observation) {
        return observation.error();
    }
    return observation.value().stream(
        detail::whole_file{snapshot.size}, [&](std::span<const std::byte> chunk) -> result<void> {
            return detail::append_byte_vector(bytes, chunk, "BA2 DX10 raw texture chunk bytes");
        });
}

struct ba2_dx10_chunk_snapshot_batch {
    std::vector<const ba2_dx10_subresource_snapshot*> snapshots;
    std::uint64_t aggregate_size{};
};

/// Collects snapshot subresources for one planned BA2 DX10 chunk in archive mip
/// order.
result<ba2_dx10_chunk_snapshot_batch> collect_chunk_snapshots(
    const ba2_dx10_writer_entry& source, const texture::planned_texture_chunk& chunk) {
    if (chunk.start_mip > chunk.end_mip) {
        return error{error_code::format_error, "BA2 DX10 planned chunk mip range is invalid"};
    }

    ba2_dx10_chunk_snapshot_batch batch;
    batch.snapshots.reserve(static_cast<std::size_t>(chunk.end_mip - chunk.start_mip) + 1U);

    // The writer does not transform DDS image data: it copies existing
    // subresource bytes in the BA2-required chunk layout without resizing,
    // transcoding, mip generation, repair, or reordering.
    for (std::uint32_t mip = chunk.start_mip;; ++mip) {
        const auto found = std::ranges::find_if(
            source.subresources, [&](const ba2_dx10_subresource_snapshot& subresource) {
                return subresource.array_index == chunk.array_index &&
                       subresource.face_index == chunk.face_index && subresource.mip == mip;
            });
        if (found == source.subresources.end()) {
            return error{error_code::format_error,
                         "BA2 DX10 source DDS is missing a planned subresource"};
        }
        if (found->size > std::numeric_limits<std::uint64_t>::max() - batch.aggregate_size) {
            return error{error_code::format_error,
                         "BA2 DX10 planned chunk snapshot size overflows"};
        }
        batch.aggregate_size += found->size;
        batch.snapshots.push_back(&*found);
        if (mip == chunk.end_mip) {
            break;
        }
    }
    return batch;
}

/// Assembles and compresses one BA2 DX10 texture chunk from writer-owned
/// snapshot files. Snapshot bytes are streamed into only the current chunk
/// buffer to preserve bounded-memory staging.
result<ba2_dx10_prepared_chunk> assemble_chunk(const ba2_profile& profile,
                                               const ba2_dx10_writer_entry& source,
                                               const texture::planned_texture_chunk& planned) {
    auto snapshots = collect_chunk_snapshots(source, planned);
    if (!snapshots) {
        return snapshots.error();
    }
    if (snapshots.value().aggregate_size != planned.raw_size) {
        return error{error_code::format_error,
                     "BA2 DX10 planned chunk size does not match source DDS bytes"};
    }
    auto raw_capacity = checked_size_t(planned.raw_size, "BA2 DX10 raw chunk size");
    if (!raw_capacity) {
        return raw_capacity.error();
    }

    std::vector<std::byte> raw_bytes;
    auto reserved = detail::reserve_byte_vector(raw_bytes, raw_capacity.value(),
                                                "BA2 DX10 raw texture chunk bytes");
    if (!reserved) {
        return reserved.error();
    }
    // Snapshot files are the source of truth after add_file, and bounded chunk
    // streaming catches missing/truncated temp data before publish can replace
    // caller-visible output.
    for (const auto* snapshot : snapshots.value().snapshots) {
        auto appended = append_snapshot_bytes(raw_bytes, *snapshot);
        if (!appended) {
            return appended.error();
        }
    }
    if (raw_bytes.empty()) {
        return error{error_code::format_error,
                     "BA2 DX10 writer refuses to serialize an empty texture chunk"};
    }
    auto raw_size = checked_u32(raw_bytes.size(), "BA2 DX10 raw chunk size");
    if (!raw_size) {
        return raw_size.error();
    }
    if (raw_size.value() != planned.raw_size) {
        return error{error_code::format_error,
                     "BA2 DX10 planned chunk size does not match source DDS bytes"};
    }

    const auto method = profile.compressed_payload_method();
    auto compressed = detail::compress_payload(method, raw_bytes);
    if (!compressed) {
        return compressed.error();
    }
    auto packed_size = checked_u32(compressed.value().size(), "BA2 DX10 packed chunk size");
    if (!packed_size) {
        return packed_size.error();
    }
    // The compressed Stored Payload is the only final-byte owner after this
    // point; release assembled DDS bytes before carrying preparation forward.
    std::vector<std::byte>{}.swap(raw_bytes);
    auto payload = detail::stored_payload::from_owned_bytes(std::move(compressed).value());
    auto start_mip = checked_u16(planned.start_mip, "BA2 DX10 chunk start mip");
    auto end_mip = checked_u16(planned.end_mip, "BA2 DX10 chunk end mip");
    if (!start_mip || !end_mip) {
        return !start_mip ? start_mip.error() : end_mip.error();
    }
    return ba2_dx10_prepared_chunk{packed_size.value(), raw_size.value(), start_mip.value(),
                                   end_mip.value(),     method,           std::move(payload)};
}

/// Assembles one entry's chunks in planned texture order, joining all work before returning.
/// Failed assembly releases partial Stored Payloads while snapshot ownership stays with the caller.
result<ba2_dx10_prepared_entry> assemble_planned_entry(const ba2_profile& profile,
                                                       std::uint32_t max_decoded_chunk_bytes,
                                                       const ba2_dx10_writer_entry& entry,
                                                       std::uint32_t worker_count) {
    texture::dds_texture_layout layout{entry.metadata.width,      entry.metadata.height,
                                       entry.metadata.mip_count,  entry.metadata.dxgi_format,
                                       entry.metadata.array_size, entry.metadata.is_cubemap};
    auto planned_chunks = texture::plan_dx10_chunks(layout, max_decoded_chunk_bytes);
    if (!planned_chunks) {
        return planned_chunks.error();
    }
    if (planned_chunks.value().empty()) {
        return error{error_code::format_error, "BA2 DX10 writer planned no chunks for texture"};
    }

    auto identity = make_ba2_record_identity(
        ba2_subtype::dx10,
        ba2_record_path{entry.archive_path_original, entry.archive_path_canonical},
        ba2_record_identity_source::writer_entry);
    if (!identity) {
        return identity.error();
    }

    auto chunk_count = checked_u8(planned_chunks.value().size(), "BA2 DX10 chunk count");
    auto height = checked_u16(entry.metadata.height, "BA2 DX10 texture height");
    auto width = checked_u16(entry.metadata.width, "BA2 DX10 texture width");
    auto mip_count = checked_u8(entry.metadata.mip_count, "BA2 DX10 mip count");
    auto dxgi_format = checked_u8(entry.metadata.dxgi_format, "BA2 DX10 DXGI format");
    if (!chunk_count || !height || !width || !mip_count || !dxgi_format) {
        return !chunk_count
                   ? chunk_count.error()
                   : (!height ? height.error()
                              : (!width ? width.error()
                                        : (!mip_count ? mip_count.error() : dxgi_format.error())));
    }

    ba2_dx10_prepared_entry prepared{
        identity.value().stored_path,
        identity.value().canonical_path,
        identity.value().extension,
        identity.value().name_hash,
        identity.value().directory_hash,
        ba2_dx10_unknown_tex_default,
        chunk_count.value(),
        height.value(),
        width.value(),
        mip_count.value(),
        dxgi_format.value(),
        entry.metadata.is_cubemap ? ba2_dx10_cubemap_raw : ba2_dx10_non_cubemap_raw,
        {}};
    // Indexed work preserves planned texture order even when worker_count enables
    // parallel assembly.
    auto prepared_chunks = detail::collect_indexed_work<ba2_dx10_prepared_chunk>(
        planned_chunks.value().size(), worker_count, [&](std::size_t index) {
            return assemble_chunk(profile, entry, planned_chunks.value()[index]);
        });
    if (!prepared_chunks) {
        return prepared_chunks.error();
    }
    prepared.chunks = std::move(prepared_chunks).value();
    return prepared;
}

}  // namespace

ba2_dx10_snapshot_store::~ba2_dx10_snapshot_store() noexcept {
    // Destruction remains a safety net for abandoned writers that never reached
    // write_to cleanup.
    clear();
}

ba2_dx10_snapshot_store::ba2_dx10_snapshot_store(ba2_dx10_snapshot_store&& other) noexcept
    : snapshot_dir_(std::move(other.snapshot_dir_)),
      entries_(std::move(other.entries_)),
      next_entry_index_(std::exchange(other.next_entry_index_, 0U)) {
    other.snapshot_dir_.clear();
    other.entries_.clear();
}

ba2_dx10_snapshot_store& ba2_dx10_snapshot_store::operator=(
    ba2_dx10_snapshot_store&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    clear();
    snapshot_dir_ = std::move(other.snapshot_dir_);
    entries_ = std::move(other.entries_);
    next_entry_index_ = std::exchange(other.next_entry_index_, 0U);
    other.snapshot_dir_.clear();
    other.entries_.clear();
    return *this;
}

result<void> ba2_dx10_snapshot_store::stage_file(std::string_view archive_path,
                                                 std::string_view dds_host_path,
                                                 const ba2_profile& profile) {
    if (!profile.is_dx10()) {
        return error{error_code::invalid_argument, "BA2 DX10 writer profile is not DX10"};
    }
    if (dds_host_path.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 DX10 DDS source host path must not be empty"};
    }

    auto path = resolve_ba2_record_path(ba2_subtype::dx10, archive_path,
                                        ba2_record_identity_source::writer_entry);
    if (!path) {
        return path.error();
    }

    auto dds_bytes = read_dds_file(dds_host_path);
    if (!dds_bytes) {
        return dds_bytes.error();
    }

    auto source = texture::analyze_dds_source(dds_bytes.value());
    if (!source) {
        return source.error();
    }
    auto target_format = profile.validate_dx10_texture_format(source.value().metadata.dxgi_format);
    if (!target_format) {
        return target_format.error();
    }

    // Defer reserving the temporary snapshot directory until all validation has
    // succeeded so invalid add_file calls never touch the temp filesystem.
    const bool newly_reserved = snapshot_dir_.empty();
    if (newly_reserved) {
        auto reserved_dir = make_unique_snapshot_directory();
        if (!reserved_dir) {
            return reserved_dir.error();
        }
        snapshot_dir_ = std::move(reserved_dir.value());
    }

    // Allocate a monotonic entry index before writing files so a failed call
    // cannot collide with later staged entries.
    const std::size_t entry_index = next_entry_index_++;

    ba2_dx10_writer_entry entry;
    entry.archive_path_original = std::move(path.value().stored_path);
    entry.archive_path_canonical = std::move(path.value().canonical_path);
    entry.metadata = source.value().metadata;
    entry.subresources.reserve(source.value().subresources.size());

    auto rollback_failed_stage = [&]() noexcept {
        std::error_code fs_error;
        for (const auto& subresource : entry.subresources) {
            std::filesystem::remove(subresource.snapshot_path, fs_error);
            fs_error.clear();
        }
        if (newly_reserved && !snapshot_dir_.empty()) {
            std::filesystem::remove_all(snapshot_dir_, fs_error);
            snapshot_dir_.clear();
        }
    };

    for (std::size_t index = 0; index < source.value().subresources.size(); ++index) {
        const auto& subresource = source.value().subresources[index];
        auto snapshot_path = snapshot_dir_ / ("entry-" + std::to_string(entry_index) +
                                              "-subresource-" + std::to_string(index) + ".bin");
        auto written = write_snapshot_file(snapshot_path, subresource.bytes);
        if (!written) {
            rollback_failed_stage();
            return written.error();
        }
        entry.subresources.push_back(ba2_dx10_subresource_snapshot{
            subresource.array_index, subresource.face_index, subresource.mip,
            subresource.bytes.size(), std::move(snapshot_path)});
    }

    // Add-time snapshots become the source of truth for later writes; source DDS
    // files may change or disappear.
    entries_.push_back(std::move(entry));
    return {};
}

std::span<const ba2_dx10_writer_entry> ba2_dx10_snapshot_store::entries() const noexcept {
    return entries_;
}

void ba2_dx10_snapshot_store::clear() noexcept {
    std::error_code fs_error;
    // D-10 keeps cleanup best-effort so validation, write, or publish failures
    // remain visible to callers.
    if (!snapshot_dir_.empty()) {
        std::filesystem::remove_all(snapshot_dir_, fs_error);
        snapshot_dir_.clear();
    }
    entries_.clear();
    next_entry_index_ = 0U;
}

result<void> ba2_dx10_validate_entries(const ba2_profile& profile,
                                       std::span<const ba2_dx10_writer_entry> entries) {
    if (!profile.is_dx10()) {
        return error{error_code::invalid_argument, "BA2 DX10 writer profile is not DX10"};
    }
    if (entries.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 DX10 writer requires at least one texture entry"};
    }

    std::unordered_set<std::string> canonical_paths;
    for (const auto& entry : entries) {
        if (!canonical_paths.insert(entry.archive_path_canonical).second) {
            return error{error_code::format_error,
                         "BA2 DX10 writer has duplicate canonical archive paths"};
        }
        auto target_format = profile.validate_dx10_texture_format(entry.metadata.dxgi_format);
        if (!target_format) {
            return target_format.error();
        }
        auto identity = make_ba2_record_identity(
            ba2_subtype::dx10,
            ba2_record_path{entry.archive_path_original, entry.archive_path_canonical},
            ba2_record_identity_source::writer_entry);
        if (!identity) {
            return identity.error();
        }
        if (entry.subresources.empty()) {
            return error{error_code::format_error,
                         "BA2 DX10 writer entry has no DDS image payload"};
        }
    }
    return {};
}

result<std::vector<ba2_dx10_prepared_entry>> ba2_dx10_prepare_entries(
    const ba2_profile& profile, std::uint32_t max_decoded_chunk_bytes,
    std::span<const ba2_dx10_writer_entry> entries, std::uint32_t worker_count) {
    if (!profile.is_dx10()) {
        return error{error_code::invalid_argument, "BA2 DX10 writer profile is not DX10"};
    }

    std::vector<ba2_dx10_prepared_entry> prepared;
    prepared.reserve(entries.size());
    for (const auto& entry : entries) {
        // Entry preparation runs detail::collect_indexed_work over each entry's
        // planned chunk indices while serializing entries before final
        // canonical-path sorting.
        auto next = assemble_planned_entry(profile, max_decoded_chunk_bytes, entry, worker_count);
        if (!next) {
            return next.error();
        }
        prepared.push_back(std::move(next.value()));
    }

    // Sorting happens only after each entry has been fully prepared, so indexed
    // chunk work remains entry-local.
    std::sort(prepared.begin(), prepared.end(),
              [](const ba2_dx10_prepared_entry& lhs, const ba2_dx10_prepared_entry& rhs) {
                  return lhs.archive_path_canonical < rhs.archive_path_canonical;
              });
    return prepared;
}

}  // namespace libbsa::formats::ba2

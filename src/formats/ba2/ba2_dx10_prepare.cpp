#include "formats/ba2/ba2_dx10_prepare.hpp"

#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_dx10_snapshot_builder.hpp"
#include "formats/ba2/ba2_record_identity.hpp"
#include "texture/dds_layout.hpp"

#include <detail/byte_vector.hpp>
#include <detail/host_file.hpp>
#include <detail/parallel_work.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa::formats::ba2 {

namespace {

constexpr detail::host_file_context ba2_dx10_snapshot_source_context{
    "BA2 DX10 writer failed to open snapshot temp file",
    "BA2 DX10 writer failed to inspect snapshot temp file",
    "BA2 DX10 writer failed while reading snapshot temp file",
    "BA2 DX10 writer failed while reading snapshot temp file", "BA2 DX10 snapshot temp file"};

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

result<ba2_dx10_writer_entry> ba2_dx10_make_writer_entry(std::string_view archive_path,
                                                         std::string_view dds_host_path,
                                                         const ba2_profile& profile,
                                                         const std::filesystem::path& snapshot_dir,
                                                         std::size_t entry_index) {
    // Add-time snapshots become the source of truth for later writes; source DDS
    // files may change or disappear.
    return ba2_dx10_build_writer_entry_snapshot(archive_path, dds_host_path, profile, snapshot_dir,
                                                entry_index);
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

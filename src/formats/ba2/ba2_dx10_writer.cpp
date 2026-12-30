#include <libbsa/writer.hpp>

#include "formats/ba2/ba2_archive_serialization.hpp"
#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_profile.hpp"
#include "formats/ba2/ba2_record_identity.hpp"
#include "formats/ba2/ba2_subtype.hpp"
#include "texture/dds_layout.hpp"
#include "texture/directxtex_analyzer.hpp"

#include <detail/byte_vector.hpp>
#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>
#include <detail/parallel_work.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_codec.hpp>
#include <detail/payload_placement.hpp>
#include <detail/stored_payload.hpp>
#include <detail/writer_publish.hpp>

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
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa {

namespace {

using detail::add_fits_u64;
using formats::ba2::ba2_dx10_chunk_header_size;
using formats::ba2::ba2_dx10_cubemap_raw;
using formats::ba2::ba2_dx10_non_cubemap_raw;
using formats::ba2::ba2_dx10_placed_chunk;
using formats::ba2::ba2_dx10_placed_record;
using formats::ba2::ba2_dx10_placement_plan;
using formats::ba2::ba2_dx10_record_size;
using formats::ba2::ba2_dx10_unknown_tex_default;
using formats::ba2::ba2_payload_placement;
using formats::ba2::ba2_profile;
using formats::ba2::ba2_record_identity;
using formats::ba2::ba2_record_identity_source;
using formats::ba2::ba2_record_path;
using formats::ba2::ba2_stored_header_fields;
using formats::ba2::ba2_subtype;
using formats::ba2::make_ba2_profile_for_dx10_writer;
using formats::ba2::make_ba2_record_identity;
using formats::ba2::resolve_ba2_record_path;
using formats::ba2::serialize_ba2_archive;

struct subresource_snapshot {
    std::uint32_t array_index{};
    std::uint32_t face_index{};
    std::uint32_t mip{};
    std::uint64_t size{};
    std::filesystem::path snapshot_path;
};

struct staged_entry {
    ba2_record_path path;
    texture_metadata metadata;
    std::vector<subresource_snapshot> subresources;
};

/// Retains one prepared DX10 chunk's decode facts and move-only Stored Payload.
///
/// The Stored Payload owns the exact post-compression bytes. Archive placement
/// and sharing belong exclusively to the later BA2 Placement Plan.
struct prepared_chunk {
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    std::uint16_t start_mip{};
    std::uint16_t end_mip{};
    detail::compression_method compression{};
    detail::stored_payload payload;
};

static_assert(std::is_move_constructible_v<prepared_chunk>);
static_assert(std::is_nothrow_move_constructible_v<prepared_chunk>);
static_assert(!std::is_copy_constructible_v<prepared_chunk>);
static_assert(
    std::is_same_v<decltype(std::declval<prepared_chunk>().payload), detail::stored_payload>);

struct prepared_entry {
    ba2_record_identity identity;
    std::uint8_t unknown_tex{0};
    std::uint16_t height{};
    std::uint16_t width{};
    std::uint8_t mip_count{};
    std::uint8_t dxgi_format{};
    std::uint16_t cube_maps_raw{};
    std::vector<prepared_chunk> chunks;
};

/// The record fields that state how one placed chunk's stored bytes decode.
///
/// These are deliberately not part of the narrowing key. They are a correctness
/// rule, not a bucketing device: two byte-equal chunks whose records declare
/// different decode facts must never share a location, or the loser's record
/// would describe content it cannot produce. Expressing them as Sharing
/// Eligibility keeps DX10's candidate key the same stored-size-and-fingerprint
/// shape as every other sharing family's (ADR-0001, GLOSSARY.md).
struct chunk_decode_facts {
    std::uint32_t raw_size{};
    std::uint32_t packed_size{};
    detail::compression_method compression{};

    /// Two chunks are decode-compatible only when all three facts agree.
    bool operator==(const chunk_decode_facts& other) const noexcept = default;
};

/// Decides whether accepted and offered chunk facts satisfy Sharing Eligibility.
struct chunk_decode_facts_agree {
    /// Compares accepted facts first and offered facts second without side effects.
    bool operator()(const chunk_decode_facts& accepted,
                    const chunk_decode_facts& offered) const noexcept {
        return accepted == offered;
    }
};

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

template <typename Target>
constexpr std::string_view narrow_range_name() noexcept {
    if constexpr (std::is_same_v<Target, std::uint8_t>) {
        return "UInt8";
    } else if constexpr (std::is_same_v<Target, std::uint16_t>) {
        return "UInt16";
    } else if constexpr (std::is_same_v<Target, std::uint32_t>) {
        return "UInt32";
    } else {
        static_assert(std::is_same_v<Target, std::size_t>);
        return "platform size";
    }
}

template <typename Target>
result<Target> checked_narrow(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<Target>::max()) {
        return error{error_code::format_error, std::string{description} + " exceeds " +
                                                   std::string{narrow_range_name<Target>()} +
                                                   " range"};
    }
    return static_cast<Target>(value);
}

bool multiply_fits_u64(std::uint64_t lhs, std::uint64_t rhs, std::uint64_t& product) noexcept {
    if (lhs != 0U && rhs > std::numeric_limits<std::uint64_t>::max() / lhs) {
        return false;
    }
    product = lhs * rhs;
    return true;
}

result<void> append_snapshot_bytes(std::vector<std::byte>& bytes,
                                   const subresource_snapshot& snapshot) {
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

struct chunk_snapshot_batch {
    std::vector<const subresource_snapshot*> snapshots;
    std::uint64_t aggregate_size{};
};

/// Collects snapshot subresources for one planned BA2 DX10 chunk in archive mip
/// order.
result<chunk_snapshot_batch> collect_chunk_snapshots(const staged_entry& source,
                                                     const texture::planned_texture_chunk& chunk) {
    if (chunk.start_mip > chunk.end_mip) {
        return error{error_code::format_error, "BA2 DX10 planned chunk mip range is invalid"};
    }

    chunk_snapshot_batch batch;
    batch.snapshots.reserve(static_cast<std::size_t>(chunk.end_mip - chunk.start_mip) + 1U);

    // The writer does not transform DDS image data: it copies existing
    // subresource bytes in the BA2-required chunk layout without resizing,
    // transcoding, mip generation, repair, or reordering.
    for (std::uint32_t mip = chunk.start_mip;; ++mip) {
        const auto found =
            std::ranges::find_if(source.subresources, [&](const subresource_snapshot& subresource) {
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
result<prepared_chunk> assemble_chunk(const ba2_profile& profile, const staged_entry& source,
                                      const texture::planned_texture_chunk& planned) {
    auto snapshots = collect_chunk_snapshots(source, planned);
    if (!snapshots) {
        return snapshots.error();
    }
    if (snapshots.value().aggregate_size != planned.raw_size) {
        return error{error_code::format_error,
                     "BA2 DX10 planned chunk size does not match source DDS bytes"};
    }
    auto raw_capacity = checked_narrow<std::size_t>(planned.raw_size, "BA2 DX10 raw chunk size");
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
    auto raw_size = checked_narrow<std::uint32_t>(raw_bytes.size(), "BA2 DX10 raw chunk size");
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
    auto packed_size =
        checked_narrow<std::uint32_t>(compressed.value().size(), "BA2 DX10 packed chunk size");
    if (!packed_size) {
        return packed_size.error();
    }
    // The compressed Stored Payload is the only final-byte owner after this
    // point; release assembled DDS bytes before carrying preparation forward.
    std::vector<std::byte>{}.swap(raw_bytes);
    auto payload = detail::stored_payload::from_owned_bytes(std::move(compressed).value());
    auto start_mip = checked_narrow<std::uint16_t>(planned.start_mip, "BA2 DX10 chunk start mip");
    auto end_mip = checked_narrow<std::uint16_t>(planned.end_mip, "BA2 DX10 chunk end mip");
    if (!start_mip || !end_mip) {
        return !start_mip ? start_mip.error() : end_mip.error();
    }
    return prepared_chunk{packed_size.value(), raw_size.value(), start_mip.value(),
                          end_mip.value(),     method,           std::move(payload)};
}

/// Assembles one entry's chunks in planned texture order, joining all work before returning.
/// Failed assembly releases partial Stored Payloads while snapshot ownership stays with the caller.
result<prepared_entry> assemble_planned_entry(const ba2_profile& profile,
                                              std::uint32_t max_decoded_chunk_bytes,
                                              const staged_entry& entry,
                                              const ba2_record_identity& identity,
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

    auto chunk_count =
        checked_narrow<std::uint8_t>(planned_chunks.value().size(), "BA2 DX10 chunk count");
    auto height = checked_narrow<std::uint16_t>(entry.metadata.height, "BA2 DX10 texture height");
    auto width = checked_narrow<std::uint16_t>(entry.metadata.width, "BA2 DX10 texture width");
    auto mip_count = checked_narrow<std::uint8_t>(entry.metadata.mip_count, "BA2 DX10 mip count");
    auto dxgi_format =
        checked_narrow<std::uint8_t>(entry.metadata.dxgi_format, "BA2 DX10 DXGI format");
    if (!chunk_count || !height || !width || !mip_count || !dxgi_format) {
        return !chunk_count
                   ? chunk_count.error()
                   : (!height ? height.error()
                              : (!width ? width.error()
                                        : (!mip_count ? mip_count.error() : dxgi_format.error())));
    }

    prepared_entry prepared{
        identity,
        ba2_dx10_unknown_tex_default,
        height.value(),
        width.value(),
        mip_count.value(),
        dxgi_format.value(),
        entry.metadata.is_cubemap ? ba2_dx10_cubemap_raw : ba2_dx10_non_cubemap_raw,
        {}};
    // Indexed work preserves planned texture order even when worker_count enables
    // parallel assembly.
    auto prepared_chunks = detail::collect_indexed_work<prepared_chunk>(
        planned_chunks.value().size(), worker_count, [&](std::size_t index) {
            return assemble_chunk(profile, entry, planned_chunks.value()[index]);
        });
    if (!prepared_chunks) {
        return prepared_chunks.error();
    }
    prepared.chunks = std::move(prepared_chunks).value();
    return prepared;
}

/// Move-only RAII owner of add-time BA2 DX10 subresource snapshots and their
/// temporary snapshot directory.
///
/// The temporary snapshot directory (`libbsa-dx10-snapshot-<128-bit hex>`) is
/// lazily reserved under `std::filesystem::temp_directory_path()` only after
/// profile validation, BA2 Record Identity path resolution, DDS Host File
/// Observation and analysis, and BA2 Profile format validation succeed.
/// Destruction and `clear()` remove the directory best-effort alongside staged
/// entries.
class snapshot_store {
   public:
    snapshot_store() noexcept = default;
    ~snapshot_store() noexcept {
        // Destruction remains a safety net for abandoned writers that never reached
        // write_to cleanup.
        clear();
    }

    snapshot_store(const snapshot_store&) = delete;
    snapshot_store& operator=(const snapshot_store&) = delete;

    snapshot_store(snapshot_store&& other) noexcept
        : snapshot_dir_(std::move(other.snapshot_dir_)),
          entries_(std::move(other.entries_)),
          next_entry_index_(std::exchange(other.next_entry_index_, 0U)) {
        other.snapshot_dir_.clear();
        other.entries_.clear();
    }

    snapshot_store& operator=(snapshot_store&& other) noexcept {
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

    /// Loads, validates, and snapshots DDS source bytes into writer-owned
    /// subresource files so add_file owns later write input even if the source
    /// file changes or disappears.
    result<void> stage_file(std::string_view archive_path, std::string_view dds_host_path,
                            const ba2_profile& profile) {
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
        auto target_format =
            profile.validate_dx10_texture_format(source.value().metadata.dxgi_format);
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

        staged_entry entry;
        entry.path = std::move(path).value();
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
            entry.subresources.push_back(subresource_snapshot{
                subresource.array_index, subresource.face_index, subresource.mip,
                subresource.bytes.size(), std::move(snapshot_path)});
        }

        // Add-time snapshots become the source of truth for later writes; source DDS
        // files may change or disappear.
        entries_.push_back(std::move(entry));
        return {};
    }

    /// Returns staged BA2 DX10 writer entries in add order.
    [[nodiscard]] std::span<const staged_entry> entries() const noexcept { return entries_; }

    /// Removes the owned snapshot directory best-effort and clears staged
    /// entries without changing the primary result that triggered cleanup.
    void clear() noexcept {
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

   private:
    std::filesystem::path snapshot_dir_;
    std::vector<staged_entry> entries_;
    std::size_t next_entry_index_{0U};
};

static_assert(std::is_move_constructible_v<snapshot_store>);
static_assert(std::is_nothrow_move_constructible_v<snapshot_store>);
static_assert(std::is_move_assignable_v<snapshot_store>);
static_assert(std::is_nothrow_move_assignable_v<snapshot_store>);
static_assert(!std::is_copy_constructible_v<snapshot_store>);
static_assert(!std::is_copy_assignable_v<snapshot_store>);

/// Validates staged BA2 DX10 entries, derives each BA2 Record Identity once,
/// and enforces the UInt16 filename-table entry length limit before reserving
/// a Finalization Workspace or compressing DDS chunks.
result<std::vector<ba2_record_identity>> validate_entries(std::span<const staged_entry> entries) {
    if (entries.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 DX10 writer requires at least one texture entry"};
    }

    std::unordered_set<std::string> canonical_paths;
    canonical_paths.reserve(entries.size());
    std::vector<ba2_record_identity> identities;
    identities.reserve(entries.size());
    for (const auto& entry : entries) {
        if (!canonical_paths.insert(entry.path.canonical_path).second) {
            return error{error_code::format_error,
                         "BA2 DX10 writer has duplicate canonical archive paths"};
        }
        auto identity = make_ba2_record_identity(ba2_subtype::dx10, entry.path,
                                                 ba2_record_identity_source::writer_entry);
        if (!identity) {
            return identity.error();
        }
        auto path_length = checked_narrow<std::uint16_t>(identity.value().stored_path.size(),
                                                         "BA2 DX10 filename-table entry length");
        if (!path_length) {
            return path_length.error();
        }
        identities.push_back(std::move(identity).value());
    }
    return identities;
}

/// Prepares BA2 DX10 entries from pre-derived BA2 Record Identities by planning
/// chunks, compressing payloads, and sorting records canonically.
result<std::vector<prepared_entry>> prepare_entries(const ba2_profile& profile,
                                                    std::uint32_t max_decoded_chunk_bytes,
                                                    std::span<const staged_entry> entries,
                                                    std::span<const ba2_record_identity> identities,
                                                    std::uint32_t worker_count) {
    std::vector<prepared_entry> prepared;
    prepared.reserve(entries.size());
    for (std::size_t index = 0; index < entries.size(); ++index) {
        // Entry preparation runs detail::collect_indexed_work over each entry's
        // planned chunk indices while serializing entries before final
        // canonical-path sorting.
        auto next = assemble_planned_entry(profile, max_decoded_chunk_bytes, entries[index],
                                           identities[index], worker_count);
        if (!next) {
            return next.error();
        }
        prepared.push_back(std::move(next.value()));
    }

    // Sorting happens only after each entry has been fully prepared, so indexed
    // chunk work remains entry-local.
    std::sort(prepared.begin(), prepared.end(),
              [](const prepared_entry& lhs, const prepared_entry& rhs) {
                  return lhs.identity.canonical_path < rhs.identity.canonical_path;
              });
    return prepared;
}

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
result<ba2_dx10_placement_plan> plan_placements(std::vector<prepared_entry> entries,
                                                const ba2_profile& profile,
                                                bool deduplicate_payloads) {
    if (entries.size() > std::numeric_limits<std::uint32_t>::max()) {
        return error{error_code::format_error, "BA2 DX10 file count exceeds UInt32 range"};
    }

    std::uint64_t record_bytes = 0;
    for (const auto& entry : entries) {
        auto chunk_count =
            checked_narrow<std::uint8_t>(entry.chunks.size(), "BA2 DX10 chunk count");
        if (!chunk_count) {
            return chunk_count.error();
        }
        std::uint64_t chunk_bytes = 0;
        if (!multiply_fits_u64(entry.chunks.size(), ba2_dx10_chunk_header_size, chunk_bytes)) {
            return error{error_code::format_error, "BA2 DX10 chunk table size overflows"};
        }
        std::uint64_t entry_record_bytes = 0;
        if (!add_fits_u64(ba2_dx10_record_size, chunk_bytes, entry_record_bytes) ||
            !add_fits_u64(record_bytes, entry_record_bytes, record_bytes)) {
            return error{error_code::format_error, "BA2 DX10 record table size overflows"};
        }
    }

    ba2_dx10_placement_plan plan;
    // Reference order, from TwbBSArchive.Save's baFO4dds/baSFdds branch: header,
    // records, payloads, names. FileTableOffset is assigned from the stream
    // position reached after every payload is packed, so payload placement
    // begins immediately after the record table and the name table is last.
    std::uint64_t payload_base_offset = 0U;
    if (!add_fits_u64(profile.header_size(), record_bytes, payload_base_offset)) {
        return error{error_code::format_error, "BA2 DX10 metadata size overflows"};
    }

    // Deduplication stays opt-in, so the caller's flag selects the policy rather
    // than this layout deciding it.
    detail::constrained_payload_placer<chunk_decode_facts, chunk_decode_facts_agree> placer{
        payload_base_offset,
        deduplicate_payloads ? detail::payload_sharing_policy::enabled
                             : detail::payload_sharing_policy::disabled,
        "BA2 DX10", chunk_decode_facts_agree{}};

    plan.records.reserve(entries.size());
    for (auto& entry : entries) {
        ba2_dx10_placed_record record{
            std::move(entry.identity.stored_path),
            entry.identity.extension,
            entry.identity.name_hash,
            entry.identity.directory_hash,
            entry.unknown_tex,
            static_cast<std::uint8_t>(entry.chunks.size()),
            entry.height,
            entry.width,
            entry.mip_count,
            entry.dxgi_format,
            entry.cube_maps_raw,
            {},
        };
        record.chunks.reserve(entry.chunks.size());

        for (auto& chunk : entry.chunks) {
            // DX10 is the only family that refuses an empty payload instead of
            // placing one at the cursor, and the rejection stays here, ahead of
            // the placer, because it is a DX10 write-path divergence from the
            // reference rather than a Payload Placement rule (ADR-0001). Moving
            // it into the module would mean giving the module a policy flag to
            // save a single condition in a single caller.
            if (chunk.payload.size() == 0U) {
                return error{error_code::format_error,
                             "BA2 DX10 writer refuses to place an empty texture chunk"};
            }

            const chunk_decode_facts facts{chunk.raw_size, chunk.packed_size, chunk.compression};

            // Sharing Eligibility keeps DX10's narrowing key to stored size and
            // fingerprint like every other sharing family. The constrained
            // placer owns each accepted payload's facts and supplies them to the
            // rule before these offered facts; no candidate index or parallel
            // family registry can drift out of sync.
            //
            // Eligibility only narrows candidates. Exact Stored Payload equality
            // remains the authority for sharing, and offered facts are retained
            // only when this payload becomes a unique accepted candidate
            // (ADR-0001, GLOSSARY.md).

            // The fingerprint is requested only under an enabled sharing policy,
            // because that is the only policy under which the placer reads the
            // narrowing key at all. `stored_payload` hashes owned bytes lazily
            // precisely so a caller that skips deduplication does not pay for a
            // scan it will never use, and every DX10 chunk payload is owned
            // bytes, so asking unconditionally would put a full byte-wise hash
            // per chunk on the default dedupe-off path.
            const detail::payload_narrowing_key key{
                chunk.payload.size(),
                deduplicate_payloads ? chunk.payload.fingerprint() : std::uint64_t{0}};
            auto placed = placer.place(
                key, detail::payload_placement_subject::of_payload(std::move(chunk.payload)),
                facts);
            if (!placed) {
                return placed.error();
            }
            const auto payload_index = placed.value().payload_index.value();
            record.chunks.push_back(ba2_dx10_placed_chunk{
                chunk.packed_size,
                chunk.raw_size,
                chunk.start_mip,
                chunk.end_mip,
                payload_index,
            });
        }

        // Preparation establishes canonical record order. Appending records in
        // that order, against a placer that keeps its earliest accepted payload
        // the sharing representative, preserves first occurrence in canonical
        // entry and entry-local chunk order as representative and physical
        // emission authority.
        plan.records.push_back(std::move(record));
    }

    // The filename table starts where the payload area ends, which is the
    // payload cursor as it stands after the final placement.
    plan.filename_table_offset = placer.cursor();

    auto accepted_payloads = std::move(placer).release();
    plan.payloads.reserve(accepted_payloads.size());
    for (auto& accepted : accepted_payloads) {
        plan.payloads.push_back(
            ba2_payload_placement{accepted.offset, std::move(accepted.payload)});
    }

    // Names are read from the placed records because `entries` has had its paths
    // moved out by now. This walk only proves the name table fits the 64-bit
    // range; its running total is not an output, because the table offset was
    // already taken from the payload cursor above.
    std::uint64_t name_table_cursor = plan.filename_table_offset;
    for (const auto& record : plan.records) {
        std::uint64_t name_bytes = 0;
        if (!add_fits_u64(2U, record.archive_path_original.size(), name_bytes) ||
            !add_fits_u64(name_table_cursor, name_bytes, name_table_cursor)) {
            return error{error_code::format_error, "BA2 DX10 filename table size overflows"};
        }
    }
    return plan;
}

}  // namespace

struct ba2_dx10_writer::state {
    ba2_dx10_target target;
    ba2_dx10_writer_options options;
    snapshot_store snapshots;
    bool consumed{false};

    state(ba2_dx10_target selected_target, ba2_dx10_writer_options selected_options)
        : target(selected_target), options(selected_options) {}
};

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_target target)
    : ba2_dx10_writer(target, ba2_dx10_writer_options{}) {}

ba2_dx10_writer::~ba2_dx10_writer() = default;

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_writer&&) noexcept = default;

ba2_dx10_writer& ba2_dx10_writer::operator=(ba2_dx10_writer&&) noexcept = default;

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_target target, ba2_dx10_writer_options options)
    : state_(std::make_unique<state>(target, options)) {}

ba2_dx10_target ba2_dx10_writer::target() const noexcept { return state_->target; }

const ba2_dx10_writer_options& ba2_dx10_writer::options() const noexcept { return state_->options; }

result<void> ba2_dx10_writer::add_file(std::string_view archive_path,
                                       std::string_view dds_host_path) {
    if (state_->consumed) {
        return error{error_code::invalid_argument, "BA2 DX10 writer has already been consumed"};
    }
    if (dds_host_path.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 DX10 DDS source host path must not be empty"};
    }

    auto profile = make_ba2_profile_for_dx10_writer(state_->target, state_->options);
    if (!profile) {
        return profile.error();
    }

    // D-17 keeps add-time ownership while avoiding a long-lived full DDS byte
    // vector in writer state.
    return state_->snapshots.stage_file(archive_path, dds_host_path, profile.value());
}

result<void> ba2_dx10_writer::write_to(std::string_view host_path) const {
    return write_to(host_path, write_execution_options{});
}

result<void> ba2_dx10_writer::write_to(std::string_view host_path,
                                       write_execution_options execution) const {
    if (state_->consumed) {
        return error{error_code::invalid_argument, "BA2 DX10 writer has already been consumed"};
    }
    if (execution.worker_count == 0U) {
        return error{error_code::invalid_argument, "BA2 DX10 writer worker_count must be positive"};
    }
    // D-03 keeps one-shot semantics local to BA2 DX10 because snapshot files are
    // discarded after an attempt.
    state_->consumed = true;
    auto written = [&]() -> result<void> {
        if (host_path.empty()) {
            return error{error_code::invalid_argument,
                         "BA2 DX10 output host path must not be empty"};
        }

        auto profile = make_ba2_profile_for_dx10_writer(state_->target, state_->options);
        if (!profile) {
            return profile.error();
        }

        auto output_path = detail::resolve_host_file_path(host_path);
        if (!output_path) {
            return output_path.error();
        }

        auto identities = validate_entries(state_->snapshots.entries());
        if (!identities) {
            return identities.error();
        }

        const ba2_stored_header_fields stored_header_fields{
            state_->options.starfield_unknown1,
            state_->options.starfield_unknown2,
            state_->options.starfield_compression_method,
        };

        return detail::publish_writer_output(
            output_path.value().resolved, state_->options.overwrite_existing, "BA2 DX10 writer",
            [&](const detail::finalization_workspace& workspace) -> result<void> {
                auto prepared = prepare_entries(
                    profile.value(), state_->options.max_decoded_chunk_bytes,
                    state_->snapshots.entries(), identities.value(), execution.worker_count);
                if (!prepared) {
                    return prepared.error();
                }

                auto plan = plan_placements(std::move(prepared).value(), profile.value(),
                                            state_->options.deduplicate_payloads);
                if (!plan) {
                    return plan.error();
                }

                return serialize_ba2_archive(profile.value(), stored_header_fields, plan.value(),
                                             workspace.temporary_archive_path());
            });
    }();
    state_->snapshots.clear();
    return written;
}

}  // namespace libbsa

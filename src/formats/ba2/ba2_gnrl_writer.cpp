#include <libbsa/writer.hpp>

#include "formats/ba2/ba2_archive_serialization.hpp"
#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_profile.hpp"
#include "formats/ba2/ba2_record_identity.hpp"
#include "formats/ba2/ba2_subtype.hpp"

#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>
#include <detail/parallel_work.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_codec.hpp>
#include <detail/payload_placement.hpp>
#include <detail/stored_payload.hpp>
#include <detail/writer_publish.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa {

namespace {

using detail::add_fits_u64;
using formats::ba2::ba2_gnrl_placed_record;
using formats::ba2::ba2_gnrl_placement_plan;
using formats::ba2::ba2_gnrl_record_flags_default;
using formats::ba2::ba2_gnrl_record_size;
using formats::ba2::ba2_packed_size_raw;
using formats::ba2::ba2_payload_placement;
using formats::ba2::ba2_profile;
using formats::ba2::ba2_record_identity;
using formats::ba2::ba2_record_identity_source;
using formats::ba2::ba2_record_path;
using formats::ba2::ba2_stored_header_fields;
using formats::ba2::ba2_subtype;
using formats::ba2::make_ba2_profile_for_gnrl_writer;
using formats::ba2::make_ba2_record_identity;
using formats::ba2::resolve_ba2_record_path;
using formats::ba2::serialize_ba2_archive;

struct staged_entry {
    std::string archive_path_original;
    std::string archive_path_canonical;
    std::string host_path;
    std::vector<std::byte> memory_bytes;
    bool from_memory{false};
    ba2_gnrl_entry_options options{};
};

struct prepared_entry {
    /// Creates one finalized GNRL record whose Stored Payload is ready for layout.
    prepared_entry(std::string archive_path_original_value,
                   std::string archive_path_canonical_value,
                   std::array<std::byte, 4> extension_value, std::uint32_t name_hash_value,
                   std::uint32_t directory_hash_value, std::uint32_t record_flags_value,
                   std::uint32_t packed_size_value, std::uint32_t raw_size_value,
                   detail::stored_payload payload_value) noexcept
        : archive_path_original{std::move(archive_path_original_value)},
          archive_path_canonical{std::move(archive_path_canonical_value)},
          extension{extension_value},
          name_hash{name_hash_value},
          directory_hash{directory_hash_value},
          record_flags{record_flags_value},
          packed_size{packed_size_value},
          raw_size{raw_size_value},
          payload{std::move(payload_value)} {}

    std::string archive_path_original;
    std::string archive_path_canonical;
    std::array<std::byte, 4> extension{};
    std::uint32_t name_hash{};
    std::uint32_t directory_hash{};
    std::uint32_t record_flags{};
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    detail::stored_payload payload;
};

result<std::uint32_t> checked_u32(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        return error{error_code::format_error, std::string{description} + " exceeds UInt32 range"};
    }
    return static_cast<std::uint32_t>(value);
}

constexpr detail::host_file_context gnrl_source_context{
    "BA2 GNRL writer failed to open disk source",
    "BA2 GNRL writer failed to inspect disk source size",
    "BA2 GNRL writer failed while reading disk source",
    "BA2 GNRL disk source changed during preparation", "BA2 GNRL disk source"};

/// Resolves BA2 GNRL disk sources once so writer preparation matches the shared
/// host-file boundary policy.
result<detail::host_file_path> resolve_source_path(std::string_view host_path) {
    return detail::resolve_host_file_path(host_path);
}

bool archive_default_compressed(archive_compression_policy policy) noexcept {
    switch (policy) {
        case archive_compression_policy::target_default:
        case archive_compression_policy::all_compressed:
            return true;
        case archive_compression_policy::all_raw:
            return false;
    }
    return true;
}

bool requested_entry_compression(bool archive_compressed,
                                 entry_compression_policy policy) noexcept {
    switch (policy) {
        case entry_compression_policy::inherit:
            return archive_compressed;
        case entry_compression_policy::raw:
            return false;
        case entry_compression_policy::compressed:
            return true;
    }
    return archive_compressed;
}

/// Builds one staged entry used by public BA2 GNRL add_file/add_bytes calls.
result<staged_entry> make_staged_entry(std::string_view archive_path,
                                       ba2_gnrl_entry_options options) {
    auto path = resolve_ba2_record_path(ba2_subtype::gnrl, archive_path,
                                        ba2_record_identity_source::writer_entry);
    if (!path) {
        return path.error();
    }

    staged_entry entry;
    entry.archive_path_original = std::move(path.value().stored_path);
    entry.archive_path_canonical = std::move(path.value().canonical_path);
    entry.options = options;
    return entry;
}

/// Validates BA2 GNRL writer entry structure and derives BA2 Record Identity
/// once per staged entry without opening disk sources.
///
/// Source paths are authoritatively resolved and opened only after the
/// Finalization Workspace has been reserved.
result<std::vector<ba2_record_identity>> validate_entries(std::span<const staged_entry> entries) {
    if (entries.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 GNRL writer requires at least one file entry"};
    }

    std::unordered_set<std::string> canonical_paths;
    canonical_paths.reserve(entries.size());
    std::vector<ba2_record_identity> identities;
    identities.reserve(entries.size());
    for (const auto& entry : entries) {
        if (!canonical_paths.insert(entry.archive_path_canonical).second) {
            return error{error_code::format_error,
                         "BA2 GNRL writer has duplicate canonical archive paths"};
        }

        auto identity = make_ba2_record_identity(
            ba2_subtype::gnrl,
            ba2_record_path{entry.archive_path_original, entry.archive_path_canonical},
            ba2_record_identity_source::writer_entry);
        if (!identity) {
            return identity.error();
        }
        identities.push_back(std::move(identity).value());
    }

    return identities;
}

/// Prepares one GNRL entry from one coherent source observation.
///
/// Disk-backed work opens exactly one Host File Observation for sizing and either
/// full compression input or transfer into a workspace-owned raw snapshot.
result<prepared_entry> prepare_entry(const ba2_profile& profile,
                                     const ba2_gnrl_writer_options& options,
                                     const staged_entry& entry, const ba2_record_identity& identity,
                                     const detail::finalization_workspace& workspace,
                                     std::size_t preparation_index) {
    const bool archive_compressed = archive_default_compressed(options.compression);
    std::uint64_t source_size = entry.from_memory ? entry.memory_bytes.size() : 0U;
    std::optional<detail::host_file_observation> disk_source;
    if (!entry.from_memory) {
        auto source_path = resolve_source_path(entry.host_path);
        if (!source_path) {
            return source_path.error();
        }
        // The observation denies writers and delete-capable handles until the
        // authoritative bytes have become writer-owned final state.
        auto opened = detail::host_file_observation::open(source_path.value(), gnrl_source_context);
        if (!opened) {
            return opened.error();
        }
        source_size = opened.value().size();
        disk_source.emplace(std::move(opened).value());
    }

    // Compression remains format policy upstream of Stored Payload. Empty
    // entries stay raw so PackedSize == 0 retains existing BA2 semantics.
    const bool entry_compressed =
        source_size != 0U &&
        requested_entry_compression(archive_compressed, entry.options.compression);
    auto raw_size = checked_u32(source_size, "BA2 GNRL raw payload size");
    if (!raw_size) {
        return raw_size.error();
    }

    std::uint32_t packed_size = ba2_packed_size_raw;
    detail::stored_payload stored_payload =
        detail::stored_payload::from_owned_bytes(std::vector<std::byte>{});
    if (!entry.from_memory && !entry_compressed) {
        // Raw disk bytes are copied once through bounded memory; the workspace,
        // not Stored Payload, owns snapshot cleanup through publication.
        auto snapshotted = detail::stored_payload::from_workspace_snapshot(
            {}, std::move(*disk_source), workspace, preparation_index);
        if (!snapshotted) {
            return snapshotted.error();
        }
        stored_payload = std::move(snapshotted).value();
    } else {
        std::span<const std::byte> raw_payload = entry.memory_bytes;
        std::vector<std::byte> disk_payload;
        if (!entry.from_memory) {
            auto read = disk_source->read(detail::whole_file{source_size});
            if (!read) {
                return read.error();
            }
            disk_payload = std::move(read).value();
            raw_payload = disk_payload;
        }

        std::vector<std::byte> final_bytes;
        if (entry_compressed) {
            auto compressed =
                detail::compress_payload(profile.compressed_payload_method(), raw_payload);
            if (!compressed) {
                return compressed.error();
            }
            auto packed = checked_u32(compressed.value().size(), "BA2 GNRL packed payload size");
            if (!packed) {
                return packed.error();
            }
            packed_size = packed.value();
            final_bytes = std::move(compressed).value();
        } else {
            final_bytes.assign(raw_payload.begin(), raw_payload.end());
        }
        stored_payload = detail::stored_payload::from_owned_bytes(std::move(final_bytes));
    }

    return prepared_entry{identity.stored_path,
                          identity.canonical_path,
                          identity.extension,
                          identity.name_hash,
                          identity.directory_hash,
                          entry.options.record_flags.value_or(ba2_gnrl_record_flags_default),
                          packed_size,
                          raw_size.value(),
                          std::move(stored_payload)};
}

/// Prepares BA2 GNRL entries into owned Stored Payloads and sorts them deterministically.
///
/// Each disk worker opens one Host File Observation. Compressed sources are
/// read through that observation into owned final bytes, while raw sources are
/// copied through bounded memory into deterministic workspace snapshots. The
/// workspace must outlive returned Stored Payloads; worker failures expose no
/// partial entries.
///
/// \param profile Resolved GNRL profile that owns compression-method routing.
/// \param options Archive and per-write behavior, including default compression.
/// \param entries Read-only staged disk or memory sources.
/// \param identities Pre-derived BA2 Record Identities aligned 1:1 with `entries`.
/// \param worker_count Positive indexed-worker concurrency bound.
/// \param workspace Owns raw disk snapshots through layout and serialization.
/// \return Prepared records or the first source, compression, or snapshot error.
result<std::vector<prepared_entry>> prepare_entries(
    const ba2_profile& profile, const ba2_gnrl_writer_options& options,
    std::span<const staged_entry> entries, std::span<const ba2_record_identity> identities,
    std::uint32_t worker_count, const detail::finalization_workspace& workspace) {
    auto collected = detail::collect_indexed_work<prepared_entry>(
        entries.size(), worker_count, [&](std::size_t index) {
            return prepare_entry(profile, options, entries[index], identities[index], workspace,
                                 index);
        });
    if (!collected) {
        return collected.error();
    }
    auto prepared = std::move(collected).value();

    // D-17 keeps Phase 8 deterministic with a canonical-path fallback because
    // traced BA2 writer evidence does not prove a stricter hash sort requirement.
    // Records and final filename-table entries stay paired by this order.
    std::sort(prepared.begin(), prepared.end(),
              [](const prepared_entry& lhs, const prepared_entry& rhs) {
                  return lhs.archive_path_canonical < rhs.archive_path_canonical;
              });
    return prepared;
}

/// Moves prepared GNRL Stored Payloads into a format-owned placement plan.
///
/// Deduplication requests fingerprints only when enabled and treats them as
/// candidate keys. Shared placement always requires exact Stored Payload
/// equality.
result<ba2_gnrl_placement_plan> plan_placements(std::vector<prepared_entry> entries,
                                                const ba2_profile& profile,
                                                bool deduplicate_payloads) {
    if (entries.size() > std::numeric_limits<std::uint64_t>::max() / ba2_gnrl_record_size) {
        return error{error_code::format_error, "BA2 GNRL record table size overflows"};
    }
    const auto record_bytes = static_cast<std::uint64_t>(entries.size()) * ba2_gnrl_record_size;

    // The payload area starts immediately past the header and record table.
    std::uint64_t payload_base_offset = 0;
    if (!add_fits_u64(profile.header_size(), record_bytes, payload_base_offset)) {
        return error{error_code::format_error, "BA2 GNRL metadata size overflows"};
    }

    // Deduplication stays opt-in, so the caller's flag selects the policy rather
    // than this layout deciding it.
    //
    // GNRL deliberately stays on unconstrained Payload Placement: its records
    // carry no decode facts beyond their stored bytes, so differing compression
    // already yields differing stored bytes and exact byte equality refuses the
    // share unaided. Manufacturing facts would claim a constraint exists where
    // none does (ADR-0001).
    detail::payload_placer placer{payload_base_offset,
                                  deduplicate_payloads ? detail::payload_sharing_policy::enabled
                                                       : detail::payload_sharing_policy::disabled,
                                  "BA2 GNRL"};

    ba2_gnrl_placement_plan plan;
    plan.records.reserve(entries.size());
    for (auto& entry : entries) {
        auto& payload = entry.payload;
        // GNRL record widths are fixed: even though Stored Payload size is
        // represented as uint64_t internally, every physical span must fit the
        // serialized UInt32 packed/raw size contract.
        if (payload.size() > std::numeric_limits<std::uint32_t>::max()) {
            return error{error_code::format_error,
                         "BA2 GNRL stored payload size exceeds UInt32 range"};
        }
        const auto stored_size = static_cast<std::uint32_t>(payload.size());

        // A disabled placer never reads the narrowing key, so keep owned
        // payload fingerprinting lazy on the default dedupe-off path.
        const detail::payload_narrowing_key key{
            stored_size, deduplicate_payloads ? payload.fingerprint() : std::uint64_t{0}};
        auto placed =
            placer.place(key, detail::payload_placement_subject::of_payload(std::move(payload)));
        if (!placed) {
            return placed.error();
        }

        // Preparation has already established deterministic canonical record
        // order. Appending records in that order, against a placer that keeps
        // its earliest accepted payload the sharing representative, makes the
        // first occurrence the dedupe representative and physical-order
        // authority.
        plan.records.push_back(ba2_gnrl_placed_record{
            std::move(entry.archive_path_original),
            entry.extension,
            entry.name_hash,
            entry.directory_hash,
            entry.record_flags,
            entry.packed_size,
            entry.raw_size,
            placed.value().payload_index.value(),
        });
    }

    // The filename table follows the payload area, so its offset is the cursor
    // as it stands after the final placement. `TwbBSArchive.PackData` records
    // `Offset := Position` unconditionally for baFO4/baSF, where Position is the
    // write cursor sampled before the payload write, and a zero-length write
    // does not move the stream. A trailing empty record therefore shares its
    // offset with the filename table, exactly as the reference produces.
    plan.filename_table_offset = placer.cursor();

    auto accepted_payloads = std::move(placer).release();
    plan.payloads.reserve(accepted_payloads.size());
    for (auto& accepted : accepted_payloads) {
        plan.payloads.push_back(
            ba2_payload_placement{accepted.offset, std::move(accepted.payload)});
    }

    return plan;
}

}  // namespace

struct ba2_gnrl_writer::state {
    ba2_gnrl_target target;
    ba2_gnrl_writer_options options;
    std::vector<staged_entry> entries;
};

ba2_gnrl_writer::ba2_gnrl_writer(ba2_gnrl_target target)
    : ba2_gnrl_writer(target, ba2_gnrl_writer_options{}) {}

ba2_gnrl_writer::~ba2_gnrl_writer() = default;

ba2_gnrl_writer::ba2_gnrl_writer(ba2_gnrl_writer&&) noexcept = default;

ba2_gnrl_writer& ba2_gnrl_writer::operator=(ba2_gnrl_writer&&) noexcept = default;

ba2_gnrl_writer::ba2_gnrl_writer(ba2_gnrl_target target, ba2_gnrl_writer_options options)
    : state_(std::make_unique<state>(state{target, options, {}})) {}

ba2_gnrl_target ba2_gnrl_writer::target() const noexcept { return state_->target; }

const ba2_gnrl_writer_options& ba2_gnrl_writer::options() const noexcept { return state_->options; }

result<void> ba2_gnrl_writer::add_file(std::string_view archive_path, std::string_view host_path,
                                       entry_compression_policy compression) {
    ba2_gnrl_entry_options entry_options;
    entry_options.compression = compression;
    return add_file(archive_path, host_path, entry_options);
}

result<void> ba2_gnrl_writer::add_file(std::string_view archive_path, std::string_view host_path,
                                       ba2_gnrl_entry_options options) {
    if (host_path.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 GNRL disk source host path must not be empty"};
    }

    auto entry = make_staged_entry(archive_path, options);
    if (!entry) {
        return entry.error();
    }

    entry.value().host_path = std::string{host_path};
    entry.value().from_memory = false;
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> ba2_gnrl_writer::add_bytes(std::string_view archive_path,
                                        std::span<const std::byte> bytes,
                                        entry_compression_policy compression) {
    ba2_gnrl_entry_options entry_options;
    entry_options.compression = compression;
    return add_bytes(archive_path, bytes, entry_options);
}

result<void> ba2_gnrl_writer::add_bytes(std::string_view archive_path,
                                        std::span<const std::byte> bytes,
                                        ba2_gnrl_entry_options options) {
    auto entry = make_staged_entry(archive_path, options);
    if (!entry) {
        return entry.error();
    }

    entry.value().memory_bytes.assign(bytes.begin(), bytes.end());
    entry.value().from_memory = true;
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> ba2_gnrl_writer::write_to(std::string_view host_path) const {
    return write_to(host_path, write_execution_options{});
}

result<void> ba2_gnrl_writer::write_to(std::string_view host_path,
                                       write_execution_options execution) const {
    if (execution.worker_count == 0U) {
        return error{error_code::invalid_argument, "BA2 GNRL writer worker_count must be positive"};
    }
    if (host_path.empty()) {
        return error{error_code::invalid_argument, "BA2 GNRL output host path must not be empty"};
    }

    auto profile = make_ba2_profile_for_gnrl_writer(state_->target, state_->options);
    if (!profile) {
        return profile.error();
    }

    auto output_path = detail::resolve_host_file_path(host_path);
    if (!output_path) {
        return output_path.error();
    }

    auto identities = validate_entries(state_->entries);
    if (!identities) {
        return identities.error();
    }

    const ba2_stored_header_fields stored_header_fields{
        state_->options.starfield_unknown1,
        state_->options.starfield_unknown2,
        state_->options.starfield_compression_method,
    };

    return detail::publish_writer_output(
        output_path.value().resolved, state_->options.overwrite_existing, "BA2 GNRL writer",
        [&](const detail::finalization_workspace& workspace) -> result<void> {
            auto prepared = prepare_entries(profile.value(), state_->options, state_->entries,
                                            identities.value(), execution.worker_count, workspace);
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
}

}  // namespace libbsa

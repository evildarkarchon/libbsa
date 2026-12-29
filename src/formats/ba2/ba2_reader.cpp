#include "formats/ba2/ba2_reader.hpp"

#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_profile.hpp"
#include "formats/ba2/ba2_record_identity.hpp"
#include "formats/ba2/ba2_subtype.hpp"
#include "texture/dds_layout.hpp"

#include <detail/binary_io.hpp>
#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_codec.hpp>
#include <detail/payload_span_exclusivity.hpp>
#include <detail/payload_stream.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa::formats::ba2 {
namespace {

using detail::add_fits_u64;
using detail::multiply_fits;

constexpr std::uint64_t reconstructed_dds_header_size = 148U;

/// Validated fixed-header facts for one BA2 archive instance.
struct archive_header {
    ba2_profile profile;
    std::uint32_t file_count;
    std::uint64_t filename_table_offset;
    ba2_archive_metadata stored_metadata;
};

/// Complete verbatim diagnostic strings, read contexts, and subtype tag for one
/// BA2 subtype.
///
/// Each string is a whole message or read context, never a fragment: wording is
/// never composed from a subtype label at run time, so GNRL and DX10 preserve
/// the exact strings their callers and tests observe.
struct subtype_wording {
    ba2_subtype subtype;
    std::string_view filename_table_entries;
    std::string_view filename_length_truncated;
    std::string_view filename_bytes_truncated;
    std::string_view empty_filename;
    std::string_view filename_length_read;
    std::string_view filename_bytes_read;
    std::string_view payload_span_outside_archive;
    std::string_view payload_span_intersects_records;
    std::string_view filename_table_intersects_payload;
    std::string_view payload_spans_partially_overlap;
    std::string_view duplicate_canonical_paths;
    std::string_view entry_metadata;
    std::string_view canonical_path_set;
};

/// GNRL diagnostic wording and read contexts; every string is verbatim.
constexpr subtype_wording gnrl_wording{
    .subtype = ba2_subtype::gnrl,
    .filename_table_entries = "BA2 GNRL filename table entries",
    .filename_length_truncated = "BA2 GNRL filename table is truncated before UInt16 length",
    .filename_bytes_truncated = "BA2 GNRL filename table is truncated before name bytes",
    .empty_filename = "BA2 GNRL filename table contains an empty name",
    .filename_length_read = "BA2 GNRL filename length",
    .filename_bytes_read = "BA2 GNRL filename bytes",
    .payload_span_outside_archive = "BA2 GNRL entry payload span is outside the archive",
    .payload_span_intersects_records =
        "BA2 GNRL entry payload span intersects header or record table",
    .filename_table_intersects_payload = "BA2 GNRL filename table intersects payload data",
    .payload_spans_partially_overlap = "BA2 GNRL entry payload spans partially overlap",
    .duplicate_canonical_paths = "BA2 GNRL contains duplicate canonical archive paths",
    .entry_metadata = "BA2 GNRL entry metadata",
    .canonical_path_set = "BA2 GNRL canonical path set",
};

/// DX10 diagnostic wording and read contexts; every string is verbatim.
constexpr subtype_wording dx10_wording{
    .subtype = ba2_subtype::dx10,
    .filename_table_entries = "BA2 DX10 filename table entries",
    .filename_length_truncated = "BA2 DX10 filename table is truncated before UInt16 length",
    .filename_bytes_truncated = "BA2 DX10 filename table is truncated before name bytes",
    .empty_filename = "BA2 DX10 filename table contains an empty name",
    .filename_length_read = "BA2 DX10 filename length",
    .filename_bytes_read = "BA2 DX10 filename bytes",
    .payload_span_outside_archive = "BA2 DX10 chunk payload span is outside the archive",
    .payload_span_intersects_records =
        "BA2 DX10 chunk payload span intersects header or record table",
    .filename_table_intersects_payload = "BA2 DX10 filename table intersects payload data",
    .payload_spans_partially_overlap = "BA2 DX10 chunk payload spans partially overlap",
    .duplicate_canonical_paths = "BA2 DX10 contains duplicate canonical archive paths",
    .entry_metadata = "BA2 DX10 entry metadata",
    .canonical_path_set = "BA2 DX10 canonical path set",
};

/// Count-delimited filename table and its measured archive extent `[offset, end)`.
///
/// `end` is the byte after the last encoded name; trailing padding after the
/// final count-delimited name is deliberately not part of the extent.
struct filename_table {
    std::uint64_t offset;
    std::uint64_t end;
    std::vector<std::string> names;
};

/// Archive and metadata-table boundaries that every admitted BA2 payload span
/// must stay inside and clear of.
struct span_admission_bounds {
    std::uint64_t archive_size;
    std::uint64_t records_end;
    std::uint64_t filename_table_offset;
    std::uint64_t filename_table_end;
};

/// One BA2 record bound to its filename-table name through BA2 Record Identity.
struct named_record {
    /// Lookup key the archive is indexed by.
    std::string canonical_path;

    /// Stored spelling with separators converted for display.
    std::string display_path;

    /// True when any stored lookup field disagrees with the filename-table name
    /// (the issue #43 tolerance: recorded, never enforced).
    bool record_identity_mismatch{false};
};

/// Raw fixed-width BA2 GNRL record.
struct gnrl_record {
    ba2_stored_record_identity identity;
    std::uint32_t unknown;
    std::uint64_t offset;
    std::uint32_t packed_size;
    std::uint32_t size;
};

/// Raw BA2 DX10 texture chunk record exactly as stored in the texture record
/// table.
struct dx10_chunk_record {
    std::uint64_t offset;
    std::uint32_t packed_size;
    std::uint32_t raw_size;
    std::uint16_t start_mip;
    std::uint16_t end_mip;
};

/// Raw BA2 DX10 texture record plus its owned chunk records.
struct dx10_record {
    ba2_stored_record_identity identity;
    std::uint8_t unknown_tex;
    std::uint16_t height;
    std::uint16_t width;
    std::uint8_t num_mips;
    std::uint8_t dxgi_format;
    std::uint16_t cube_maps_raw;
    std::vector<dx10_chunk_record> chunks;
};

/// Runs a metadata-materialization step and translates allocation failures into
/// a libbsa `format_error` using `description`.
template <typename Fn>
auto guard_metadata_allocation(std::string_view description, Fn&& fn) -> decltype(fn()) {
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        return detail::metadata_allocation_error(description);
    } catch (const std::length_error&) {
        return detail::metadata_allocation_error(description);
    }
}

/// Reads one required little-endian fixed-header integer field with a
/// header-specific truncation error.
template <typename T>
result<T> read_required_header_field(detail::binary_reader& reader, std::string_view field_name) {
    result<T> value = [&] {
        if constexpr (std::is_same_v<T, std::uint32_t>) {
            return reader.read_u32_le();
        } else {
            static_assert(std::is_same_v<T, std::uint64_t>);
            return reader.read_u64_le();
        }
    }();
    if (!value) {
        return error{error_code::format_error,
                     "BA2 header is truncated before " + std::string{field_name}};
    }
    return value.value();
}

/// Returns normalized public archive metadata derived from a validated header.
archive_metadata materialize_archive_metadata(const archive_header& header) {
    return archive_metadata{archive_type::ba2,        header.profile.variant(),
                            header.profile.version(), 0U,
                            header.file_count,        header.profile.default_compression(),
                            header.stored_metadata};
}

/// Decodes and validates one complete version-specific BA2 fixed header.
///
/// `archive_size` must come from the same Host File Observation as `bytes`; it
/// is used to reject archive-instance offsets that cannot address that
/// observation.
result<archive_header> decode_archive_header(std::span<const std::byte> bytes,
                                             std::uint64_t archive_size) {
    detail::binary_reader reader{bytes};
    auto magic = read_required_header_field<std::uint32_t>(reader, "BTDX magic");
    if (!magic) {
        return magic.error();
    }
    if (magic.value() != ba2_btdx_magic) {
        return error{error_code::unsupported, "archive bytes do not start with BTDX magic"};
    }

    auto version = read_required_header_field<std::uint32_t>(reader, "version");
    if (!version) {
        return version.error();
    }
    auto subtype_magic = read_required_header_field<std::uint32_t>(reader, "subtype");
    if (!subtype_magic) {
        return subtype_magic.error();
    }
    auto subtype = ba2_subtype_from_magic(subtype_magic.value());
    if (!subtype) {
        return subtype.error();
    }
    auto file_count = read_required_header_field<std::uint32_t>(reader, "file count");
    if (!file_count) {
        return file_count.error();
    }
    auto filename_table_offset =
        read_required_header_field<std::uint64_t>(reader, "filename table offset");
    if (!filename_table_offset) {
        return filename_table_offset.error();
    }

    // The trailing header fields are driven by the shared per-version layout
    // table so the decoder and the profile can never disagree about how wide
    // the fixed header is or which optional fields it carries.
    auto layout = ba2_header_layout_for_version(version.value());
    if (!layout) {
        return layout.error();
    }

    ba2_archive_metadata stored_metadata{};
    if (layout.value().has_starfield_unknown_fields) {
        auto unknown1 = read_required_header_field<std::uint32_t>(reader, "Starfield Unknown1");
        if (!unknown1) {
            return unknown1.error();
        }
        auto unknown2 = read_required_header_field<std::uint32_t>(reader, "Starfield Unknown2");
        if (!unknown2) {
            return unknown2.error();
        }
        stored_metadata.starfield_unknown1 = unknown1.value();
        stored_metadata.starfield_unknown2 = unknown2.value();
    }
    if (layout.value().has_compression_method) {
        auto compression_method =
            read_required_header_field<std::uint32_t>(reader, "Starfield CompressionMethod");
        if (!compression_method) {
            return compression_method.error();
        }
        stored_metadata.compression_method = compression_method.value();
    }

    auto profile = make_ba2_profile_from_header(version.value(), subtype.value(), stored_metadata);
    if (!profile) {
        return profile.error();
    }
    auto count_limit = detail::validate_metadata_count(
        file_count.value(), detail::metadata_entry_count_limit, "BA2 file count");
    if (!count_limit) {
        return count_limit.error();
    }
    if (filename_table_offset.value() < profile.value().header_size() ||
        filename_table_offset.value() > archive_size) {
        return error{error_code::format_error, "BA2 filename table offset is outside the archive"};
    }

    return archive_header{std::move(profile).value(), file_count.value(),
                          filename_table_offset.value(), std::move(stored_metadata)};
}

/// Reads the bounded fixed-header prefix needed by every supported BA2 version.
result<archive_header> read_authoritative_header(const detail::host_file_observation& observation) {
    std::array<std::byte, ba2_starfield_v3_header_size> header_buffer{};
    auto read_count = observation.read_prefix_into(header_buffer);
    if (!read_count) {
        return read_count.error();
    }
    return decode_archive_header(
        std::span<const std::byte>{header_buffer.data(), read_count.value()}, observation.size());
}

/// Reads exactly `header.file_count` length-prefixed names through the Host
/// File Observation.
///
/// The table is count-delimited (UInt16 little-endian length, then that many
/// name bytes), so the archive size is only a truncation guard; bounding it by
/// the first payload offset instead would reject the reference layout, where
/// BSArchPro writes the filename table after every payload. Overlap between the
/// names and the payload area is checked afterwards against the measured extent.
///
/// The filename-table offset is not re-checked against the archive size because
/// `decode_archive_header` has already rejected an offset beyond the archive.
/// Every failure carries the subtype's wording verbatim.
result<filename_table> read_filename_table(const detail::host_file_observation& observation,
                                           const archive_header& header,
                                           const subtype_wording& wording) {
    const auto archive_size = observation.size();

    std::vector<std::string> names;
    auto reserved =
        detail::reserve_metadata_vector(names, header.file_count, wording.filename_table_entries);
    if (!reserved) {
        return reserved.error();
    }

    std::uint64_t cursor = header.filename_table_offset;
    for (std::uint32_t index = 0; index < header.file_count; ++index) {
        if (!detail::span_fits_u64(cursor, 2U, archive_size)) {
            return error{error_code::format_error, std::string{wording.filename_length_truncated}};
        }

        std::array<std::byte, 2U> length_bytes{};
        auto length_read =
            observation.read_into(cursor, length_bytes, wording.filename_length_read);
        if (!length_read) {
            return length_read.error();
        }

        detail::binary_reader length_reader{length_bytes};
        const auto length = length_reader.read_u16_le();
        if (!length) {
            return error{error_code::format_error, std::string{wording.filename_length_truncated}};
        }
        cursor += 2U;
        if (!detail::span_fits_u64(cursor, length.value(), archive_size)) {
            return error{error_code::format_error, std::string{wording.filename_bytes_truncated}};
        }
        if (length.value() == 0U) {
            return error{error_code::format_error, std::string{wording.empty_filename}};
        }

        auto name_bytes = observation.read(
            detail::observed_range{cursor, length.value(), wording.filename_bytes_read});
        if (!name_bytes) {
            return name_bytes.error();
        }
        auto name =
            detail::archive_string_from_bytes(name_bytes.value(), wording.filename_bytes_read);
        if (!name) {
            return name.error();
        }
        // Cannot reallocate: the vector was reserved for `file_count` names above,
        // so the only allocation failure on this path is the reported one.
        names.push_back(std::move(name.value()));
        cursor += length.value();
    }
    return filename_table{header.filename_table_offset, cursor, std::move(names)};
}

/// Admits one stored payload span, `[offset, offset + stored_size)`.
///
/// Runs four checks in this fixed order and reports the first failure with the
/// subtype's wording: the span lies inside the archive; it is clear of the
/// header and record table; it is clear of the filename table; it satisfies
/// Payload Span Exclusivity against every span admitted before it. The order is
/// observable diagnostic precedence (ADR-0002). An empty span still runs the
/// first three checks but is not added to the accepted set.
///
/// Growing `accepted_spans` may throw `std::bad_alloc`; callers invoke this
/// inside their subtype-scoped allocation guard.
result<void> admit_payload_span(const span_admission_bounds& bounds, const subtype_wording& wording,
                                detail::payload_span_exclusivity& accepted_spans,
                                std::uint64_t offset, std::uint64_t stored_size) {
    if (!detail::span_fits_u64(offset, stored_size, bounds.archive_size)) {
        return error{error_code::format_error, std::string{wording.payload_span_outside_archive}};
    }
    // BSArchPro writes BA2 payloads after the fixed header and records; spans
    // into this prefix would later extract archive metadata bytes as if they
    // were file payload.
    if (detail::spans_overlap_u64(offset, stored_size, 0U, bounds.records_end)) {
        return error{error_code::format_error,
                     std::string{wording.payload_span_intersects_records}};
    }
    if (detail::spans_overlap_u64(offset, stored_size, bounds.filename_table_offset,
                                  bounds.filename_table_end - bounds.filename_table_offset)) {
        return error{error_code::format_error,
                     std::string{wording.filename_table_intersects_payload}};
    }
    if (stored_size == 0U) {
        // An empty span overlaps nothing, so it is accepted without joining the
        // exclusivity set. GNRL can reach this with a zero-size entry; DX10
        // rejects every empty chunk before admission.
        return {};
    }

    // Writer dedupe can intentionally publish exact duplicate stored spans;
    // partial sharing would make two entries read ambiguous bytes from each
    // other's payload ranges, and for DX10 would make texture chunk extraction
    // ambiguous because logical DDS segments would read bytes from each other's
    // ranges. Exclusivity runs last, after the bounds and metadata-intersect
    // checks, because which diagnostic a multi-defect archive reports is
    // observable behavior.
    return accepted_spans.insert(offset, stored_size, wording.payload_spans_partially_overlap);
}

/// Binds one BA2 record to its filename-table name through BA2 Record Identity.
///
/// Runs four steps in this fixed order: builds the BA2 Record Identity from
/// `stored_name` for `wording.subtype`; rejects a canonical path already
/// present in `seen_canonical_paths`; compares `stored` against the identity to
/// produce the mismatch flag (recorded, never enforced); and converts
/// separators for display. Callers invoke this inside their subtype-scoped
/// allocation guard.
result<named_record> name_record(std::string_view stored_name,
                                 const ba2_stored_record_identity& stored,
                                 std::unordered_set<std::string>& seen_canonical_paths,
                                 const subtype_wording& wording) {
    auto identity = make_ba2_record_identity(wording.subtype, stored_name,
                                             ba2_record_identity_source::filename_table);
    if (!identity) {
        return identity.error();
    }
    if (!seen_canonical_paths.insert(identity.value().canonical_path).second) {
        return error{error_code::format_error, std::string{wording.duplicate_canonical_paths}};
    }

    // Stored lookup fields are recorded, not enforced: BSArchPro never
    // compares them against the filename table, and retail archives ship
    // records whose stored NameHash no reconstruction reproduces.
    // Fallout4 - Voices.ba2 has three in 116,101, and failing the archive
    // over them rejected every good entry with them (issue #43). All
    // three carry non-ASCII names, which hash_fo4 skips byte-for-byte as
    // the reference does, so the cause is an unresolved encoding
    // question in Bethesda's packer rather than proven corruption.
    // BSArchPro reads these fields verbatim and only ever recomputes hashes
    // from a query path.
    const auto identity_mismatch = compare_ba2_record_identity(stored, identity.value());

    // BA2 stores `/` in its filename table; the display spelling libbsa
    // reports is `\` on every format. Convert here rather than in
    // `resolve_ba2_record_path`, which the BA2 writers share for the
    // bytes they serialize.
    auto display_path = std::move(identity.value().stored_path);
    detail::normalize_display_separators(display_path);

    return named_record{std::move(identity.value().canonical_path), std::move(display_path),
                        identity_mismatch.any()};
}

/// Reserves the entry vector and canonical-path set inside the subtype's
/// allocation guard, invokes `populate`, and sorts the materialized catalog.
template <typename PopulateFn>
result<std::vector<entry_metadata>> build_sorted_entries(std::size_t record_count,
                                                         const subtype_wording& wording,
                                                         PopulateFn&& populate) {
    return guard_metadata_allocation(
        wording.entry_metadata, [&]() -> result<std::vector<entry_metadata>> {
            std::vector<entry_metadata> entries;
            auto reserved_entries =
                detail::reserve_metadata_vector(entries, record_count, wording.entry_metadata);
            if (!reserved_entries) {
                return reserved_entries.error();
            }
            // Keep the canonical-path set reservation after the entry-vector
            // reservation above so the two allocation diagnostics stay in their
            // established order.
            std::unordered_set<std::string> seen_canonical_paths;
            auto reserved_paths = detail::reserve_metadata_set(seen_canonical_paths, record_count,
                                                               wording.canonical_path_set);
            if (!reserved_paths) {
                return reserved_paths.error();
            }

            auto populated = populate(entries, seen_canonical_paths);
            if (!populated) {
                return populated.error();
            }

            std::sort(entries.begin(), entries.end(),
                      [](const entry_metadata& lhs, const entry_metadata& rhs) {
                          return lhs.path < rhs.path;
                      });
            return entries;
        });
}

detail::host_file_context ba2_gnrl_extraction_host_context() noexcept {
    return detail::host_file_context{"failed to open BA2 archive host path for extraction",
                                     "failed to inspect BA2 archive host path for extraction",
                                     "failed while reading BA2 archive payload",
                                     "BA2 archive host path changed while reading payload",
                                     "BA2 archive payload bytes"};
}

result<void> stream_gnrl_raw_payload(const detail::host_file_path& host_path,
                                     const entry_metadata& entry, payload_sink& sink) {
    if (entry.raw_size != entry.stored_size) {
        return error{error_code::format_error,
                     "BA2 GNRL raw payload size does not match stored size"};
    }

    auto observation =
        detail::host_file_observation::open(host_path, ba2_gnrl_extraction_host_context());
    if (!observation) {
        return observation.error();
    }
    return observation.value().stream(
        detail::observed_range{entry.payload_offset, entry.stored_size, "BA2 GNRL entry payload"},
        detail::payload_sink_consumer{sink, "BA2 GNRL entry payload"});
}

result<void> extract_gnrl_compressed_payload(const detail::host_file_path& host_path,
                                             const entry_metadata& entry, payload_sink& sink) {
    auto observation =
        detail::host_file_observation::open(host_path, ba2_gnrl_extraction_host_context());
    if (!observation) {
        return observation.error();
    }

    auto method = ba2_compressed_payload_method(ba2_subtype::gnrl, entry.compression);
    if (!method) {
        return method.error();
    }
    // Corrupt BA2 compressed payloads are malformed archive bytes, so preserve
    // the codec's stable format_error result instead of attempting partial
    // extraction.
    return detail::decompress_payload_exact_to_sink(
        method.value(), observation.value(),
        detail::observed_range{entry.payload_offset, entry.stored_size,
                               "BA2 GNRL compressed payload"},
        entry.raw_size, sink);
}

/// Extracts one BA2 GNRL entry by establishing a fresh Host File Observation on
/// the already-resolved host archive path into a caller-owned sink.
///
/// The entry's parsed compression metadata selects raw, deflate, or raw
/// LZ4-block handling; BA2 GNRL extraction deliberately never infers codec
/// behavior from names or extensions.
result<void> extract_gnrl_payload(const detail::host_file_path& host_path,
                                  const entry_metadata& entry, payload_sink& sink) {
    if (entry.has_embedded_name || entry.embedded_name_prefix_size != 0U) {
        return error{error_code::format_error,
                     "BA2 GNRL entries must not carry embedded-name prefixes"};
    }
    if (entry.compression == entry_compression::none) {
        return stream_gnrl_raw_payload(host_path, entry, sink);
    }
    return extract_gnrl_compressed_payload(host_path, entry, sink);
}

/// Decodes the fixed-width GNRL records from the already-bounded record table.
result<std::vector<gnrl_record>> read_gnrl_records(detail::binary_reader& reader,
                                                   std::uint32_t file_count) {
    std::vector<gnrl_record> records;
    auto reserved = detail::reserve_metadata_vector(records, file_count, "BA2 GNRL records");
    if (!reserved) {
        return reserved.error();
    }
    for (std::uint32_t index = 0; index < file_count; ++index) {
        const auto name_hash = reader.read_u32_le();
        auto extension_bytes = reader.read_bytes(4U);
        const auto directory_hash = reader.read_u32_le();
        const auto unknown = reader.read_u32_le();
        const auto offset = reader.read_u64_le();
        const auto packed_size = reader.read_u32_le();
        const auto size = reader.read_u32_le();
        const auto sentinel = reader.read_u32_le();
        if (!name_hash || !extension_bytes || !directory_hash || !unknown || !offset ||
            !packed_size || !size || !sentinel) {
            return error{error_code::format_error, "BA2 GNRL record table is truncated"};
        }
        if (sentinel.value() != ba2_record_sentinel) {
            return error{error_code::format_error, "BA2 GNRL record BAADF00D sentinel is invalid"};
        }
        std::array<std::byte, 4> extension{};
        std::copy(extension_bytes.value().begin(), extension_bytes.value().end(),
                  extension.begin());
        records.push_back(gnrl_record{
            ba2_stored_record_identity{name_hash.value(), directory_hash.value(), extension},
            unknown.value(), offset.value(), packed_size.value(), size.value()});
    }
    return records;
}

/// Validates GNRL record/name relationships and builds deterministic public entries.
///
/// Each record is named before its payload span is admitted, preserving GNRL's
/// interleaved per-record diagnostic precedence (ADR-0002).
result<std::vector<entry_metadata>> materialize_gnrl_entries(std::span<const gnrl_record> records,
                                                             std::span<const std::string> names,
                                                             const span_admission_bounds& bounds,
                                                             const ba2_profile& profile) {
    return build_sorted_entries(
        records.size(), gnrl_wording,
        [&](std::vector<entry_metadata>& entries,
            std::unordered_set<std::string>& seen_canonical_paths) -> result<void> {
            detail::payload_span_exclusivity accepted_payload_spans;
            for (std::size_t index = 0; index < records.size(); ++index) {
                auto named = name_record(names[index], records[index].identity,
                                         seen_canonical_paths, gnrl_wording);
                if (!named) {
                    return named.error();
                }

                const auto stored_size = records[index].packed_size != 0U
                                             ? records[index].packed_size
                                             : records[index].size;
                // The call stays here, interleaved with the record's other checks
                // (after its duplicate-path check, before the next record), because
                // which diagnostic an archive with several defects reports is
                // observable behavior.
                auto admitted = admit_payload_span(bounds, gnrl_wording, accepted_payload_spans,
                                                   records[index].offset, stored_size);
                if (!admitted) {
                    return admitted.error();
                }

                auto entry = entry_metadata{std::move(named.value().canonical_path),
                                            std::move(named.value().display_path),
                                            records[index].size,
                                            stored_size,
                                            records[index].offset,
                                            records[index].identity.name_hash,
                                            profile.stored_compression(records[index].packed_size),
                                            records[index].unknown,
                                            false,
                                            0U};
                // Assigned rather than appended positionally: the aggregate already
                // carries ten fields, and a future field inserted mid-struct would
                // silently shift a trailing positional initializer onto it.
                entry.record_identity_mismatch = named.value().record_identity_mismatch;
                entries.push_back(std::move(entry));
            }
            return {};
        });
}

/// Materializes checked BA2 GNRL records, count-delimited names, and public metadata.
result<opened_ba2_archive> open_gnrl_archive(const detail::host_file_observation& observation,
                                             const archive_header& header) {
    std::size_t records_size = 0U;
    if (!multiply_fits(header.file_count, ba2_gnrl_record_size, records_size)) {
        return error{error_code::format_error, "BA2 GNRL record table is too large"};
    }
    std::uint64_t records_end = 0U;
    if (!add_fits_u64(static_cast<std::uint64_t>(header.profile.header_size()),
                      static_cast<std::uint64_t>(records_size), records_end) ||
        header.filename_table_offset < records_end) {
        return error{error_code::format_error,
                     "BA2 GNRL FileTableOffset is outside the metadata span"};
    }

    auto record_bytes = observation.read(detail::observed_range{
        header.profile.header_size(), records_size, "BA2 GNRL record table"});
    if (!record_bytes) {
        return record_bytes.error();
    }
    detail::binary_reader record_reader{record_bytes.value()};
    auto records = read_gnrl_records(record_reader, header.file_count);
    if (!records) {
        return records.error();
    }

    // The writer-required BA2 layout can place payload bytes before the final
    // filename table, so the observation reads exactly file_count
    // length-prefixed names from FileTableOffset instead of deriving a table
    // size from the first payload offset. This preserves bounded open behavior
    // for both sparse payloads and end tables.
    auto filenames = read_filename_table(observation, header, gnrl_wording);
    if (!filenames) {
        return filenames.error();
    }

    const span_admission_bounds bounds{observation.size(), records_end, filenames.value().offset,
                                       filenames.value().end};
    auto entries =
        materialize_gnrl_entries(records.value(), filenames.value().names, bounds, header.profile);
    if (!entries) {
        return entries.error();
    }

    return opened_ba2_archive{materialize_archive_metadata(header), std::move(entries).value(),
                              extract_gnrl_payload};
}

detail::host_file_context ba2_dx10_extraction_host_context() noexcept {
    return detail::host_file_context{
        "failed to open BA2 archive host path for DX10 extraction",
        "failed to inspect BA2 archive host path for DX10 extraction",
        "failed while reading BA2 DX10 chunk payload",
        "BA2 archive host path changed while reading DX10 chunk payload", "BA2 DX10 payload bytes"};
}

result<void> stream_dx10_raw_chunk(const detail::host_file_observation& observation,
                                   const texture_chunk_metadata& chunk, payload_sink& sink) {
    if (chunk.raw_size != chunk.stored_size) {
        return error{error_code::format_error,
                     "BA2 DX10 raw chunk size does not match stored size"};
    }
    return observation.stream(
        detail::observed_range{chunk.payload_offset, chunk.stored_size, "BA2 DX10 chunk payload"},
        detail::payload_sink_consumer{sink, "BA2 DX10 chunk payload"});
}

result<void> extract_dx10_compressed_chunk(const detail::host_file_observation& observation,
                                           const texture_chunk_metadata& chunk,
                                           payload_sink& sink) {
    auto method = ba2_compressed_payload_method(ba2_subtype::dx10, chunk.compression);
    if (!method) {
        return method.error();
    }
    // D-32: every compressed texture chunk must decode to exactly the
    // parser-declared raw size.
    return detail::decompress_payload_exact_to_sink(
        method.value(), observation,
        detail::observed_range{chunk.payload_offset, chunk.stored_size,
                               "BA2 DX10 compressed chunk"},
        chunk.raw_size, sink);
}

/// Extracts one BA2 DX10 entry as a reconstructed DDS byte stream by
/// establishing a fresh Host File Observation on the already-resolved host
/// archive path.
///
/// DDS extraction writes the reconstructed DXT10 header first, then each
/// decoded texture chunk in parser-validated DDS order. Chunk codec routing
/// comes only from parsed texture metadata and exact decoded-size validation is
/// applied to every compressed chunk.
result<void> extract_dx10_payload(const detail::host_file_path& host_path,
                                  const entry_metadata& entry, payload_sink& sink) {
    if (!entry.texture.has_value()) {
        return error{error_code::format_error, "BA2 DX10 extraction requires texture metadata"};
    }
    if (entry.has_embedded_name || entry.embedded_name_prefix_size != 0U) {
        return error{error_code::format_error,
                     "BA2 DX10 entries must not carry embedded-name prefixes"};
    }

    texture::dds_texture_layout layout{entry.texture->width,      entry.texture->height,
                                       entry.texture->mip_count,  entry.texture->dxgi_format,
                                       entry.texture->array_size, entry.texture->is_cubemap};
    auto header = texture::build_dds_dxt10_header(layout);
    if (!header) {
        return header.error();
    }

    // D-13/D-30: write the reconstructed DDS header first and keep later work
    // bounded to one chunk.
    auto wrote_header = detail::write_payload_exact(sink, header.value(), "BA2 DX10 DDS header");
    if (!wrote_header) {
        return wrote_header.error();
    }

    auto observation =
        detail::host_file_observation::open(host_path, ba2_dx10_extraction_host_context());
    if (!observation) {
        return observation.error();
    }

    // D-12: DirectXTex validation is intentionally not called here; tests
    // validate returned DDS bytes. D-15: entry.texture->chunks is already ordered
    // by the parser's logical_texture_segment/ source_chunk_index mapping, so
    // extraction reads parser-validated source chunks instead of raw order. D-31:
    // chunk compression comes from parsed metadata, never the texture's archive
    // path or extension.
    for (const auto& chunk : entry.texture->chunks) {
        if (chunk.compression == entry_compression::none) {
            auto streamed = stream_dx10_raw_chunk(observation.value(), chunk, sink);
            if (!streamed) {
                return streamed.error();
            }
            continue;
        }
        auto extracted = extract_dx10_compressed_chunk(observation.value(), chunk, sink);
        if (!extracted) {
            return extracted.error();
        }
    }
    return {};
}

/// Reads the variable-width BA2 DX10 texture record and chunk tables without
/// materializing public entries.
///
/// The table is walked record by record from `table_offset` because each record
/// declares its own chunk count, so the table width is only knowable by parsing
/// it. Reads never cross `observation.size()`, and only one record's bytes are
/// held at a time, which keeps opening a multi-gigabyte archive bounded.
///
/// `table_end` receives the archive-absolute byte after the last chunk record.
/// It is the reader's own record-table extent rather than something derived from
/// FileTableOffset, so the caller can validate archives whose filename table
/// follows the payload area — the layout BSArchPro and Bethesda actually write.
result<std::vector<dx10_record>> read_dx10_records(const detail::host_file_observation& observation,
                                                   std::uint64_t table_offset,
                                                   std::uint32_t file_count,
                                                   std::uint64_t& table_end) {
    const auto archive_size = observation.size();
    std::vector<dx10_record> records;
    auto reserved = detail::reserve_metadata_vector(records, file_count, "BA2 DX10 records");
    if (!reserved) {
        return reserved.error();
    }
    constexpr std::size_t max_chunk_table_bytes =
        static_cast<std::size_t>(std::numeric_limits<std::uint8_t>::max()) *
        ba2_dx10_chunk_header_size;
    std::array<std::byte, ba2_dx10_record_size> fixed_bytes{};
    std::array<std::byte, max_chunk_table_bytes> chunk_buffer{};
    std::uint64_t aggregate_chunk_count = 0;
    std::uint64_t cursor = table_offset;
    for (std::uint32_t index = 0; index < file_count; ++index) {
        if (!detail::span_fits_u64(cursor, ba2_dx10_record_size, archive_size)) {
            return error{error_code::format_error, "BA2 DX10 record table is truncated"};
        }
        auto fixed_read = observation.read_into(cursor, fixed_bytes, "BA2 DX10 record");
        if (!fixed_read) {
            return fixed_read.error();
        }
        detail::binary_reader reader{fixed_bytes};

        const auto name_hash = reader.read_u32_le();
        const auto extension_bytes = reader.read_bytes(4U);
        const auto directory_hash = reader.read_u32_le();
        const auto unknown_tex = reader.read_u8();
        const auto chunk_count = reader.read_u8();
        const auto chunk_header_size = reader.read_u16_le();
        const auto height = reader.read_u16_le();
        const auto width = reader.read_u16_le();
        const auto num_mips = reader.read_u8();
        const auto dxgi_format = reader.read_u8();
        const auto cube_maps_raw = reader.read_u16_le();
        if (!name_hash || !extension_bytes || !directory_hash || !unknown_tex || !chunk_count ||
            !chunk_header_size || !height || !width || !num_mips || !dxgi_format ||
            !cube_maps_raw) {
            return error{error_code::format_error, "BA2 DX10 record table is truncated"};
        }
        if (chunk_count.value() == 0U) {
            return error{error_code::format_error, "BA2 DX10 record has no texture chunks"};
        }
        // TES5Edit writes and reads a fixed 24-byte DX10 chunk header. Phase 6
        // rejects other widths so parser position cannot drift into payload or
        // filename bytes.
        if (chunk_header_size.value() != ba2_dx10_chunk_header_size) {
            return error{error_code::format_error, "BA2 DX10 chunk_header_size is unsupported"};
        }
        std::uint64_t next_aggregate_chunk_count = 0;
        if (!add_fits_u64(aggregate_chunk_count, chunk_count.value(), next_aggregate_chunk_count) ||
            next_aggregate_chunk_count > detail::metadata_dx10_chunk_count_limit) {
            return error{error_code::format_error,
                         "BA2 DX10 aggregate texture chunk count exceeds libbsa "
                         "metadata limit"};
        }
        aggregate_chunk_count = next_aggregate_chunk_count;
        cursor += ba2_dx10_record_size;

        // chunk_header_size was just proven to equal the fixed 24-byte layout, so
        // the chunk table width cannot drift even though it is attacker-supplied.
        const auto chunk_bytes_size =
            static_cast<std::uint64_t>(chunk_count.value()) * ba2_dx10_chunk_header_size;
        if (!detail::span_fits_u64(cursor, chunk_bytes_size, archive_size)) {
            return error{error_code::format_error, "BA2 DX10 chunk table is truncated"};
        }
        const auto chunk_span =
            std::span<std::byte>{chunk_buffer.data(), static_cast<std::size_t>(chunk_bytes_size)};
        auto chunk_read = observation.read_into(cursor, chunk_span, "BA2 DX10 chunk table");
        if (!chunk_read) {
            return chunk_read.error();
        }
        detail::binary_reader chunk_reader{chunk_span};
        cursor += chunk_bytes_size;

        std::array<std::byte, 4> extension{};
        std::copy(extension_bytes.value().begin(), extension_bytes.value().end(),
                  extension.begin());
        dx10_record record{
            ba2_stored_record_identity{name_hash.value(), directory_hash.value(), extension},
            unknown_tex.value(),
            height.value(),
            width.value(),
            num_mips.value(),
            dxgi_format.value(),
            cube_maps_raw.value(),
            {}};
        auto reserved_chunks = detail::reserve_metadata_vector(record.chunks, chunk_count.value(),
                                                               "BA2 DX10 chunk records");
        if (!reserved_chunks) {
            return reserved_chunks.error();
        }
        for (std::uint8_t chunk_index = 0; chunk_index < chunk_count.value(); ++chunk_index) {
            const auto offset = chunk_reader.read_u64_le();
            const auto packed_size = chunk_reader.read_u32_le();
            const auto raw_size = chunk_reader.read_u32_le();
            const auto start_mip = chunk_reader.read_u16_le();
            const auto end_mip = chunk_reader.read_u16_le();
            const auto sentinel = chunk_reader.read_u32_le();
            if (!offset || !packed_size || !raw_size || !start_mip || !end_mip || !sentinel) {
                return error{error_code::format_error, "BA2 DX10 chunk table is truncated"};
            }
            if (sentinel.value() != ba2_record_sentinel) {
                return error{error_code::format_error,
                             "BA2 DX10 chunk BAADF00D sentinel is invalid"};
            }
            record.chunks.push_back(dx10_chunk_record{offset.value(), packed_size.value(),
                                                      raw_size.value(), start_mip.value(),
                                                      end_mip.value()});
        }
        records.push_back(std::move(record));
    }
    table_end = cursor;
    return records;
}

/// Validates every stored DX10 chunk span against the archive and its metadata areas.
///
/// DX10 physical order is not fixed by the format: BSArchPro writes the filename
/// table after all payloads, while earlier libbsa releases wrote it before them.
/// Both are accepted, so instead of requiring an order this checks the two
/// properties that order was standing in for — payload bytes never reach into
/// the header/record prefix, and never into the filename table.
///
/// Payload Span Exclusivity is enforced through the shared collection rather
/// than a per-chunk scan over every accepted span, so a DX10 archive opens in
/// O(n log n) in total chunk count instead of quadratically (ADR-0002). Unlike
/// the sibling families, this pass has no enclosing entry-materialization guard,
/// so it owns its own allocation boundary: constructing or growing the local
/// node-based collection translates `std::bad_alloc` into the established
/// `"BA2 DX10 stored chunk spans"` wording, and releases the set before entry
/// materialization begins.
result<void> validate_dx10_chunk_payload_spans(std::span<const dx10_record> records,
                                               const span_admission_bounds& bounds) {
    return guard_metadata_allocation("BA2 DX10 stored chunk spans", [&]() -> result<void> {
        detail::payload_span_exclusivity accepted_payload_spans;
        for (const auto& record : records) {
            for (const auto& chunk : record.chunks) {
                const auto stored_size = static_cast<std::uint64_t>(
                    chunk.packed_size != 0U ? chunk.packed_size : chunk.raw_size);
                if (stored_size == 0U || chunk.raw_size == 0U) {
                    return error{error_code::format_error, "BA2 DX10 chunk sizes are inconsistent"};
                }
                // The call stays here, after the chunk size consistency check and
                // inside the same per-chunk loop, ahead of any record naming,
                // because which diagnostic a multi-defect archive reports is
                // observable behavior. Admission's empty-span path never runs for
                // DX10: the consistency check above has already rejected every
                // empty stored span.
                auto admitted = admit_payload_span(bounds, dx10_wording, accepted_payload_spans,
                                                   chunk.offset, stored_size);
                if (!admitted) {
                    return admitted.error();
                }
            }
        }
        return {};
    });
}

std::uint32_t inferred_array_size(const dx10_record& record) noexcept {
    // TES5Edit treats CubeMaps == 2049 as the cubemap signal. Preserve
    // cube_maps_raw separately so future compatibility work can revisit broader
    // Bethesda-specific flag meanings without data loss.
    std::uint32_t slices = 0;
    for (const auto& chunk : record.chunks) {
        if (chunk.start_mip == 0U) {
            ++slices;
        }
    }
    if (record.cube_maps_raw == ba2_dx10_cubemap_raw) {
        // BA2 stores one start-mip sequence per cubemap face, so logical cube-array
        // count is face groups divided by the six DDS cubemap faces rather than a
        // value encoded in CubeMaps.
        return std::max(1U, slices / 6U);
    }
    return std::max(1U, slices);
}

result<std::vector<texture_chunk_metadata>> public_chunks_for(const dx10_record& record,
                                                              const ba2_profile& profile) {
    return guard_metadata_allocation(
        "BA2 DX10 public texture chunks", [&]() -> result<std::vector<texture_chunk_metadata>> {
            std::vector<texture_chunk_metadata> archive_chunks;
            auto reserved_archive_chunks = detail::reserve_metadata_vector(
                archive_chunks, record.chunks.size(), "BA2 DX10 public texture chunks");
            if (!reserved_archive_chunks) {
                return reserved_archive_chunks.error();
            }
            for (const auto& chunk : record.chunks) {
                const auto compression = profile.stored_compression(chunk.packed_size);
                archive_chunks.push_back(texture_chunk_metadata{
                    chunk.offset, chunk.packed_size == 0U ? chunk.raw_size : chunk.packed_size,
                    chunk.raw_size, chunk.start_mip, chunk.end_mip, compression});
            }

            texture::dds_texture_layout layout{record.width,
                                               record.height,
                                               record.num_mips,
                                               record.dxgi_format,
                                               inferred_array_size(record),
                                               record.cube_maps_raw == ba2_dx10_cubemap_raw};
            // Target-specific Fallout 4 vs Starfield DX10 texture format gating is
            // intentionally writer-only (matching TES4 BSA Profile); BA2 Archive
            // Opening stays permissive and accepts any format `dds_layout` can
            // reconstruct.
            auto ordered_segments = texture::validate_and_order_chunks(layout, archive_chunks);
            if (!ordered_segments) {
                return ordered_segments.error();
            }

            std::vector<texture_chunk_metadata> ordered_chunks;
            auto reserved_ordered_chunks = detail::reserve_metadata_vector(
                ordered_chunks, ordered_segments.value().size(), "BA2 DX10 ordered texture chunks");
            if (!reserved_ordered_chunks) {
                return reserved_ordered_chunks.error();
            }
            for (const auto& logical_texture_segment : ordered_segments.value()) {
                ordered_chunks.push_back(
                    archive_chunks.at(logical_texture_segment.source_chunk_index));
            }
            return ordered_chunks;
        });
}

/// Names every DX10 record and builds deterministic public texture entries.
///
/// Runs only after `validate_dx10_chunk_payload_spans` has admitted every chunk
/// span, so a partial overlap is reported ahead of a duplicate canonical path
/// (ADR-0002).
result<std::vector<entry_metadata>> materialize_dx10_entries(std::span<const dx10_record> records,
                                                             std::span<const std::string> names,
                                                             const ba2_profile& profile) {
    return build_sorted_entries(
        records.size(), dx10_wording,
        [&](std::vector<entry_metadata>& entries,
            std::unordered_set<std::string>& seen_canonical_paths) -> result<void> {
            for (std::size_t index = 0; index < records.size(); ++index) {
                auto named = name_record(names[index], records[index].identity,
                                         seen_canonical_paths, dx10_wording);
                if (!named) {
                    return named.error();
                }

                auto chunks = public_chunks_for(records[index], profile);
                if (!chunks) {
                    return chunks.error();
                }

                std::uint64_t raw_payload_size = 0;
                std::uint64_t stored_payload_size = 0;
                bool has_compressed_chunk = false;
                std::uint64_t payload_offset = std::numeric_limits<std::uint64_t>::max();
                for (const auto& chunk : chunks.value()) {
                    // Current BA2 DX10 record fields bound these totals below UInt64 max,
                    // but keep the public metadata boundary checked so future chunk-size
                    // widening cannot expose wrapped sizes.
                    if (!add_fits_u64(raw_payload_size, chunk.raw_size, raw_payload_size)) {
                        return error{error_code::format_error,
                                     "BA2 DX10 raw payload aggregate size overflows"};
                    }
                    if (!add_fits_u64(stored_payload_size, chunk.stored_size,
                                      stored_payload_size)) {
                        return error{error_code::format_error,
                                     "BA2 DX10 stored payload aggregate size overflows"};
                    }
                    payload_offset = std::min(payload_offset, chunk.payload_offset);
                    has_compressed_chunk =
                        has_compressed_chunk || chunk.compression != entry_compression::none;
                }

                std::uint64_t entry_raw_size = 0;
                if (!add_fits_u64(reconstructed_dds_header_size, raw_payload_size,
                                  entry_raw_size)) {
                    return error{error_code::format_error,
                                 "BA2 DX10 reconstructed DDS size overflows"};
                }

                const auto array_size = inferred_array_size(records[index]);
                const auto is_cubemap = records[index].cube_maps_raw == ba2_dx10_cubemap_raw;
                texture_metadata texture{records[index].width,
                                         records[index].height,
                                         records[index].num_mips,
                                         records[index].dxgi_format,
                                         array_size,
                                         is_cubemap,
                                         records[index].unknown_tex,
                                         records[index].cube_maps_raw,
                                         std::move(chunks.value())};

                auto entry = entry_metadata{
                    std::move(named.value().canonical_path),
                    std::move(named.value().display_path),
                    entry_raw_size,
                    stored_payload_size,
                    payload_offset,
                    records[index].identity.name_hash,
                    has_compressed_chunk ? profile.default_compression() : entry_compression::none,
                    records[index].unknown_tex,
                    false,
                    0U,
                    std::move(texture)};
                // Assigned rather than appended positionally; see the matching note
                // in `materialize_gnrl_entries`.
                entry.record_identity_mismatch = named.value().record_identity_mismatch;
                entries.push_back(std::move(entry));
            }
            return {};
        });
}

/// Materializes checked BA2 DX10 records, chunks, count-delimited names, and metadata.
result<opened_ba2_archive> open_dx10_archive(const detail::host_file_observation& observation,
                                             const archive_header& header) {
    // DX10 records are variable width, so the record table has to be measured by
    // parsing rather than derived from FileTableOffset. Deriving it was what made
    // the reference layout unreadable: with the filename table written after the
    // payloads, FileTableOffset - HeaderSize spans the whole payload area.
    std::uint64_t records_end = 0U;
    auto records = read_dx10_records(observation, header.profile.header_size(), header.file_count,
                                     records_end);
    if (!records) {
        return records.error();
    }

    if (header.filename_table_offset < records_end) {
        return error{error_code::format_error,
                     "BA2 DX10 FileTableOffset is inside the texture record table"};
    }

    // BSArchPro writes the DX10 filename table after every payload, so the table
    // is bounded by the archive rather than by the first payload offset. It is
    // count-delimited, so padding after the last encoded name is never read.
    auto filenames = read_filename_table(observation, header, dx10_wording);
    if (!filenames) {
        return filenames.error();
    }

    const span_admission_bounds bounds{observation.size(), records_end, filenames.value().offset,
                                       filenames.value().end};
    auto validated_spans = validate_dx10_chunk_payload_spans(records.value(), bounds);
    if (!validated_spans) {
        return validated_spans.error();
    }

    auto entries =
        materialize_dx10_entries(records.value(), filenames.value().names, header.profile);
    if (!entries) {
        return entries.error();
    }

    return opened_ba2_archive{materialize_archive_metadata(header), std::move(entries).value(),
                              extract_dx10_payload};
}

}  // namespace

result<opened_ba2_archive> open_ba2_archive(detail::host_file_observation observation) {
    auto header = read_authoritative_header(observation);
    if (!header) {
        return header.error();
    }

    if (header.value().profile.is_dx10()) {
        return open_dx10_archive(observation, header.value());
    }

    return open_gnrl_archive(observation, header.value());
}

}  // namespace libbsa::formats::ba2

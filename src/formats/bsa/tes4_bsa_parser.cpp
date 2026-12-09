#include "formats/bsa/tes4_bsa_parser.hpp"

#include "formats/bsa/tes4_bsa_constants.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/archive_path.hpp>
#include <detail/bethesda_hash.hpp>
#include <detail/binary_io.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_span_exclusivity.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace libbsa::formats::bsa {
namespace {

using detail::add_fits;
using detail::archive_string_from_bytes;
using detail::multiply_fits;
using detail::normalize_display_separators;
using detail::span_fits;

// A folder-name block entry is a bzstring behind a one-byte length prefix, and
// read_bsa_name rejects a zero length, so the smallest legal entry is the prefix
// plus a lone terminator.
inline constexpr std::size_t minimum_folder_name_block_entry_size = 2U;

/// Checked TES4-family BSA fixed header fields.
struct header_fields {
    std::uint32_t version;
    std::uint32_t folder_offset;
    std::uint32_t archive_flags;
    std::uint32_t folder_count;
    std::uint32_t file_count;
    std::uint32_t total_folder_name_length;
    std::uint32_t total_file_name_length;
    std::uint32_t file_flags;
};

/// Raw TES4 folder table record before public path materialization.
struct folder_record {
    std::uint64_t hash;
    std::uint32_t file_count;
    std::uint64_t offset;
};

/// Raw TES4 file table record before payload descriptor and path
/// materialization.
struct file_record {
    std::uint64_t hash;
    std::uint32_t size_flags;
    std::uint32_t offset;
};

/// Raw TES4 folder block containing stored folder spelling and file records
/// only.
struct folder_block {
    std::string name;
    std::vector<file_record> files;
};

/// Folder blocks plus whether the header's folder-name total agreed with them.
struct parsed_folder_blocks {
    std::vector<folder_block> blocks;

    /// True when TotalFolderNameLength disagrees with the bzstring bytes the
    /// walk actually consumed. Nothing in parsing depends on the header value,
    /// so this is a pure cross-check surfaced as a public compatibility warning.
    bool folder_name_length_mismatch{false};
};

/// File-name table parse result plus whether the declared table outran its
/// names.
struct parsed_file_name_table {
    std::vector<std::string> names;

    /// True when bytes remain between the last parsed name and the end of the
    /// declared table. Retail archives pad with NULs there, but the surplus is
    /// never inspected -- see `read_file_names`. Only the fact is kept, not the
    /// surplus byte count: nothing consumes the count, and `validation_report`
    /// deliberately exposes no parser offsets.
    bool has_trailing_bytes{false};
};

/// Private TES4 payload facts derived from a raw file record before public
/// entry materialization.
struct payload_descriptor {
    std::uint64_t payload_offset;
    std::uint32_t stored_size;
    std::uint32_t embedded_prefix_size;
    std::uint32_t raw_size;
    entry_compression compression;
};

result<void> skip_checked(detail::binary_reader& reader, std::size_t count) {
    auto skipped = reader.skip(count);
    if (!skipped) {
        return error{error_code::format_error, "TES4 BSA table is truncated"};
    }
    return {};
}

result<header_fields> read_header(detail::binary_reader& reader) {
    const auto magic = reader.read_u32_le();
    if (!magic) {
        return magic.error();
    }
    if (magic.value() != tes4_bsa_magic) {
        return error{error_code::unsupported, "TES4 BSA magic is not supported"};
    }

    const auto version = reader.read_u32_le();
    const auto folder_offset = reader.read_u32_le();
    const auto archive_flags = reader.read_u32_le();
    const auto folder_count = reader.read_u32_le();
    const auto file_count = reader.read_u32_le();
    const auto total_folder_name_length = reader.read_u32_le();
    const auto total_file_name_length = reader.read_u32_le();
    const auto file_flags = reader.read_u32_le();
    if (!version || !folder_offset || !archive_flags || !folder_count || !file_count ||
        !total_folder_name_length || !total_file_name_length || !file_flags) {
        return error{error_code::format_error, "TES4 BSA fixed header is truncated"};
    }

    return header_fields{version.value(),
                         folder_offset.value(),
                         archive_flags.value(),
                         folder_count.value(),
                         file_count.value(),
                         total_folder_name_length.value(),
                         total_file_name_length.value(),
                         file_flags.value()};
}

result<std::string> read_bsa_name(detail::binary_reader& reader, std::uint8_t encoded_size,
                                  std::string_view table_name) {
    if (encoded_size == 0U) {
        return error{error_code::unsupported,
                     std::string{"TES4 BSA "} + std::string{table_name} + " is missing"};
    }
    const auto bytes = reader.read_bytes(encoded_size);
    if (!bytes) {
        return error{error_code::format_error,
                     std::string{"TES4 BSA "} + std::string{table_name} + " table is truncated"};
    }
    if (bytes.value().empty() || bytes.value().back() != std::byte{0}) {
        return error{error_code::unsupported, std::string{"TES4 BSA "} + std::string{table_name} +
                                                  " is not null-terminated"};
    }
    const auto description = std::string{"TES4 BSA "} + std::string{table_name};
    return archive_string_from_bytes(bytes.value().first(bytes.value().size() - 1U), description);
}

result<void> validate_folder_file_counts(const header_fields& header,
                                         std::span<const folder_record> folders) {
    std::size_t file_records_seen = 0;
    const auto expected_records = static_cast<std::size_t>(header.file_count);
    for (const auto& folder : folders) {
        if (folder.file_count > expected_records - file_records_seen) {
            return error{error_code::format_error,
                         "TES4 BSA folder file counts exceed header file count"};
        }
        file_records_seen += folder.file_count;
    }
    if (file_records_seen != expected_records) {
        return error{error_code::format_error,
                     "TES4 BSA folder file counts do not match header file count"};
    }
    return {};
}

result<std::vector<folder_record>> read_folder_records(detail::binary_reader& reader,
                                                       const header_fields& header,
                                                       const tes4_bsa_profile& profile) {
    std::vector<folder_record> records;
    auto reserved =
        detail::reserve_metadata_vector(records, header.folder_count, "TES4 BSA folder records");
    if (!reserved) {
        return reserved.error();
    }
    for (std::uint32_t index = 0; index < header.folder_count; ++index) {
        const auto hash = reader.read_u64_le();
        const auto file_count = reader.read_u32_le();
        if (!hash || !file_count) {
            return error{error_code::format_error, "TES4 BSA folder record table is truncated"};
        }
        auto file_count_limit = detail::validate_metadata_count(
            file_count.value(), detail::metadata_entry_count_limit, "TES4 BSA folder file count");
        if (!file_count_limit) {
            return file_count_limit.error();
        }

        std::uint64_t offset = 0;
        if (profile.folder_record_shape() == tes4_folder_record_shape::sse_64_bit_offset) {
            const auto unknown = reader.read_u32_le();
            const auto wide_offset = reader.read_u64_le();
            if (!unknown || !wide_offset) {
                return error{error_code::format_error, "TES4 BSA SSE folder record is truncated"};
            }
            offset = wide_offset.value();
        } else {
            const auto narrow_offset = reader.read_u32_le();
            if (!narrow_offset) {
                return error{error_code::format_error,
                             "TES4 BSA folder record offset is truncated"};
            }
            offset = narrow_offset.value();
        }

        records.push_back(folder_record{hash.value(), file_count.value(), offset});
    }
    return records;
}

result<void> validate_tables(detail::binary_reader& reader, const header_fields& header,
                             std::span<const folder_record> folders, std::size_t archive_size) {
    std::size_t file_records_seen = 0;
    for (const auto& folder : folders) {
        if (folder.offset > archive_size) {
            return error{error_code::format_error,
                         "TES4 BSA folder block offset is outside the archive"};
        }
        // TES4 folder offsets are stored biased by TotalFileNameLength:
        // wbBSArchive.pas:1483-1498 seeds fDataOffset with the folder-record span,
        // then does `Inc(fDataOffset, fHeaderTES4.FileNamesLength)` under the
        // comment "Offsets are stored including this value" before assigning each
        // folder's Offset. Reading the field as a plain archive offset overshoots
        // by the whole file-name block. The reference never navigates by it -- it
        // reads folder names, file records, and file names sequentially from
        // FoldersOffset (wbBSArchive.pas:1209-1237) -- and neither does this
        // parser, so the field is only ever a cross-check. Stale but in-range
        // offsets must still fail before entry metadata is materialized.
        if (folder.offset !=
            static_cast<std::uint64_t>(reader.position()) + header.total_file_name_length) {
            return error{error_code::format_error,
                         "TES4 BSA folder block offset does not match parsed table layout"};
        }
        const auto name_size = reader.read_u8();
        if (!name_size) {
            return error{error_code::format_error, "TES4 BSA folder name table is truncated"};
        }
        auto skipped_name = skip_checked(reader, name_size.value());
        if (!skipped_name) {
            return skipped_name.error();
        }
        std::size_t file_record_bytes = 0;
        if (!multiply_fits(folder.file_count, tes4_bsa_file_record_size, file_record_bytes)) {
            return error{error_code::format_error, "TES4 BSA file record table is too large"};
        }
        auto skipped_records = skip_checked(reader, file_record_bytes);
        if (!skipped_records) {
            return skipped_records.error();
        }
        file_records_seen += folder.file_count;
    }

    if (file_records_seen != header.file_count) {
        return error{error_code::format_error,
                     "TES4 BSA folder file counts do not match header file count"};
    }

    const auto file_names_start = reader.position();
    if (!span_fits(file_names_start, header.total_file_name_length, archive_size)) {
        return error{error_code::format_error,
                     "TES4 BSA file name table extends beyond archive bytes"};
    }
    auto skipped_names = skip_checked(reader, header.total_file_name_length);
    if (!skipped_names) {
        return skipped_names.error();
    }

    return {};
}

/// Walks the folder-name and file-record blocks, materializing folder names and
/// file records in archive order.
///
/// `reader` must be positioned at the first folder block, immediately past the
/// folder record table. Each block is located by walking, exactly as
/// `TwbBSArchive.LoadFromFile` does (`wbBSArchive.pas:1224-1232`); no header
/// total is used to find anything. Folder hashes and per-folder file counts are
/// still enforced against the folder records, because a disagreement there makes
/// an entry unreachable by game-style lookup. The declared folder-name total is
/// only compared, and the result is reported on `parsed_folder_blocks` rather
/// than failing the archive.
result<parsed_folder_blocks> read_folder_blocks(detail::binary_reader& reader,
                                                const header_fields& header,
                                                std::span<const folder_record> folders) {
    std::vector<folder_block> blocks;
    auto reserved_blocks =
        detail::reserve_metadata_vector(blocks, folders.size(), "TES4 BSA folder blocks");
    if (!reserved_blocks) {
        return reserved_blocks.error();
    }
    std::size_t file_records_seen = 0;
    std::size_t folder_name_bytes_seen = 0;
    for (const auto& folder : folders) {
        // TES5Edit-compatible folder offsets include the later file-name table
        // length, even though this parser consumes folder blocks sequentially from
        // the stream.
        if (folder.offset !=
            static_cast<std::uint64_t>(reader.position()) + header.total_file_name_length) {
            return error{error_code::format_error,
                         "TES4 BSA folder block offset does not match parsed table layout"};
        }

        const auto name_size = reader.read_u8();
        if (!name_size) {
            return error{error_code::format_error, "TES4 BSA folder name table is truncated"};
        }

        auto folder_name = read_bsa_name(reader, name_size.value(), "folder name");
        if (!folder_name) {
            return folder_name.error();
        }
        // TES4 folder lookup reaches the stored folder hash before any per-file
        // hash, so a mismatched folder record cannot resolve through game-style
        // lookup.
        if (folder.hash != detail::hash_tes4(folder_name.value(), {})) {
            return error{error_code::format_error,
                         "TES4 BSA folder record hash does not match folder name table"};
        }
        // TotalFolderNameLength counts the bzstring bytes only -- the name plus
        // its null terminator -- and excludes the one-byte length prefix.
        // wbBSArchive.pas:1469 says so outright when writing the header
        // ("+ terminator only, length prefix is not counted"). Accumulated purely
        // to cross-check the header afterwards; the walk above is what actually
        // locates every block.
        folder_name_bytes_seen += name_size.value();

        std::vector<file_record> file_records;
        auto reserved_files = detail::reserve_metadata_vector(file_records, folder.file_count,
                                                              "TES4 BSA file records");
        if (!reserved_files) {
            return reserved_files.error();
        }
        for (std::uint32_t index = 0; index < folder.file_count; ++index) {
            const auto hash = reader.read_u64_le();
            const auto size_flags = reader.read_u32_le();
            const auto offset = reader.read_u32_le();
            if (!hash || !size_flags || !offset) {
                return error{error_code::format_error, "TES4 BSA file record table is truncated"};
            }
            file_records.push_back(file_record{hash.value(), size_flags.value(), offset.value()});
        }
        file_records_seen += folder.file_count;
        blocks.push_back(folder_block{std::move(folder_name.value()), std::move(file_records)});
    }

    if (file_records_seen != header.file_count) {
        return error{error_code::format_error,
                     "TES4 BSA folder file counts do not match header file count"};
    }
    // A disagreement here is reported, not fatal. Nothing in this parser navigates
    // by TotalFolderNameLength any more -- folder blocks are located by walking,
    // exactly as the reference does -- so a wrong value costs the archive nothing.
    return parsed_folder_blocks{std::move(blocks),
                                folder_name_bytes_seen != header.total_folder_name_length};
}

/// Reads exactly `file_count` NUL-terminated names from the declared file-name
/// table and reports any declared bytes the names did not consume.
///
/// The reference reads names with `file_count` sequential `ReadStringTerm` calls
/// and never compares the resulting stream position against
/// `TotalFileNameLength` (`wbBSArchive.pas:1235-1237`), so surplus table bytes
/// are invisible to it. Retail `Fallout - Voices1.bsa` declares 105 bytes more
/// than its 105,517 names consume, all of them NUL. Requiring exact consumption
/// rejected that archive outright (issue #45); the surplus is now reported as a
/// compatibility warning instead. The surplus bytes are never inspected -- the
/// loop stops after `file_count` names, so their value is irrelevant, and the
/// reference does not look at them either. Names that run past the declared table
/// stay a hard error, because then the archive genuinely cannot be listed.
result<parsed_file_name_table> read_file_names(detail::binary_reader& reader,
                                               std::uint32_t file_count,
                                               std::uint32_t total_file_name_length) {
    auto table_bytes = reader.read_bytes(total_file_name_length);
    if (!table_bytes) {
        return error{error_code::format_error, "TES4 BSA file name table is truncated"};
    }

    detail::binary_reader name_reader{table_bytes.value()};
    std::vector<std::string> names;
    auto reserved_names =
        detail::reserve_metadata_vector(names, file_count, "TES4 BSA file name table entries");
    if (!reserved_names) {
        return reserved_names.error();
    }
    while (names.size() < file_count) {
        const auto name_start = name_reader.position();
        bool terminated = false;
        while (name_reader.position() < table_bytes.value().size()) {
            const auto ch = name_reader.read_u8();
            if (!ch) {
                return error{error_code::format_error, "TES4 BSA file name table is truncated"};
            }
            if (ch.value() == 0U) {
                terminated = true;
                break;
            }
        }
        const auto name_end = terminated ? name_reader.position() - 1U : name_reader.position();
        if (!terminated || name_end == name_start) {
            return error{error_code::unsupported, "TES4 BSA file name table lacks usable names"};
        }
        auto name = archive_string_from_bytes(
            table_bytes.value().subspan(name_start, name_end - name_start),
            "TES4 BSA file name table entry");
        if (!name) {
            return name.error();
        }
        names.push_back(std::move(name.value()));
    }
    return parsed_file_name_table{std::move(names),
                                  name_reader.position() != table_bytes.value().size()};
}

/// Returns how many leading archive bytes the parser must read to be sure it
/// holds the whole TES4 metadata table.
///
/// This is an upper bound, not the table's true size, and it deliberately does
/// not derive the folder-name block from `TotalFolderNameLength`. The reference
/// never reads that field back -- it appears only on the write path
/// (`wbBSArchive.pas:1393`, `:1469`) and `TwbBSArchive.LoadFromFile` walks folder
/// names sequentially instead -- so an archive may carry a wrong value and still
/// be perfectly readable. The block is bounded by `tes4_bsa_max_folder_name_block_entry_size`
/// per folder and the result is clamped to `archive_size`.
/// `parse_tes4_bsa_archive_impl` measures the table's true size by walking.
result<std::size_t> metadata_table_read_bound(const header_fields& header,
                                              std::size_t folder_record_size,
                                              std::size_t archive_size) {
    std::size_t folder_records_size = 0;
    std::size_t folder_name_block_bound = 0;
    std::size_t file_records_size = 0;
    if (!multiply_fits(header.folder_count, folder_record_size, folder_records_size) ||
        !multiply_fits(header.folder_count, tes4_bsa_max_folder_name_block_entry_size,
                       folder_name_block_bound) ||
        !multiply_fits(header.file_count, tes4_bsa_file_record_size, file_records_size)) {
        return error{error_code::format_error, "TES4 BSA metadata table is too large"};
    }

    // Reject before reading anything when even the parts whose size is not in
    // question cannot fit. A folder-name block entry is at least a length prefix
    // plus a lone terminator, so two bytes per folder is the floor. The caller
    // already caps folder_count well below the point this could overflow, but the
    // checked helper is used anyway rather than relying on that precondition.
    std::size_t folder_name_block_floor = 0;
    if (!multiply_fits(header.folder_count, minimum_folder_name_block_entry_size,
                       folder_name_block_floor)) {
        return error{error_code::format_error, "TES4 BSA metadata table is too large"};
    }
    std::size_t minimum = tes4_bsa_header_size;
    if (!add_fits(minimum, folder_records_size, minimum) ||
        !add_fits(minimum, folder_name_block_floor, minimum) ||
        !add_fits(minimum, file_records_size, minimum) ||
        !add_fits(minimum, static_cast<std::size_t>(header.total_file_name_length), minimum)) {
        return error{error_code::format_error, "TES4 BSA metadata table is too large"};
    }
    if (!span_fits(0U, minimum, archive_size)) {
        return error{error_code::format_error,
                     "TES4 BSA metadata table extends beyond archive bytes"};
    }

    std::size_t bound = tes4_bsa_header_size;
    if (!add_fits(bound, folder_records_size, bound) ||
        !add_fits(bound, folder_name_block_bound, bound) ||
        !add_fits(bound, file_records_size, bound) ||
        !add_fits(bound, static_cast<std::size_t>(header.total_file_name_length), bound)) {
        return error{error_code::format_error, "TES4 BSA metadata table is too large"};
    }

    // The bound over-estimates whenever folder names are shorter than 255 bytes,
    // which they always are in practice -- retail folder counts are in the low
    // thousands, so the slack is kilobytes against megabytes of table. Clamping to
    // the archive keeps the read legal; a table that truly needs more bytes than
    // the archive holds fails when the sequential walk runs off the end.
    return std::min(bound, archive_size);
}

bool non_empty_span_intersects_prefix(std::size_t start, std::size_t length,
                                      std::size_t prefix_size) noexcept {
    return length != 0U && start < prefix_size;
}

/// Rejects archive-controlled TES4 payload spans outside the archive or
/// overlapping metadata.
result<std::uint32_t> stored_payload_size(const file_record& record, std::size_t archive_size,
                                          std::size_t metadata_size) {
    const auto stored_size = record.size_flags & ~tes4_bsa_file_size_compression_toggle;
    if (!detail::span_fits(record.offset, stored_size, archive_size)) {
        return error{error_code::format_error,
                     "TES4 BSA entry payload span is outside the archive"};
    }
    // Payload offsets are archive-controlled; non-empty file bytes must not point
    // back into the header or name tables.
    if (non_empty_span_intersects_prefix(record.offset, stored_size, metadata_size)) {
        return error{error_code::format_error, "TES4 BSA entry payload span overlaps metadata"};
    }
    return stored_size;
}

/// Reads prefix-dependent TES4 payload metadata directly from the borrowed
/// Host File Observation into stack buffers.
result<payload_descriptor> make_payload_descriptor(
    const tes4_bsa_profile& profile, const header_fields& header, const file_record& record,
    std::size_t archive_size, std::size_t metadata_size,
    const detail::host_file_observation& observation) {
    auto stored_size = stored_payload_size(record, archive_size, metadata_size);
    if (!stored_size) {
        return stored_size.error();
    }

    const auto compression =
        profile.reader_entry_compression(header.archive_flags, record.size_flags);
    std::uint32_t embedded_prefix = 0;
    if (profile.reader_has_embedded_names(header.archive_flags)) {
        if (!detail::span_fits(record.offset, 1U, archive_size)) {
            return error{error_code::format_error,
                         "TES4 BSA embedded-name prefix is outside the archive"};
        }
        std::array<std::byte, 1U> length_byte{};
        auto read_result =
            observation.read_into(record.offset, length_byte, "TES4 BSA payload prefix");
        if (!read_result) {
            return read_result.error();
        }
        const auto length =
            static_cast<std::uint32_t>(std::to_integer<unsigned char>(length_byte[0]));
        embedded_prefix = length + 1U;
        if (embedded_prefix > stored_size.value() ||
            !detail::span_fits(record.offset, embedded_prefix, archive_size)) {
            return error{error_code::format_error,
                         "TES4 BSA embedded-name prefix exceeds stored payload"};
        }
    }

    const auto cursor = static_cast<std::size_t>(record.offset) + embedded_prefix;
    const auto remaining = stored_size.value() - embedded_prefix;
    std::uint32_t raw_size = remaining;
    if (compression != entry_compression::none) {
        if (remaining < 4U || !detail::span_fits(cursor, 4U, archive_size)) {
            return error{error_code::format_error,
                         "TES4 BSA compressed payload size prefix is truncated"};
        }
        std::array<std::byte, 4U> raw_size_bytes{};
        auto read_result = observation.read_into(cursor, raw_size_bytes, "TES4 BSA payload prefix");
        if (!read_result) {
            return read_result.error();
        }
        raw_size =
            static_cast<std::uint32_t>(std::to_integer<unsigned char>(raw_size_bytes[0])) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned char>(raw_size_bytes[1U])) << 8U) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned char>(raw_size_bytes[2U]))
             << 16U) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned char>(raw_size_bytes[3U])) << 24U);
    }

    return payload_descriptor{record.offset, stored_size.value(), embedded_prefix, raw_size,
                              compression};
}

result<std::vector<entry_metadata>> materialize_entries(
    std::size_t archive_size, const header_fields& header, std::size_t metadata_table_size,
    std::span<const folder_block> folder_blocks, std::span<const std::string> file_names,
    const tes4_bsa_profile& profile, const detail::host_file_observation& observation) {
    try {
        std::vector<entry_metadata> entries;
        auto reserved_entries =
            detail::reserve_metadata_vector(entries, header.file_count, "TES4 BSA entry metadata");
        if (!reserved_entries) {
            return reserved_entries.error();
        }
        std::unordered_set<std::string> canonical_paths;
        auto reserved_paths = detail::reserve_metadata_set(canonical_paths, header.file_count,
                                                           "TES4 BSA canonical path set");
        if (!reserved_paths) {
            return reserved_paths.error();
        }
        detail::payload_span_exclusivity accepted_payload_spans;
        std::size_t name_index = 0;

        for (const auto& folder : folder_blocks) {
            auto folder_original = folder.name;
            normalize_display_separators(folder_original);
            for (const auto& record : folder.files) {
                const auto& file_name = file_names[name_index++];
                // TES4 stores the folder path with `\` natively and the file name
                // separately, so the display join uses the same separator the
                // format already uses. The normalize call still runs, to cover a
                // separator spelled the other way inside either half.
                auto original_path = folder_original + "\\" + file_name;
                normalize_display_separators(original_path);
                auto canonical = detail::normalize_archive_path(original_path);
                if (!canonical) {
                    return canonical.error();
                }
                if (!canonical_paths.insert(canonical.value().value).second) {
                    return error{error_code::format_error,
                                 "TES4 BSA contains duplicate canonical archive paths"};
                }
                const auto file_hash = detail::hash_tes4(file_name);
                // TES4 lookup tables are hash-driven; accepting a mismatched record
                // would publish an entry that game-style lookup cannot resolve from its
                // name.
                if (record.hash != file_hash) {
                    return error{error_code::format_error,
                                 "TES4 BSA file record hash does not match filename table"};
                }

                auto payload = make_payload_descriptor(profile, header, record, archive_size,
                                                       metadata_table_size, observation);
                if (!payload) {
                    return payload.error();
                }
                if (payload.value().stored_size != 0U) {
                    // Writer dedupe can intentionally publish exact duplicate stored
                    // spans; partial sharing would make two entries read ambiguous bytes
                    // from each other's payload ranges. The call stays here, inside the
                    // per-record loop, because which diagnostic an archive with several
                    // defects reports is observable behavior. The zero-size guard is
                    // kept rather than delegated to the module's own empty-span
                    // handling: unlike BA2 DX10, nothing upstream rejects a zero-size
                    // stored payload, so this is where that exclusion is stated for this
                    // family, as it is for BA2 GNRL.
                    auto exclusive = accepted_payload_spans.insert(
                        payload.value().payload_offset, payload.value().stored_size,
                        "TES4 BSA entry payload spans partially overlap");
                    if (!exclusive) {
                        return exclusive.error();
                    }
                }

                entries.push_back(entry_metadata{
                    canonical.value().value, std::move(original_path), payload.value().raw_size,
                    payload.value().stored_size, payload.value().payload_offset, record.hash,
                    payload.value().compression,
                    record.size_flags & tes4_bsa_file_size_compression_toggle,
                    profile.reader_has_embedded_names(header.archive_flags),
                    payload.value().embedded_prefix_size});
            }
        }

        std::sort(entries.begin(), entries.end(),
                  [](const entry_metadata& lhs, const entry_metadata& rhs) {
                      return lhs.path < rhs.path;
                  });
        return entries;
    } catch (const std::bad_alloc&) {
        return detail::metadata_allocation_error("TES4 BSA entry metadata");
    } catch (const std::length_error&) {
        return detail::metadata_allocation_error("TES4 BSA entry metadata");
    }
}

/// Materializes the catalog from observed TES4 tables and the same Host File Observation.
result<opened_bsa_archive> parse_tes4_bsa_archive_impl(
    const header_fields& header, std::size_t read_bound, std::span<const std::byte> table_bytes,
    std::size_t archive_size, const tes4_bsa_profile& profile,
    const detail::host_file_observation& observation) {
    detail::binary_reader reader{table_bytes};
    auto skipped_header = reader.skip(tes4_bsa_header_size);
    if (!skipped_header) {
        return skipped_header.error();
    }
    if (header.folder_offset != tes4_bsa_header_size) {
        return error{error_code::format_error,
                     "TES4 BSA folder record offset does not match supported table layout"};
    }
    // TotalFolderNameLength is deliberately absent from this test. It used to be
    // rejected when zero, which contradicts the rest of this parser: folder names
    // are walked, never located from the field, and the reference zeroes it at
    // wbBSArchive.pas:1393 without ever reading it back. A zero there is just a
    // wrong value, reported through folder_name_table_length_mismatch. The two
    // archive flags carry the actual "does this archive have usable names?"
    // question, and TotalFileNameLength stays load-bearing because read_file_names
    // consumes exactly that many bytes.
    if ((header.archive_flags & tes4_bsa_archive_include_directory_names) == 0U ||
        (header.archive_flags & tes4_bsa_archive_include_file_names) == 0U ||
        (header.file_count > 0U && header.total_file_name_length == 0U)) {
        return error{error_code::unsupported,
                     "TES4 BSA archive does not include usable entry names"};
    }

    const auto folder_record_size = profile.folder_record_size();
    // The caller must have supplied at least the read bound; anything past the
    // table's true end is simply never walked. Requiring the bound rather than a
    // header-derived exact size is what lets an archive with a wrong
    // TotalFolderNameLength still be read.
    std::size_t folder_records_size = 0;
    if (!multiply_fits(header.folder_count, folder_record_size, folder_records_size) ||
        !span_fits(tes4_bsa_header_size, folder_records_size, table_bytes.size()) ||
        table_bytes.size() < read_bound) {
        return error{error_code::format_error,
                     "TES4 BSA folder record span is outside the archive"};
    }

    auto folder_records = read_folder_records(reader, header, profile);
    if (!folder_records) {
        return folder_records.error();
    }
    auto folder_counts = validate_folder_file_counts(header, folder_records.value());
    if (!folder_counts) {
        return folder_counts.error();
    }
    detail::binary_reader table_validator{table_bytes};
    auto skipped_header_and_records =
        table_validator.skip(tes4_bsa_header_size + folder_records_size);
    if (!skipped_header_and_records) {
        return skipped_header_and_records.error();
    }
    auto tables =
        validate_tables(table_validator, header, folder_records.value(), table_bytes.size());
    if (!tables) {
        return tables.error();
    }
    auto folder_blocks = read_folder_blocks(reader, header, folder_records.value());
    if (!folder_blocks) {
        return folder_blocks.error();
    }
    const auto file_names_start = reader.position();
    if (!span_fits(file_names_start, header.total_file_name_length, table_bytes.size())) {
        return error{error_code::format_error,
                     "TES4 BSA file name table extends beyond archive bytes"};
    }
    auto file_names = read_file_names(reader, header.file_count, header.total_file_name_length);
    if (!file_names) {
        return file_names.error();
    }

    // The table's true size is where the walk finished, not what the header
    // totals add up to. The folder-name block contributes the bytes that were
    // walked, not what TotalFolderNameLength declared, so a wrong value there
    // cannot inflate this and make the payload/metadata overlap check reject
    // legal payloads as overlapping a phantom metadata region.
    // TotalFileNameLength is still taken at its word, because the file-name
    // table is the last thing before the payload region and retail archives
    // place their first payload after the whole declared table, padding
    // included -- true even of `Fallout - Voices1.bsa`, whose last 105 declared
    // bytes no name consumes.
    const auto metadata_table_size = reader.position();

    auto entries =
        materialize_entries(archive_size, header, metadata_table_size, folder_blocks.value().blocks,
                            file_names.value().names, profile, observation);
    if (!entries) {
        return entries.error();
    }
    (void)header.file_flags;
    archive_metadata metadata{archive_type::bsa, profile.variant(),
                              header.version,    header.archive_flags,
                              header.file_count, profile.compressed_entry_metadata()};
    // Assigned rather than passed positionally so the aggregate initializer above
    // does not have to name the unrelated BA2 metadata optional in between.
    metadata.file_name_table_has_trailing_bytes = file_names.value().has_trailing_bytes;
    metadata.folder_name_table_length_mismatch = folder_blocks.value().folder_name_length_mismatch;
    return opened_bsa_archive{std::move(metadata), std::move(entries.value())};
}

}  // namespace

result<opened_bsa_archive> materialize_tes4_bsa_archive(
    const detail::host_file_observation& observation, const tes4_bsa_profile& profile) {
    // BSA Archive Opening resolves the TES4 BSA Profile before table sizing,
    // so every version-derived decision shares that observation's header facts.
    const auto archive_size = observation.size();
    if (archive_size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return error{error_code::format_error, "TES4 BSA archive exceeds platform limits"};
    }

    std::array<std::byte, tes4_bsa_header_size> header_bytes{};
    auto header_read = observation.read_into(0U, header_bytes, "TES4 BSA fixed header");
    if (!header_read) {
        return header_read.error();
    }

    detail::binary_reader header_reader{header_bytes};
    auto header = read_header(header_reader);
    if (!header) {
        return header.error();
    }
    if (header.value().version != profile.version()) {
        return error{error_code::format_error,
                     "TES4 BSA detected version does not match parsed header"};
    }
    auto folder_count_limit = detail::validate_metadata_count(
        header.value().folder_count, detail::metadata_bsa_folder_count_limit,
        "TES4 BSA folder count");
    if (!folder_count_limit) {
        return folder_count_limit.error();
    }
    auto file_count_limit = detail::validate_metadata_count(
        header.value().file_count, detail::metadata_entry_count_limit, "TES4 BSA file count");
    if (!file_count_limit) {
        return file_count_limit.error();
    }
    // An upper bound, not the exact table size: the folder-name block is measured
    // by walking it, so this read must not depend on TotalFolderNameLength being
    // right. Over-reading costs at most 256 bytes per folder, kilobytes against
    // the megabytes of table a retail archive carries.
    auto read_bound = metadata_table_read_bound(header.value(), profile.folder_record_size(),
                                                static_cast<std::size_t>(archive_size));
    if (!read_bound) {
        return read_bound.error();
    }

    auto table_bytes = observation.read({0U, read_bound.value(), "TES4 BSA metadata table"});
    if (!table_bytes) {
        return table_bytes.error();
    }

    return parse_tes4_bsa_archive_impl(header.value(), read_bound.value(), table_bytes.value(),
                                       static_cast<std::size_t>(archive_size), profile,
                                       observation);
}

}  // namespace libbsa::formats::bsa

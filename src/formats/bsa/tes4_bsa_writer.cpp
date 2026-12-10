#include <libbsa/writer.hpp>

#include "formats/bsa/tes4_bsa_constants.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"
#include "texture/directxtex_analyzer.hpp"

#include <detail/archive_path.hpp>
#include <detail/bethesda_hash.hpp>
#include <detail/binary_io.hpp>
#include <detail/compression_router.hpp>
#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>
#include <detail/parallel_work.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_placement.hpp>
#include <detail/stored_payload.hpp>
#include <detail/writer_publish.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace libbsa {

namespace {

// Table and record geometry below is all 64-bit accumulation. It uses the
// shared overflow-checked add rather than a private copy, which is the same
// primitive the Payload Placement module applies to the payload cursor.
using detail::add_fits_u64;
using formats::bsa::make_tes4_bsa_profile_for_writer;
using formats::bsa::tes4_bsa_archive_compress_by_default;
using formats::bsa::tes4_bsa_archive_embed_names;
using formats::bsa::tes4_bsa_archive_include_directory_names;
using formats::bsa::tes4_bsa_archive_include_file_names;
using formats::bsa::tes4_bsa_file_flag_textures;
using formats::bsa::tes4_bsa_file_record_size;
using formats::bsa::tes4_bsa_file_size_compression_toggle;
using formats::bsa::tes4_bsa_header_size;
using formats::bsa::tes4_bsa_magic;
using formats::bsa::tes4_bsa_profile;
using formats::bsa::tes4_folder_record_shape;

constexpr std::size_t dds_metadata_probe_size = 148U;
constexpr std::size_t metadata_write_chunk_size = 64U * 1024U;

constexpr detail::host_file_context tes4_source_context{
    "TES4 BSA writer failed to open disk source", "TES4 BSA writer failed to inspect disk source",
    "TES4 BSA writer failed while reading disk source",
    "TES4 BSA disk source changed during finalization", "TES4 BSA disk source"};

using staged_source = std::variant<std::string, std::vector<std::byte>>;

struct staged_entry {
    std::string archive_path_original;
    std::string archive_path_canonical;
    // UTF-8 host path (resolved only after Finalization Workspace reservation)
    // or caller-copied in-memory payload bytes.
    staged_source source;
    entry_compression_policy compression{entry_compression_policy::inherit};
};

struct folder_entry {
    std::string file_name;
    std::uint64_t file_hash{0};
    std::uint32_t record_flags{0};
    detail::stored_payload payload;
    std::size_t payload_index{0};
};

struct folder_record {
    std::string name;
    std::uint64_t hash{0};
    std::uint64_t block_offset{0};
    std::vector<folder_entry> entries;
};

struct worker_entry_result {
    std::string folder;
    std::string canonical_folder;
    folder_entry entry;
    std::uint32_t file_flags{0};
};

struct table_lengths {
    std::uint32_t total_folder_name_length{0};
    std::uint32_t total_file_name_length{0};
    std::uint32_t file_count{0};
};

std::string stored_tes4_archive_path(std::string_view archive_path) {
    std::string preserved{archive_path};
    // TES4 BSA folder records and embedded-name prefixes use Bethesda-style
    // backslashes even though public lookup keys normalize both separator forms.
    std::replace(preserved.begin(), preserved.end(), '/', '\\');
    return preserved;
}

result<std::uint32_t> checked_u32(std::uint64_t value, std::string_view description) {
    if (value > std::numeric_limits<std::uint32_t>::max()) {
        return error{error_code::format_error,
                     std::string{description} + " exceeds uint32_t limits"};
    }
    return static_cast<std::uint32_t>(value);
}

result<std::uint32_t> checked_stored_size(std::uint64_t value) {
    if (value > std::numeric_limits<std::uint32_t>::max() ||
        (value & tes4_bsa_file_size_compression_toggle) != 0U) {
        // The compression toggle occupies bit 30 of the serialized size field,
        // so an otherwise uint32-sized payload can still be unrepresentable.
        return error{error_code::format_error,
                     "TES4 BSA stored payload size exceeds size-flag limits"};
    }
    return static_cast<std::uint32_t>(value);
}

result<std::uint8_t> checked_name_size(std::size_t size, std::string_view description) {
    if (size > static_cast<std::size_t>(std::numeric_limits<std::uint8_t>::max())) {
        return error{error_code::format_error,
                     std::string{description} + " exceeds BSA name length limits"};
    }
    return static_cast<std::uint8_t>(size);
}

std::uint64_t file_hash_for(std::string_view file_name) {
    const auto dot = file_name.find_last_of('.');
    if (dot == std::string_view::npos) {
        return detail::hash_tes4(file_name, {});
    }
    return detail::hash_tes4(file_name.substr(0, dot), file_name.substr(dot));
}

/// Analyzes texture-classified source bytes and delegates compatibility of the
/// resulting libbsa-native metadata to the resolved TES4 BSA Profile.
result<void> validate_parseable_dds_texture(std::span<const std::byte> probe,
                                            std::uint32_t file_flags,
                                            const tes4_bsa_profile& profile) {
    if ((file_flags & tes4_bsa_file_flag_textures) == 0U) {
        return {};
    }

    auto metadata = texture::analyze_dds_metadata(probe);
    if (!metadata) {
        // The generic BSA writer can store arbitrary payloads under .dds paths.
        // Only parseable DDS metadata is target-gated so malformed or synthetic
        // test bytes keep their container behavior.
        return {};
    }

    return profile.validate_texture_metadata(metadata.value());
}

void append_u32_le(std::vector<std::byte>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
}

result<std::vector<std::byte>> make_embedded_name_prefix(bool emit_embedded_name,
                                                         std::string_view file_name) {
    std::vector<std::byte> stored;
    if (!emit_embedded_name) {
        return stored;
    }

    auto embedded_name_length = checked_name_size(file_name.size(), "TES4 BSA embedded file name");
    if (!embedded_name_length) {
        return embedded_name_length.error();
    }
    stored.reserve(1U + file_name.size());
    stored.push_back(static_cast<std::byte>(embedded_name_length.value()));
    for (const char ch : file_name) {
        stored.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return stored;
}

/// Encodes one owned payload using the profile-selected codec and
/// archive-specific embedded-name choice.
result<std::vector<std::byte>> encode_stored_payload(const tes4_bsa_profile& profile,
                                                     std::span<const std::byte> raw_payload,
                                                     bool effective_compressed,
                                                     bool emit_embedded_name,
                                                     std::string_view file_name) {
    auto stored = make_embedded_name_prefix(emit_embedded_name, file_name);
    if (!stored) {
        return stored.error();
    }

    if (!effective_compressed) {
        stored.value().reserve(stored.value().size() + raw_payload.size());
        stored.value().insert(stored.value().end(), raw_payload.begin(), raw_payload.end());
        return stored.value();
    }

    auto raw_size = checked_u32(raw_payload.size(), "TES4 BSA compressed raw payload size");
    if (!raw_size) {
        return raw_size.error();
    }
    auto compressed = detail::compress_payload(profile.compressed_payload_method(), raw_payload);
    if (!compressed) {
        return compressed.error();
    }

    stored.value().reserve(stored.value().size() + 4U + compressed.value().size());
    append_u32_le(stored.value(), raw_size.value());
    stored.value().insert(stored.value().end(), compressed.value().begin(),
                          compressed.value().end());
    return stored.value();
}

std::pair<std::string, std::string> split_folder_file(std::string_view path) {
    const auto separator = path.find_last_of("/\\");
    if (separator == std::string_view::npos) {
        return {{}, std::string{path}};
    }
    return {std::string{path.substr(0, separator)}, std::string{path.substr(separator + 1U)}};
}

std::string join_folder_file(std::string_view folder, std::string_view file_name) {
    std::string path;
    path.reserve(folder.size() + 1U + file_name.size());
    path.append(folder);
    path.push_back('\\');
    path.append(file_name);
    return path;
}

result<staged_entry> make_staged_entry(std::string_view archive_path,
                                       entry_compression_policy compression) {
    auto canonical = detail::normalize_archive_path(archive_path);
    if (!canonical) {
        return canonical.error();
    }

    staged_entry entry;
    entry.archive_path_original = stored_tes4_archive_path(archive_path);
    entry.archive_path_canonical = std::move(canonical.value().value);
    entry.compression = compression;
    return entry;
}

/// Validates TES4 BSA writer entry structure without opening disk sources.
///
/// Source paths are authoritatively resolved and opened only after the
/// Finalization Workspace has been reserved.
result<void> validate_entries(std::span<const staged_entry> entries) {
    if (entries.empty()) {
        return error{error_code::invalid_argument,
                     "TES4 BSA writer requires at least one file entry"};
    }

    std::unordered_set<std::string> canonical_paths;
    for (const auto& entry : entries) {
        if (!canonical_paths.insert(entry.archive_path_canonical).second) {
            return error{error_code::format_error,
                         "TES4 BSA writer has duplicate canonical archive paths"};
        }
    }

    return {};
}

/// Prepares one entry from one coherent source observation.
///
/// Disk-backed work opens one Host File Observation for sizing, optional DDS
/// probing, and either complete compression input or workspace snapshotting.
result<worker_entry_result> prepare_one_entry(const staged_entry& entry,
                                              const tes4_bsa_profile& profile,
                                              const tes4_bsa_writer_options& options,
                                              const detail::finalization_workspace& workspace,
                                              std::size_t preparation_index) {
    auto [folder, file_name] = split_folder_file(entry.archive_path_original);
    auto [canonical_folder, canonical_file_name] = split_folder_file(entry.archive_path_canonical);
    if (folder.empty() || file_name.empty()) {
        return error{error_code::invalid_argument,
                     "TES4 BSA writer archive paths must include folder and file names"};
    }
    if (canonical_folder.empty() || canonical_file_name.empty()) {
        return error{error_code::invalid_argument,
                     "TES4 BSA writer archive paths must include canonical folders "
                     "and files"};
    }

    const auto entry_file_flags = profile.file_flag_for_path(entry.archive_path_original);
    const auto* memory_bytes = std::get_if<std::vector<std::byte>>(&entry.source);
    std::uint32_t raw_size = 0U;
    std::optional<detail::host_file_observation> disk_source;
    if (memory_bytes != nullptr) {
        auto memory_size = checked_u32(memory_bytes->size(), "TES4 BSA raw payload size");
        if (!memory_size) {
            return memory_size.error();
        }
        raw_size = memory_size.value();

        auto texture_format =
            validate_parseable_dds_texture(*memory_bytes, entry_file_flags, profile);
        if (!texture_format) {
            return texture_format.error();
        }
    } else {
        const auto& host_path = std::get<std::string>(entry.source);
        auto source_path = detail::resolve_host_file_path(host_path);
        if (!source_path) {
            return source_path.error();
        }
        auto opened = detail::host_file_observation::open(source_path.value(), tes4_source_context);
        if (!opened) {
            return opened.error();
        }
        auto file_size = checked_u32(opened.value().size(), "TES4 BSA disk source size");
        if (!file_size) {
            return file_size.error();
        }
        raw_size = file_size.value();
        disk_source.emplace(std::move(opened).value());

        if ((entry_file_flags & tes4_bsa_file_flag_textures) != 0U) {
            std::array<std::byte, dds_metadata_probe_size> probe{};
            auto probe_size = disk_source->read_prefix_into(probe);
            if (!probe_size) {
                return probe_size.error();
            }
            auto texture_format = validate_parseable_dds_texture(
                std::span<const std::byte>{probe}.first(probe_size.value()), entry_file_flags,
                profile);
            if (!texture_format) {
                return texture_format.error();
            }
        }
    }

    const auto compression =
        profile.writer_entry_compression(options.compression_policy, entry.compression, raw_size);
    const bool effective_compressed = compression.compression != entry_compression::none;
    const bool emit_embedded_names = profile.writer_emits_embedded_names(options);
    const auto file_hash = file_hash_for(file_name);
    const auto embedded_name = join_folder_file(folder, file_name);

    if (memory_bytes == nullptr && !effective_compressed) {
        auto prefix = make_embedded_name_prefix(emit_embedded_names, embedded_name);
        if (!prefix) {
            return prefix.error();
        }
        auto payload = detail::stored_payload::from_workspace_snapshot(
            std::move(prefix).value(), std::move(*disk_source), workspace, preparation_index);
        if (!payload) {
            return payload.error();
        }
        return worker_entry_result{
            std::move(folder), std::move(canonical_folder),
            folder_entry{std::move(file_name), file_hash, compression.record_flags,
                         std::move(payload).value(), 0U},
            entry_file_flags};
    }

    std::span<const std::byte> raw_payload;
    std::vector<std::byte> disk_payload;
    if (memory_bytes != nullptr) {
        raw_payload = *memory_bytes;
    } else {
        auto read = disk_source->read(detail::whole_file{static_cast<std::uint64_t>(raw_size)});
        if (!read) {
            return read.error();
        }
        disk_payload = std::move(read).value();
        raw_payload = disk_payload;
    }

    auto stored_bytes = encode_stored_payload(profile, raw_payload, effective_compressed,
                                              emit_embedded_names, embedded_name);
    if (!stored_bytes) {
        return stored_bytes.error();
    }
    return worker_entry_result{
        std::move(folder), std::move(canonical_folder),
        folder_entry{std::move(file_name), file_hash, compression.record_flags,
                     detail::stored_payload::from_owned_bytes(std::move(stored_bytes).value()), 0U},
        entry_file_flags};
}

/// Prepares sources in input order before choosing folder spellings and
/// aggregating file flags. Worker results are joined by entry index before
/// deterministic grouping and sorting; worker failure leaves `file_flags`
/// untouched, and the workspace owns all snapshot cleanup.
result<std::vector<folder_record>> prepare_folders(
    std::span<const staged_entry> entries, const tes4_bsa_profile& profile,
    const tes4_bsa_writer_options& options, std::uint32_t worker_count, std::uint32_t& file_flags,
    const detail::finalization_workspace& workspace) {
    auto collected = detail::collect_indexed_work<worker_entry_result>(
        entries.size(), worker_count, [&](std::size_t index) {
            return prepare_one_entry(entries[index], profile, options, workspace, index);
        });
    if (!collected) {
        return collected.error();
    }

    std::map<std::string, folder_record> grouped;
    file_flags = 0U;
    for (auto& prepared : collected.value()) {
        file_flags |= prepared.file_flags;
        // TES4 folder hashes fold ASCII case, so mixed-case spellings of the
        // same virtual folder must serialize as one folder record.
        auto [group, inserted] = grouped.try_emplace(std::move(prepared.canonical_folder));
        if (inserted) {
            group->second.name = std::move(prepared.folder);
        }
        group->second.entries.push_back(std::move(prepared.entry));
    }

    std::vector<folder_record> folders;
    folders.reserve(grouped.size());
    for (auto& [canonical_folder, folder] : grouped) {
        (void)canonical_folder;
        std::sort(folder.entries.begin(), folder.entries.end(),
                  [](const folder_entry& lhs, const folder_entry& rhs) {
                      return lhs.file_hash < rhs.file_hash;
                  });
        folder.hash = detail::hash_tes4(folder.name, {});
        folders.push_back(std::move(folder));
    }
    std::sort(
        folders.begin(), folders.end(),
        [](const folder_record& lhs, const folder_record& rhs) { return lhs.hash < rhs.hash; });
    return folders;
}

std::uint32_t archive_flags_for(const tes4_bsa_profile& profile,
                                const tes4_bsa_writer_options& options) noexcept {
    std::uint32_t archive_flags =
        tes4_bsa_archive_include_directory_names | tes4_bsa_archive_include_file_names;
    if (profile.archive_default_compressed(options.compression_policy)) {
        archive_flags |= tes4_bsa_archive_compress_by_default;
    }
    if (profile.writer_emits_embedded_names(options)) {
        archive_flags |= tes4_bsa_archive_embed_names;
    }
    return archive_flags;
}

result<table_lengths> calculate_table_lengths(const std::vector<folder_record>& folders) {
    std::uint64_t total_folder_name_length64 = 0;
    std::uint64_t total_file_name_length64 = 0;
    std::uint64_t file_count64 = 0;
    for (const auto& folder : folders) {
        // Name plus null terminator only. The one-byte bzstring length prefix is
        // written to the folder-name table but is deliberately not counted here,
        // matching wbBSArchive.pas:1469 ("+ terminator only, length prefix is not
        // counted") and every retail archive header.
        std::uint64_t folder_name_length = 0;
        if (!add_fits_u64(static_cast<std::uint64_t>(folder.name.size()), 1U, folder_name_length) ||
            !add_fits_u64(total_folder_name_length64, folder_name_length,
                          total_folder_name_length64) ||
            !add_fits_u64(file_count64, folder.entries.size(), file_count64)) {
            return error{error_code::format_error, "TES4 BSA table size overflows"};
        }
        auto folder_name_size = checked_name_size(folder.name.size() + 1U, "TES4 BSA folder name");
        if (!folder_name_size) {
            return folder_name_size.error();
        }
        for (const auto& entry : folder.entries) {
            auto file_name_size =
                checked_u32(static_cast<std::uint64_t>(entry.file_name.size()) + 1U,
                            "TES4 BSA file name length");
            if (!file_name_size) {
                return file_name_size.error();
            }
            if (!add_fits_u64(total_file_name_length64, file_name_size.value(),
                              total_file_name_length64)) {
                return error{error_code::format_error, "TES4 BSA file-name table size overflows"};
            }
        }
    }

    auto total_folder_name_length =
        checked_u32(total_folder_name_length64, "TES4 BSA folder-name table size");
    auto total_file_name_length =
        checked_u32(total_file_name_length64, "TES4 BSA file-name table size");
    auto file_count = checked_u32(file_count64, "TES4 BSA file count");
    if (!total_folder_name_length || !total_file_name_length || !file_count) {
        return !total_folder_name_length ? total_folder_name_length.error()
                                         : (!total_file_name_length ? total_file_name_length.error()
                                                                    : file_count.error());
    }

    return table_lengths{total_folder_name_length.value(), total_file_name_length.value(),
                         file_count.value()};
}

result<void> write_string_terminated(detail::binary_writer& writer, std::string_view value) {
    for (const char ch : value) {
        auto written = writer.write_u8(static_cast<std::uint8_t>(static_cast<unsigned char>(ch)));
        if (!written) {
            return written.error();
        }
    }
    return writer.write_u8(0U);
}

result<void> write_folder_name(detail::binary_writer& writer, std::string_view value) {
    auto written = writer.write_u8(static_cast<std::uint8_t>(value.size() + 1U));
    if (!written) {
        return written.error();
    }
    return write_string_terminated(writer, value);
}

result<void> write_metadata(std::ofstream& output, std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
        const auto chunk_size = std::min<std::size_t>(bytes.size(), metadata_write_chunk_size);
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(chunk_size));
        if (!output) {
            return error{error_code::io_error,
                         "TES4 BSA writer metadata failed while writing temporary output"};
        }
        bytes = bytes.subspan(chunk_size);
    }
    return {};
}

/// Computes TES4 wire geometry, runs unconstrained Payload Placement, assembles
/// the complete header and tables before opening `output_path`, and emits each
/// unique Stored Payload once in physical order.
result<void> layout_and_write_archive(std::vector<folder_record> folders,
                                      const tes4_bsa_profile& profile,
                                      const tes4_bsa_writer_options& options,
                                      std::uint32_t file_flags,
                                      const std::filesystem::path& output_path) {
    auto lengths = calculate_table_lengths(folders);
    if (!lengths) {
        return lengths.error();
    }
    auto folder_count = checked_u32(folders.size(), "TES4 BSA folder count");
    if (!folder_count) {
        return folder_count.error();
    }

    const auto total_folder_name_length = lengths.value().total_folder_name_length;
    const auto total_file_name_length = lengths.value().total_file_name_length;
    const auto file_count = lengths.value().file_count;

    const auto folder_record_size = static_cast<std::uint64_t>(profile.folder_record_size());
    if (folders.size() > std::numeric_limits<std::uint64_t>::max() / folder_record_size) {
        return error{error_code::format_error, "TES4 BSA folder record table size overflows"};
    }
    const std::uint64_t folder_records_size = folder_record_size * folders.size();
    std::uint64_t folder_block_cursor = 0;
    if (!add_fits_u64(tes4_bsa_header_size, folder_records_size, folder_block_cursor)) {
        return error{error_code::format_error, "TES4 BSA folder record table size overflows"};
    }
    std::uint64_t folder_blocks_size = 0;

    for (auto& folder : folders) {
        std::uint64_t folder_name_size = 0;
        if (!add_fits_u64(static_cast<std::uint64_t>(folder.name.size()), 2U, folder_name_size)) {
            return error{error_code::format_error, "TES4 BSA folder name size overflows"};
        }
        if (folder.entries.size() >
            std::numeric_limits<std::uint64_t>::max() / tes4_bsa_file_record_size) {
            return error{error_code::format_error, "TES4 BSA file record table size overflows"};
        }
        const auto file_record_bytes =
            static_cast<std::uint64_t>(folder.entries.size()) * tes4_bsa_file_record_size;

        std::uint64_t folder_block_offset = 0;
        // BSArchPro-compatible offsets include the later file-name table even
        // though folder block bytes are physically serialized before that table.
        if (!add_fits_u64(folder_block_cursor, total_file_name_length, folder_block_offset)) {
            return error{error_code::format_error, "TES4 BSA folder offset overflows"};
        }
        if (profile.folder_record_shape() == tes4_folder_record_shape::legacy_32_bit_offset) {
            auto narrowed = checked_u32(folder_block_offset, "TES4 BSA folder offset");
            if (!narrowed) {
                return narrowed.error();
            }
        }

        std::uint64_t folder_block_size = 0;
        if (!add_fits_u64(folder_name_size, file_record_bytes, folder_block_size) ||
            !add_fits_u64(folder_blocks_size, folder_block_size, folder_blocks_size) ||
            !add_fits_u64(folder_block_cursor, folder_block_size, folder_block_cursor)) {
            return error{error_code::format_error, "TES4 BSA folder block size overflows"};
        }

        folder.block_offset = folder_block_offset;
    }

    // The payload area starts past the header, the folder record table, every
    // folder block, and the file-name table. The file-name table is included
    // even though it is serialized after the folder blocks, which is the same
    // BSArchPro-compatible accounting the folder block offsets above use.
    std::uint64_t payload_base_offset = 0;
    if (!add_fits_u64(tes4_bsa_header_size, folder_records_size, payload_base_offset) ||
        !add_fits_u64(payload_base_offset, folder_blocks_size, payload_base_offset) ||
        !add_fits_u64(payload_base_offset, total_file_name_length, payload_base_offset)) {
        return error{error_code::format_error, "TES4 BSA metadata size overflows"};
    }

    // Deduplication stays opt-in, so the writer option selects the policy rather
    // than this writer deciding it.
    //
    // TES4-family BSA deliberately stays on unconstrained Payload Placement:
    // its records carry no decode facts beyond their stored bytes, so differing
    // compression already yields differing stored bytes and exact byte equality
    // refuses the share unaided. Manufacturing facts would claim a constraint
    // exists where none does (ADR-0001).
    detail::payload_placer placer{payload_base_offset,
                                  options.deduplicate_payloads
                                      ? detail::payload_sharing_policy::enabled
                                      : detail::payload_sharing_policy::disabled,
                                  "TES4 BSA"};

    for (auto& folder : folders) {
        for (auto& entry : folder.entries) {
            auto stored_size = checked_stored_size(entry.payload.size());
            if (!stored_size) {
                return stored_size.error();
            }

            // A disabled placer never reads the narrowing key, so keep owned
            // payload fingerprinting lazy on the default dedupe-off path.
            const detail::payload_narrowing_key key{
                stored_size.value(),
                options.deduplicate_payloads ? entry.payload.fingerprint() : std::uint64_t{0}};
            auto placed = placer.place(
                key, detail::payload_placement_subject::of_payload(std::move(entry.payload)));
            if (!placed) {
                return placed.error();
            }

            entry.payload_index = placed.value().payload_index.value();
        }
    }

    // Distinct zero-length placements may intentionally share an offset because
    // Bethesda's cursor does not advance when no stored bytes are emitted.
    auto accepted_payloads = std::move(placer).release();
    for (const auto& accepted : accepted_payloads) {
        // TES4-family file records serialize a UInt32 offset, so the module's
        // 64-bit cursor narrows here, at read-out. Every accepted payload passed
        // `checked_stored_size` before it was placed, so its size is already
        // known to fit the serialized size field.
        auto offset = checked_u32(accepted.offset, "TES4 BSA payload offset");
        if (!offset) {
            return offset.error();
        }
    }

    const auto archive_flags = archive_flags_for(profile, options);
    const auto folder_record_shape = profile.folder_record_shape();

    detail::binary_writer writer;
    auto written = writer.write_u32_le(tes4_bsa_magic);
    if (!written) {
        return written.error();
    }
    if (!(written = writer.write_u32_le(profile.version())) ||
        !(written = writer.write_u32_le(tes4_bsa_header_size)) ||
        !(written = writer.write_u32_le(archive_flags)) ||
        !(written = writer.write_u32_le(folder_count.value())) ||
        !(written = writer.write_u32_le(file_count)) ||
        !(written = writer.write_u32_le(total_folder_name_length)) ||
        !(written = writer.write_u32_le(total_file_name_length)) ||
        !(written = writer.write_u32_le(file_flags))) {
        return written.error();
    }

    for (const auto& folder : folders) {
        if (!(written = writer.write_u64_le(folder.hash)) ||
            !(written = writer.write_u32_le(static_cast<std::uint32_t>(folder.entries.size())))) {
            return written.error();
        }
        switch (folder_record_shape) {
            case tes4_folder_record_shape::legacy_32_bit_offset:
                if (!(written =
                          writer.write_u32_le(static_cast<std::uint32_t>(folder.block_offset)))) {
                    return written.error();
                }
                break;
            case tes4_folder_record_shape::sse_64_bit_offset:
                // v105 keeps the established zero unknown field before its
                // widened folder offset.
                if (!(written = writer.write_u32_le(0U)) ||
                    !(written = writer.write_u64_le(folder.block_offset))) {
                    return written.error();
                }
                break;
        }
    }

    for (const auto& folder : folders) {
        if (!(written = write_folder_name(writer, folder.name))) {
            return written.error();
        }
        for (const auto& entry : folder.entries) {
            const auto& accepted = accepted_payloads[entry.payload_index];
            const auto stored_size = static_cast<std::uint32_t>(accepted.payload.size());
            const auto offset = static_cast<std::uint32_t>(accepted.offset);
            if (!(written = writer.write_u64_le(entry.file_hash)) ||
                !(written = writer.write_u32_le(stored_size | entry.record_flags)) ||
                !(written = writer.write_u32_le(offset))) {
                return written.error();
            }
        }
    }

    for (const auto& folder : folders) {
        for (const auto& entry : folder.entries) {
            if (!(written = write_string_terminated(writer, entry.file_name))) {
                return written.error();
            }
        }
    }

    std::ofstream output{output_path, std::ios::binary | std::ios::trunc};
    if (!output) {
        return error{error_code::io_error, "TES4 BSA writer failed to create temporary output"};
    }
    auto metadata_written = write_metadata(output, writer.bytes());
    if (!metadata_written) {
        return metadata_written.error();
    }

    for (const auto& accepted : accepted_payloads) {
        auto emitted = accepted.payload.emit(output);
        if (!emitted) {
            return emitted.error();
        }
    }
    return {};
}

}  // namespace

struct tes4_bsa_writer::state {
    tes4_bsa_target target;
    tes4_bsa_writer_options options;
    std::vector<staged_entry> entries;
};

tes4_bsa_writer::tes4_bsa_writer(tes4_bsa_target target)
    : tes4_bsa_writer(target, tes4_bsa_writer_options{}) {}

tes4_bsa_writer::~tes4_bsa_writer() = default;

tes4_bsa_writer::tes4_bsa_writer(tes4_bsa_writer&&) noexcept = default;

tes4_bsa_writer& tes4_bsa_writer::operator=(tes4_bsa_writer&&) noexcept = default;

tes4_bsa_writer::tes4_bsa_writer(tes4_bsa_target target, tes4_bsa_writer_options options)
    : state_(std::make_unique<state>(state{target, options, {}})) {}

tes4_bsa_target tes4_bsa_writer::target() const noexcept { return state_->target; }

const tes4_bsa_writer_options& tes4_bsa_writer::options() const noexcept { return state_->options; }

result<void> tes4_bsa_writer::add_file(std::string_view archive_path, std::string_view host_path,
                                       entry_compression_policy compression) {
    if (host_path.empty()) {
        return error{error_code::invalid_argument,
                     "TES4 BSA disk source host path must not be empty"};
    }

    auto entry = make_staged_entry(archive_path, compression);
    if (!entry) {
        return entry.error();
    }

    entry.value().source.emplace<std::string>(host_path);
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> tes4_bsa_writer::add_bytes(std::string_view archive_path,
                                        std::span<const std::byte> bytes,
                                        entry_compression_policy compression) {
    auto entry = make_staged_entry(archive_path, compression);
    if (!entry) {
        return entry.error();
    }

    entry.value().source.emplace<std::vector<std::byte>>(bytes.begin(), bytes.end());
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> tes4_bsa_writer::write_to(std::string_view host_path) const {
    return write_to(host_path, write_execution_options{});
}

result<void> tes4_bsa_writer::write_to(std::string_view host_path,
                                       write_execution_options execution) const {
    if (execution.worker_count == 0U) {
        return error{error_code::invalid_argument, "TES4 BSA writer worker_count must be positive"};
    }
    if (host_path.empty()) {
        return error{error_code::invalid_argument, "TES4 BSA output host path must not be empty"};
    }

    auto output_path = detail::resolve_host_file_path(host_path);
    if (!output_path) {
        return output_path.error();
    }

    auto validated = validate_entries(state_->entries);
    if (!validated) {
        return validated.error();
    }

    // Output-path and entry validation intentionally precede resolving target
    // into the single TES4 BSA Profile used by downstream writer policy.
    auto profile = make_tes4_bsa_profile_for_writer(state_->target);
    if (!profile) {
        return profile.error();
    }

    return detail::publish_writer_output(
        output_path.value().resolved, state_->options.overwrite_existing, "TES4 BSA writer",
        [&](const detail::finalization_workspace& workspace) -> result<void> {
            std::uint32_t file_flags = 0U;
            auto folders = prepare_folders(state_->entries, profile.value(), state_->options,
                                           execution.worker_count, file_flags, workspace);
            if (!folders) {
                return folders.error();
            }

            return layout_and_write_archive(std::move(folders).value(), profile.value(),
                                            state_->options, file_flags,
                                            workspace.temporary_archive_path());
        });
}

}  // namespace libbsa

#include "formats/bsa/tes4_bsa_writer.hpp"

#include "formats/bsa/tes4_bsa_constants.hpp"
#include "formats/bsa/tes4_bsa_prepare.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/binary_io.hpp>
#include <detail/host_file_path.hpp>
#include <detail/parser_primitives.hpp>
#include <detail/payload_placement.hpp>
#include <detail/writer_publish.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace libbsa {

struct tes4_bsa_writer::state {
    tes4_bsa_target target;
    tes4_bsa_writer_options options;
    std::vector<formats::bsa::tes4_writer_entry> entries;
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

    auto entry = formats::bsa::tes4_make_writer_entry(archive_path, compression);
    if (!entry) {
        return entry.error();
    }

    entry.value().host_path = std::string{host_path};
    entry.value().from_memory = false;
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> tes4_bsa_writer::add_bytes(std::string_view archive_path,
                                        std::span<const std::byte> bytes,
                                        entry_compression_policy compression) {
    auto entry = formats::bsa::tes4_make_writer_entry(archive_path, compression);
    if (!entry) {
        return entry.error();
    }

    entry.value().memory_bytes.assign(bytes.begin(), bytes.end());
    entry.value().from_memory = true;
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
    return formats::bsa::write_tes4_bsa_archive(state_->target, state_->options, state_->entries,
                                                host_path, execution.worker_count);
}

}  // namespace libbsa

namespace libbsa::formats::bsa {

namespace {

// Table and record geometry below is all 64-bit accumulation. It uses the
// shared overflow-checked add rather than a private copy, which is the same
// primitive the Payload Placement module applies to the payload cursor.
using detail::add_fits_u64;

constexpr std::size_t metadata_write_chunk_size = 64U * 1024U;

struct tes4_table_lengths {
    std::uint32_t total_folder_name_length{0};
    std::uint32_t total_file_name_length{0};
    std::uint32_t file_count{0};
};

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

result<tes4_table_lengths> calculate_table_lengths(
    const std::vector<tes4_prepared_folder>& folders) {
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

    return tes4_table_lengths{total_folder_name_length.value(), total_file_name_length.value(),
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
result<void> layout_and_write_archive(std::vector<tes4_prepared_folder> folders,
                                      const tes4_bsa_profile& profile,
                                      const tes4_bsa_writer_options& options,
                                      std::uint32_t file_flags,
                                      const std::filesystem::path& output_path) {
    auto table_lengths = calculate_table_lengths(folders);
    if (!table_lengths) {
        return table_lengths.error();
    }
    auto folder_count = checked_u32(folders.size(), "TES4 BSA folder count");
    if (!folder_count) {
        return folder_count.error();
    }

    const auto total_folder_name_length = table_lengths.value().total_folder_name_length;
    const auto total_file_name_length = table_lengths.value().total_file_name_length;
    const auto file_count = table_lengths.value().file_count;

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

    std::vector<std::uint64_t> folder_block_offsets;
    folder_block_offsets.reserve(folders.size());
    for (const auto& folder : folders) {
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

        folder_block_offsets.push_back(folder_block_offset);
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

    std::vector<std::size_t> entry_payload_indices;
    entry_payload_indices.reserve(file_count);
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

            entry_payload_indices.push_back(placed.value().payload_index.value());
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

    for (std::size_t folder_index = 0U; folder_index < folders.size(); ++folder_index) {
        const auto& folder = folders[folder_index];
        const auto folder_block_offset = folder_block_offsets[folder_index];
        if (!(written = writer.write_u64_le(folder.hash)) ||
            !(written = writer.write_u32_le(static_cast<std::uint32_t>(folder.entries.size())))) {
            return written.error();
        }
        switch (folder_record_shape) {
            case tes4_folder_record_shape::legacy_32_bit_offset:
                if (!(written =
                          writer.write_u32_le(static_cast<std::uint32_t>(folder_block_offset)))) {
                    return written.error();
                }
                break;
            case tes4_folder_record_shape::sse_64_bit_offset:
                // v105 keeps the established zero unknown field before its
                // widened folder offset.
                if (!(written = writer.write_u32_le(0U)) ||
                    !(written = writer.write_u64_le(folder_block_offset))) {
                    return written.error();
                }
                break;
        }
    }

    std::size_t flat_entry_index = 0U;
    for (const auto& folder : folders) {
        if (!(written = write_folder_name(writer, folder.name))) {
            return written.error();
        }
        for (const auto& entry : folder.entries) {
            const auto& accepted = accepted_payloads[entry_payload_indices[flat_entry_index++]];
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

result<void> write_tes4_bsa_archive(tes4_bsa_target target, const tes4_bsa_writer_options& options,
                                    std::span<const tes4_writer_entry> entries,
                                    std::string_view output_host_path, std::uint32_t worker_count) {
    if (output_host_path.empty()) {
        return error{error_code::invalid_argument, "TES4 BSA output host path must not be empty"};
    }
    if (worker_count == 0U) {
        return error{error_code::invalid_argument, "TES4 BSA writer worker_count must be positive"};
    }

    auto output_path = detail::resolve_host_file_path(output_host_path);
    if (!output_path) {
        return output_path.error();
    }

    auto validated = tes4_validate_entries(entries);
    if (!validated) {
        return validated.error();
    }

    auto profile = make_tes4_bsa_profile_for_writer(target);
    if (!profile) {
        return profile.error();
    }

    return detail::publish_writer_output(
        output_path.value().resolved, options.overwrite_existing, "TES4 BSA writer",
        [&](const detail::finalization_workspace& workspace) -> result<void> {
            std::uint32_t file_flags = 0U;
            auto folders = tes4_prepare_folders(entries, profile.value(), options, worker_count,
                                                file_flags, workspace);
            if (!folders) {
                return folders.error();
            }

            return layout_and_write_archive(std::move(folders).value(), profile.value(), options,
                                            file_flags, workspace.temporary_archive_path());
        });
}

}  // namespace libbsa::formats::bsa

#include <libbsa/writer.hpp>

#include <detail/archive_path.hpp>
#include <detail/bethesda_hash.hpp>
#include <detail/binary_io.hpp>
#include <detail/host_file.hpp>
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
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace libbsa {

namespace {

constexpr std::uint32_t tes3_magic_version = 0x00000100U;
constexpr std::uint32_t fixed_header_size = 12U;
constexpr std::uint32_t file_record_size = 8U;
constexpr std::uint32_t name_offset_size = 4U;
constexpr std::uint32_t hash_record_size = 8U;

// Name-table accumulation is 64-bit. It uses the shared overflow-checked add
// rather than a private copy, which is the same primitive the Payload Placement
// module applies to the payload cursor.
using detail::add_fits_u64;

constexpr detail::host_file_context tes3_source_context{
    .open_error = "TES3 BSA writer failed to open disk source",
    .inspect_error = "TES3 BSA writer failed to inspect disk source",
    .read_error = "TES3 BSA writer failed while reading disk source",
    .changed_error = "TES3 BSA disk source changed during finalization",
    .allocation_description = "TES3 BSA disk source"};

using staged_source = std::variant<std::string, std::vector<std::byte>>;

struct staged_entry {
    std::string archive_path_original;
    std::string archive_path_canonical;
    // UTF-8 host path (resolved only after Finalization Workspace reservation)
    // or caller-copied in-memory payload bytes.
    staged_source source;
};

using prepared_source = std::variant<detail::host_file_path, std::vector<std::byte>>;

struct prepared_entry {
    std::string archive_path_original;
    prepared_source source;
    std::uint64_t hash{0};
    std::uint32_t payload_size{0};
};

/// Returns the spelling a TES3 name-table entry is serialized and hashed with.
///
/// Morrowind resolves a file by hashing the stored name, and `hash_tes3` folds
/// ASCII case but not path separators: 11089 of the 11090 names in vanilla
/// `Morrowind.bsa` hash differently after a `\` to `/` swap. Bethesda stores
/// backslashes in all 11090, so a forward-slash name is one the game cannot
/// find. libbsa used to normalize the other way, which made its TES3 output
/// unresolvable regardless of the hash word order (issue #54).
///
/// The reference rejects a forward slash rather than converting it
/// (`TAsset.IsValidAssetName`, `wbAssets.pas:302`). libbsa normalizes instead, so
/// callers may pass either spelling and neither is an error.
///
/// Casing is deliberately left alone. The reference lowercases stored names
/// (`wbBSArchive.pas:1367`), but `CreateHashTES3` folds case, so preserving the
/// caller's spelling costs no lookup compatibility and keeps the display path
/// faithful to what the caller asked for.
std::string preserved_archive_path(std::string_view archive_path) {
    std::string preserved{archive_path};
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

result<std::uint32_t> checked_add_u32(std::uint32_t lhs, std::uint32_t rhs,
                                      std::string_view description) {
    return checked_u32(static_cast<std::uint64_t>(lhs) + rhs, description);
}

result<std::uint32_t> checked_mul_u32(std::uint32_t lhs, std::uint32_t rhs,
                                      std::string_view description) {
    return checked_u32(static_cast<std::uint64_t>(lhs) * rhs, description);
}

/// Validates a TES3 writer host path with the format-specific diagnostics.
result<void> validate_host_path(std::string_view host_path, std::string_view description) {
    if (host_path.empty()) {
        return error{error_code::invalid_argument, std::string{description} + " must not be empty"};
    }
    if (host_path.find('\0') != std::string_view::npos) {
        return error{error_code::invalid_argument,
                     std::string{description} + " must not contain NUL bytes"};
    }
    return {};
}

/// Builds a staged entry used by public TES3 `add_file`/`add_bytes` calls.
result<staged_entry> make_staged_entry(std::string_view archive_path) {
    if (archive_path.find('\0') != std::string_view::npos) {
        return error{error_code::invalid_argument,
                     "TES3 BSA archive path must not contain NUL bytes"};
    }

    auto canonical = detail::normalize_archive_path(archive_path);
    if (!canonical) {
        return canonical.error();
    }

    staged_entry entry;
    entry.archive_path_original = preserved_archive_path(archive_path);
    entry.archive_path_canonical = std::move(canonical.value().value);
    return entry;
}

/// Validates the TES3 entry list before reserving a workspace or inspecting
/// disk sources.
result<void> validate_entries(std::span<const staged_entry> entries) {
    if (entries.empty()) {
        return error{error_code::invalid_argument,
                     "TES3 BSA writer requires at least one file entry"};
    }

    std::unordered_set<std::string> canonical_paths;
    for (const auto& entry : entries) {
        if (!canonical_paths.insert(entry.archive_path_canonical).second) {
            return error{error_code::format_error,
                         "TES3 BSA writer has duplicate canonical archive paths"};
        }
    }

    return {};
}

result<std::uint32_t> disk_payload_size(const detail::host_file_path& host_path) {
    auto observation = detail::host_file_observation::open(host_path, tes3_source_context);
    if (!observation) {
        return observation.error();
    }

    return checked_u32(observation.value().size(), "TES3 BSA disk source size");
}

/// Prepares TES3 writer entries by sizing payloads through one Host File
/// Observation per disk source, preserving serialized names, and sorting by
/// TES3 hash order.
result<std::vector<prepared_entry>> prepare_entries(std::span<const staged_entry> entries) {
    std::vector<prepared_entry> prepared;
    prepared.reserve(entries.size());

    for (const auto& entry : entries) {
        prepared_entry prepared_item;
        prepared_item.archive_path_original = entry.archive_path_original;
        prepared_item.hash = detail::hash_tes3(entry.archive_path_original);
        if (const auto* memory_bytes = std::get_if<std::vector<std::byte>>(&entry.source)) {
            auto payload_size = checked_u32(memory_bytes->size(), "TES3 BSA payload size");
            if (!payload_size) {
                return payload_size.error();
            }
            prepared_item.source.emplace<std::vector<std::byte>>(*memory_bytes);
            prepared_item.payload_size = payload_size.value();
        } else {
            auto source_path = detail::resolve_host_file_path(std::get<std::string>(entry.source));
            if (!source_path) {
                return source_path.error();
            }
            auto payload_size = disk_payload_size(source_path.value());
            if (!payload_size) {
                return payload_size.error();
            }
            prepared_item.source.emplace<detail::host_file_path>(std::move(source_path).value());
            prepared_item.payload_size = payload_size.value();
        }

        // TES3 hashes are computed from the preserved serialized name, not the
        // canonical lowercase lookup key.
        prepared.push_back(std::move(prepared_item));
    }

    std::sort(prepared.begin(), prepared.end(),
              [](const prepared_entry& lhs, const prepared_entry& rhs) {
                  // Retail record order compares the two stored hash words in the
                  // order they appear on disk -- first-half sum, then second-half
                  // sum -- which is ascending `hash_tes3` value. libbsa used to
                  // compare low32 first, an order no retail archive uses; all
                  // 11090 records of vanilla `Morrowind.bsa` are sorted the way
                  // this comparator now sorts them (issue #46). The reference
                  // sorts the same way: `HashPairSort` compares `DirHash` then
                  // `FileHash` (`wbBSArchive.pas:1251-1265`), and the TES3 path
                  // only ever populates `FileHash` with `CreateHashTES3`
                  // (`wbBSArchive.pas:1355-1360`), leaving `DirHash` zero.
                  return lhs.hash < rhs.hash;
              });
    return prepared;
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

result<void> write_span_to_stream(std::ofstream& output, std::span<const std::byte> bytes,
                                  std::string_view description) {
    while (!bytes.empty()) {
        const auto chunk_size = std::min<std::size_t>(bytes.size(), detail::host_file_chunk_size);
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(chunk_size));
        if (!output) {
            return error{error_code::io_error,
                         std::string{description} + " failed while writing temporary output"};
        }
        bytes = bytes.subspan(chunk_size);
    }
    return {};
}

result<void> stream_disk_payload_to_output(const detail::host_file_path& host_path,
                                           std::uint32_t expected_size, std::ofstream& output) {
    auto observation = detail::host_file_observation::open(host_path, tes3_source_context);
    if (!observation) {
        return observation.error();
    }

    // The metadata was sized during the earlier preparation Host File
    // Observation. Passing the expected size via whole_file fails if a caller
    // mutates the source between preparation and finalization.
    return observation.value().stream(detail::whole_file{static_cast<std::uint64_t>(expected_size)},
                                      [&output](std::span<const std::byte> chunk) -> result<void> {
                                          return write_span_to_stream(output, chunk,
                                                                      "TES3 BSA writer");
                                      });
}

/// Places every prepared TES3 payload and writes the archive bytes to the
/// temporary output path supplied by the publish helper.
///
/// Placement runs through the shared Payload Placement module with a base
/// offset of zero and sharing permanently disabled, so every entry receives a
/// distinct data-section-relative location whatever its content. Each 64-bit
/// offset narrows to the UInt32 a TES3 file record holds as records are
/// assembled, before the temporary output stream is opened.
result<void> layout_and_write_archive(std::span<const prepared_entry> entries,
                                      const std::filesystem::path& output_path) {
    std::uint64_t name_table_size64 = 0;
    for (const auto& entry : entries) {
        if (!add_fits_u64(name_table_size64,
                          static_cast<std::uint64_t>(entry.archive_path_original.size()) + 1U,
                          name_table_size64)) {
            return error{error_code::format_error, "TES3 BSA name table size overflows"};
        }
    }

    const auto file_count = checked_u32(entries.size(), "TES3 BSA file count");
    const auto name_table_size = checked_u32(name_table_size64, "TES3 BSA name table size");
    if (!file_count || !name_table_size) {
        return !file_count ? file_count.error() : name_table_size.error();
    }

    const auto records_size =
        checked_mul_u32(file_count.value(), file_record_size, "TES3 BSA file records");
    const auto name_offsets_size =
        checked_mul_u32(file_count.value(), name_offset_size, "TES3 BSA name offsets");
    const auto hash_records_size =
        checked_mul_u32(file_count.value(), hash_record_size, "TES3 BSA hash records");
    if (!records_size || !name_offsets_size || !hash_records_size) {
        return !records_size
                   ? records_size.error()
                   : (!name_offsets_size ? name_offsets_size.error() : hash_records_size.error());
    }

    auto hash_table_start =
        checked_add_u32(fixed_header_size, records_size.value(), "TES3 BSA hash table offset");
    if (hash_table_start) {
        hash_table_start = checked_add_u32(hash_table_start.value(), name_offsets_size.value(),
                                           "TES3 BSA hash table offset");
    }
    if (hash_table_start) {
        hash_table_start = checked_add_u32(hash_table_start.value(), name_table_size.value(),
                                           "TES3 BSA hash table offset");
    }
    if (!hash_table_start) {
        return hash_table_start.error();
    }
    auto data_section_start = checked_add_u32(hash_table_start.value(), hash_records_size.value(),
                                              "TES3 BSA data section offset");
    if (!data_section_start) {
        return data_section_start.error();
    }
    const auto hash_offset_minus_header = checked_u32(hash_table_start.value() - fixed_header_size,
                                                      "TES3 BSA hash table relative offset");
    if (!hash_offset_minus_header) {
        return hash_offset_minus_header.error();
    }
    (void)data_section_start;

    detail::binary_writer writer;
    auto written = writer.write_u32_le(tes3_magic_version);
    if (!written) {
        return written.error();
    }
    if (!(written = writer.write_u32_le(hash_offset_minus_header.value())) ||
        !(written = writer.write_u32_le(file_count.value()))) {
        return written.error();
    }

    // The payload area is seeded at zero because TES3 file records store
    // data-section-relative offsets and readers add the computed data section
    // start back. That relativity is a TES3 serialization fact rather than a
    // placement fact, so it stays with this family instead of moving into the
    // module.
    //
    // Sharing is a stated policy rather than absent code. TES3's reader exempts
    // no duplicate span, so a TES3 writer that ever shared a location could emit
    // an archive libbsa itself refuses to reopen; ADR-0002 records that as an
    // open question, and this policy value is what makes the exclusion greppable
    // instead of something a reader has to infer from code that is not there.
    detail::payload_placer placer{0U, detail::payload_sharing_policy::disabled, "TES3 BSA"};

    for (const auto& entry : entries) {
        // TES3 deliberately does not adopt Stored Payload, so it offers a size
        // and takes only the cursor and the overflow arithmetic. A size-only
        // subject can never share under any policy — exact byte equality is the
        // sole authority for sharing (ADR-0001) and there are no bytes here to
        // supply that proof — so the narrowing key is inert and carries no
        // fingerprint.
        auto placed = placer.place(detail::payload_narrowing_key{entry.payload_size, 0U},
                                   detail::payload_placement_subject::of_size(entry.payload_size));
        if (!placed) {
            return placed.error();
        }

        // A TES3 file record holds a UInt32 data-section-relative offset, so the
        // placer's 64-bit offset narrows here, where the record is written.
        //
        // What is checked is the span end rather than the offset itself. The
        // standalone offset assignment this replaced walked a UInt32 cursor and
        // failed as soon as a running total passed UInt32; the largest span end
        // is that total, so this refuses exactly the same archives, at the same
        // entry, with the same message. Placement already proved the sum fits
        // 64 bits.
        //
        // What did move is precedence: the span check now runs after the name
        // table, file count, hash table and data section checks above, where it
        // used to run before all of them. Only an archive that overflows both
        // can tell, and it is refused either way. Writer diagnostic text is not
        // a stable contract, and no test pins the order.
        const auto span_end =
            checked_u32(placed.value().offset + entry.payload_size, "TES3 BSA payload span");
        if (!span_end) {
            return span_end.error();
        }
        if (!(written = writer.write_u32_le(entry.payload_size)) ||
            !(written = writer.write_u32_le(static_cast<std::uint32_t>(placed.value().offset)))) {
            return written.error();
        }
    }

    std::uint32_t name_offset = 0;
    for (const auto& entry : entries) {
        if (!(written = writer.write_u32_le(name_offset))) {
            return written.error();
        }
        const auto next_name_offset = checked_u32(
            static_cast<std::uint64_t>(name_offset) + entry.archive_path_original.size() + 1U,
            "TES3 BSA name offset");
        if (!next_name_offset) {
            return next_name_offset.error();
        }
        name_offset = next_name_offset.value();
    }

    for (const auto& entry : entries) {
        if (!(written = write_string_terminated(writer, entry.archive_path_original))) {
            return written.error();
        }
    }
    // A TES3 hash record is two consecutive little-endian `u32` values: the
    // first-half byte sum, then the second-half sum. `hash_tes3` packs those the
    // other way round, so writing it as one `u64` emits Bethesda's words
    // transposed -- archives Morrowind cannot resolve by name, even though
    // libbsa's own reader round-tripped them because it read them back the same
    // wrong way. The reference writer does what this loop now does:
    // `fStream.WriteCardinal(Hash shr 32)` then
    // `fStream.WriteCardinal(Hash and $FFFFFFFF)` (`wbBSArchive.pas:1613-1616`),
    // and retail `Morrowind.bsa` agrees (issue #46).
    for (const auto& entry : entries) {
        if (!(written = writer.write_u32_le(detail::tes3_hash_high32(entry.hash))) ||
            !(written = writer.write_u32_le(detail::tes3_hash_low32(entry.hash)))) {
            return written.error();
        }
    }

    std::ofstream output{output_path, std::ios::binary | std::ios::trunc};
    if (!output) {
        return error{error_code::io_error, "TES3 BSA writer failed to create temporary output"};
    }
    auto metadata_written =
        write_span_to_stream(output, writer.bytes(), "TES3 BSA writer metadata");
    if (!metadata_written) {
        return metadata_written.error();
    }
    for (const auto& entry : entries) {
        if (const auto* memory_bytes = std::get_if<std::vector<std::byte>>(&entry.source)) {
            auto payload_written =
                write_span_to_stream(output, *memory_bytes, "TES3 BSA writer memory payload");
            if (!payload_written) {
                return payload_written.error();
            }
            continue;
        }

        auto payload_written = stream_disk_payload_to_output(
            std::get<detail::host_file_path>(entry.source), entry.payload_size, output);
        if (!payload_written) {
            return payload_written.error();
        }
    }
    return {};
}

}  // namespace

struct tes3_bsa_writer::state {
    tes3_bsa_writer_options options;
    std::vector<staged_entry> entries;
};

tes3_bsa_writer::tes3_bsa_writer() : tes3_bsa_writer(tes3_bsa_writer_options{}) {}

tes3_bsa_writer::~tes3_bsa_writer() = default;

tes3_bsa_writer::tes3_bsa_writer(tes3_bsa_writer&&) noexcept = default;

tes3_bsa_writer& tes3_bsa_writer::operator=(tes3_bsa_writer&&) noexcept = default;

tes3_bsa_writer::tes3_bsa_writer(tes3_bsa_writer_options options)
    : state_(std::make_unique<state>(state{options, {}})) {}

const tes3_bsa_writer_options& tes3_bsa_writer::options() const noexcept { return state_->options; }

result<void> tes3_bsa_writer::add_file(std::string_view archive_path, std::string_view host_path) {
    auto validated_host_path = validate_host_path(host_path, "TES3 BSA disk source host path");
    if (!validated_host_path) {
        return validated_host_path.error();
    }

    auto entry = make_staged_entry(archive_path);
    if (!entry) {
        return entry.error();
    }

    entry.value().source.emplace<std::string>(host_path);
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> tes3_bsa_writer::add_bytes(std::string_view archive_path,
                                        std::span<const std::byte> bytes) {
    auto entry = make_staged_entry(archive_path);
    if (!entry) {
        return entry.error();
    }

    entry.value().source.emplace<std::vector<std::byte>>(bytes.begin(), bytes.end());
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> tes3_bsa_writer::write_to(std::string_view host_path) const {
    return write_to(host_path, write_execution_options{});
}

result<void> tes3_bsa_writer::write_to(std::string_view host_path,
                                       write_execution_options execution) const {
    if (execution.worker_count == 0U) {
        return error{error_code::invalid_argument, "TES3 BSA writer worker_count must be positive"};
    }

    auto validated_host_path = validate_host_path(host_path, "TES3 BSA output host path");
    if (!validated_host_path) {
        return validated_host_path.error();
    }

    auto output_path = detail::resolve_host_file_path(host_path);
    if (!output_path) {
        return output_path.error();
    }

    auto validated = validate_entries(state_->entries);
    if (!validated) {
        return validated.error();
    }

    return detail::publish_writer_output(
        output_path.value().resolved, state_->options.overwrite_existing, "TES3 BSA writer",
        [&](const detail::finalization_workspace& workspace) -> result<void> {
            // The workspace must exist before D-16 preparation inspects a
            // path-backed source, and it must outlive serialization and publish.
            auto prepared = prepare_entries(state_->entries);
            if (!prepared) {
                return prepared.error();
            }

            return layout_and_write_archive(prepared.value(), workspace.temporary_archive_path());
        });
}

}  // namespace libbsa

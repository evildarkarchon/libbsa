#include "formats/bsa/bsa_reader.hpp"

#include "formats/bsa/tes3_bsa_parser.hpp"
#include "formats/bsa/tes4_bsa_constants.hpp"
#include "formats/bsa/tes4_bsa_parser.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/binary_io.hpp>
#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>
#include <detail/payload_codec.hpp>
#include <detail/payload_stream.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace libbsa::formats::bsa {
namespace {

constexpr std::uint32_t tes3_magic_version = 0x00000100U;

detail::host_file_context tes3_extraction_host_context() noexcept {
    return detail::host_file_context{"failed to open TES3 archive host path for extraction",
                                     "failed to inspect TES3 archive host path for extraction",
                                     "failed while reading TES3 archive payload",
                                     "TES3 archive host path changed while reading payload",
                                     "TES3 archive payload bytes"};
}

result<void> stream_tes3_from_host(const detail::host_file_path& host_path,
                                   const entry_metadata& entry, payload_sink& sink) {
    auto observation =
        detail::host_file_observation::open(host_path, tes3_extraction_host_context());
    if (!observation) {
        return observation.error();
    }

    return observation.value().stream(
        detail::observed_range{entry.payload_offset, entry.stored_size, "TES3 archive payload"},
        detail::payload_sink_consumer{sink, "TES3 archive payload"});
}

/// Streams one validated TES3 raw payload by reopening the already-resolved
/// host archive path.
result<void> extract_tes3_payload(const detail::host_file_path& host_path,
                                  const entry_metadata& entry, payload_sink& sink) {
    if (entry.compression != entry_compression::none) {
        return error{error_code::format_error,
                     "TES3 BSA entries must be stored without compression"};
    }
    if (entry.stored_size == 0U) {
        return {};
    }
    return stream_tes3_from_host(host_path, entry, sink);
}

detail::host_file_context tes4_extraction_host_context() noexcept {
    return detail::host_file_context{"failed to open archive host path for TES4 BSA extraction",
                                     "failed to inspect archive host path for TES4 BSA extraction",
                                     "failed while reading TES4 archive payload",
                                     "archive host path changed while reading TES4 BSA payload",
                                     "TES4 BSA payload bytes"};
}

std::uint32_t read_u32_le(std::span<const std::byte> bytes) noexcept {
    return static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[0])) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[1])) << 8U) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[2])) << 16U) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[3])) << 24U);
}

detail::compression_method compression_method_for(entry_compression compression) noexcept {
    switch (compression) {
        case entry_compression::none:
            return detail::compression_method::none;
        case entry_compression::deflate:
            return detail::compression_method::zlib;
        case entry_compression::lz4_frame:
            return detail::compression_method::lz4_frame;
        case entry_compression::lz4_block:
            return detail::compression_method::lz4_block;
    }
    return detail::compression_method::none;
}

result<void> extract_tes4_file_payload(const detail::host_file_observation& observation,
                                       const entry_metadata& entry, payload_sink& sink) {
    if (entry.embedded_name_prefix_size > entry.stored_size) {
        return error{error_code::format_error,
                     "TES4 BSA embedded-name prefix exceeds stored payload"};
    }
    const auto payload_offset = entry.payload_offset + entry.embedded_name_prefix_size;
    if (payload_offset < entry.payload_offset) {
        return error{error_code::format_error, "TES4 BSA consumer payload offset overflows"};
    }
    const auto payload_size = entry.stored_size - entry.embedded_name_prefix_size;
    if (entry.compression == entry_compression::none) {
        return observation.stream(
            detail::observed_range{payload_offset, payload_size, "TES4 BSA payload"},
            detail::payload_sink_consumer{sink, "TES4 BSA payload"});
    }
    if (payload_size < 4U) {
        return error{error_code::format_error,
                     "TES4 BSA compressed payload size prefix is truncated"};
    }

    std::array<std::byte, 4U> expected_size_bytes{};
    auto read_prefix = observation.read_into(payload_offset, expected_size_bytes,
                                             "TES4 BSA compressed payload size prefix");
    if (!read_prefix) {
        return read_prefix.error();
    }
    const auto expected_size = read_u32_le(expected_size_bytes);
    if (expected_size != entry.raw_size) {
        return error{error_code::format_error,
                     "TES4 BSA compressed payload size prefix does not match metadata"};
    }

    const auto compressed_payload_offset = payload_offset + 4U;
    if (compressed_payload_offset < payload_offset) {
        return error{error_code::format_error, "TES4 BSA compressed payload offset overflows"};
    }
    return detail::decompress_payload_exact_to_sink(
        compression_method_for(entry.compression), observation,
        detail::observed_range{compressed_payload_offset, payload_size - 4U,
                               "TES4 BSA compressed payload"},
        expected_size, sink);
}

/// Extracts one TES4-family entry by reopening the already-resolved host
/// archive into a caller-owned sink.
result<void> extract_tes4_payload(const detail::host_file_path& host_path,
                                  const entry_metadata& entry, payload_sink& sink) {
    auto observation =
        detail::host_file_observation::open(host_path, tes4_extraction_host_context());
    if (!observation) {
        return observation.error();
    }
    return extract_tes4_file_payload(observation.value(), entry, sink);
}

}  // namespace

result<opened_bsa_archive> open_bsa_archive(detail::host_file_observation observation) {
    // The reference observes metadata through one fmShareDenyWrite stream
    // (wbBSArchive.pas:1077). Our Host File Observation also denies delete
    // access; ownership ends at materialization, rather than the public reader
    // lifetime.
    // The earlier BSA/BA2 probe only selects a candidate family. Resolve the
    // authoritative magic/version here, from the same observation as all tables.
    std::array<std::byte, 8U> prefix{};
    auto prefix_size = observation.read_prefix_into(prefix);
    if (!prefix_size) {
        return prefix_size.error();
    }
    detail::binary_reader reader{std::span<const std::byte>{prefix}.first(prefix_size.value())};
    auto magic = reader.read_u32_le();
    if (!magic) {
        return magic.error();
    }
    if (magic.value() == tes3_magic_version) {
        auto materialized = materialize_tes3_bsa_archive(observation);
        if (!materialized) {
            return materialized.error();
        }
        return opened_bsa_archive{std::move(materialized.value().metadata),
                                  std::move(materialized.value().entries), &extract_tes3_payload};
    }
    if (magic.value() != tes4_bsa_magic) {
        return error{error_code::unsupported, "archive bytes do not start with BSA magic"};
    }
    auto version = reader.read_u32_le();
    if (!version) {
        return version.error();
    }
    // Unsupported versions must still win over truncation of the remaining
    // TES4 fixed header, matching the previous file-parser ordering.
    auto profile = make_tes4_bsa_profile_from_header(version.value());
    if (!profile) {
        return profile.error();
    }
    auto materialized = materialize_tes4_bsa_archive(observation, profile.value());
    if (!materialized) {
        return materialized.error();
    }
    return opened_bsa_archive{std::move(materialized.value().metadata),
                              std::move(materialized.value().entries), &extract_tes4_payload};
}

}  // namespace libbsa::formats::bsa

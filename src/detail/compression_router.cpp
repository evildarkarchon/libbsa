#include <detail/compression_router.hpp>

#include <detail/byte_vector.hpp>
#include <detail/payload_stream.hpp>

#include <libdeflate.h>
#include <lz4.h>
#include <lz4frame.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace libbsa::detail {
namespace {

result<std::vector<std::byte>> copy_bytes(std::span<const std::byte> input) {
    auto output = make_byte_vector(input.size(), "compression router uncompressed payload");
    if (!output) {
        return output.error();
    }
    std::copy(input.begin(), input.end(), output.value().begin());
    return std::move(output).value();
}

libbsa::error unsupported_method_error() {
    return {libbsa::error_code::invalid_argument, "unsupported compression method"};
}

namespace zlib_codec {

struct compressor_deleter {
    void operator()(libdeflate_compressor* compressor) const noexcept {
        libdeflate_free_compressor(compressor);
    }
};

struct decompressor_deleter {
    void operator()(libdeflate_decompressor* decompressor) const noexcept {
        libdeflate_free_decompressor(decompressor);
    }
};

using compressor_ptr = std::unique_ptr<libdeflate_compressor, compressor_deleter>;
using decompressor_ptr = std::unique_ptr<libdeflate_decompressor, decompressor_deleter>;

/// Default libdeflate compression level for RFC1950 zlib payloads.
constexpr int default_compression_level = 6;

/// Size of the RFC1950 header (CMF + FLG) that precedes the DEFLATE stream.
constexpr std::size_t zlib_header_size = 2U;

/// Size of the RFC1950 Adler-32 trailer that follows the DEFLATE stream.
constexpr std::size_t zlib_trailer_size = 4U;

libbsa::error codec_error() {
    return {libbsa::error_code::format_error,
            "zlib payload could not be decoded to the expected size"};
}

/// Validates the two RFC1950 header bytes the way a zlib decoder would.
///
/// Checked before the missing-trailer fallback so that a bare RFC1951 stream
/// cannot be smuggled through the tolerance path: the fallback decodes from
/// `compressed[2]`, which for raw deflate input would silently skip two bytes of
/// real payload.
bool has_valid_zlib_header(std::span<const std::byte> compressed) noexcept {
    if (compressed.size() < zlib_header_size) {
        return false;
    }
    const auto cmf = std::to_integer<std::uint32_t>(compressed[0]);
    const auto flg = std::to_integer<std::uint32_t>(compressed[1]);
    if ((cmf & 0x0FU) != 8U) {  // CM must be DEFLATE.
        return false;
    }
    if ((cmf >> 4U) > 7U) {  // CINFO must not exceed the 32 KiB window.
        return false;
    }
    if ((flg & 0x20U) != 0U) {  // FDICT is never used by Bethesda archives.
        return false;
    }
    return (((cmf << 8U) | flg) % 31U) == 0U;  // FCHECK.
}

/// Second-chance decode for the vanilla `Fallout - Misc.bsa` entry whose
/// Adler-32 trailer is missing.
///
/// Only accepts input whose DEFLATE stream is complete, yields exactly
/// `expected_size` bytes, and is followed by fewer than four bytes. A full
/// trailer that is present means the strict decode failed on verification, not
/// on truncation, and that is corruption the reference re-raises rather than
/// swallows.
result<std::vector<std::byte>> decompress_without_adler32_trailer(
    libdeflate_decompressor* decompressor, std::span<const std::byte> compressed,
    std::size_t expected_size) {
    if (!has_valid_zlib_header(compressed)) {
        return codec_error();
    }

    auto output = make_byte_vector(expected_size, "zlib output");
    if (!output) {
        return output.error();
    }

    const auto body = compressed.subspan(zlib_header_size);
    std::size_t actual_in = 0;
    std::size_t actual_out = 0;
    const auto status = libdeflate_deflate_decompress_ex(
        decompressor, body.data(), body.size(), output.value().data(), output.value().size(),
        &actual_in, &actual_out);
    if (status != LIBDEFLATE_SUCCESS || actual_out != expected_size) {
        return codec_error();
    }
    if (body.size() - actual_in >= zlib_trailer_size) {
        return codec_error();
    }
    return std::move(output).value();
}

/// Compresses a payload into an RFC1950 zlib-wrapped DEFLATE stream through the
/// private libdeflate adapter.
///
/// Bethesda archives store zlib-wrapped streams, never bare RFC1951 deflate:
/// `TwbBSArchive.CompressStream` routes `ctZlib` through Delphi's
/// `ZCompressStream`, and `ctZlib` is the compression type every BA2 and every
/// TES4-family BSA v103/v104 selects (`wbBSArchive.pas:1089`, `1301-1335`,
/// `1790-1795`). Emitting raw deflate here produces archives the games cannot
/// read, so libbsa deliberately has no raw-deflate route at all.
result<std::vector<std::byte>> compress(std::span<const std::byte> input) {
    compressor_ptr compressor{libdeflate_alloc_compressor(default_compression_level)};
    if (!compressor) {
        return libbsa::error{libbsa::error_code::io_error, "failed to allocate zlib compressor"};
    }

    const auto bound = libdeflate_zlib_compress_bound(compressor.get(), input.size());
    auto compressed = make_byte_vector(bound, "zlib compressed output");
    if (!compressed) {
        return compressed.error();
    }
    const auto actual =
        libdeflate_zlib_compress(compressor.get(), input.data(), input.size(),
                                 compressed.value().data(), compressed.value().size());
    if (actual == 0) {
        return libbsa::error{libbsa::error_code::io_error, "zlib compression failed"};
    }
    compressed.value().resize(actual);
    return std::move(compressed).value();
}

/// Decompresses an RFC1950 zlib-wrapped stream and requires exactly
/// `expected_size` bytes.
///
/// Malformed data or a mismatched output size returns `format_error`, matching
/// the archive metadata validation format parsers need.
///
/// Two shapes found in vanilla retail archives are tolerated, both of which
/// still honour the exact-size contract:
///
/// - An empty payload decoding to zero bytes. `Fallout - Misc.bsa` stores one
///   zero-length file whose compressed payload is zero bytes long, with no zlib
///   header at all.
/// - A stream whose DEFLATE data is complete and yields exactly
///   `expected_size` bytes but whose four-byte Adler-32 trailer is missing or
///   short. `Fallout - Misc.bsa` contains one such entry. This is the case the
///   reference implementation calls out by name: `TwbBSArchive.DecompressBuf`
///   swallows Delphi zlib's `Buffer error` because "it happens in vanilla
///   'Fallout - Misc.bsa'" (`wbBSArchive.pas:1800-1810`). A trailer that is
///   present but fails verification is still rejected, so genuine corruption
///   does not slip through.
result<std::vector<std::byte>> decompress_exact(std::span<const std::byte> compressed,
                                                std::size_t expected_size) {
    // Vanilla archives store zero-length files as compressed entries with a
    // zero-length payload, which carries no zlib framing to decode.
    if (expected_size == 0U && compressed.empty()) {
        return std::vector<std::byte>{};
    }

    decompressor_ptr decompressor{libdeflate_alloc_decompressor()};
    if (!decompressor) {
        return libbsa::error{libbsa::error_code::io_error, "failed to allocate zlib decompressor"};
    }

    auto output = make_byte_vector(expected_size, "zlib output");
    if (!output) {
        return output.error();
    }
    std::size_t actual_out = 0;
    const auto status =
        libdeflate_zlib_decompress(decompressor.get(), compressed.data(), compressed.size(),
                                   output.value().data(), output.value().size(), &actual_out);
    if (status == LIBDEFLATE_SUCCESS && actual_out == expected_size) {
        return std::move(output).value();
    }
    if (status == LIBDEFLATE_SUCCESS) {
        // The stream decoded cleanly but disagrees with the archive metadata.
        // That is a size contract failure, not the truncated-trailer shape.
        return codec_error();
    }
    return decompress_without_adler32_trailer(decompressor.get(), compressed, expected_size);
}

}  // namespace zlib_codec

namespace lz4_frame_codec {

struct frame_context_deleter {
    void operator()(LZ4F_dctx* context) const noexcept {
        (void)LZ4F_freeDecompressionContext(context);
    }
};

using frame_context_ptr = std::unique_ptr<LZ4F_dctx, frame_context_deleter>;

libbsa::error frame_error() {
    return {libbsa::error_code::format_error,
            "LZ4 frame payload could not be decoded to the expected size"};
}

/// Compresses bytes as an LZ4 frame payload for Skyrim SE/AE-style archives.
result<std::vector<std::byte>> compress(std::span<const std::byte> input) {
    const auto bound = LZ4F_compressFrameBound(input.size(), nullptr);
    if (LZ4F_isError(bound)) {
        return libbsa::error{libbsa::error_code::format_error,
                             "LZ4 frame compression bound failed"};
    }
    auto compressed = make_byte_vector(bound, "LZ4 frame compressed output");
    if (!compressed) {
        return compressed.error();
    }
    const auto actual = LZ4F_compressFrame(compressed.value().data(), compressed.value().size(),
                                           input.data(), input.size(), nullptr);
    if (LZ4F_isError(actual)) {
        return libbsa::error{libbsa::error_code::io_error, "LZ4 frame compression failed"};
    }
    compressed.value().resize(actual);
    return std::move(compressed).value();
}

/// Decompresses an LZ4 frame and requires exactly `expected_size` output bytes.
result<std::vector<std::byte>> decompress_exact(std::span<const std::byte> compressed,
                                                std::size_t expected_size) {
    LZ4F_dctx* raw_context = nullptr;
    const auto create_status = LZ4F_createDecompressionContext(&raw_context, LZ4F_VERSION);
    if (LZ4F_isError(create_status)) {
        return libbsa::error{libbsa::error_code::io_error,
                             "failed to create LZ4 frame decompressor"};
    }
    frame_context_ptr context{raw_context};

    auto output = make_byte_vector(expected_size, "LZ4 frame output");
    if (!output) {
        return output.error();
    }
    std::size_t source_offset = 0;
    std::size_t output_offset = 0;
    std::size_t status = 0;
    do {
        std::size_t source_size = compressed.size() - source_offset;
        std::size_t output_size = output.value().size() - output_offset;
        status = LZ4F_decompress(context.get(), output.value().data() + output_offset, &output_size,
                                 compressed.data() + source_offset, &source_size, nullptr);
        if (LZ4F_isError(status)) {
            return frame_error();
        }
        source_offset += source_size;
        output_offset += output_size;
        if (source_size == 0 && status != 0) {
            return frame_error();
        }
    } while (status != 0 && source_offset < compressed.size());

    if (status != 0 || output_offset != expected_size || source_offset != compressed.size()) {
        return frame_error();
    }
    return std::move(output).value();
}

/// Decompresses an LZ4 frame streamed from `source` and writes exactly
/// `expected_size` bytes to `sink`.
///
/// Decoded scratch output is bounded by `chunk_size`. Malformed frame data,
/// trailing compressed bytes after the endmark, or exact-size mismatches return
/// `format_error`; source and sink errors propagate unchanged. A caller sink
/// may have received partial decoded output before a later frame error is
/// detected.
result<void> decompress_exact_to_sink(const host_file_observation& source,
                                      observed_range stored_range, std::uint64_t expected_size,
                                      libbsa::payload_sink& sink, std::size_t chunk_size) {
    LZ4F_dctx* raw_context = nullptr;
    const auto create_status = LZ4F_createDecompressionContext(&raw_context, LZ4F_VERSION);
    if (LZ4F_isError(create_status)) {
        return libbsa::error{libbsa::error_code::io_error,
                             "failed to create LZ4 frame decompressor"};
    }
    frame_context_ptr context{raw_context};

    const auto description = stored_range.description;
    auto output_buffer_result =
        make_byte_vector(chunk_size, std::string{description} + " decoded scratch buffer");
    if (!output_buffer_result) {
        return output_buffer_result.error();
    }
    auto output_buffer = std::move(output_buffer_result).value();

    std::uint64_t decoded_total = 0U;
    bool fed_any_bytes = false;
    bool frame_finished = false;

    auto consume = [&](std::span<const std::byte> chunk) -> result<void> {
        if (chunk.empty()) {
            return {};
        }
        if (frame_finished) {
            return frame_error();
        }
        fed_any_bytes = true;

        std::size_t source_offset = 0U;
        while (source_offset < chunk.size()) {
            const auto remaining_output = expected_size - decoded_total;
            // Even when remaining_output reaches 0, LZ4F_decompress must keep
            // running with output_capacity == 0 so it can consume and verify
            // the trailing frame endmark and optional content checksum.
            const auto output_capacity = static_cast<std::size_t>(
                std::min<std::uint64_t>(remaining_output, output_buffer.size()));
            std::size_t source_size = chunk.size() - source_offset;
            std::size_t output_size = output_capacity;
            const auto status =
                LZ4F_decompress(context.get(), output_buffer.data(), &output_size,
                                chunk.data() + source_offset, &source_size, nullptr);
            if (LZ4F_isError(status)) {
                return frame_error();
            }
            if (source_size > chunk.size() - source_offset) {
                return frame_error();
            }
            if (source_size == 0U && output_size == 0U && status != 0U) {
                return frame_error();
            }
            if (output_size > output_capacity || output_size > expected_size - decoded_total) {
                return frame_error();
            }

            source_offset += source_size;
            if (output_size != 0U) {
                auto written = write_payload_exact(
                    sink, std::span<const std::byte>{output_buffer.data(), output_size},
                    description);
                if (!written) {
                    return written.error();
                }
                decoded_total += output_size;
            }

            if (status == 0U) {
                if (decoded_total != expected_size || source_offset != chunk.size()) {
                    return frame_error();
                }
                frame_finished = true;
                return {};
            }
        }
        return {};
    };

    auto fed = source.stream(stored_range, consume, chunk_size);
    if (!fed) {
        return fed.error();
    }
    if (!fed_any_bytes) {
        return frame_error();
    }

    // Drain any buffered decoded bytes if the final compressed chunk consumed
    // all source bytes before LZ4F flushed its internal output buffer.
    while (!frame_finished) {
        const auto remaining_output = expected_size - decoded_total;
        const auto output_capacity = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining_output, output_buffer.size()));
        std::byte empty_source{};
        std::size_t source_size = 0U;
        std::size_t output_size = output_capacity;
        const auto status = LZ4F_decompress(context.get(), output_buffer.data(), &output_size,
                                            &empty_source, &source_size, nullptr);
        if (LZ4F_isError(status)) {
            return frame_error();
        }
        if (output_size > output_capacity || output_size > expected_size - decoded_total) {
            return frame_error();
        }
        if (output_size != 0U) {
            auto written = write_payload_exact(
                sink, std::span<const std::byte>{output_buffer.data(), output_size}, description);
            if (!written) {
                return written.error();
            }
            decoded_total += output_size;
        }
        if (status == 0U) {
            frame_finished = true;
            break;
        }
        if (output_size == 0U) {
            return frame_error();
        }
    }

    if (decoded_total != expected_size) {
        return frame_error();
    }
    return {};
}

}  // namespace lz4_frame_codec

namespace lz4_block_codec {

libbsa::error block_error() {
    return {libbsa::error_code::format_error,
            "raw LZ4 block could not be decoded to the expected size"};
}

result<int> checked_int_size(std::size_t size, const char* label,
                             libbsa::error_code code = libbsa::error_code::invalid_argument) {
    if (size > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return libbsa::error{code, std::string{label} + " exceeds LZ4 one-shot size limit"};
    }
    return static_cast<int>(size);
}

/// Compresses bytes as a raw LZ4 block for Starfield BA2 v3-style chunks.
result<std::vector<std::byte>> compress(std::span<const std::byte> input) {
    auto source_size = checked_int_size(input.size(), "input");
    if (!source_size) {
        return source_size.error();
    }
    const auto bound = LZ4_compressBound(source_size.value());
    auto compressed =
        make_byte_vector(static_cast<std::size_t>(bound), "raw LZ4 block compressed output");
    if (!compressed) {
        return compressed.error();
    }
    const auto actual = LZ4_compress_default(reinterpret_cast<const char*>(input.data()),
                                             reinterpret_cast<char*>(compressed.value().data()),
                                             source_size.value(), bound);
    if (actual <= 0) {
        return libbsa::error{libbsa::error_code::io_error, "raw LZ4 block compression failed"};
    }
    compressed.value().resize(static_cast<std::size_t>(actual));
    return std::move(compressed).value();
}

/// Decompresses a raw LZ4 block and requires exactly `expected_size` output
/// bytes.
result<std::vector<std::byte>> decompress_exact(std::span<const std::byte> compressed,
                                                std::size_t expected_size) {
    auto compressed_size = checked_int_size(compressed.size(), "compressed input");
    if (!compressed_size) {
        return compressed_size.error();
    }
    auto output_size =
        checked_int_size(expected_size, "expected output", libbsa::error_code::format_error);
    if (!output_size) {
        return output_size.error();
    }
    auto output = make_byte_vector(expected_size, "raw LZ4 block output");
    if (!output) {
        return output.error();
    }
    const auto actual = LZ4_decompress_safe(reinterpret_cast<const char*>(compressed.data()),
                                            reinterpret_cast<char*>(output.value().data()),
                                            compressed_size.value(), output_size.value());
    if (actual < 0 || static_cast<std::size_t>(actual) != expected_size) {
        return block_error();
    }
    return std::move(output).value();
}

}  // namespace lz4_block_codec

}  // namespace

result<std::vector<std::byte>> compress_payload(compression_method method,
                                                std::span<const std::byte> input) {
    switch (method) {
        case compression_method::none:
            return copy_bytes(input);
        case compression_method::zlib:
            return zlib_codec::compress(input);
        case compression_method::lz4_frame:
            return lz4_frame_codec::compress(input);
        case compression_method::lz4_block:
            return lz4_block_codec::compress(input);
    }
    return unsupported_method_error();
}

result<std::vector<std::byte>> decompress_payload_exact(compression_method method,
                                                        std::span<const std::byte> input,
                                                        std::size_t expected_size) {
    switch (method) {
        case compression_method::none:
            if (input.size() != expected_size) {
                return libbsa::error{libbsa::error_code::format_error,
                                     "uncompressed payload size did not match metadata"};
            }
            return copy_bytes(input);
        case compression_method::zlib:
            return zlib_codec::decompress_exact(input, expected_size);
        case compression_method::lz4_frame:
            return lz4_frame_codec::decompress_exact(input, expected_size);
        case compression_method::lz4_block:
            return lz4_block_codec::decompress_exact(input, expected_size);
    }
    return unsupported_method_error();
}

result<void> decompress_payload_exact_to_sink(compression_method method,
                                              const host_file_observation& source,
                                              observed_range stored_range,
                                              std::uint64_t expected_size,
                                              libbsa::payload_sink& sink, std::size_t chunk_size) {
    if (chunk_size == 0U) {
        return libbsa::error{libbsa::error_code::invalid_argument,
                             std::string{stored_range.description} + " chunk size must be nonzero"};
    }

    switch (method) {
        case compression_method::none:
            if (stored_range.size != expected_size) {
                return libbsa::error{libbsa::error_code::format_error,
                                     "uncompressed payload size did not match metadata"};
            }
            return source.stream(stored_range,
                                 payload_sink_consumer{sink, stored_range.description}, chunk_size);
        case compression_method::lz4_frame:
            return lz4_frame_codec::decompress_exact_to_sink(source, stored_range, expected_size,
                                                             sink, chunk_size);
        case compression_method::zlib:
        case compression_method::lz4_block: {
            auto checked_size = checked_materialized_payload_size(
                expected_size, std::string{stored_range.description} + " decoded payload");
            if (!checked_size) {
                return checked_size.error();
            }
            auto stored = source.read(stored_range);
            if (!stored) {
                return stored.error();
            }
            auto decoded = decompress_payload_exact(method, stored.value(), checked_size.value());
            if (!decoded) {
                return decoded.error();
            }
            return write_payload_chunks(sink, decoded.value(), chunk_size,
                                        stored_range.description);
        }
    }
    return unsupported_method_error();
}

}  // namespace libbsa::detail

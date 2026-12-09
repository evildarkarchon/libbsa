#include <detail/lz4_frame_codec.hpp>

#include <detail/byte_vector.hpp>

#include <lz4frame.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace libbsa::detail {
namespace {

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

}  // namespace

result<std::vector<std::byte>> compress_lz4_frame(std::span<const std::byte> input) {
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

result<std::vector<std::byte>> decompress_lz4_frame_exact(std::span<const std::byte> compressed,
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

result<void> decompress_lz4_frame_exact_to_sink(std::uint64_t expected_size,
                                                libbsa::payload_sink& sink, std::size_t chunk_size,
                                                std::string_view description,
                                                lz4_frame_chunk_feeder_ref feed_chunks) {
    if (chunk_size == 0U) {
        return libbsa::error{libbsa::error_code::invalid_argument,
                             std::string{description} + " chunk size must be nonzero"};
    }
    if (!feed_chunks) {
        return libbsa::error{libbsa::error_code::invalid_argument,
                             std::string{description} + " chunk feeder must not be empty"};
    }

    LZ4F_dctx* raw_context = nullptr;
    const auto create_status = LZ4F_createDecompressionContext(&raw_context, LZ4F_VERSION);
    if (LZ4F_isError(create_status)) {
        return libbsa::error{libbsa::error_code::io_error,
                             "failed to create LZ4 frame decompressor"};
    }
    frame_context_ptr context{raw_context};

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

    auto fed = feed_chunks(consume);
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

}  // namespace libbsa::detail

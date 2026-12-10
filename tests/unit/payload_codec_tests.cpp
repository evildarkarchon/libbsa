#include <catch2/catch_test_macros.hpp>

#include <libbsa/archive.hpp>

#include <detail/host_file.hpp>
#include <detail/payload_codec.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr libbsa::detail::host_file_context payload_codec_host_context{
    "payload codec test failed to open payload", "payload codec test failed to inspect payload",
    "payload codec test failed to read payload", "payload codec test payload changed",
    "payload codec test payload"};

std::vector<std::byte> payload_codec_vector() {
    constexpr std::string_view text = "libbsa explicit payload codec vector";
    std::vector<std::byte> bytes;
    for (int repeat = 0; repeat < 4; ++repeat) {
        std::transform(text.begin(), text.end(), std::back_inserter(bytes),
                       [](char value) { return static_cast<std::byte>(value); });
    }
    return bytes;
}

std::vector<std::byte> zlib_vector() {
    constexpr std::string_view text = "libbsa zlib vector";
    std::vector<std::byte> bytes;
    for (int repeat = 0; repeat < 4; ++repeat) {
        std::transform(text.begin(), text.end(), std::back_inserter(bytes),
                       [](char value) { return static_cast<std::byte>(value); });
    }
    return bytes;
}

std::vector<std::byte> lz4_vector() {
    constexpr std::string_view text = "libbsa lz4 frame and raw block vector";
    std::vector<std::byte> bytes;
    for (int repeat = 0; repeat < 8; ++repeat) {
        std::transform(text.begin(), text.end(), std::back_inserter(bytes),
                       [](char value) { return static_cast<std::byte>(value); });
    }
    return bytes;
}

std::size_t impossible_byte_vector_size() {
    const auto max_size = std::vector<std::byte>{}.max_size();
    if (max_size == (std::numeric_limits<std::size_t>::max)()) {
        SKIP("byte vector max_size cannot be overflowed on this standard library");
    }
    return max_size + 1U;
}

/// Reproduces the `Fallout - Misc.bsa` entry the reference tolerates: a
/// complete DEFLATE stream under a valid zlib header, with the four-byte
/// Adler-32 trailer chopped off entirely.
std::vector<std::byte> without_adler32_trailer(std::vector<std::byte> stream) {
    REQUIRE(stream.size() > 4U);
    stream.resize(stream.size() - 4U);
    return stream;
}

std::vector<std::byte> wrap_with_padding(std::span<const std::byte> payload) {
    std::vector<std::byte> wrapped;
    wrapped.reserve(payload.size() + 2U);
    wrapped.push_back(std::byte{0xA5});
    wrapped.insert(wrapped.end(), payload.begin(), payload.end());
    wrapped.push_back(std::byte{0x5A});
    return wrapped;
}

class recording_sink final : public libbsa::payload_sink {
   public:
    /// Records each accepted write so payload codec tests can verify exact bytes
    /// and chunk bounds.
    libbsa::result<std::size_t> write(std::span<const std::byte> bytes) override {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
        write_sizes_.push_back(bytes.size());
        return bytes.size();
    }

    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return bytes_; }
    [[nodiscard]] const std::vector<std::size_t>& write_sizes() const noexcept {
        return write_sizes_;
    }

   private:
    std::vector<std::byte> bytes_;
    std::vector<std::size_t> write_sizes_;
};

class failing_sink final : public libbsa::payload_sink {
   public:
    libbsa::result<std::size_t> write(std::span<const std::byte>) override {
        return libbsa::error{libbsa::error_code::io_error, "sink write failed"};
    }
};

class partial_sink final : public libbsa::payload_sink {
   public:
    libbsa::result<std::size_t> write(std::span<const std::byte> bytes) override {
        return bytes.empty() ? 0U : bytes.size() - 1U;
    }
};

class temporary_payload_file final {
   public:
    /// Writes `bytes` to a unique temporary file for payload codec sink tests.
    explicit temporary_payload_file(std::span<const std::byte> bytes) : path_{next_temp_path()} {
        std::ofstream output{path_, std::ios::binary | std::ios::trunc};
        REQUIRE(output.good());
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
        REQUIRE(output.good());
    }

    temporary_payload_file(const temporary_payload_file&) = delete;
    temporary_payload_file& operator=(const temporary_payload_file&) = delete;

    ~temporary_payload_file() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

   private:
    static std::filesystem::path next_temp_path() {
        static std::atomic<std::uint64_t> counter{0U};
        return std::filesystem::temp_directory_path() /
               ("libbsa_payload_codec_" +
                std::to_string(counter.fetch_add(1U, std::memory_order_relaxed)) + ".bin");
    }

    std::filesystem::path path_;
};

libbsa::detail::host_file_observation open_observation(const temporary_payload_file& file) {
    auto opened =
        libbsa::detail::host_file_observation::open_native(file.path(), payload_codec_host_context);
    REQUIRE(opened.has_value());
    return std::move(opened).value();
}

}  // namespace

TEST_CASE("payload_codec dispatches explicit codec methods", "[unit][compression][payload-codec]") {
    const auto original = payload_codec_vector();
    for (auto method :
         {libbsa::detail::compression_method::zlib, libbsa::detail::compression_method::lz4_frame,
          libbsa::detail::compression_method::lz4_block}) {
        auto compressed = libbsa::detail::compress_payload(method, original);
        REQUIRE(compressed);
        auto decoded =
            libbsa::detail::decompress_payload_exact(method, compressed.value(), original.size());
        REQUIRE(decoded);
        REQUIRE(decoded.value() == original);
    }
}

TEST_CASE("payload_codec none method preserves exact input bytes",
          "[unit][compression][payload-codec]") {
    const auto original = payload_codec_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::none, original);
    REQUIRE(compressed);
    REQUIRE(compressed.value() == original);

    auto decoded = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::none, original, original.size());
    REQUIRE(decoded);
    REQUIRE(decoded.value() == original);

    auto wrong_size = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::none, original, original.size() + 1);
    REQUIRE_FALSE(wrong_size);
    REQUIRE(wrong_size.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec sink route streams uncompressed payloads and validates size",
          "[unit][compression][payload-codec][sink]") {
    constexpr std::size_t chunk_size = 19U;
    const auto original = payload_codec_vector();
    const auto wrapped = wrap_with_padding(original);
    temporary_payload_file file{wrapped};
    const auto observation = open_observation(file);

    recording_sink sink;
    auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
        libbsa::detail::compression_method::none, observation,
        libbsa::detail::observed_range{1U, original.size(), "payload codec uncompressed payload"},
        original.size(), sink, chunk_size);

    REQUIRE(decoded);
    REQUIRE(sink.bytes() == original);
    REQUIRE_FALSE(sink.write_sizes().empty());
    for (const auto write_size : sink.write_sizes()) {
        REQUIRE(write_size <= chunk_size);
    }

    recording_sink mismatch_sink;
    auto mismatch = libbsa::detail::decompress_payload_exact_to_sink(
        libbsa::detail::compression_method::none, observation,
        libbsa::detail::observed_range{1U, original.size(), "payload codec uncompressed mismatch"},
        original.size() + 1U, mismatch_sink, chunk_size);
    REQUIRE_FALSE(mismatch);
    CHECK(mismatch.error().code == libbsa::error_code::format_error);
    CHECK(mismatch_sink.bytes().empty());
}

TEST_CASE("payload_codec sink route streams LZ4 frame payloads",
          "[unit][compression][payload-codec][sink]") {
    constexpr std::size_t chunk_size = 19U;
    const auto original = payload_codec_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original);
    REQUIRE(compressed);
    const auto wrapped = wrap_with_padding(compressed.value());
    temporary_payload_file file{wrapped};
    const auto observation = open_observation(file);
    recording_sink sink;

    auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
        libbsa::detail::compression_method::lz4_frame, observation,
        libbsa::detail::observed_range{1U, compressed.value().size(),
                                       "payload codec LZ4 frame payload"},
        original.size(), sink, chunk_size);

    REQUIRE(decoded);
    REQUIRE(sink.bytes() == original);
    REQUIRE_FALSE(sink.write_sizes().empty());
    for (const auto write_size : sink.write_sizes()) {
        REQUIRE(write_size <= chunk_size);
    }
}

TEST_CASE("payload_codec sink fallbacks preserve bytes and exact-size errors",
          "[unit][compression][payload-codec][sink]") {
    constexpr std::size_t chunk_size = 23U;
    const auto original = payload_codec_vector();
    for (const auto method : {libbsa::detail::compression_method::zlib,
                              libbsa::detail::compression_method::lz4_block}) {
        auto compressed = libbsa::detail::compress_payload(method, original);
        REQUIRE(compressed);
        const auto wrapped = wrap_with_padding(compressed.value());
        temporary_payload_file file{wrapped};
        const auto observation = open_observation(file);

        recording_sink sink;
        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{1U, compressed.value().size(),
                                           "payload codec fallback payload"},
            original.size(), sink, chunk_size);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
        REQUIRE_FALSE(sink.write_sizes().empty());
        for (const auto write_size : sink.write_sizes()) {
            REQUIRE(write_size <= chunk_size);
        }

        recording_sink mismatch_sink;
        auto mismatch = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{1U, compressed.value().size(),
                                           "payload codec fallback payload mismatch"},
            original.size() - 1U, mismatch_sink, chunk_size);
        REQUIRE_FALSE(mismatch);
        REQUIRE(mismatch.error().code == libbsa::error_code::format_error);
    }
}

TEST_CASE("payload_codec sink route rejects out-of-bounds ranges and zero chunk size",
          "[unit][malformed][compression][payload-codec][sink]") {
    const auto original = payload_codec_vector();
    temporary_payload_file file{original};
    const auto observation = open_observation(file);

    for (const auto method :
         {libbsa::detail::compression_method::none, libbsa::detail::compression_method::zlib,
          libbsa::detail::compression_method::lz4_frame,
          libbsa::detail::compression_method::lz4_block}) {
        recording_sink oob_sink;
        auto oob = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{original.size(), 1U, "oob payload codec span"}, 1U,
            oob_sink, 16U);
        REQUIRE_FALSE(oob);
        CHECK(oob.error().code == libbsa::error_code::format_error);
        CHECK(oob.error().message.find("oob payload codec span") != std::string::npos);

        recording_sink zero_chunk_sink;
        auto zero_chunk = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{0U, original.size(), "zero-chunk payload codec span"},
            original.size(), zero_chunk_sink, 0U);
        REQUIRE_FALSE(zero_chunk);
        CHECK(zero_chunk.error().code == libbsa::error_code::invalid_argument);
    }
}

TEST_CASE("payload_codec rejects unsupported explicit enum values",
          "[unit][malformed][compression][payload-codec]") {
    const auto original = payload_codec_vector();
    const auto unsupported = static_cast<libbsa::detail::compression_method>(255);

    auto compressed = libbsa::detail::compress_payload(unsupported, original);
    REQUIRE_FALSE(compressed);
    REQUIRE(compressed.error().code == libbsa::error_code::invalid_argument);

    auto decoded = libbsa::detail::decompress_payload_exact(unsupported, original, original.size());
    REQUIRE_FALSE(decoded);
    REQUIRE(decoded.error().code == libbsa::error_code::invalid_argument);

    temporary_payload_file file{original};
    const auto observation = open_observation(file);
    recording_sink sink;
    auto sink_decoded = libbsa::detail::decompress_payload_exact_to_sink(
        unsupported, observation,
        libbsa::detail::observed_range{0U, original.size(), "unsupported payload codec payload"},
        original.size(), sink, 8U);
    REQUIRE_FALSE(sink_decoded);
    REQUIRE(sink_decoded.error().code == libbsa::error_code::invalid_argument);
}

TEST_CASE("payload_codec zlib emits RFC1950-framed streams", "[unit][compression][zlib]") {
    const auto original = zlib_vector();

    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);
    REQUIRE(compressed.value().size() >= 6U);

    // Bethesda archives store zlib-wrapped payloads, so the writer must emit a
    // valid RFC1950 header: CM == 8 and the two header bytes a multiple of 31.
    const auto cmf = std::to_integer<std::uint32_t>(compressed.value()[0]);
    const auto flg = std::to_integer<std::uint32_t>(compressed.value()[1]);
    CHECK((cmf & 0x0FU) == 8U);
    CHECK((((cmf << 8U) | flg) % 31U) == 0U);
}

TEST_CASE("payload_codec zlib round trips exact-size payloads", "[unit][compression][zlib]") {
    const auto original = zlib_vector();

    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);
    auto decompressed = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, compressed.value(), original.size());

    REQUIRE(decompressed);
    REQUIRE(decompressed.value() == original);
}

TEST_CASE("payload_codec zlib rejects raw deflate payloads",
          "[unit][malformed][compression][zlib]") {
    const auto original = zlib_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);

    // Strip the RFC1950 header to leave a bare RFC1951 stream. libbsa decoded
    // BA2 payloads this way before issue #42; the zlib route must not accept it.
    std::vector<std::byte> raw_deflate(compressed.value().begin() + 2, compressed.value().end());
    auto decompressed = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, raw_deflate, original.size());

    REQUIRE_FALSE(decompressed);
    REQUIRE(decompressed.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec zlib rejects truncated and exact-size mismatches",
          "[unit][malformed][compression][zlib]") {
    const auto original = zlib_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);

    auto truncated_bytes = compressed.value();
    truncated_bytes.resize(truncated_bytes.size() / 2);
    auto truncated = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, truncated_bytes, original.size());
    REQUIRE_FALSE(truncated);
    REQUIRE(truncated.error().code == libbsa::error_code::format_error);

    auto too_large = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, compressed.value(), original.size() + 1);
    REQUIRE_FALSE(too_large);
    REQUIRE(too_large.error().code == libbsa::error_code::format_error);

    auto too_small = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, compressed.value(), original.size() - 1);
    REQUIRE_FALSE(too_small);
    REQUIRE(too_small.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec zlib tolerates a missing Adler-32 trailer at the exact size",
          "[unit][compression][zlib][compatibility]") {
    const auto original = zlib_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);

    auto trimmed = without_adler32_trailer(compressed.value());
    auto decompressed = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, trimmed, original.size());

    REQUIRE(decompressed);
    REQUIRE(decompressed.value() == original);

    // The tolerance is only for the trailer, not for the size contract.
    auto wrong_size = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, trimmed, original.size() - 1);
    REQUIRE_FALSE(wrong_size);
    REQUIRE(wrong_size.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec zlib rejects a present but corrupt Adler-32 trailer",
          "[unit][malformed][compression][zlib]") {
    const auto original = zlib_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::zlib, original);
    REQUIRE(compressed);

    // A full-length trailer that fails verification is corruption, not the
    // vanilla short-stream shape, so the missing-trailer tolerance must not
    // cover it.
    auto corrupted = compressed.value();
    corrupted.back() =
        static_cast<std::byte>(std::to_integer<std::uint32_t>(corrupted.back()) ^ 0xFFU);
    auto decompressed = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, corrupted, original.size());

    REQUIRE_FALSE(decompressed);
    REQUIRE(decompressed.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec zlib decodes an empty payload to zero bytes",
          "[unit][compression][zlib][compatibility]") {
    // Vanilla Fallout - Misc.bsa stores a zero-length file as a compressed
    // entry whose payload is zero bytes long, with no zlib header at all.
    auto decompressed =
        libbsa::detail::decompress_payload_exact(libbsa::detail::compression_method::zlib, {}, 0U);

    REQUIRE(decompressed);
    CHECK(decompressed.value().empty());
}

TEST_CASE("payload_codec zlib rejects an empty payload when bytes are expected",
          "[unit][malformed][compression][zlib]") {
    auto decompressed =
        libbsa::detail::decompress_payload_exact(libbsa::detail::compression_method::zlib, {}, 1U);

    REQUIRE_FALSE(decompressed);
    REQUIRE(decompressed.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec zlib translates impossible output allocations",
          "[unit][malformed][compression][zlib][allocation]") {
    auto decompressed = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::zlib, {}, impossible_byte_vector_size());
    REQUIRE_FALSE(decompressed);
    REQUIRE(decompressed.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec lz4 frame and raw block round trip independently",
          "[unit][compression][lz4]") {
    const auto original = lz4_vector();

    auto frame =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original);
    REQUIRE(frame);
    auto frame_decoded = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_frame, frame.value(), original.size());
    REQUIRE(frame_decoded);
    REQUIRE(frame_decoded.value() == original);

    auto raw_block =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_block, original);
    REQUIRE(raw_block);
    auto block_decoded = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_block, raw_block.value(), original.size());
    REQUIRE(block_decoded);
    REQUIRE(block_decoded.value() == original);
}

TEST_CASE("payload_codec lz4 rejects malformed frame and raw block payloads",
          "[unit][malformed][compression][lz4]") {
    const auto original = lz4_vector();
    auto frame =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original)
            .value();
    auto raw_block =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_block, original)
            .value();

    frame.resize(frame.size() / 2);
    raw_block.resize(raw_block.size() / 2);

    auto bad_frame = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_frame, frame, original.size());
    REQUIRE_FALSE(bad_frame);
    REQUIRE(bad_frame.error().code == libbsa::error_code::format_error);

    auto bad_block = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_block, raw_block, original.size());
    REQUIRE_FALSE(bad_block);
    REQUIRE(bad_block.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec lz4 frame exact-to-sink streams bounded chunks",
          "[unit][compression][lz4][sink]") {
    const auto original = lz4_vector();
    auto frame =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original);
    REQUIRE(frame);

    SECTION("multi-chunk slices write bounded decoded chunks") {
        constexpr std::size_t chunk_size = 17U;
        temporary_payload_file file{frame.value()};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.value().size(), "test LZ4 frame payload"},
            original.size(), sink, chunk_size);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
        REQUIRE_FALSE(sink.write_sizes().empty());
        for (const auto write_size : sink.write_sizes()) {
            REQUIRE(write_size <= chunk_size);
        }
    }

    SECTION("1-byte slices split frame headers, blocks, and endmark cleanly") {
        constexpr std::size_t chunk_size = 1U;
        temporary_payload_file file{frame.value()};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.value().size(), "1-byte LZ4 frame payload"},
            original.size(), sink, chunk_size);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
        REQUIRE_FALSE(sink.write_sizes().empty());
        for (const auto write_size : sink.write_sizes()) {
            REQUIRE(write_size <= chunk_size);
        }
    }

    SECTION("zero-byte payload frame decodes cleanly") {
        auto empty_frame =
            libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, {});
        REQUIRE(empty_frame);
        temporary_payload_file file{empty_frame.value()};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, empty_frame.value().size(),
                                           "empty LZ4 frame payload"},
            0U, sink, 2U);

        REQUIRE(decoded);
        REQUIRE(sink.bytes().empty());
    }
}

TEST_CASE(
    "payload_codec lz4 frame exact-to-sink rejects malformed, trailing, and mismatched frames",
    "[unit][malformed][compression][lz4][sink]") {
    const auto original = lz4_vector();

    SECTION("truncated frame") {
        auto frame = libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame,
                                                      original)
                         .value();
        frame.resize(frame.size() / 2U);
        temporary_payload_file file{frame};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "truncated LZ4 frame payload"},
            original.size(), sink, 13U);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("zero-byte stored range") {
        temporary_payload_file file{{}};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, 0U, "empty-stream LZ4 frame payload"}, 0U, sink,
            13U);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("trailing compressed bytes appended inside final chunk") {
        auto frame = libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame,
                                                      original)
                         .value();
        frame.push_back(std::byte{0x5A});
        temporary_payload_file file{frame};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(),
                                           "trailing-same-chunk LZ4 frame payload"},
            original.size(), sink, frame.size());

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("trailing compressed bytes delivered in a subsequent chunk after endmark") {
        auto frame = libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame,
                                                      original)
                         .value();
        const auto frame_size = frame.size();
        frame.push_back(std::byte{0xA5});
        temporary_payload_file file{frame};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(),
                                           "trailing-next-chunk LZ4 frame payload"},
            original.size(), sink, frame_size);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("undersized expected_size rejects overproducing frame") {
        auto frame = libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame,
                                                      original)
                         .value();
        temporary_payload_file file{frame};
        const auto observation = open_observation(file);
        recording_sink sink;
        const auto declared_size = original.size() - 1U;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "overproducing LZ4 frame payload"},
            declared_size, sink, 13U);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
        REQUIRE(sink.bytes().size() <= declared_size);
    }

    SECTION("oversized expected_size rejects short frame") {
        auto frame = libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame,
                                                      original)
                         .value();
        temporary_payload_file file{frame};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "underproducing LZ4 frame payload"},
            original.size() + 1U, sink, 13U);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("raw LZ4 block is not a frame") {
        auto raw_block = libbsa::detail::compress_payload(
                             libbsa::detail::compression_method::lz4_block, original)
                             .value();
        temporary_payload_file file{raw_block};
        const auto observation = open_observation(file);
        recording_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, raw_block.size(), "non-frame LZ4 payload"},
            original.size(), sink, 13U);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }
}

TEST_CASE("payload_codec lz4 frame exact-to-sink propagates sink and argument errors",
          "[unit][malformed][compression][lz4][sink]") {
    const auto original = lz4_vector();
    auto frame =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original)
            .value();
    temporary_payload_file file{frame};
    const auto observation = open_observation(file);

    SECTION("sink write error propagates unchanged") {
        failing_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "sink error LZ4 frame payload"},
            original.size(), sink, 16U);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::io_error);
        CHECK(decoded.error().message == "sink write failed");
    }

    SECTION("partial sink write returns io_error") {
        partial_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "partial sink LZ4 frame payload"},
            original.size(), sink, 16U);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::io_error);
    }

    SECTION("zero chunk size is rejected before writing to sink") {
        failing_sink sink;

        auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
            libbsa::detail::compression_method::lz4_frame, observation,
            libbsa::detail::observed_range{0U, frame.size(), "zero-chunk LZ4 frame payload"},
            original.size(), sink, 0U);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::invalid_argument);
    }
}

TEST_CASE("payload_codec lz4 rejects cross-format and exact-size mismatches",
          "[unit][malformed][compression][lz4]") {
    const auto original = lz4_vector();
    auto frame =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original)
            .value();
    auto raw_block =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_block, original)
            .value();

    auto raw_as_frame = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_frame, raw_block, original.size());
    REQUIRE_FALSE(raw_as_frame);
    REQUIRE(raw_as_frame.error().code == libbsa::error_code::format_error);

    auto frame_as_raw = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_block, frame, original.size());
    REQUIRE_FALSE(frame_as_raw);
    REQUIRE(frame_as_raw.error().code == libbsa::error_code::format_error);

    auto frame_wrong_size = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_frame, frame, original.size() + 1);
    REQUIRE_FALSE(frame_wrong_size);
    REQUIRE(frame_wrong_size.error().code == libbsa::error_code::format_error);

    auto block_wrong_size = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_block, raw_block, original.size() - 1);
    REQUIRE_FALSE(block_wrong_size);
    REQUIRE(block_wrong_size.error().code == libbsa::error_code::format_error);
}

TEST_CASE("payload_codec lz4 translates impossible output allocations",
          "[unit][malformed][compression][lz4][allocation]") {
    const auto impossible_size = impossible_byte_vector_size();

    auto frame = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_frame, {}, impossible_size);
    REQUIRE_FALSE(frame);
    REQUIRE(frame.error().code == libbsa::error_code::format_error);

    auto block = libbsa::detail::decompress_payload_exact(
        libbsa::detail::compression_method::lz4_block, {}, impossible_size);
    REQUIRE_FALSE(block);
    REQUIRE(block.error().code == libbsa::error_code::format_error);
}

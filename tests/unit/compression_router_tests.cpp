#include <catch2/catch_test_macros.hpp>

#include <libbsa/archive.hpp>

#include <detail/compression_router.hpp>
#include <detail/host_file.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

constexpr libbsa::detail::host_file_context router_host_context{
    "router test failed to open payload", "router test failed to inspect payload",
    "router test failed to read payload", "router test payload changed", "router test payload"};

std::vector<std::byte> router_vector() {
    constexpr std::string_view text = "libbsa explicit compression router vector";
    std::vector<std::byte> bytes;
    for (int repeat = 0; repeat < 4; ++repeat) {
        std::transform(text.begin(), text.end(), std::back_inserter(bytes),
                       [](char value) { return static_cast<std::byte>(value); });
    }
    return bytes;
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
    /// Records each accepted write so router tests can verify exact bytes and
    /// chunk bounds.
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

class temporary_payload_file final {
   public:
    /// Writes `bytes` to a unique temporary file for router sink tests.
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
               ("libbsa_compression_router_" +
                std::to_string(counter.fetch_add(1U, std::memory_order_relaxed)) + ".bin");
    }

    std::filesystem::path path_;
};

libbsa::detail::host_file_observation open_observation(const temporary_payload_file& file) {
    auto opened =
        libbsa::detail::host_file_observation::open_native(file.path(), router_host_context);
    REQUIRE(opened.has_value());
    return std::move(opened).value();
}

}  // namespace

TEST_CASE("compression_router dispatches explicit codec methods",
          "[unit][compression][compression-router]") {
    const auto original = router_vector();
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

TEST_CASE("compression_router none method preserves exact input bytes",
          "[unit][compression][compression-router]") {
    const auto original = router_vector();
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

TEST_CASE("compression_router sink route streams uncompressed payloads and validates size",
          "[unit][compression][compression-router][sink]") {
    constexpr std::size_t chunk_size = 19U;
    const auto original = router_vector();
    const auto wrapped = wrap_with_padding(original);
    temporary_payload_file file{wrapped};
    const auto observation = open_observation(file);

    recording_sink sink;
    auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
        libbsa::detail::compression_method::none, observation,
        libbsa::detail::observed_range{1U, original.size(), "router uncompressed payload"},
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
        libbsa::detail::observed_range{1U, original.size(), "router uncompressed mismatch"},
        original.size() + 1U, mismatch_sink, chunk_size);
    REQUIRE_FALSE(mismatch);
    CHECK(mismatch.error().code == libbsa::error_code::format_error);
    CHECK(mismatch_sink.bytes().empty());
}

TEST_CASE("compression_router sink route streams LZ4 frame payloads",
          "[unit][compression][compression-router][sink]") {
    constexpr std::size_t chunk_size = 19U;
    const auto original = router_vector();
    auto compressed =
        libbsa::detail::compress_payload(libbsa::detail::compression_method::lz4_frame, original);
    REQUIRE(compressed);
    const auto wrapped = wrap_with_padding(compressed.value());
    temporary_payload_file file{wrapped};
    const auto observation = open_observation(file);
    recording_sink sink;

    auto decoded = libbsa::detail::decompress_payload_exact_to_sink(
        libbsa::detail::compression_method::lz4_frame, observation,
        libbsa::detail::observed_range{1U, compressed.value().size(), "router LZ4 frame payload"},
        original.size(), sink, chunk_size);

    REQUIRE(decoded);
    REQUIRE(sink.bytes() == original);
    REQUIRE_FALSE(sink.write_sizes().empty());
    for (const auto write_size : sink.write_sizes()) {
        REQUIRE(write_size <= chunk_size);
    }
}

TEST_CASE("compression_router sink fallbacks preserve bytes and exact-size errors",
          "[unit][compression][compression-router][sink]") {
    constexpr std::size_t chunk_size = 23U;
    const auto original = router_vector();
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
                                           "router fallback payload"},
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
                                           "router fallback payload mismatch"},
            original.size() - 1U, mismatch_sink, chunk_size);
        REQUIRE_FALSE(mismatch);
        REQUIRE(mismatch.error().code == libbsa::error_code::format_error);
    }
}

TEST_CASE("compression_router sink route rejects out-of-bounds ranges and zero chunk size",
          "[unit][malformed][compression][compression-router][sink]") {
    const auto original = router_vector();
    temporary_payload_file file{original};
    const auto observation = open_observation(file);

    for (const auto method :
         {libbsa::detail::compression_method::none, libbsa::detail::compression_method::zlib,
          libbsa::detail::compression_method::lz4_frame,
          libbsa::detail::compression_method::lz4_block}) {
        recording_sink oob_sink;
        auto oob = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{original.size(), 1U, "oob router span"}, 1U, oob_sink,
            16U);
        REQUIRE_FALSE(oob);
        CHECK(oob.error().code == libbsa::error_code::format_error);
        CHECK(oob.error().message.find("oob router span") != std::string::npos);

        recording_sink zero_chunk_sink;
        auto zero_chunk = libbsa::detail::decompress_payload_exact_to_sink(
            method, observation,
            libbsa::detail::observed_range{0U, original.size(), "zero-chunk router span"},
            original.size(), zero_chunk_sink, 0U);
        REQUIRE_FALSE(zero_chunk);
        CHECK(zero_chunk.error().code == libbsa::error_code::invalid_argument);
    }
}

TEST_CASE("compression_router rejects unsupported explicit enum values",
          "[unit][malformed][compression][compression-router]") {
    const auto original = router_vector();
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
        libbsa::detail::observed_range{0U, original.size(), "unsupported router payload"},
        original.size(), sink, 8U);
    REQUIRE_FALSE(sink_decoded);
    REQUIRE(sink_decoded.error().code == libbsa::error_code::invalid_argument);
}

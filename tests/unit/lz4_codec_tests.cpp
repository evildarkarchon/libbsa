#include <catch2/catch_test_macros.hpp>

#include <libbsa/archive.hpp>

#include <detail/byte_vector.hpp>
#include <detail/lz4_block_codec.hpp>
#include <detail/lz4_frame_codec.hpp>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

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

class recording_sink final : public libbsa::payload_sink {
   public:
    /// Records each accepted write so tests can verify exact bytes and chunk
    /// bounds.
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

/// Returns an in-memory feeder delivering `bytes` in chunks of at most `slice_size`.
auto slice_feeder(std::span<const std::byte> bytes, std::size_t slice_size) {
    return [bytes, slice_size](libbsa::detail::chunk_consumer_ref consume) -> libbsa::result<void> {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            const auto count = (std::min)(slice_size, bytes.size() - offset);
            auto status = consume(bytes.subspan(offset, count));
            if (!status) {
                return status.error();
            }
            offset += count;
        }
        return {};
    };
}

}  // namespace

TEST_CASE("lz4_codec frame and raw block round trip independently", "[unit][compression][lz4]") {
    const auto original = lz4_vector();

    auto frame = libbsa::detail::compress_lz4_frame(original);
    REQUIRE(frame);
    auto frame_decoded = libbsa::detail::decompress_lz4_frame_exact(frame.value(), original.size());
    REQUIRE(frame_decoded);
    REQUIRE(frame_decoded.value() == original);

    auto raw_block = libbsa::detail::compress_lz4_block(original);
    REQUIRE(raw_block);
    auto block_decoded =
        libbsa::detail::decompress_lz4_block_exact(raw_block.value(), original.size());
    REQUIRE(block_decoded);
    REQUIRE(block_decoded.value() == original);
}

TEST_CASE("lz4_codec rejects malformed frame and raw block payloads",
          "[unit][malformed][compression][lz4]") {
    const auto original = lz4_vector();
    auto frame = libbsa::detail::compress_lz4_frame(original).value();
    auto raw_block = libbsa::detail::compress_lz4_block(original).value();

    frame.resize(frame.size() / 2);
    raw_block.resize(raw_block.size() / 2);

    auto bad_frame = libbsa::detail::decompress_lz4_frame_exact(frame, original.size());
    REQUIRE_FALSE(bad_frame);
    REQUIRE(bad_frame.error().code == libbsa::error_code::format_error);

    auto bad_block = libbsa::detail::decompress_lz4_block_exact(raw_block, original.size());
    REQUIRE_FALSE(bad_block);
    REQUIRE(bad_block.error().code == libbsa::error_code::format_error);
}

TEST_CASE("lz4_codec frame exact-to-sink streams bounded chunks without disk I/O",
          "[unit][compression][lz4][sink]") {
    const auto original = lz4_vector();
    auto frame = libbsa::detail::compress_lz4_frame(original);
    REQUIRE(frame);

    SECTION("multi-chunk slices write bounded decoded chunks") {
        constexpr std::size_t chunk_size = 17U;
        recording_sink sink;
        auto feed = slice_feeder(frame.value(), 17U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, chunk_size, "test LZ4 frame payload", feed);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
        REQUIRE_FALSE(sink.write_sizes().empty());
        for (const auto write_size : sink.write_sizes()) {
            REQUIRE(write_size <= chunk_size);
        }
    }

    SECTION("1-byte slices split frame headers, blocks, and endmark cleanly") {
        constexpr std::size_t chunk_size = 7U;
        recording_sink sink;
        auto feed = slice_feeder(frame.value(), 1U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, chunk_size, "1-byte LZ4 frame payload", feed);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
        REQUIRE_FALSE(sink.write_sizes().empty());
        for (const auto write_size : sink.write_sizes()) {
            REQUIRE(write_size <= chunk_size);
        }
    }

    SECTION("empty intermediate slices are tolerated") {
        recording_sink sink;
        const auto compressed = std::span<const std::byte>{frame.value()};
        const auto split = compressed.size() / 2U;
        auto feed = [&](libbsa::detail::chunk_consumer_ref consume) -> libbsa::result<void> {
            auto status = consume({});
            if (!status) {
                return status.error();
            }
            status = consume(compressed.first(split));
            if (!status) {
                return status.error();
            }
            status = consume({});
            if (!status) {
                return status.error();
            }
            return consume(compressed.subspan(split));
        };

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 19U, "empty-slice LZ4 frame payload", feed);

        REQUIRE(decoded);
        REQUIRE(sink.bytes() == original);
    }

    SECTION("zero-byte payload frame decodes cleanly") {
        auto empty_frame = libbsa::detail::compress_lz4_frame({});
        REQUIRE(empty_frame);
        recording_sink sink;
        auto feed = slice_feeder(empty_frame.value(), 2U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            0U, sink, 8U, "empty LZ4 frame payload", feed);

        REQUIRE(decoded);
        REQUIRE(sink.bytes().empty());
    }
}

TEST_CASE("lz4_codec frame exact-to-sink rejects malformed, trailing, and mismatched frames",
          "[unit][malformed][compression][lz4][sink]") {
    const auto original = lz4_vector();

    SECTION("truncated frame") {
        auto frame = libbsa::detail::compress_lz4_frame(original).value();
        frame.resize(frame.size() / 2U);
        recording_sink sink;
        auto feed = slice_feeder(frame, 13U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 13U, "truncated LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("feeder producing zero compressed bytes") {
        recording_sink sink;
        auto feed = [](libbsa::detail::chunk_consumer_ref) -> libbsa::result<void> { return {}; };

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            0U, sink, 13U, "empty-stream LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("trailing compressed bytes appended inside final chunk") {
        auto frame = libbsa::detail::compress_lz4_frame(original).value();
        frame.push_back(std::byte{0x5A});
        recording_sink sink;
        auto feed = slice_feeder(frame, frame.size());

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 32U, "trailing-same-chunk LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("trailing compressed bytes delivered in a subsequent chunk after endmark") {
        auto frame = libbsa::detail::compress_lz4_frame(original).value();
        const std::byte trailing{0xA5};
        recording_sink sink;
        auto feed = [&](libbsa::detail::chunk_consumer_ref consume) -> libbsa::result<void> {
            auto status = consume(frame);
            if (!status) {
                return status.error();
            }
            return consume(std::span<const std::byte>{&trailing, 1U});
        };

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 32U, "trailing-next-chunk LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("undersized expected_size rejects overproducing frame") {
        auto frame = libbsa::detail::compress_lz4_frame(original).value();
        recording_sink sink;
        const auto declared_size = original.size() - 1U;
        auto feed = slice_feeder(frame, 13U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            declared_size, sink, 13U, "overproducing LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
        REQUIRE(sink.bytes().size() <= declared_size);
    }

    SECTION("oversized expected_size rejects short frame") {
        auto frame = libbsa::detail::compress_lz4_frame(original).value();
        recording_sink sink;
        auto feed = slice_feeder(frame, 13U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size() + 1U, sink, 13U, "underproducing LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }

    SECTION("raw LZ4 block is not a frame") {
        auto raw_block = libbsa::detail::compress_lz4_block(original).value();
        recording_sink sink;
        auto feed = slice_feeder(raw_block, 13U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 13U, "non-frame LZ4 payload", feed);

        REQUIRE_FALSE(decoded);
        REQUIRE(decoded.error().code == libbsa::error_code::format_error);
    }
}

TEST_CASE("lz4_codec frame exact-to-sink propagates feeder, sink, and argument errors",
          "[unit][malformed][compression][lz4][sink]") {
    const auto original = lz4_vector();
    auto frame = libbsa::detail::compress_lz4_frame(original).value();

    SECTION("mid-stream feeder error propagates unchanged") {
        recording_sink sink;
        const auto split = frame.size() / 2U;
        auto feed = [&](libbsa::detail::chunk_consumer_ref consume) -> libbsa::result<void> {
            auto status = consume(std::span<const std::byte>{frame.data(), split});
            if (!status) {
                return status.error();
            }
            return libbsa::error{libbsa::error_code::io_error, "feeder failed mid-stream"};
        };

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 16U, "mid-stream error LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::io_error);
        CHECK(decoded.error().message == "feeder failed mid-stream");
    }

    SECTION("sink write error propagates unchanged") {
        failing_sink sink;
        auto feed = slice_feeder(frame, 16U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 16U, "sink error LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::io_error);
        CHECK(decoded.error().message == "sink write failed");
    }

    SECTION("partial sink write returns io_error") {
        partial_sink sink;
        auto feed = slice_feeder(frame, 16U);

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 16U, "partial sink LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::io_error);
    }

    SECTION("zero chunk size is rejected before invoking feeder") {
        recording_sink sink;
        bool feeder_invoked = false;
        auto feed = [&](libbsa::detail::chunk_consumer_ref) -> libbsa::result<void> {
            feeder_invoked = true;
            return {};
        };

        auto decoded = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 0U, "zero-chunk LZ4 frame payload", feed);

        REQUIRE_FALSE(decoded);
        CHECK(decoded.error().code == libbsa::error_code::invalid_argument);
        CHECK_FALSE(feeder_invoked);
    }

    SECTION("empty feeder reference is rejected") {
        recording_sink sink;
        auto empty_default = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 16U, "empty-feeder LZ4 frame payload",
            libbsa::detail::lz4_frame_chunk_feeder_ref{});
        REQUIRE_FALSE(empty_default);
        CHECK(empty_default.error().code == libbsa::error_code::invalid_argument);

        auto empty_fn = libbsa::detail::decompress_lz4_frame_exact_to_sink(
            original.size(), sink, 16U, "null-feeder LZ4 frame payload",
            libbsa::detail::lz4_frame_chunk_feeder_ref{
                static_cast<libbsa::detail::lz4_frame_chunk_feeder_ref::function_pointer>(
                    nullptr)});
        REQUIRE_FALSE(empty_fn);
        CHECK(empty_fn.error().code == libbsa::error_code::invalid_argument);
    }
}

TEST_CASE("lz4_codec rejects cross-format and exact-size mismatches",
          "[unit][malformed][compression][lz4]") {
    const auto original = lz4_vector();
    auto frame = libbsa::detail::compress_lz4_frame(original).value();
    auto raw_block = libbsa::detail::compress_lz4_block(original).value();

    auto raw_as_frame = libbsa::detail::decompress_lz4_frame_exact(raw_block, original.size());
    REQUIRE_FALSE(raw_as_frame);
    REQUIRE(raw_as_frame.error().code == libbsa::error_code::format_error);

    auto frame_as_raw = libbsa::detail::decompress_lz4_block_exact(frame, original.size());
    REQUIRE_FALSE(frame_as_raw);
    REQUIRE(frame_as_raw.error().code == libbsa::error_code::format_error);

    auto frame_wrong_size = libbsa::detail::decompress_lz4_frame_exact(frame, original.size() + 1);
    REQUIRE_FALSE(frame_wrong_size);
    REQUIRE(frame_wrong_size.error().code == libbsa::error_code::format_error);

    auto block_wrong_size =
        libbsa::detail::decompress_lz4_block_exact(raw_block, original.size() - 1);
    REQUIRE_FALSE(block_wrong_size);
    REQUIRE(block_wrong_size.error().code == libbsa::error_code::format_error);
}

TEST_CASE("byte_vector helpers translate impossible byte-buffer growth",
          "[unit][allocation][byte_vector]") {
    const auto impossible_size = impossible_byte_vector_size();

    auto allocated = libbsa::detail::make_byte_vector(impossible_size, "test byte allocation");
    REQUIRE_FALSE(allocated);
    REQUIRE(allocated.error().code == libbsa::error_code::format_error);

    std::vector<std::byte> reserved_bytes;
    auto reserved =
        libbsa::detail::reserve_byte_vector(reserved_bytes, impossible_size, "test byte reserve");
    REQUIRE_FALSE(reserved);
    REQUIRE(reserved.error().code == libbsa::error_code::format_error);

    const std::byte source{};
    auto appended = libbsa::detail::append_byte_vector(
        reserved_bytes, std::span<const std::byte>{&source, impossible_size}, "test byte append");
    REQUIRE_FALSE(appended);
    REQUIRE(appended.error().code == libbsa::error_code::format_error);
}

TEST_CASE("lz4_codec translates impossible output allocations",
          "[unit][malformed][compression][lz4][allocation]") {
    const auto impossible_size = impossible_byte_vector_size();

    auto frame = libbsa::detail::decompress_lz4_frame_exact({}, impossible_size);
    REQUIRE_FALSE(frame);
    REQUIRE(frame.error().code == libbsa::error_code::format_error);

    auto block = libbsa::detail::decompress_lz4_block_exact({}, impossible_size);
    REQUIRE_FALSE(block);
    REQUIRE(block.error().code == libbsa::error_code::format_error);
}

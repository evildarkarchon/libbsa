#include <catch2/catch_test_macros.hpp>

#include <detail/payload_stream.hpp>

#include <libbsa/archive.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

class memory_sink final : public libbsa::payload_sink {
   public:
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
        return libbsa::error{libbsa::error_code::format_error, "sink failed"};
    }
};

class partial_sink final : public libbsa::payload_sink {
   public:
    libbsa::result<std::size_t> write(std::span<const std::byte> bytes) override {
        return bytes.empty() ? 0U : bytes.size() - 1U;
    }
};

struct const_counting_consumer {
    std::size_t* calls{nullptr};
    std::size_t* total_bytes{nullptr};

    libbsa::result<void> operator()(std::span<const std::byte> chunk) const {
        ++(*calls);
        *total_bytes += chunk.size();
        return {};
    }
};

libbsa::result<void> accept_chunk_function(std::span<const std::byte>) { return {}; }

libbsa::result<void> reject_chunk_function(std::span<const std::byte>) {
    return libbsa::error{libbsa::error_code::format_error, "function rejected chunk"};
}

std::vector<std::byte> payload_bytes() {
    std::vector<std::byte> bytes(256U);
    for (std::size_t index = 0U; index < bytes.size(); ++index) {
        bytes[index] = static_cast<std::byte>(static_cast<std::uint8_t>(index));
    }
    return bytes;
}

}  // namespace

TEST_CASE("payload_stream validates single-vector materialization limits",
          "[unit][malformed][payload-stream][allocation]") {
    auto zero = libbsa::detail::checked_materialized_payload_size(0U, "test materialized payload");
    REQUIRE(zero);
    CHECK(zero.value() == 0U);

    auto checked =
        libbsa::detail::checked_materialized_payload_size(42U, "test materialized payload");
    REQUIRE(checked);
    CHECK(checked.value() == 42U);

    const auto max_size = std::vector<std::byte>{}.max_size();
    auto exact_max = libbsa::detail::checked_materialized_payload_size(
        static_cast<std::uint64_t>(max_size), "test materialized payload");
    REQUIRE(exact_max);
    CHECK(exact_max.value() == max_size);

    if (max_size == (std::numeric_limits<std::uint64_t>::max)()) {
        SKIP("byte vector max_size cannot be overflowed on this standard library");
    }

    auto rejected = libbsa::detail::checked_materialized_payload_size(
        static_cast<std::uint64_t>(max_size) + 1U, "test materialized payload");
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == libbsa::error_code::format_error);
    CHECK(rejected.error().message.find("test materialized payload") != std::string::npos);
}

TEST_CASE("payload_stream writes exact spans and reports partial or failing sinks",
          "[unit][payload-stream]") {
    const auto bytes = payload_bytes();

    memory_sink sink;
    auto empty = libbsa::detail::write_payload_exact(sink, {}, "empty payload");
    REQUIRE(empty);
    CHECK(sink.bytes().empty());
    CHECK(sink.write_sizes() == std::vector<std::size_t>{0U});

    auto written = libbsa::detail::write_payload_exact(sink, bytes, "exact payload");
    REQUIRE(written);
    CHECK(sink.bytes() == bytes);
    CHECK(sink.write_sizes() == std::vector<std::size_t>{0U, bytes.size()});

    partial_sink short_sink;
    auto partial = libbsa::detail::write_payload_exact(
        short_sink, std::span<const std::byte>{bytes.data(), 8U}, "partial payload");
    REQUIRE_FALSE(partial);
    CHECK(partial.error().code == libbsa::error_code::io_error);
    CHECK(partial.error().message.find("partial payload") != std::string::npos);

    failing_sink bad_sink;
    auto failed = libbsa::detail::write_payload_exact(
        bad_sink, std::span<const std::byte>{bytes.data(), 8U}, "failing payload");
    REQUIRE_FALSE(failed);
    CHECK(failed.error().code == libbsa::error_code::format_error);
    CHECK(failed.error().message == "sink failed");
}

TEST_CASE("payload_stream writes decoded spans in bounded chunks", "[unit][payload-stream]") {
    const auto bytes = payload_bytes();

    memory_sink sink;
    auto written = libbsa::detail::write_payload_chunks(sink, bytes, 100U, "decoded payload");
    REQUIRE(written);
    CHECK(sink.bytes() == bytes);
    CHECK(sink.write_sizes() == std::vector<std::size_t>{100U, 100U, 56U});

    memory_sink empty_sink;
    auto empty = libbsa::detail::write_payload_chunks(empty_sink, {}, 16U, "empty payload");
    REQUIRE(empty);
    CHECK(empty_sink.bytes().empty());
    CHECK(empty_sink.write_sizes().empty());

    auto zero_chunk = libbsa::detail::write_payload_chunks(empty_sink, bytes, 0U, "zero chunk");
    REQUIRE_FALSE(zero_chunk);
    CHECK(zero_chunk.error().code == libbsa::error_code::invalid_argument);

    partial_sink short_sink;
    auto partial = libbsa::detail::write_payload_chunks(short_sink, bytes, 17U, "decoded payload");
    REQUIRE_FALSE(partial);
    CHECK(partial.error().code == libbsa::error_code::io_error);

    failing_sink bad_sink;
    auto failed = libbsa::detail::write_payload_chunks(bad_sink, bytes, 17U, "decoded payload");
    REQUIRE_FALSE(failed);
    CHECK(failed.error().code == libbsa::error_code::format_error);
    CHECK(failed.error().message == "sink failed");
}

TEST_CASE("payload_stream chunk_consumer_ref binds callables and rejects empty invocation",
          "[unit][payload-stream]") {
    const auto bytes = payload_bytes();
    const auto sample = std::span<const std::byte>{bytes.data(), 12U};

    SECTION("default-constructed and null function pointer references are empty") {
        libbsa::detail::chunk_consumer_ref empty_default{};
        CHECK_FALSE(static_cast<bool>(empty_default));
        auto default_result = empty_default(sample);
        REQUIRE_FALSE(default_result);
        CHECK(default_result.error().code == libbsa::error_code::invalid_argument);

        libbsa::detail::chunk_consumer_ref empty_fn{
            static_cast<libbsa::detail::chunk_consumer_ref::function_pointer>(nullptr)};
        CHECK_FALSE(static_cast<bool>(empty_fn));
        auto fn_result = empty_fn(sample);
        REQUIRE_FALSE(fn_result);
        CHECK(fn_result.error().code == libbsa::error_code::invalid_argument);
    }

    SECTION("mutable lambda binds by reference, copies trivially, and propagates errors") {
        std::vector<std::byte> collected;
        bool should_fail = false;
        auto lambda = [&](std::span<const std::byte> chunk) -> libbsa::result<void> {
            if (should_fail) {
                return libbsa::error{libbsa::error_code::io_error, "consumer failed"};
            }
            collected.insert(collected.end(), chunk.begin(), chunk.end());
            return {};
        };

        libbsa::detail::chunk_consumer_ref ref{lambda};
        const auto copied_ref = ref;
        REQUIRE(static_cast<bool>(ref));
        REQUIRE(static_cast<bool>(copied_ref));
        REQUIRE(ref(sample.first(5U)).has_value());
        REQUIRE(copied_ref(sample.subspan(5U)).has_value());
        CHECK(collected == std::vector<std::byte>{sample.begin(), sample.end()});

        should_fail = true;
        auto failed = ref(sample);
        REQUIRE_FALSE(failed);
        CHECK(failed.error().code == libbsa::error_code::io_error);
        CHECK(failed.error().message == "consumer failed");
    }

    SECTION("const functor and free function pointers bind cleanly") {
        std::size_t calls = 0U;
        std::size_t total_bytes = 0U;
        const const_counting_consumer functor{&calls, &total_bytes};
        libbsa::detail::chunk_consumer_ref functor_ref{functor};
        REQUIRE(static_cast<bool>(functor_ref));
        REQUIRE(functor_ref(sample).has_value());
        CHECK(calls == 1U);
        CHECK(total_bytes == sample.size());

        libbsa::detail::chunk_consumer_ref ok_fn{&accept_chunk_function};
        REQUIRE(static_cast<bool>(ok_fn));
        REQUIRE(ok_fn(sample).has_value());

        libbsa::detail::chunk_consumer_ref bad_fn{&reject_chunk_function};
        REQUIRE(static_cast<bool>(bad_fn));
        auto rejected = bad_fn(sample);
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == libbsa::error_code::format_error);
        CHECK(rejected.error().message == "function rejected chunk");
    }
}

TEST_CASE("payload_stream payload_sink_consumer adapts payload_sink as a byte_chunk_consumer",
          "[unit][payload-stream]") {
    const auto bytes = payload_bytes();

    memory_sink sink;
    const libbsa::detail::payload_sink_consumer adapter{sink, "adapted payload"};
    const libbsa::detail::chunk_consumer_ref consumer{adapter};
    REQUIRE(static_cast<bool>(consumer));

    REQUIRE(consumer(std::span<const std::byte>{bytes.data(), 64U}).has_value());
    REQUIRE(
        consumer(std::span<const std::byte>{bytes.data() + 64U, bytes.size() - 64U}).has_value());
    CHECK(sink.bytes() == bytes);
    CHECK(sink.write_sizes() == std::vector<std::size_t>{64U, bytes.size() - 64U});

    partial_sink short_sink;
    const libbsa::detail::payload_sink_consumer partial_adapter{short_sink, "adapted partial"};
    auto partial = libbsa::detail::chunk_consumer_ref{partial_adapter}(
        std::span<const std::byte>{bytes.data(), 8U});
    REQUIRE_FALSE(partial);
    CHECK(partial.error().code == libbsa::error_code::io_error);
    CHECK(partial.error().message.find("adapted partial") != std::string::npos);

    failing_sink bad_sink;
    const libbsa::detail::payload_sink_consumer failing_adapter{bad_sink, "adapted failing"};
    auto failed = libbsa::detail::chunk_consumer_ref{failing_adapter}(
        std::span<const std::byte>{bytes.data(), 8U});
    REQUIRE_FALSE(failed);
    CHECK(failed.error().code == libbsa::error_code::format_error);
    CHECK(failed.error().message == "sink failed");
}

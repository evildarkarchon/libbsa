#include <catch2/catch_test_macros.hpp>

#include <detail/host_file.hpp>
#include <detail/host_file_path.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

libbsa::detail::host_file_context test_context() noexcept {
    return {"test failed to open source", "test failed to inspect source",
            "test failed while reading source", "test source changed", "test source allocation"};
}

std::filesystem::path source_test_dir() {
    auto path = std::filesystem::temp_directory_path() / "libbsa_host_file_tests";
    std::filesystem::create_directories(path);
    return path;
}

/// Reserves an OS-unique fixture path without process-global mutable state.
std::filesystem::path unique_source_path() {
    std::array<wchar_t, MAX_PATH> buffer{};
    REQUIRE(::GetTempFileNameW(source_test_dir().c_str(), L"bsa", 0U, buffer.data()) != 0U);
    return std::filesystem::path{buffer.data()};
}

std::vector<std::byte> bytes_from_text(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char ch : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

void write_binary_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    REQUIRE(output.good());
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

/// Attempts to acquire access that must conflict with a Host File Observation.
HANDLE open_conflicting_handle(const std::filesystem::path& path, DWORD desired_access) {
    return ::CreateFileW(path.c_str(), desired_access,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

/// Requires a conflicting access request to fail for Windows sharing reasons.
void require_sharing_violation(const std::filesystem::path& path, DWORD desired_access) {
    ::SetLastError(ERROR_SUCCESS);
    const auto handle = open_conflicting_handle(path, desired_access);
    const auto native_error = ::GetLastError();
    if (handle != INVALID_HANDLE_VALUE) {
        CHECK(::CloseHandle(handle) != FALSE);
    }
    REQUIRE(handle == INVALID_HANDLE_VALUE);
    CHECK(native_error == ERROR_SHARING_VIOLATION);
}

/// Removes one unique host-file fixture after its handles leave scope.
class scoped_source_cleanup final {
   public:
    /// Takes cleanup responsibility for `path`.
    explicit scoped_source_cleanup(std::filesystem::path path) : path_{std::move(path)} {}

    /// Removes the test fixture without obscuring an earlier assertion failure.
    ~scoped_source_cleanup() {
        std::error_code ignored;
        // Test cleanup is best-effort so it cannot replace the test's real result.
        std::filesystem::remove(path_, ignored);
    }

    /// Fixture cleanup ownership cannot be copied.
    scoped_source_cleanup(const scoped_source_cleanup&) = delete;

    /// Fixture cleanup ownership cannot be copy-assigned.
    scoped_source_cleanup& operator=(const scoped_source_cleanup&) = delete;

   private:
    std::filesystem::path path_;
};

template <typename PathArg>
concept can_open_native_with =
    requires(const PathArg& path, const libbsa::detail::host_file_context& ctx) {
        libbsa::detail::host_file_observation::open_native(path, ctx);
    };

}  // namespace

static_assert(!std::is_copy_constructible_v<libbsa::detail::host_file_observation>);
static_assert(!std::is_copy_assignable_v<libbsa::detail::host_file_observation>);
static_assert(std::is_nothrow_move_constructible_v<libbsa::detail::host_file_observation>);
static_assert(std::is_nothrow_move_assignable_v<libbsa::detail::host_file_observation>);

static_assert(can_open_native_with<std::filesystem::path>);
static_assert(!can_open_native_with<const char*>);
static_assert(!can_open_native_with<std::string>);
static_assert(!can_open_native_with<std::string_view>);
static_assert(!can_open_native_with<char[16]>);
static_assert(!can_open_native_with<const wchar_t*>);
static_assert(!can_open_native_with<std::wstring>);

TEST_CASE("host_file_observation opens resolved and native paths with stateless reads",
          "[unit][host_file][host_file_observation]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    const auto expected = bytes_from_text("one coherent source observation");
    write_binary_file(path, expected);

    auto resolved = libbsa::detail::resolve_host_file_path(path.string());
    REQUIRE(resolved.has_value());

    auto opened = libbsa::detail::host_file_observation::open(resolved.value(), test_context());
    REQUIRE(opened.has_value());
    const auto observation = std::move(opened).value();
    CHECK(observation.size() == expected.size());

    auto native_opened = libbsa::detail::host_file_observation::open_native(path, test_context());
    REQUIRE(native_opened.has_value());
    const auto native_observation = std::move(native_opened).value();
    CHECK(native_observation.size() == expected.size());

    // Interleave prefix, explicit range, full read, and streaming calls on the
    // same const observation without any rewind step.
    std::array<std::byte, 7U> prefix{};
    auto prefix_count = observation.read_prefix_into(prefix);
    REQUIRE(prefix_count.has_value());
    CHECK(prefix_count.value() == 7U);
    CHECK(std::vector<std::byte>{prefix.begin(), prefix.end()} ==
          std::vector<std::byte>{expected.begin(), expected.begin() + 7});

    auto tail = observation.read(libbsa::detail::observed_range{
        static_cast<std::uint64_t>(expected.size() - 3U), 3U, "test tail range"});
    REQUIRE(tail.has_value());
    CHECK(tail.value() == std::vector<std::byte>{expected.end() - 3, expected.end()});

    auto full = observation.read();
    REQUIRE(full.has_value());
    CHECK(full.value() == expected);

    auto native_full = native_observation.read(libbsa::detail::whole_file{expected.size()});
    REQUIRE(native_full.has_value());
    CHECK(native_full.value() == expected);

    std::vector<std::byte> streamed;
    std::size_t chunk_count = 0U;
    auto streamed_result = observation.stream(
        libbsa::detail::whole_file{},
        [&](std::span<const std::byte> chunk) -> libbsa::result<void> {
            ++chunk_count;
            CHECK(chunk.size() <= 5U);
            streamed.insert(streamed.end(), chunk.begin(), chunk.end());
            return {};
        },
        5U);
    REQUIRE(streamed_result.has_value());
    CHECK(chunk_count > 1U);
    CHECK(streamed == expected);
}

TEST_CASE("host_file_observation read_prefix_into handles shorter, longer, and empty files",
          "[unit][host_file][host_file_observation]") {
    SECTION("non-empty file with shorter, exact, longer, and empty buffers") {
        const auto path = unique_source_path();
        const scoped_source_cleanup cleanup{path};
        const auto expected = bytes_from_text("abcdef");
        write_binary_file(path, expected);

        auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
        REQUIRE(opened.has_value());
        const auto observation = std::move(opened).value();

        std::array<std::byte, 3U> short_buf{};
        auto short_count = observation.read_prefix_into(short_buf);
        REQUIRE(short_count.has_value());
        CHECK(short_count.value() == 3U);
        CHECK(std::vector<std::byte>{short_buf.begin(), short_buf.end()} == bytes_from_text("abc"));

        std::array<std::byte, 6U> exact_buf{};
        auto exact_count = observation.read_prefix_into(exact_buf);
        REQUIRE(exact_count.has_value());
        CHECK(exact_count.value() == 6U);
        CHECK(std::vector<std::byte>{exact_buf.begin(), exact_buf.end()} == expected);

        std::array<std::byte, 10U> long_buf{};
        long_buf.fill(std::byte{0xCC});
        auto long_count = observation.read_prefix_into(long_buf);
        REQUIRE(long_count.has_value());
        CHECK(long_count.value() == 6U);
        CHECK(std::vector<std::byte>{long_buf.begin(), long_buf.begin() + 6} == expected);
        for (std::size_t index = 6U; index < long_buf.size(); ++index) {
            CHECK(long_buf[index] == std::byte{0xCC});
        }

        auto empty_count = observation.read_prefix_into({});
        REQUIRE(empty_count.has_value());
        CHECK(empty_count.value() == 0U);
    }

    SECTION("zero-byte file returns zero bytes read") {
        const auto path = unique_source_path();
        const scoped_source_cleanup cleanup{path};
        write_binary_file(path, {});

        auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
        REQUIRE(opened.has_value());
        const auto observation = std::move(opened).value();
        CHECK(observation.size() == 0U);

        std::array<std::byte, 8U> buffer{};
        buffer.fill(std::byte{0xAA});
        auto count = observation.read_prefix_into(buffer);
        REQUIRE(count.has_value());
        CHECK(count.value() == 0U);
        CHECK(buffer[0] == std::byte{0xAA});

        auto empty_count = observation.read_prefix_into({});
        REQUIRE(empty_count.has_value());
        CHECK(empty_count.value() == 0U);
    }
}

TEST_CASE("host_file_observation range reads and streams enforce bounds, options, and errors",
          "[unit][host_file][host_file_observation]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    const auto expected = bytes_from_text("0123456789abcdef");
    write_binary_file(path, expected);

    auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
    REQUIRE(opened.has_value());
    const auto observation = std::move(opened).value();
    constexpr auto max_u64 = (std::numeric_limits<std::uint64_t>::max)();

    SECTION("read(observed_range) materializes valid spans and zero-length at EOF") {
        auto mid = observation.read(libbsa::detail::observed_range{3U, 7U, "mid span"});
        REQUIRE(mid.has_value());
        CHECK(mid.value() == bytes_from_text("3456789"));

        auto zero_start = observation.read(libbsa::detail::observed_range{0U, 0U, "zero start"});
        REQUIRE(zero_start.has_value());
        CHECK(zero_start.value().empty());

        auto zero_eof =
            observation.read(libbsa::detail::observed_range{observation.size(), 0U, "zero at eof"});
        REQUIRE(zero_eof.has_value());
        CHECK(zero_eof.value().empty());
    }

    SECTION("read(observed_range) rejects out-of-bounds and overflow spans with description") {
        auto zero_past_eof = observation.read(
            libbsa::detail::observed_range{observation.size() + 1U, 0U, "zero past eof"});
        REQUIRE_FALSE(zero_past_eof.has_value());
        CHECK(zero_past_eof.error().code == libbsa::error_code::format_error);
        CHECK(zero_past_eof.error().message.find("zero past eof") != std::string::npos);

        auto past_end = observation.read(
            libbsa::detail::observed_range{observation.size() - 2U, 4U, "past end span"});
        REQUIRE_FALSE(past_end.has_value());
        CHECK(past_end.error().code == libbsa::error_code::format_error);
        CHECK(past_end.error().message.find("past end span") != std::string::npos);

        auto offset_overflow =
            observation.read(libbsa::detail::observed_range{max_u64, 1U, "offset overflow span"});
        REQUIRE_FALSE(offset_overflow.has_value());
        CHECK(offset_overflow.error().code == libbsa::error_code::format_error);
        CHECK(offset_overflow.error().message.find("offset overflow span") != std::string::npos);

        auto size_overflow =
            observation.read(libbsa::detail::observed_range{2U, max_u64, "size overflow span"});
        REQUIRE_FALSE(size_overflow.has_value());
        CHECK(size_overflow.error().code == libbsa::error_code::format_error);
        CHECK(size_overflow.error().message.find("size overflow span") != std::string::npos);
    }

    SECTION("read_into fills destination and rejects out-of-bounds or overflowing ranges") {
        std::array<std::byte, 5U> subrange{};
        REQUIRE(observation.read_into(4U, subrange, "subrange").has_value());
        CHECK(std::vector<std::byte>{subrange.begin(), subrange.end()} == bytes_from_text("45678"));

        REQUIRE(observation.read_into(observation.size(), {}, "zero at eof").has_value());

        auto zero_past = observation.read_into(observation.size() + 1U, {}, "zero past eof");
        REQUIRE_FALSE(zero_past.has_value());
        CHECK(zero_past.error().code == libbsa::error_code::format_error);
        CHECK(zero_past.error().message.find("zero past eof") != std::string::npos);

        std::array<std::byte, 2U> two_bytes{};
        auto past_end = observation.read_into(observation.size() - 1U, two_bytes, "past end into");
        REQUIRE_FALSE(past_end.has_value());
        CHECK(past_end.error().code == libbsa::error_code::format_error);
        CHECK(past_end.error().message.find("past end into") != std::string::npos);

        auto overflow = observation.read_into(max_u64, two_bytes, "overflow into");
        REQUIRE_FALSE(overflow.has_value());
        CHECK(overflow.error().code == libbsa::error_code::format_error);
        CHECK(overflow.error().message.find("overflow into") != std::string::npos);
    }

    SECTION("stream(observed_range) streams multi-chunk and handles zero-length and errors") {
        std::vector<std::byte> collected;
        std::vector<std::size_t> chunk_sizes;
        auto streamed = observation.stream(
            libbsa::detail::observed_range{2U, 11U, "streamed subrange"},
            [&](std::span<const std::byte> chunk) -> libbsa::result<void> {
                chunk_sizes.push_back(chunk.size());
                collected.insert(collected.end(), chunk.begin(), chunk.end());
                return {};
            },
            4U);
        REQUIRE(streamed.has_value());
        CHECK(collected == bytes_from_text("23456789abc"));
        CHECK(chunk_sizes == std::vector<std::size_t>{4U, 4U, 3U});

        std::size_t invoked = 0U;
        auto count_consumer = [&](std::span<const std::byte>) -> libbsa::result<void> {
            ++invoked;
            return {};
        };

        REQUIRE(observation
                    .stream(libbsa::detail::observed_range{observation.size(), 0U, "zero at eof"},
                            count_consumer, 4U)
                    .has_value());
        CHECK(invoked == 0U);

        auto zero_past = observation.stream(
            libbsa::detail::observed_range{observation.size() + 1U, 0U, "zero past eof stream"},
            count_consumer, 4U);
        REQUIRE_FALSE(zero_past.has_value());
        CHECK(zero_past.error().code == libbsa::error_code::format_error);
        CHECK(zero_past.error().message.find("zero past eof stream") != std::string::npos);
        CHECK(invoked == 0U);

        auto oob = observation.stream(
            libbsa::detail::observed_range{observation.size() - 2U, 5U, "oob stream"},
            count_consumer, 4U);
        REQUIRE_FALSE(oob.has_value());
        CHECK(oob.error().code == libbsa::error_code::format_error);
        CHECK(oob.error().message.find("oob stream") != std::string::npos);

        auto overflow = observation.stream(
            libbsa::detail::observed_range{max_u64, 1U, "overflow stream"}, count_consumer, 4U);
        REQUIRE_FALSE(overflow.has_value());
        CHECK(overflow.error().code == libbsa::error_code::format_error);
        CHECK(overflow.error().message.find("overflow stream") != std::string::npos);

        auto zero_chunk = observation.stream(libbsa::detail::observed_range{0U, 4U, "zero chunk"},
                                             count_consumer, 0U);
        REQUIRE_FALSE(zero_chunk.has_value());
        CHECK(zero_chunk.error().code == libbsa::error_code::invalid_argument);

        auto empty_consumer =
            observation.stream(libbsa::detail::observed_range{0U, 4U, "empty consumer"},
                               libbsa::detail::chunk_consumer_ref{}, 4U);
        REQUIRE_FALSE(empty_consumer.has_value());
        CHECK(empty_consumer.error().code == libbsa::error_code::invalid_argument);

        std::size_t stop_calls = 0U;
        auto propagated = observation.stream(
            libbsa::detail::observed_range{0U, 12U, "propagating stream"},
            [&](std::span<const std::byte>) -> libbsa::result<void> {
                ++stop_calls;
                if (stop_calls == 2U) {
                    return libbsa::error{libbsa::error_code::format_error, "stop consumer"};
                }
                return {};
            },
            4U);
        REQUIRE_FALSE(propagated.has_value());
        CHECK(propagated.error().code == libbsa::error_code::format_error);
        CHECK(propagated.error().message == "stop consumer");
        CHECK(stop_calls == 2U);
    }
}

TEST_CASE(
    "host_file_observation whole_file reads and streams validate expected size and empty files",
    "[unit][host_file][host_file_observation]") {
    SECTION("non-empty file matches exact size, streams multi-chunk, and rejects mismatches") {
        const auto path = unique_source_path();
        const scoped_source_cleanup cleanup{path};
        const auto expected = bytes_from_text("whole file payload");
        write_binary_file(path, expected);

        auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
        REQUIRE(opened.has_value());
        const auto observation = std::move(opened).value();

        auto read_default = observation.read();
        REQUIRE(read_default.has_value());
        CHECK(read_default.value() == expected);

        auto read_exact = observation.read(libbsa::detail::whole_file{expected.size()});
        REQUIRE(read_exact.has_value());
        CHECK(read_exact.value() == expected);

        auto read_too_small = observation.read(libbsa::detail::whole_file{expected.size() - 1U});
        REQUIRE_FALSE(read_too_small.has_value());
        CHECK(read_too_small.error().code == libbsa::error_code::io_error);
        CHECK(read_too_small.error().message == "test source changed");

        auto read_too_large = observation.read(libbsa::detail::whole_file{expected.size() + 1U});
        REQUIRE_FALSE(read_too_large.has_value());
        CHECK(read_too_large.error().code == libbsa::error_code::io_error);
        CHECK(read_too_large.error().message == "test source changed");

        std::vector<std::byte> streamed;
        std::vector<std::size_t> chunk_sizes;
        auto streamed_res = observation.stream(
            libbsa::detail::whole_file{expected.size()},
            [&](std::span<const std::byte> chunk) -> libbsa::result<void> {
                chunk_sizes.push_back(chunk.size());
                streamed.insert(streamed.end(), chunk.begin(), chunk.end());
                return {};
            },
            5U);
        REQUIRE(streamed_res.has_value());
        CHECK(streamed == expected);
        CHECK(chunk_sizes == std::vector<std::size_t>{5U, 5U, 5U, 3U});

        std::size_t mismatch_calls = 0U;
        auto mismatch_consumer = [&](std::span<const std::byte>) -> libbsa::result<void> {
            ++mismatch_calls;
            return {};
        };
        auto stream_too_small = observation.stream(libbsa::detail::whole_file{expected.size() - 1U},
                                                   mismatch_consumer, 5U);
        REQUIRE_FALSE(stream_too_small.has_value());
        CHECK(stream_too_small.error().code == libbsa::error_code::io_error);
        CHECK(stream_too_small.error().message == "test source changed");
        CHECK(mismatch_calls == 0U);

        auto stream_too_large = observation.stream(libbsa::detail::whole_file{expected.size() + 1U},
                                                   mismatch_consumer, 5U);
        REQUIRE_FALSE(stream_too_large.has_value());
        CHECK(stream_too_large.error().code == libbsa::error_code::io_error);
        CHECK(stream_too_large.error().message == "test source changed");
        CHECK(mismatch_calls == 0U);

        auto zero_chunk = observation.stream(libbsa::detail::whole_file{}, mismatch_consumer, 0U);
        REQUIRE_FALSE(zero_chunk.has_value());
        CHECK(zero_chunk.error().code == libbsa::error_code::invalid_argument);

        auto empty_consumer = observation.stream(libbsa::detail::whole_file{},
                                                 libbsa::detail::chunk_consumer_ref{}, 5U);
        REQUIRE_FALSE(empty_consumer.has_value());
        CHECK(empty_consumer.error().code == libbsa::error_code::invalid_argument);

        std::size_t fail_calls = 0U;
        auto consumer_error = observation.stream(
            libbsa::detail::whole_file{},
            [&](std::span<const std::byte>) -> libbsa::result<void> {
                ++fail_calls;
                return libbsa::error{libbsa::error_code::io_error, "whole stream stop"};
            },
            5U);
        REQUIRE_FALSE(consumer_error.has_value());
        CHECK(consumer_error.error().code == libbsa::error_code::io_error);
        CHECK(consumer_error.error().message == "whole stream stop");
        CHECK(fail_calls == 1U);
    }

    SECTION("zero-byte file succeeds without invoking consumer and enforces expected_size") {
        const auto path = unique_source_path();
        const scoped_source_cleanup cleanup{path};
        write_binary_file(path, {});

        auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
        REQUIRE(opened.has_value());
        const auto observation = std::move(opened).value();
        CHECK(observation.size() == 0U);

        auto read_default = observation.read();
        REQUIRE(read_default.has_value());
        CHECK(read_default.value().empty());

        auto read_zero = observation.read(libbsa::detail::whole_file{0U});
        REQUIRE(read_zero.has_value());
        CHECK(read_zero.value().empty());

        auto read_nonzero = observation.read(libbsa::detail::whole_file{1U});
        REQUIRE_FALSE(read_nonzero.has_value());
        CHECK(read_nonzero.error().code == libbsa::error_code::io_error);
        CHECK(read_nonzero.error().message == "test source changed");

        std::size_t calls = 0U;
        auto consumer = [&](std::span<const std::byte>) -> libbsa::result<void> {
            ++calls;
            return {};
        };
        REQUIRE(observation.stream(libbsa::detail::whole_file{}, consumer, 8U).has_value());
        REQUIRE(observation.stream(libbsa::detail::whole_file{0U}, consumer, 8U).has_value());
        CHECK(calls == 0U);

        auto stream_nonzero = observation.stream(libbsa::detail::whole_file{1U}, consumer, 8U);
        REQUIRE_FALSE(stream_nonzero.has_value());
        CHECK(stream_nonzero.error().code == libbsa::error_code::io_error);
        CHECK(stream_nonzero.error().message == "test source changed");
    }
}

TEST_CASE("host_file_observation rejects all read and stream calls after move",
          "[unit][host_file][host_file_observation]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    const auto expected = bytes_from_text("moved-from check");
    write_binary_file(path, expected);

    auto opened = libbsa::detail::host_file_observation::open_native(path, test_context());
    REQUIRE(opened.has_value());
    auto original = std::move(opened).value();
    const auto moved_to = std::move(original);

    CHECK(original.size() == 0U);

    auto noop = [](std::span<const std::byte>) -> libbsa::result<void> { return {}; };
    std::array<std::byte, 4U> buffer{};

    auto range_read = original.read(libbsa::detail::observed_range{0U, 0U, "moved"});
    REQUIRE_FALSE(range_read.has_value());
    CHECK(range_read.error().code == libbsa::error_code::invalid_argument);

    auto whole_read = original.read();
    REQUIRE_FALSE(whole_read.has_value());
    CHECK(whole_read.error().code == libbsa::error_code::invalid_argument);

    auto into_read = original.read_into(0U, buffer, "moved");
    REQUIRE_FALSE(into_read.has_value());
    CHECK(into_read.error().code == libbsa::error_code::invalid_argument);

    auto prefix_read = original.read_prefix_into(buffer);
    REQUIRE_FALSE(prefix_read.has_value());
    CHECK(prefix_read.error().code == libbsa::error_code::invalid_argument);

    auto range_stream = original.stream(libbsa::detail::observed_range{0U, 0U, "moved"}, noop);
    REQUIRE_FALSE(range_stream.has_value());
    CHECK(range_stream.error().code == libbsa::error_code::invalid_argument);

    auto whole_stream = original.stream(libbsa::detail::whole_file{}, noop);
    REQUIRE_FALSE(whole_stream.has_value());
    CHECK(whole_stream.error().code == libbsa::error_code::invalid_argument);

    auto live_read = moved_to.read();
    REQUIRE(live_read.has_value());
    CHECK(live_read.value() == expected);
}

TEST_CASE("host_file_observation move assignment transfers exactly one handle",
          "[unit][host_file][host_file_observation][windows_sharing]") {
    const auto first_path = unique_source_path();
    const auto second_path = unique_source_path();
    const scoped_source_cleanup first_cleanup{first_path};
    const scoped_source_cleanup second_cleanup{second_path};
    write_binary_file(first_path, bytes_from_text("first"));
    write_binary_file(second_path, bytes_from_text("second"));

    auto first_resolved = libbsa::detail::resolve_host_file_path(first_path.string());
    auto second_resolved = libbsa::detail::resolve_host_file_path(second_path.string());
    REQUIRE(first_resolved.has_value());
    REQUIRE(second_resolved.has_value());

    {
        auto first_opened =
            libbsa::detail::host_file_observation::open(first_resolved.value(), test_context());
        auto second_opened =
            libbsa::detail::host_file_observation::open(second_resolved.value(), test_context());
        REQUIRE(first_opened.has_value());
        REQUIRE(second_opened.has_value());
        auto first = std::move(first_opened).value();
        auto second = std::move(second_opened).value();

        second = std::move(first);

        const auto released_second = open_conflicting_handle(second_path, GENERIC_WRITE);
        REQUIRE(released_second != INVALID_HANDLE_VALUE);
        CHECK(::CloseHandle(released_second) != FALSE);
        require_sharing_violation(first_path, GENERIC_WRITE);
    }

    const auto released_first = open_conflicting_handle(first_path, GENERIC_WRITE);
    REQUIRE(released_first != INVALID_HANDLE_VALUE);
    CHECK(::CloseHandle(released_first) != FALSE);
}

TEST_CASE("host_file_observation move construction outlives the moved-from owner",
          "[unit][host_file][host_file_observation][windows_sharing]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    write_binary_file(path, bytes_from_text("move construction"));
    auto resolved = libbsa::detail::resolve_host_file_path(path.string());
    REQUIRE(resolved.has_value());

    {
        auto moved_to = [&] {
            auto opened =
                libbsa::detail::host_file_observation::open(resolved.value(), test_context());
            REQUIRE(opened.has_value());
            auto original = std::move(opened).value();
            return libbsa::detail::host_file_observation{std::move(original)};
        }();

        require_sharing_violation(path, GENERIC_WRITE);
        require_sharing_violation(path, DELETE);
        CHECK(moved_to.size() == bytes_from_text("move construction").size());
    }

    const auto writer = open_conflicting_handle(path, GENERIC_WRITE);
    REQUIRE(writer != INVALID_HANDLE_VALUE);
    CHECK(::CloseHandle(writer) != FALSE);
}

TEST_CASE("host_file_observation permits readers and denies write and delete sharing",
          "[unit][host_file][host_file_observation][windows_sharing]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    write_binary_file(path, bytes_from_text("shared read only"));
    auto resolved = libbsa::detail::resolve_host_file_path(path.string());
    REQUIRE(resolved.has_value());

    {
        auto opened = libbsa::detail::host_file_observation::open(resolved.value(), test_context());
        REQUIRE(opened.has_value());
        const auto observation = std::move(opened).value();

        auto concurrent_observation =
            libbsa::detail::host_file_observation::open(resolved.value(), test_context());
        REQUIRE(concurrent_observation.has_value());
        CHECK(concurrent_observation.value().size() == observation.size());

        const auto reader = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(reader != INVALID_HANDLE_VALUE);
        CHECK(::CloseHandle(reader) != FALSE);

        require_sharing_violation(path, GENERIC_WRITE);
        require_sharing_violation(path, DELETE);
    }

    const auto writer = open_conflicting_handle(path, GENERIC_WRITE);
    REQUIRE(writer != INVALID_HANDLE_VALUE);
    CHECK(::CloseHandle(writer) != FALSE);
    const auto deleter = open_conflicting_handle(path, DELETE);
    REQUIRE(deleter != INVALID_HANDLE_VALUE);
    CHECK(::CloseHandle(deleter) != FALSE);
}

TEST_CASE("host_file_observation reports open failures with caller diagnostics",
          "[unit][host_file][host_file_observation]") {
    const auto path = unique_source_path();
    const scoped_source_cleanup cleanup{path};
    std::error_code removal_error;
    REQUIRE(std::filesystem::remove(path, removal_error));
    REQUIRE_FALSE(removal_error);
    auto resolved = libbsa::detail::resolve_host_file_path(path.string());
    REQUIRE(resolved.has_value());

    auto opened = libbsa::detail::host_file_observation::open(resolved.value(), test_context());
    REQUIRE_FALSE(opened.has_value());
    CHECK(opened.error().code == libbsa::error_code::io_error);
    CHECK(opened.error().message == "test failed to open source");

    auto native_opened = libbsa::detail::host_file_observation::open_native(path, test_context());
    REQUIRE_FALSE(native_opened.has_value());
    CHECK(native_opened.error().code == libbsa::error_code::io_error);
    CHECK(native_opened.error().message == "test failed to open source");
}

#include <catch2/catch_test_macros.hpp>

#include <detail/byte_vector.hpp>

#include <cstddef>
#include <limits>
#include <span>
#include <vector>

namespace {

std::size_t impossible_byte_vector_size() {
    const auto max_size = std::vector<std::byte>{}.max_size();
    if (max_size == (std::numeric_limits<std::size_t>::max)()) {
        SKIP("byte vector max_size cannot be overflowed on this standard library");
    }
    return max_size + 1U;
}

}  // namespace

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

#include <catch2/catch_test_macros.hpp>

#include "support/byte_vector_test_helpers.hpp"

#include <detail/byte_vector.hpp>

#include <cstddef>
#include <span>
#include <vector>

TEST_CASE("byte_vector helpers translate impossible byte-buffer growth",
          "[unit][allocation][byte_vector]") {
    const auto impossible_size = libbsa::tests::impossible_byte_vector_size();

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

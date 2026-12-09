#include "formats/bsa/tes4_bsa_profile.hpp"
#include "formats/bsa/tes4_bsa_table.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>
#include <vector>

namespace {

std::filesystem::path generated_archive_path(std::string_view filename) {
    return std::filesystem::path{LIBBSA_SOURCE_DIR} / "tests" / "fixtures" / "generated" /
           "archives" / std::string{filename};
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    std::vector<std::byte> bytes;
    for (char ch = 0; input.get(ch);) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) {
    std::uint32_t value = 0;
    for (std::uint32_t index = 0; index < 4U; ++index) {
        value |= static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset + index]))
                 << (index * 8U);
    }
    return value;
}

}  // namespace

TEST_CASE(
    "tes4 raw table seam reports table sizing and folder file-name "
    "offset handling",
    "[unit][fixture][tes4_bsa][parser_preparer_seam]") {
    const auto bytes = read_binary_file(generated_archive_path("tes4_v103.bsa"));
    auto profile = libbsa::formats::bsa::make_tes4_bsa_profile_from_header(103U);
    REQUIRE(profile.has_value());

    auto table =
        libbsa::formats::bsa::read_tes4_bsa_raw_table(bytes, bytes.size(), profile.value());

    REQUIRE(table.has_value());
    CHECK(table.value().metadata_table_size == 124U);
    REQUIRE(table.value().folder_records.size() == 1U);
    CHECK(table.value().folder_records.front().offset == 79U);
    REQUIRE(table.value().folder_blocks.size() == 1U);
    CHECK(table.value().folder_blocks.front().name == "Meshes\\Tiny");
    REQUIRE(table.value().folder_blocks.front().files.size() == 2U);
    REQUIRE(table.value().file_names.size() == 2U);
    CHECK(table.value().file_names[0] == "RawMesh.nif");
    CHECK(table.value().file_names[1] == "PackedMesh.nif");
}

TEST_CASE("tes4 raw table seam preserves TES4 BSA Profile and header mismatch diagnostics",
          "[unit][fixture][tes4_bsa][parser_preparer_seam]") {
    const auto bytes = read_binary_file(generated_archive_path("tes4_v103.bsa"));
    auto mismatched_profile = libbsa::formats::bsa::make_tes4_bsa_profile_from_header(104U);
    REQUIRE(mismatched_profile.has_value());

    auto table = libbsa::formats::bsa::read_tes4_bsa_raw_table(bytes, bytes.size(),
                                                               mismatched_profile.value());

    REQUIRE_FALSE(table.has_value());
    CHECK(table.error().code == libbsa::error_code::format_error);
    CHECK(table.error().message == "TES4 BSA detected version does not match parsed header");
}

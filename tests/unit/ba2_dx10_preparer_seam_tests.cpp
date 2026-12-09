#include "formats/ba2/ba2_dx10_prepare.hpp"
#include "formats/ba2/ba2_dx10_snapshot_builder.hpp"
#include "formats/ba2/ba2_profile.hpp"
#include "texture/directxtex_analyzer.hpp"

#include <catch2/catch_test_macros.hpp>

#include <libbsa/libbsa.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

std::filesystem::path generated_source_dir() {
    return std::filesystem::path{LIBBSA_SOURCE_DIR} / "tests" / "fixtures" / "generated" / "source";
}

std::filesystem::path seam_test_dir() {
    auto path = std::filesystem::temp_directory_path() / "libbsa_ba2_dx10_preparer_seam_tests";
    std::filesystem::create_directories(path);
    return path;
}

std::filesystem::path seam_output_path(std::string name) {
    return seam_test_dir() / std::move(name);
}

nlohmann::json read_json_file(const std::filesystem::path& path) {
    std::ifstream input{path};
    REQUIRE(input.is_open());
    return nlohmann::json::parse(input);
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    REQUIRE(input.is_open());

    std::vector<std::byte> bytes;
    for (char ch = 0; input.get(ch);) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    REQUIRE_FALSE(input.bad());
    return bytes;
}

void write_binary_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    REQUIRE(output.is_open());
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

const nlohmann::json& valid_source_case(const nlohmann::json& manifest, std::string_view id) {
    const auto found =
        std::ranges::find_if(manifest.at("valid_cases"), [id](const nlohmann::json& source_case) {
            return source_case.at("id").get<std::string>() == id;
        });
    REQUIRE(found != manifest.at("valid_cases").end());
    return *found;
}

libbsa::formats::ba2::ba2_profile require_dx10_profile(
    libbsa::ba2_dx10_target target = libbsa::ba2_dx10_target::fallout4) {
    auto profile = libbsa::formats::ba2::make_ba2_profile_for_dx10_writer(
        target, libbsa::ba2_dx10_writer_options{});
    REQUIRE(profile.has_value());
    return profile.value();
}

}  // namespace

TEST_CASE(
    "BA2 DX10 snapshot builder preserves add-time snapshot immutability "
    "and target validation",
    "[unit][writer-stage][ba2_dx10_writer][parser_preparer_seam]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto original_bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    auto original_source = libbsa::texture::analyze_dds_source(original_bytes);
    REQUIRE(original_source.has_value());

    const auto scratch_path = seam_output_path("snapshot-builder-source.dds");
    write_binary_file(scratch_path, original_bytes);
    const auto snapshot_dir = seam_output_path("snapshot-builder-snapshots");
    std::filesystem::remove_all(snapshot_dir);
    std::filesystem::create_directories(snapshot_dir);

    const auto fallout4_profile = require_dx10_profile(libbsa::ba2_dx10_target::fallout4);
    auto built = libbsa::formats::ba2::ba2_dx10_build_writer_entry_snapshot(
        source_case.at("archive_path").get<std::string>(), scratch_path.string(), fallout4_profile,
        snapshot_dir, 7U);

    REQUIRE(built.has_value());
    CHECK(built.value().metadata.dxgi_format == original_source.value().metadata.dxgi_format);
    REQUIRE(built.value().subresources.size() == original_source.value().subresources.size());
    const auto malformed_bytes =
        read_binary_file(generated_source_dir() / "ba2_dx10_malformed_truncated.dds");
    write_binary_file(scratch_path, malformed_bytes);
    std::filesystem::remove(scratch_path);

    for (std::size_t index = 0; index < built.value().subresources.size(); ++index) {
        const auto& snapshot = built.value().subresources[index];
        CHECK(read_binary_file(snapshot.snapshot_path) ==
              original_source.value().subresources[index].bytes);
    }

    const auto& starfield_only = valid_source_case(manifest, "bc7_unorm_srgb");
    auto unsupported = libbsa::formats::ba2::ba2_dx10_build_writer_entry_snapshot(
        starfield_only.at("archive_path").get<std::string>(),
        (generated_source_dir() / starfield_only.at("file").get<std::string>()).string(),
        fallout4_profile, snapshot_dir, 8U);
    REQUIRE_FALSE(unsupported.has_value());
    CHECK(unsupported.error().code == libbsa::error_code::format_error);
}

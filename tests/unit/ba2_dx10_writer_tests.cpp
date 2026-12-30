#include <catch2/catch_test_macros.hpp>

#include "support/child_test_process.hpp"
#include "support/dds_test_helpers.hpp"
#include "support/private_temp_root.hpp"

#include <detail/bethesda_hash.hpp>

#include <libbsa/libbsa.hpp>

#include "texture/dds_layout.hpp"
#include "texture/directxtex_analyzer.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <aclapi.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

std::filesystem::path generated_source_dir() {
    return std::filesystem::path{LIBBSA_SOURCE_DIR} / "tests" / "fixtures" / "generated" / "source";
}

nlohmann::json read_json_file(const std::filesystem::path& path) {
    std::ifstream stream{path};
    REQUIRE(stream.is_open());
    return nlohmann::json::parse(stream);
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& path) {
    std::ifstream stream{path, std::ios::binary};
    REQUIRE(stream.is_open());
    stream.seekg(0, std::ios::end);
    const auto size = stream.tellg();
    REQUIRE(size >= 0);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    stream.seekg(0, std::ios::beg);
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE((stream.good() || stream.eof()));
    return bytes;
}

std::filesystem::path writer_test_dir() {
    auto path = std::filesystem::temp_directory_path() / "libbsa_ba2_dx10_writer_tests";
    std::filesystem::create_directories(path);
    return path;
}

std::string utf8_string_from_path(const std::filesystem::path& path) {
    // Public writer APIs take UTF-8 host text, so tests must avoid Windows
    // ACP-dependent narrow conversions.
    const auto utf8 = path.u8string();
    return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
}

struct collecting_sink final : libbsa::payload_sink {
    std::vector<std::byte> bytes;

    libbsa::result<std::size_t> write(std::span<const std::byte> chunk) override {
        bytes.insert(bytes.end(), chunk.begin(), chunk.end());
        return chunk.size();
    }
};

struct writer_proof_case {
    std::string_view id;
    std::string_view format_name;
    libbsa::ba2_dx10_target target;
};

struct ba2_dx10_record_metadata {
    std::string filename_table_path;
    std::uint32_t name_hash{};
    std::array<char, 4> extension{};
    std::uint32_t directory_hash{};
};

constexpr std::string_view snapshot_directory_prefix = "libbsa-dx10-snapshot-";

constexpr auto writer_proof_matrix = std::to_array<writer_proof_case>({
    {"bc1_unorm", "BC1_UNORM", libbsa::ba2_dx10_target::fallout4},
    {"bc1_unorm_srgb", "BC1_UNORM_SRGB", libbsa::ba2_dx10_target::starfield_v3},
    {"bc3_unorm", "BC3_UNORM", libbsa::ba2_dx10_target::fallout4},
    {"bc4_unorm", "BC4_UNORM", libbsa::ba2_dx10_target::fallout4},
    {"bc5_unorm", "BC5_UNORM", libbsa::ba2_dx10_target::fallout4},
    {"bc5_snorm", "BC5_SNORM", libbsa::ba2_dx10_target::starfield_v3},
    {"bc6h_uf16", "BC6H_UF16", libbsa::ba2_dx10_target::starfield_v3},
    {"bc6h_sf16", "BC6H_SF16", libbsa::ba2_dx10_target::starfield_v3},
    {"bc7_unorm", "BC7_UNORM", libbsa::ba2_dx10_target::starfield_v3},
    {"bc7_unorm_srgb", "BC7_UNORM_SRGB", libbsa::ba2_dx10_target::starfield_v3},
    {"r8g8b8a8_unorm", "R8G8B8A8_UNORM", libbsa::ba2_dx10_target::starfield_v3},
    {"r8g8b8a8_unorm_srgb", "R8G8B8A8_UNORM_SRGB", libbsa::ba2_dx10_target::starfield_v3},
    {"b8g8r8a8_unorm", "B8G8R8A8_UNORM", libbsa::ba2_dx10_target::starfield_v3},
    {"r8_unorm", "R8_UNORM", libbsa::ba2_dx10_target::fallout4},
    {"r8g8b8a8_snorm", "R8G8B8A8_SNORM", libbsa::ba2_dx10_target::starfield_v3},
});

std::filesystem::path unique_output_path(std::string_view stem) {
    static std::uint32_t counter = 0;
    auto path = writer_test_dir() / (std::string{stem} + "-" + std::to_string(++counter) + ".ba2");
    std::filesystem::remove(path);
    return path;
}

std::filesystem::path unique_non_ascii_output_path(std::string_view stem) {
    static std::uint32_t counter = 0;
    auto root = writer_test_dir() / std::filesystem::path{L"libbsa-Angstrom-日本語"} / "outputs";
    std::filesystem::create_directories(root);
    auto path = root / (std::string{stem} + "-" + std::to_string(++counter) + ".ba2");
    std::filesystem::remove(path);
    return path;
}

/// Lists BA2 DX10 snapshot temp directories owned by this process, without
/// querying metadata for unrelated temp entries.
///
/// Scoped to the process's private temp root rather than to the system temp
/// root. The writer resolves `std::filesystem::temp_directory_path()`, which
/// under issue #62 is the private root, so nothing writer-owned is missed. What
/// the narrower scan drops is precisely what this process does *not* own: a
/// second test binary's snapshots, and a real libbsa tool's in-flight snapshot
/// directory belonging to the user. Scanning the shared root made the
/// before/after diff below a guess about ownership; scanning the private root
/// makes it a fact.
std::set<std::filesystem::path> snapshot_directories() {
    std::set<std::filesystem::path> paths;
    std::error_code fs_error;
    for (const auto& entry :
         std::filesystem::directory_iterator{libbsa::tests::private_temp_root(), fs_error}) {
        const auto name = entry.path().filename().string();
        if (name.rfind(snapshot_directory_prefix, 0U) != 0U) {
            continue;
        }

        std::error_code entry_error;
        if (entry.is_directory(entry_error)) {
            paths.insert(entry.path());
        }
    }
    REQUIRE_FALSE(fs_error);
    return paths;
}

/// This process's private temp root in canonical form, resolved once.
///
/// Resolved on first use and cached for the life of the process, which is safe
/// only because every caller runs inside a test body -- by which point the
/// listener has installed the root. A caller that ran earlier would cache an
/// empty path and leave the guard below refusing everything for the whole run.
const std::filesystem::path& canonical_private_temp_root() {
    static const std::filesystem::path root = [] {
        std::error_code fs_error;
        auto canonical = std::filesystem::canonical(libbsa::tests::private_temp_root(), fs_error);
        // The listener already canonicalises the system root it builds under, so
        // this normally changes nothing; falling back to the raw path keeps a
        // canonicalisation failure from silently widening the guard below.
        return fs_error ? libbsa::tests::private_temp_root() : canonical;
    }();
    return root;
}

/// Reports whether `path` names something strictly inside this process's private
/// temp root.
///
/// `weakly_canonical` rather than `canonical` because every caller asks this
/// about a directory that is *expected to be gone* -- the recovery removal below
/// only matters when the writer failed to delete -- and canonicalising a missing
/// path fails. `weakly_canonical` resolves the longest existing prefix, which is
/// always at least the private root itself, and normalises the rest lexically.
///
/// The private root is rejected along with everything outside it: deleting the
/// root would take the rest of the process's test state with it.
bool is_inside_private_temp_root(const std::filesystem::path& path) {
    const auto& root = canonical_private_temp_root();
    if (root.empty()) {
        return false;
    }

    std::error_code fs_error;
    const auto resolved = std::filesystem::weakly_canonical(path, fs_error);
    if (fs_error) {
        return false;
    }

    const auto relative = resolved.lexically_relative(root);
    return !relative.empty() && relative != "." && *relative.begin() != "..";
}

/// Deletes `path` and everything under it, but only if `path` lies inside this
/// process's private temp root.
///
/// Keep the guard even though issue #62 already makes it unreachable. Every
/// directory `snapshot_directories()` can now hand a caller is inside the private
/// root by construction, so the refusal branch never fires today -- that is the
/// point, not a reason to delete it as dead code. What this buys is the property
/// that the helper *cannot* damage state it does not own, and that property has
/// to survive someone later widening the scan back to the system temp root, where
/// a real libbsa tool's in-flight snapshot directory is sitting (issue #64). A
/// guard that only exists while the caller happens to be careful is not a guard.
///
/// @param path Directory to remove. A path outside the private root is left
///        untouched; a removal that fails is ignored, since this is a recovery
///        step and not the behaviour under test.
void remove_snapshot_directory_if_owned(const std::filesystem::path& path) {
    if (!is_inside_private_temp_root(path)) {
        return;
    }

    std::error_code fs_error;
    std::filesystem::remove_all(path, fs_error);
}

/// Returns only the writer-owned snapshot directories created after a baseline
/// scan.
std::set<std::filesystem::path> new_snapshot_directories_since(
    const std::set<std::filesystem::path>& before) {
    std::set<std::filesystem::path> created;
    const auto after = snapshot_directories();
    for (const auto& path : after) {
        if (!before.contains(path)) {
            created.insert(path);
        }
    }
    return created;
}

void require_snapshot_directories_removed(const std::set<std::filesystem::path>& paths) {
    REQUIRE_FALSE(paths.empty());
    for (const auto& path : paths) {
        INFO("writer-owned BA2 DX10 snapshot directory: " << path.string());
        CHECK_FALSE(std::filesystem::exists(path));
        // If the behavior under test regresses, keep later test runs isolated by
        // removing our own directory.
        remove_snapshot_directory_if_owned(path);
    }
}

std::filesystem::path first_snapshot_file(const std::set<std::filesystem::path>& snapshot_dirs) {
    REQUIRE_FALSE(snapshot_dirs.empty());
    for (const auto& dir : snapshot_dirs) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator{dir}) {
            std::error_code fs_error;
            if (entry.is_regular_file(fs_error)) {
                return entry.path();
            }
        }
    }
    FAIL(
        "expected a BA2 DX10 snapshot file in the writer-owned snapshot "
        "directory");
}

void write_binary_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    REQUIRE(output.is_open());
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

std::uint16_t read_u16_le(std::span<const std::byte> bytes, std::size_t offset) {
    REQUIRE(offset + 2U <= bytes.size());
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset])) |
           static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset + 1U]) << 8U);
}

std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) {
    REQUIRE(offset + 4U <= bytes.size());
    std::uint32_t value = 0;
    for (std::uint32_t index = 0; index < 4U; ++index) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + index]))
                 << (index * 8U);
    }
    return value;
}

std::uint64_t read_u64_le(std::span<const std::byte> bytes, std::size_t offset) {
    REQUIRE(offset + 8U <= bytes.size());
    std::uint64_t value = 0;
    for (std::uint32_t index = 0; index < 8U; ++index) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + index]))
                 << (index * 8U);
    }
    return value;
}

std::array<char, 4> read_ascii4(std::span<const std::byte> bytes, std::size_t offset) {
    REQUIRE(offset + 4U <= bytes.size());
    return {static_cast<char>(bytes[offset]), static_cast<char>(bytes[offset + 1U]),
            static_cast<char>(bytes[offset + 2U]), static_cast<char>(bytes[offset + 3U])};
}

std::string canonicalize_archive_path(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

std::pair<std::string_view, std::string_view> split_directory_file(
    std::string_view archive_path) noexcept {
    const auto slash = archive_path.find_last_of('/');
    if (slash == std::string_view::npos) {
        return {{}, archive_path};
    }
    return {archive_path.substr(0U, slash), archive_path.substr(slash + 1U)};
}

std::pair<std::string_view, std::string_view> split_stem_extension(std::string_view file_name) {
    const auto dot = file_name.find_last_of('.');
    REQUIRE(dot != std::string_view::npos);
    REQUIRE(dot != 0U);
    REQUIRE(dot + 1U != file_name.size());
    return {file_name.substr(0U, dot), file_name.substr(dot + 1U)};
}

std::array<char, 4> expected_extension_fourcc(std::string_view extension) {
    REQUIRE(extension.size() <= 4U);
    std::array<char, 4> value{};
    std::copy(extension.begin(), extension.end(), value.begin());
    return value;
}

ba2_dx10_record_metadata expected_record_metadata_for(std::string_view archive_path) {
    const auto canonical = canonicalize_archive_path(std::string{archive_path});
    const auto [directory, file_name] = split_directory_file(canonical);
    const auto [stem, extension] = split_stem_extension(file_name);
    return {std::string{archive_path}, libbsa::detail::hash_fo4(stem),
            expected_extension_fourcc(extension), libbsa::detail::hash_fo4(directory)};
}

std::vector<ba2_dx10_record_metadata> read_ba2_dx10_record_metadata(
    const std::filesystem::path& archive_path) {
    const auto bytes = read_binary_file(archive_path);
    REQUIRE(read_u32_le(bytes, 0U) == 0x5844'5442U);
    const auto version = read_u32_le(bytes, 4U);
    REQUIRE(read_u32_le(bytes, 8U) == 0x3031'5844U);
    const auto file_count = read_u32_le(bytes, 12U);
    const auto file_table_offset = read_u64_le(bytes, 16U);

    std::vector<ba2_dx10_record_metadata> records;
    records.reserve(file_count);
    std::size_t record_cursor = version >= 3U ? 36U : (version >= 2U ? 32U : 24U);
    for (std::uint32_t index = 0; index < file_count; ++index) {
        const auto chunk_count = static_cast<unsigned char>(bytes[record_cursor + 13U]);
        records.push_back({{},
                           read_u32_le(bytes, record_cursor),
                           read_ascii4(bytes, record_cursor + 4U),
                           read_u32_le(bytes, record_cursor + 8U)});
        record_cursor += 24U + static_cast<std::size_t>(chunk_count) * 24U;
    }

    std::size_t name_cursor = static_cast<std::size_t>(file_table_offset);
    for (auto& record : records) {
        const auto name_size = read_u16_le(bytes, name_cursor);
        name_cursor += 2U;
        REQUIRE(name_cursor + name_size <= bytes.size());
        record.filename_table_path.assign(reinterpret_cast<const char*>(bytes.data() + name_cursor),
                                          name_size);
        name_cursor += name_size;
    }
    return records;
}

void require_writer_record_metadata_matches_reference(
    const std::filesystem::path& archive_path,
    std::span<const std::string_view> added_archive_paths) {
    const auto records = read_ba2_dx10_record_metadata(archive_path);
    REQUIRE(records.size() == added_archive_paths.size());
    for (const auto archive_path_text : added_archive_paths) {
        const auto expected = expected_record_metadata_for(archive_path_text);
        const auto found =
            std::ranges::find_if(records, [&](const ba2_dx10_record_metadata& record) {
                return record.filename_table_path == expected.filename_table_path;
            });
        REQUIRE(found != records.end());
        CHECK(found->name_hash == expected.name_hash);
        CHECK(found->directory_hash == expected.directory_hash);
        CHECK(found->extension == expected.extension);
    }
}

const nlohmann::json& structural_case(const nlohmann::json& manifest, std::string_view key) {
    return manifest.at("structural_cases").at(std::string{key});
}

void require_source_case_shape(const nlohmann::json& source_case) {
    REQUIRE(source_case.contains("format_id"));
    REQUIRE(source_case.contains("format_name"));
    REQUIRE(source_case.contains("width"));
    REQUIRE(source_case.contains("height"));
    REQUIRE(source_case.contains("mip_count"));
    REQUIRE(source_case.contains("array_size"));
    REQUIRE(source_case.contains("is_cubemap"));
    REQUIRE(source_case.contains("archive_path"));
    REQUIRE(source_case.contains("structural_case"));
}

void require_analyzes_valid_source_case(const nlohmann::json& source_case) {
    require_source_case_shape(source_case);
    const auto bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    auto analysis = libbsa::texture::analyze_dds_source(bytes);
    REQUIRE(analysis.has_value());
    CHECK(analysis.value().metadata.dxgi_format ==
          source_case.at("format_id").get<std::uint32_t>());
    CHECK(analysis.value().metadata.width == source_case.at("width").get<std::uint32_t>());
    CHECK(analysis.value().metadata.height == source_case.at("height").get<std::uint32_t>());
    CHECK(analysis.value().metadata.mip_count == source_case.at("mip_count").get<std::uint32_t>());
    CHECK(analysis.value().metadata.array_size ==
          source_case.at("array_size").get<std::uint32_t>());
    CHECK(analysis.value().metadata.is_cubemap == source_case.at("is_cubemap").get<bool>());
    REQUIRE_FALSE(analysis.value().subresources.empty());
    for (const auto& subresource : analysis.value().subresources) {
        CHECK_FALSE(subresource.bytes.empty());
    }
}

const nlohmann::json& valid_source_case(const nlohmann::json& manifest, std::string_view id) {
    const auto found =
        std::ranges::find_if(manifest.at("valid_cases"), [id](const nlohmann::json& source_case) {
            return source_case.at("id").get<std::string>() == id;
        });
    REQUIRE(found != manifest.at("valid_cases").end());
    return *found;
}

const nlohmann::json& invalid_source_case(const nlohmann::json& manifest, std::string_view id) {
    const auto found =
        std::ranges::find_if(manifest.at("invalid_cases"), [id](const nlohmann::json& source_case) {
            return source_case.at("id").get<std::string>() == id;
        });
    REQUIRE(found != manifest.at("invalid_cases").end());
    return *found;
}

void add_matrix_cases(libbsa::ba2_dx10_writer& writer, const nlohmann::json& manifest,
                      libbsa::ba2_dx10_target target,
                      std::vector<const nlohmann::json*>& added_cases) {
    for (const auto& matrix_case : writer_proof_matrix) {
        const bool reuse_starfield_v3_case_for_v2 =
            target == libbsa::ba2_dx10_target::starfield_v2 &&
            matrix_case.target == libbsa::ba2_dx10_target::starfield_v3;
        if (matrix_case.target != target && !reuse_starfield_v3_case_for_v2) {
            continue;
        }
        const auto& source_case = valid_source_case(manifest, matrix_case.id);
        INFO("writer proof matrix format: " << matrix_case.format_name);
        auto added = writer.add_file(
            source_case.at("archive_path").get<std::string>(),
            (generated_source_dir() / source_case.at("file").get<std::string>()).string());
        REQUIRE(added.has_value());
        added_cases.push_back(&source_case);
    }
}

void require_metadata_matches_source(const libbsa::texture_metadata& texture,
                                     const libbsa::texture::dds_source_analysis& source) {
    CHECK(texture.dxgi_format == source.metadata.dxgi_format);
    CHECK(texture.width == source.metadata.width);
    CHECK(texture.height == source.metadata.height);
    CHECK(texture.mip_count == source.metadata.mip_count);
    CHECK(texture.array_size == source.metadata.array_size);
    CHECK(texture.is_cubemap == source.metadata.is_cubemap);
}

void require_extracted_matches_source(std::span<const std::byte> dds_bytes,
                                      const libbsa::texture::dds_source_analysis& source) {
    auto extracted = libbsa::texture::analyze_dds_source(dds_bytes);
    REQUIRE(extracted.has_value());
    require_metadata_matches_source(extracted.value().metadata, source);
    libbsa::tests::require_subresources_match(extracted.value().subresources, source.subresources);
}

void require_reader_backed_entry(const libbsa::archive_reader& reader,
                                 const nlohmann::json& source_case,
                                 libbsa::entry_compression expected_compression) {
    const auto archive_path = source_case.at("archive_path").get<std::string>();
    auto found = reader.find(archive_path);
    REQUIRE(found.has_value());
    REQUIRE(found.value().has_value());
    auto contains = reader.contains(archive_path);
    REQUIRE(contains.has_value());
    CHECK(contains.value());

    const auto source_bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    auto source = libbsa::texture::analyze_dds_source(source_bytes);
    REQUIRE(source.has_value());
    REQUIRE(found.value()->texture.has_value());
    require_metadata_matches_source(found.value()->texture.value(), source.value());

    bool saw_compressed_chunk = false;
    for (const auto& chunk : found.value()->texture->chunks) {
        CHECK(chunk.stored_size != 0U);
        CHECK(chunk.compression == expected_compression);
        saw_compressed_chunk = true;
    }
    CHECK(saw_compressed_chunk);

    collecting_sink sink;
    auto extracted_to_sink = reader.extract(archive_path, sink);
    REQUIRE(extracted_to_sink.has_value());
    require_extracted_matches_source(sink.bytes, source.value());

    auto extracted_bytes = reader.extract_bytes(archive_path);
    REQUIRE(extracted_bytes.has_value());
    require_extracted_matches_source(extracted_bytes.value(), source.value());
}

void require_writer_round_trip(libbsa::ba2_dx10_target target,
                               std::uint32_t starfield_compression_method, std::string_view stem,
                               libbsa::entry_compression expected_compression) {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    libbsa::ba2_dx10_writer_options options;
    options.starfield_compression_method = starfield_compression_method;
    libbsa::ba2_dx10_writer writer{target, options};
    std::vector<const nlohmann::json*> added_cases;
    add_matrix_cases(writer, manifest, target, added_cases);
    REQUIRE_FALSE(added_cases.empty());

    const auto output_path = unique_output_path(stem);
    auto written = writer.write_to(output_path.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    auto metadata = opened.value().metadata();
    REQUIRE(metadata.has_value());
    CHECK(metadata.value().type == libbsa::archive_type::ba2);
    CHECK(metadata.value().file_count == added_cases.size());
    CHECK(metadata.value().default_compression == expected_compression);

    REQUIRE(metadata.value().ba2.has_value());
    switch (target) {
        case libbsa::ba2_dx10_target::fallout4:
            CHECK(metadata.value().variant == libbsa::archive_variant::fallout4);
            CHECK(metadata.value().version == 1U);
            CHECK_FALSE(metadata.value().ba2->starfield_unknown1.has_value());
            CHECK_FALSE(metadata.value().ba2->starfield_unknown2.has_value());
            CHECK_FALSE(metadata.value().ba2->compression_method.has_value());
            break;
        case libbsa::ba2_dx10_target::starfield_v2:
            CHECK(metadata.value().variant == libbsa::archive_variant::starfield);
            CHECK(metadata.value().version == 2U);
            REQUIRE(metadata.value().ba2->starfield_unknown1.has_value());
            CHECK(metadata.value().ba2->starfield_unknown1.value() == 1U);
            REQUIRE(metadata.value().ba2->starfield_unknown2.has_value());
            CHECK(metadata.value().ba2->starfield_unknown2.value() == 0U);
            CHECK_FALSE(metadata.value().ba2->compression_method.has_value());
            break;
        case libbsa::ba2_dx10_target::starfield_v3:
            CHECK(metadata.value().variant == libbsa::archive_variant::starfield);
            CHECK(metadata.value().version == 3U);
            REQUIRE(metadata.value().ba2->starfield_unknown1.has_value());
            CHECK(metadata.value().ba2->starfield_unknown1.value() == 1U);
            REQUIRE(metadata.value().ba2->starfield_unknown2.has_value());
            CHECK(metadata.value().ba2->starfield_unknown2.value() == 0U);
            REQUIRE(metadata.value().ba2->compression_method.has_value());
            CHECK(metadata.value().ba2->compression_method.value() == starfield_compression_method);
            break;
    }

    auto entries = opened.value().entries();
    REQUIRE(entries.has_value());
    CHECK(entries.value().size() == added_cases.size());
    std::vector<std::string_view> added_archive_paths;
    added_archive_paths.reserve(added_cases.size());
    for (const auto* source_case : added_cases) {
        added_archive_paths.push_back(
            source_case->at("archive_path").get_ref<const std::string&>());
        require_reader_backed_entry(opened.value(), *source_case, expected_compression);
    }
    require_writer_record_metadata_matches_reference(output_path, added_archive_paths);

    std::filesystem::remove(output_path);
}

void require_structural_writer_round_trip() {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::starfield_v3};
    std::vector<const nlohmann::json*> added_cases;
    for (const auto id : {"multi_mip_bc7_unorm", "array_bc5_unorm_2slice",
                          "cubemap_bc1_unorm_6face", "cubemap_array_bc1_unorm_12face"}) {
        const auto& source_case = valid_source_case(manifest, id);
        auto added = writer.add_file(
            source_case.at("archive_path").get<std::string>(),
            (generated_source_dir() / source_case.at("file").get<std::string>()).string());
        REQUIRE(added.has_value());
        added_cases.push_back(&source_case);
    }

    const auto output_path = unique_output_path("starfield-v3-dx10-structural-writer");
    auto written = writer.write_to(output_path.string());
    REQUIRE(written.has_value());
    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());

    for (const auto* source_case : added_cases) {
        require_reader_backed_entry(opened.value(), *source_case,
                                    libbsa::entry_compression::lz4_block);
    }

    const auto cubemap = opened.value().find("textures/structural/cubemap_bc1_unorm_6face.dds");
    REQUIRE(cubemap.has_value());
    REQUIRE(cubemap.value().has_value());
    REQUIRE(cubemap.value()->texture.has_value());
    CHECK(cubemap.value()->texture->is_cubemap);

    const auto array = opened.value().find("textures/structural/array_bc5_unorm_2slice.dds");
    REQUIRE(array.has_value());
    REQUIRE(array.value().has_value());
    REQUIRE(array.value()->texture.has_value());
    CHECK(array.value()->texture->array_size == 2U);

    const auto cubemap_array =
        opened.value().find("textures/structural/cubemap_array_bc1_unorm_12face.dds");
    REQUIRE(cubemap_array.has_value());
    REQUIRE(cubemap_array.value().has_value());
    REQUIRE(cubemap_array.value()->texture.has_value());
    CHECK(cubemap_array.value()->texture->is_cubemap);
    CHECK(cubemap_array.value()->texture->array_size == 2U);

    const auto multi = opened.value().find("textures/structural/multi_mip_bc7_unorm.dds");
    REQUIRE(multi.has_value());
    REQUIRE(multi.value().has_value());
    REQUIRE(multi.value()->texture.has_value());
    CHECK(multi.value()->texture->mip_count == 5U);

    std::filesystem::remove(output_path);
}

std::vector<libbsa::texture_chunk_metadata> texture_chunks_for(const libbsa::archive_reader& reader,
                                                               std::string_view archive_path) {
    auto found = reader.find(archive_path);
    REQUIRE(found.has_value());
    REQUIRE(found.value().has_value());
    REQUIRE(found.value()->texture.has_value());
    return found.value()->texture->chunks;
}

void add_duplicate_dds_pair(libbsa::ba2_dx10_writer& writer, const nlohmann::json& source_case) {
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    REQUIRE(writer.add_file("textures/dedupe/a.dds", source_path).has_value());
    REQUIRE(writer.add_file("textures/dedupe/b.dds", source_path).has_value());
}

std::vector<std::byte> bytes_from_text(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char ch : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

std::set<std::filesystem::path> snapshot_directories_under(const std::filesystem::path& root) {
    std::set<std::filesystem::path> directories;
    std::error_code fs_error;
    for (const auto& entry : std::filesystem::directory_iterator{root, fs_error}) {
        if (fs_error) {
            break;
        }
        std::error_code entry_error;
        if (!entry.is_directory(entry_error) || entry_error) {
            continue;
        }
        const auto name = entry.path().filename().string();
        if (name.rfind(snapshot_directory_prefix, 0U) == 0U) {
            directories.insert(entry.path());
        }
    }
    return directories;
}

/// Restores Win32 TMP and TEMP environment variables when leaving scope.
class scoped_temp_redirect {
   public:
    explicit scoped_temp_redirect(const std::filesystem::path& target_root)
        : tmp_(L"TMP", target_root), temp_(L"TEMP", target_root) {}

   private:
    libbsa::tests::scoped_environment_variable tmp_;
    libbsa::tests::scoped_environment_variable temp_;
};

/// Applies an inherit-only NTFS DENY FILE_ADD_FILE ACE on a directory so direct
/// child directories can be created and deleted while file creation inside
/// newly created subdirectories fails with access denied.
void deny_inherited_file_creation(const std::filesystem::path& directory) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    // Inherit-only DENY of FILE_ADD_FILE (0x2) for Everyone (WD) on child
    // containers/objects leaves directory creation and deletion on `directory`
    // intact while rejecting new files inside freshly created subdirectories.
    REQUIRE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(D;OICIIO;0x00000002;;;WD)", SDDL_REVISION_1, &descriptor, nullptr) != 0);
    struct descriptor_guard {
        PSECURITY_DESCRIPTOR ptr;
        ~descriptor_guard() {
            if (ptr != nullptr) {
                ::LocalFree(ptr);
            }
        }
    } guard{descriptor};

    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    PACL dacl = nullptr;
    REQUIRE(::GetSecurityDescriptorDacl(descriptor, &dacl_present, &dacl, &dacl_defaulted) != 0);
    REQUIRE(dacl_present == TRUE);
    REQUIRE(dacl != nullptr);

    std::wstring path_buffer = directory.native();
    const DWORD status =
        ::SetNamedSecurityInfoW(path_buffer.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                nullptr, nullptr, dacl, nullptr);
    REQUIRE(status == ERROR_SUCCESS);
}

struct ba2_dx10_physical_chunk {
    std::uint64_t payload_offset{};
    std::uint32_t packed_size{};
    std::uint32_t raw_size{};
    std::uint16_t start_mip{};
    std::uint16_t end_mip{};
};

struct ba2_dx10_physical_record {
    std::uint8_t chunk_count{};
    std::vector<ba2_dx10_physical_chunk> chunks;
};

struct ba2_dx10_physical_layout {
    std::uint32_t version{};
    std::size_t header_size{};
    std::uint64_t file_table_offset{};
    std::size_t file_size{};
    std::vector<ba2_dx10_physical_record> records;
    std::vector<std::string> names;
};

ba2_dx10_physical_layout read_ba2_dx10_physical_layout(const std::filesystem::path& archive_path) {
    const auto bytes = read_binary_file(archive_path);
    REQUIRE(read_u32_le(bytes, 0U) == 0x5844'5442U);  // BTDX
    ba2_dx10_physical_layout layout;
    layout.version = read_u32_le(bytes, 4U);
    REQUIRE(read_u32_le(bytes, 8U) == 0x3031'5844U);  // DX10
    const auto file_count = read_u32_le(bytes, 12U);
    layout.file_table_offset = read_u64_le(bytes, 16U);
    layout.file_size = bytes.size();

    switch (layout.version) {
        case 1U:
            layout.header_size = 24U;
            break;
        case 2U:
            layout.header_size = 32U;
            break;
        case 3U:
            layout.header_size = 36U;
            break;
        default:
            FAIL("unexpected BA2 DX10 archive version: " << layout.version);
    }

    std::size_t cursor = layout.header_size;
    layout.records.reserve(file_count);
    for (std::uint32_t index = 0; index < file_count; ++index) {
        REQUIRE(cursor + 24U <= bytes.size());
        const auto chunk_count = static_cast<std::uint8_t>(bytes[cursor + 13U]);
        const auto chunk_header_size = read_u16_le(bytes, cursor + 14U);
        CHECK(chunk_header_size == 24U);
        cursor += 24U;

        ba2_dx10_physical_record record;
        record.chunk_count = chunk_count;
        record.chunks.reserve(chunk_count);
        for (std::uint8_t chunk_index = 0; chunk_index < chunk_count; ++chunk_index) {
            REQUIRE(cursor + 24U <= bytes.size());
            const auto payload_offset = read_u64_le(bytes, cursor);
            const auto packed_size = read_u32_le(bytes, cursor + 8U);
            const auto raw_size = read_u32_le(bytes, cursor + 12U);
            const auto start_mip = read_u16_le(bytes, cursor + 16U);
            const auto end_mip = read_u16_le(bytes, cursor + 18U);
            CHECK(read_u32_le(bytes, cursor + 20U) == 0xBAAD'F00DU);
            record.chunks.push_back(
                ba2_dx10_physical_chunk{payload_offset, packed_size, raw_size, start_mip, end_mip});
            cursor += 24U;
        }
        layout.records.push_back(std::move(record));
    }

    REQUIRE(layout.file_table_offset <= bytes.size());
    std::size_t name_cursor = static_cast<std::size_t>(layout.file_table_offset);
    layout.names.reserve(file_count);
    for (std::uint32_t index = 0; index < file_count; ++index) {
        const auto length = read_u16_le(bytes, name_cursor);
        name_cursor += 2U;
        REQUIRE(name_cursor + length <= bytes.size());
        layout.names.emplace_back(reinterpret_cast<const char*>(bytes.data() + name_cursor),
                                  length);
        name_cursor += length;
    }
    CHECK(name_cursor == bytes.size());
    return layout;
}

std::vector<std::byte> build_synthetic_256_slice_bc1_dds() {
    const libbsa::texture::dds_texture_layout layout{4U, 4U, 1U, 71U, 256U, false};
    auto header = libbsa::texture::build_dds_dxt10_header(layout);
    REQUIRE(header.has_value());
    auto mip_size = libbsa::texture::mip_size_for_format(layout, 0U);
    REQUIRE(mip_size.has_value());
    REQUIRE(mip_size.value() == 8U);

    std::vector<std::byte> bytes = std::move(header).value();
    bytes.reserve(bytes.size() + static_cast<std::size_t>(256U * mip_size.value()));
    for (std::uint32_t slice = 0; slice < 256U; ++slice) {
        for (std::uint64_t byte_index = 0; byte_index < mip_size.value(); ++byte_index) {
            bytes.push_back(static_cast<std::byte>((slice + byte_index) & 0xFFU));
        }
    }
    return bytes;
}

}  // namespace

TEST_CASE("BA2 DX10 writer DDS source manifest covers locked formats",
          "[unit][fixture][ba2_dx10_writer][dds]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    constexpr auto locked_formats = std::to_array<std::uint32_t>(
        {28U, 71U, 72U, 77U, 80U, 83U, 84U, 95U, 96U, 98U, 99U, 29U, 87U, 61U, 31U});

    std::set<std::uint32_t> present_formats;
    for (const auto& source_case : manifest.at("valid_cases")) {
        require_analyzes_valid_source_case(source_case);
        present_formats.insert(source_case.at("format_id").get<std::uint32_t>());
    }

    for (const auto format : locked_formats) {
        INFO("locked DXGI format id: " << format);
        REQUIRE(present_formats.contains(format));
    }
}

TEST_CASE("BA2 DX10 writer DDS source manifest exposes dedicated structural cases",
          "[unit][fixture][ba2_dx10_writer][dds]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");

    const auto& multi_mip = structural_case(manifest, "multi_mip_bc7_unorm");
    CHECK(multi_mip.at("file").get<std::string>() == "ba2_dx10_multi_mip_bc7_unorm.dds");
    CHECK(multi_mip.at("format_id").get<std::uint32_t>() == 98U);
    CHECK(multi_mip.at("format_name").get<std::string>() == "BC7_UNORM");
    CHECK(multi_mip.at("width").get<std::uint32_t>() == 128U);
    CHECK(multi_mip.at("height").get<std::uint32_t>() == 128U);
    CHECK(multi_mip.at("mip_count").get<std::uint32_t>() == 5U);
    CHECK(multi_mip.at("array_size").get<std::uint32_t>() == 1U);
    CHECK_FALSE(multi_mip.at("is_cubemap").get<bool>());
    CHECK(multi_mip.at("archive_path").get<std::string>() ==
          "textures/structural/multi_mip_bc7_unorm.dds");
    CHECK(multi_mip.at("structural_case").get<std::string>() == "multi_mip");
    require_analyzes_valid_source_case(multi_mip);

    const auto& array = structural_case(manifest, "array_bc5_unorm_2slice");
    CHECK(array.at("file").get<std::string>() == "ba2_dx10_array_bc5_unorm_2slice.dds");
    CHECK(array.at("format_id").get<std::uint32_t>() == 83U);
    CHECK(array.at("format_name").get<std::string>() == "BC5_UNORM");
    CHECK(array.at("width").get<std::uint32_t>() == 64U);
    CHECK(array.at("height").get<std::uint32_t>() == 64U);
    CHECK(array.at("mip_count").get<std::uint32_t>() == 1U);
    CHECK(array.at("array_size").get<std::uint32_t>() == 2U);
    CHECK_FALSE(array.at("is_cubemap").get<bool>());
    CHECK(array.at("archive_path").get<std::string>() ==
          "textures/structural/array_bc5_unorm_2slice.dds");
    CHECK(array.at("structural_case").get<std::string>() == "array");
    require_analyzes_valid_source_case(array);

    const auto& cubemap = structural_case(manifest, "cubemap_bc1_unorm_6face");
    CHECK(cubemap.at("file").get<std::string>() == "ba2_dx10_cubemap_bc1_unorm_6face.dds");
    CHECK(cubemap.at("format_id").get<std::uint32_t>() == 71U);
    CHECK(cubemap.at("format_name").get<std::string>() == "BC1_UNORM");
    CHECK(cubemap.at("width").get<std::uint32_t>() == 32U);
    CHECK(cubemap.at("height").get<std::uint32_t>() == 32U);
    CHECK(cubemap.at("mip_count").get<std::uint32_t>() == 1U);
    CHECK(cubemap.at("array_size").get<std::uint32_t>() == 1U);
    CHECK(cubemap.at("is_cubemap").get<bool>());
    CHECK(cubemap.at("archive_path").get<std::string>() ==
          "textures/structural/cubemap_bc1_unorm_6face.dds");
    CHECK(cubemap.at("structural_case").get<std::string>() == "cubemap");
    require_analyzes_valid_source_case(cubemap);

    const auto& cubemap_array = structural_case(manifest, "cubemap_array_bc1_unorm_12face");
    CHECK(cubemap_array.at("file").get<std::string>() ==
          "ba2_dx10_cubemap_array_bc1_unorm_12face.dds");
    CHECK(cubemap_array.at("format_id").get<std::uint32_t>() == 71U);
    CHECK(cubemap_array.at("format_name").get<std::string>() == "BC1_UNORM");
    CHECK(cubemap_array.at("width").get<std::uint32_t>() == 32U);
    CHECK(cubemap_array.at("height").get<std::uint32_t>() == 32U);
    CHECK(cubemap_array.at("mip_count").get<std::uint32_t>() == 1U);
    CHECK(cubemap_array.at("array_size").get<std::uint32_t>() == 2U);
    CHECK(cubemap_array.at("is_cubemap").get<bool>());
    CHECK(cubemap_array.at("archive_path").get<std::string>() ==
          "textures/structural/cubemap_array_bc1_unorm_12face.dds");
    CHECK(cubemap_array.at("structural_case").get<std::string>() == "cubemap_array");
    require_analyzes_valid_source_case(cubemap_array);
}

TEST_CASE(
    "BA2 DX10 writer DDS source manifest rejects malformed and "
    "unsupported DDS sources",
    "[unit][fixture][ba2_dx10_writer][dds]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");

    for (const auto& source_case : manifest.at("invalid_cases")) {
        const auto bytes =
            read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
        auto analysis = libbsa::texture::analyze_dds_source(bytes);
        REQUIRE_FALSE(analysis.has_value());
        CHECK(analysis.error().code == libbsa::error_code::format_error);
        CHECK(source_case.at("expected_error").get<std::string>() == "format_error");
    }
}

TEST_CASE("BA2 DX10 writer rejects valid non-2D DDS sources", "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");

    for (const auto id : {"unsupported_r8_unorm_1d", "unsupported_r8g8b8a8_unorm_3d"}) {
        const auto& source_case = invalid_source_case(manifest, id);
        const auto source_path = generated_source_dir() / source_case.at("file").get<std::string>();
        const auto bytes = read_binary_file(source_path);
        INFO("non-2D DDS source: " << id);

        auto metadata = libbsa::texture::analyze_dds_metadata(bytes);
        REQUIRE(metadata.has_value());

        auto analysis = libbsa::texture::analyze_dds_source(bytes);
        REQUIRE_FALSE(analysis.has_value());
        CHECK(analysis.error().code == libbsa::error_code::format_error);

        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
        auto added = writer.add_file("textures/non-2d.dds", source_path.string());
        REQUIRE_FALSE(added.has_value());
        CHECK(added.error().code == libbsa::error_code::format_error);
    }
}

TEST_CASE("BA2 DX10 writer rejects Starfield-only DDS formats for Fallout 4 archives",
          "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");

    for (const auto id : {"bc1_unorm_srgb", "bc5_snorm", "bc6h_uf16", "bc6h_sf16", "bc7_unorm_srgb",
                          "r8g8b8a8_unorm_srgb", "r8g8b8a8_snorm"}) {
        const auto& source_case = valid_source_case(manifest, id);
        const auto source_path = generated_source_dir() / source_case.at("file").get<std::string>();
        const auto archive_path = source_case.at("archive_path").get<std::string>();
        INFO("Starfield-only format: " << id);

        const auto bytes = read_binary_file(source_path);
        auto analysis = libbsa::texture::analyze_dds_source(bytes);
        REQUIRE(analysis.has_value());

        libbsa::ba2_dx10_writer fallout4_writer{libbsa::ba2_dx10_target::fallout4};
        auto fallout4_added = fallout4_writer.add_file(archive_path, source_path.string());
        REQUIRE_FALSE(fallout4_added.has_value());
        CHECK(fallout4_added.error().code == libbsa::error_code::format_error);
        CHECK(fallout4_added.error().message ==
              "BA2 DX10 Fallout 4 target does not support BC6, SRGB, or SNORM DDS formats");

        libbsa::ba2_dx10_writer starfield_v2_writer{libbsa::ba2_dx10_target::starfield_v2};
        auto starfield_v2_added = starfield_v2_writer.add_file(archive_path, source_path.string());
        REQUIRE(starfield_v2_added.has_value());

        libbsa::ba2_dx10_writer starfield_v3_writer{libbsa::ba2_dx10_target::starfield_v3};
        auto starfield_v3_added = starfield_v3_writer.add_file(archive_path, source_path.string());
        REQUIRE(starfield_v3_added.has_value());
    }
}

TEST_CASE("ba2_dx10_writer::add_file accepts a valid DDS source", "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc7_unorm");

    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
    auto added = writer.add_file(
        source_case.at("archive_path").get<std::string>(),
        (generated_source_dir() / source_case.at("file").get<std::string>()).string());

    REQUIRE(added.has_value());
}

TEST_CASE("BA2 DX10 writer resolves non-ASCII UTF-8 output host paths", "[unit][ba2_dx10_writer]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto archive_path = source_case.at("archive_path").get<std::string>();
    const auto source_path = generated_source_dir() / source_case.at("file").get<std::string>();
    const auto output_path = unique_non_ascii_output_path("dx10-output");

    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
    REQUIRE(writer.add_file(archive_path, source_path.string()).has_value());

    REQUIRE(writer.write_to(utf8_string_from_path(output_path)).has_value());
    auto opened = libbsa::archive_reader::open(utf8_string_from_path(output_path));
    REQUIRE(opened.has_value());
    require_reader_backed_entry(opened.value(), source_case, libbsa::entry_compression::deflate);
}

TEST_CASE("BA2 DX10 writer records use canonical stem hash and extension metadata",
          "[unit][ba2_dx10_writer][metadata]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    constexpr std::string_view mixed_case_archive_path = "Textures/HashCase/MixedName.DDS";
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
    REQUIRE(
        writer
            .add_file(mixed_case_archive_path,
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());

    const auto output_path = unique_output_path("dx10-record-metadata");
    REQUIRE(writer.write_to(output_path.string()).has_value());

    constexpr auto added_paths = std::to_array<std::string_view>({mixed_case_archive_path});
    require_writer_record_metadata_matches_reference(output_path, added_paths);
    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    auto found = opened.value().find("textures/hashcase/mixedname.dds");
    REQUIRE(found.has_value());
    CHECK(found.value().has_value());
    std::filesystem::remove(output_path);
}

TEST_CASE("ba2_dx10_writer::add_file rejects an empty DDS host path",
          "[unit][ba2_dx10_writer][add]") {
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added = writer.add_file("textures/empty-host.dds", "");

    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code == libbsa::error_code::invalid_argument);
}

TEST_CASE(
    "ba2_dx10_writer::add_file rejects a missing DDS host path with "
    "structured error",
    "[unit][ba2_dx10_writer][add]") {
    const auto missing = writer_test_dir() / "missing-source.dds";
    std::filesystem::remove(missing);
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added = writer.add_file("textures/missing.dds", missing.string());

    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code == libbsa::error_code::io_error);
}

TEST_CASE("ba2_dx10_writer::add_file rejects malformed DDS bytes", "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = invalid_source_case(manifest, "malformed_truncated_dds");
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added = writer.add_file(
        "textures/malformed.dds",
        (generated_source_dir() / source_case.at("file").get<std::string>()).string());

    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code == libbsa::error_code::format_error);
}

TEST_CASE("ba2_dx10_writer::add_file rejects unsupported DDS formats",
          "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = invalid_source_case(manifest, "unsupported_r32g32b32a32_float");
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added = writer.add_file(
        "textures/unsupported.dds",
        (generated_source_dir() / source_case.at("file").get<std::string>()).string());

    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code == libbsa::error_code::format_error);
}

TEST_CASE(
    "ba2_dx10_writer::add_file snapshots DDS bytes before later source "
    "file changes",
    "[unit][ba2_dx10_writer][bounded_memory_policy][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto original_bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    auto original_source = libbsa::texture::analyze_dds_source(original_bytes);
    REQUIRE(original_source.has_value());
    const auto scratch_path = writer_test_dir() / "snapshot-source.dds";
    write_binary_file(scratch_path, original_bytes);
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added =
        writer.add_file(source_case.at("archive_path").get<std::string>(), scratch_path.string());

    REQUIRE(added.has_value());
    const auto malformed_bytes =
        read_binary_file(generated_source_dir() / "ba2_dx10_malformed_truncated.dds");
    write_binary_file(scratch_path, malformed_bytes);
    std::filesystem::remove(scratch_path);

    const auto output_path = unique_output_path("dx10-snapshot-source-mutated");
    auto written = writer.write_to(output_path.string());
    REQUIRE(written.has_value());
    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    auto extracted =
        opened.value().extract_bytes(source_case.at("archive_path").get<std::string>());
    REQUIRE(extracted.has_value());
    require_extracted_matches_source(extracted.value(), original_source.value());
    std::filesystem::remove(output_path);
}

TEST_CASE("BA2 DX10 writer state removes snapshot temp directory on teardown",
          "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto before = snapshot_directories();
    std::set<std::filesystem::path> staged_snapshot_dirs;

    {
        const auto manifest =
            read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
        const auto& source_case = valid_source_case(manifest, "bc1_unorm");
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

        REQUIRE(
            writer
                .add_file(
                    source_case.at("archive_path").get<std::string>(),
                    (generated_source_dir() / source_case.at("file").get<std::string>()).string())
                .has_value());

        const auto during = snapshot_directories();
        for (const auto& path : during) {
            if (!before.contains(path)) {
                staged_snapshot_dirs.insert(path);
            }
        }

        REQUIRE_FALSE(staged_snapshot_dirs.empty());
        for (const auto& path : staged_snapshot_dirs) {
            INFO("staged BA2 DX10 snapshot directory: " << path.string());
            CHECK(std::filesystem::exists(path));
        }
    }

    for (const auto& path : staged_snapshot_dirs) {
        INFO("teardown-owned BA2 DX10 snapshot directory: " << path.string());
        CHECK_FALSE(std::filesystem::exists(path));
        // If this check fails, still remove the test-created snapshot so later runs
        // start cleanly.
        remove_snapshot_directory_if_owned(path);
    }
}

TEST_CASE(
    "BA2 DX10 writer removes snapshot temp directories after successful "
    "write while alive",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path = generated_source_dir() / source_case.at("file").get<std::string>();
    const auto output_path = unique_output_path("dx10-success-cleans-snapshot");
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(writer.add_file(source_case.at("archive_path").get<std::string>(), source_path.string())
                .has_value());
    const auto created = new_snapshot_directories_since(before);
    REQUIRE_FALSE(created.empty());
    REQUIRE(writer.write_to(output_path.string()).has_value());

    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    require_reader_backed_entry(opened.value(), source_case, libbsa::entry_compression::deflate);
    require_snapshot_directories_removed(created);
}

TEST_CASE("BA2 DX10 writer snapshot directory names are unpredictable",
          "[unit][ba2_dx10_writer][bounded_memory_policy][security]") {
    // Snapshot directories live in the shared temp directory, so a predictable
    // name would let another process pre-create or squat the path a writer is
    // about to use. Previously this was guarded by grepping the implementation
    // for BCryptGenRandom and against a sequential counter, which proved only
    // that certain tokens appeared in the source. Observe the actual names
    // instead: two concurrent writers must not produce adjacent suffixes.
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = manifest.at("valid_cases").at(0);
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();

    libbsa::ba2_dx10_writer first{libbsa::ba2_dx10_target::fallout4};
    libbsa::ba2_dx10_writer second{libbsa::ba2_dx10_target::fallout4};
    REQUIRE(first.add_file("textures/first.dds", source_path).has_value());
    REQUIRE(second.add_file("textures/second.dds", source_path).has_value());

    const auto created = new_snapshot_directories_since(before);
    REQUIRE(created.size() == 2U);

    std::vector<std::string> suffixes;
    for (const auto& path : created) {
        const auto name = path.filename().string();
        REQUIRE(name.rfind(snapshot_directory_prefix, 0U) == 0U);
        auto suffix = name.substr(snapshot_directory_prefix.size());
        REQUIRE_FALSE(suffix.empty());
        suffixes.push_back(std::move(suffix));
    }

    CHECK(suffixes.front() != suffixes.back());
    // A counter-derived name differs only in its final digits. Require the two
    // suffixes to diverge somewhere other than the very end.
    const auto shared_prefix = static_cast<std::size_t>(std::distance(
        suffixes.front().begin(), std::mismatch(suffixes.front().begin(), suffixes.front().end(),
                                                suffixes.back().begin(), suffixes.back().end())
                                      .first));
    INFO("snapshot suffixes: " << suffixes.front() << " and " << suffixes.back());
    CHECK(shared_prefix < suffixes.front().size() / 2U);

    REQUIRE(first.write_to(unique_output_path("dx10-unpredictable-first").string()).has_value());
    REQUIRE(second.write_to(unique_output_path("dx10-unpredictable-second").string()).has_value());
    require_snapshot_directories_removed(created);
}

TEST_CASE(
    "BA2 DX10 writer cleans snapshot directories on validation failure "
    "and consumes writer",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(writer.add_file("Textures/Duplicate.dds", source_path).has_value());
    REQUIRE(writer.add_file("textures/duplicate.dds", source_path).has_value());
    const auto created = new_snapshot_directories_since(before);
    REQUIRE_FALSE(created.empty());

    auto written = writer.write_to(unique_output_path("dx10-validation-failure-cleans").string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::format_error);
    require_snapshot_directories_removed(created);
    auto later_add = writer.add_file("textures/after-failed-write.dds", source_path);
    REQUIRE_FALSE(later_add.has_value());
    CHECK(later_add.error().code == libbsa::error_code::invalid_argument);
    auto later_write = writer.write_to(unique_output_path("dx10-validation-consumed").string());
    REQUIRE_FALSE(later_write.has_value());
    CHECK(later_write.error().code == libbsa::error_code::invalid_argument);
}

TEST_CASE("BA2 DX10 writer cleans snapshot directories on missing snapshot failure",
          "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(writer.add_file(source_case.at("archive_path").get<std::string>(), source_path)
                .has_value());
    const auto created = new_snapshot_directories_since(before);
    const auto snapshot = first_snapshot_file(created);
    std::filesystem::remove(snapshot);

    auto written = writer.write_to(unique_output_path("dx10-missing-snapshot-cleans").string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    require_snapshot_directories_removed(created);
}

TEST_CASE("BA2 DX10 writer validates the destination before reading add-time snapshots",
          "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][publish][workspace]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    const auto output = unique_output_path("dx10-destination-before-snapshot");
    const std::vector<std::byte> sentinel{std::byte{0x4F}, std::byte{0x4C}, std::byte{0x44}};
    write_binary_file(output, sentinel);
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(writer.add_file(source_case.at("archive_path").get<std::string>(), source_path)
                .has_value());
    const auto created = new_snapshot_directories_since(before);
    std::filesystem::remove(first_snapshot_file(created));

    auto written = writer.write_to(output.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("output host path already exists") != std::string::npos);
    CHECK(read_binary_file(output) == sentinel);
    require_snapshot_directories_removed(created);
}

TEST_CASE(
    "BA2 DX10 writer cleans snapshot directories on truncated snapshot "
    "failure and preserves destination bytes",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][publish]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    const auto output = unique_output_path("dx10-truncated-snapshot-cleans");
    const std::vector<std::byte> sentinel{std::byte{0x53}, std::byte{0x4E}, std::byte{0x41},
                                          std::byte{0x50}};
    write_binary_file(output, sentinel);
    libbsa::ba2_dx10_writer_options options;
    options.overwrite_existing = true;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};

    REQUIRE(writer.add_file(source_case.at("archive_path").get<std::string>(), source_path)
                .has_value());
    const auto created = new_snapshot_directories_since(before);
    write_binary_file(first_snapshot_file(created), std::span<const std::byte>{sentinel}.first(1U));

    auto written = writer.write_to(output.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(read_binary_file(output) == sentinel);
    require_snapshot_directories_removed(created);
}

TEST_CASE(
    "BA2 DX10 writer cleans snapshot directories on output failure and "
    "preserves primary error",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][publish]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto output = writer_test_dir() / "dx10-output-failure-cleans.ba2";
    const std::vector<std::byte> sentinel{std::byte{0x4F}, std::byte{0x4C}, std::byte{0x44}};
    write_binary_file(output, sentinel);
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(
        writer
            .add_file(source_case.at("archive_path").get<std::string>(),
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());
    const auto created = new_snapshot_directories_since(before);

    auto written = writer.write_to(output.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("BA2 DX10 writer") != std::string::npos);
    CHECK(read_binary_file(output) == sentinel);
    require_snapshot_directories_removed(created);
}

TEST_CASE(
    "BA2 DX10 writer cleans newly reserved snapshot directory when "
    "add_file fails",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][add]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = invalid_source_case(manifest, "malformed_truncated_dds");
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto added = writer.add_file(
        "textures/malformed-cleanup.dds",
        (generated_source_dir() / source_case.at("file").get<std::string>()).string());

    REQUIRE_FALSE(added.has_value());
    CHECK(added.error().code == libbsa::error_code::format_error);
    CHECK(new_snapshot_directories_since(before).empty());
}

TEST_CASE(
    "BA2 DX10 writer fails fast on unsupported Starfield v3 compression method "
    "in add_file without leaving a snapshot directory",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][add]") {
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    const auto archive_path = source_case.at("archive_path").get<std::string>();

    libbsa::ba2_dx10_writer_options options;
    options.starfield_compression_method = 99U;

    libbsa::ba2_dx10_writer starfield_v3_writer{libbsa::ba2_dx10_target::starfield_v3, options};
    auto starfield_v3_added = starfield_v3_writer.add_file(archive_path, source_path);

    REQUIRE_FALSE(starfield_v3_added.has_value());
    CHECK(starfield_v3_added.error().code == libbsa::error_code::unsupported);
    CHECK(starfield_v3_added.error().message ==
          "BA2 DX10 Starfield v3 compression method is unsupported");
    CHECK(new_snapshot_directories_since(before).empty());

    // Starfield v2 has no CompressionMethod header field and must continue to
    // ignore starfield_compression_method during add_file.
    libbsa::ba2_dx10_writer starfield_v2_writer{libbsa::ba2_dx10_target::starfield_v2, options};
    auto starfield_v2_added = starfield_v2_writer.add_file(archive_path, source_path);
    REQUIRE(starfield_v2_added.has_value());
}

TEST_CASE(
    "BA2 DX10 snapshot cleanup refuses to remove a directory outside the "
    "private temp root",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup][security]") {
    // Stands in for a real libbsa tool packing a DX10 archive on this machine
    // while the suite runs: a directory carrying the production snapshot name
    // prefix, mid-write, owned by somebody else. It sits in the *system* temp
    // root because that is where such a directory really would be, and because
    // that is exactly the place the cleanup helpers must not reach into.
    //
    // Both accessors return an empty path when the listener has not run, and an
    // empty system root would silently turn the composition below into a
    // *relative* path -- so this test would create and delete a directory in the
    // process working directory, which is the build tree. Assert rather than
    // discover that the way this test's own tearing-down is scoped depends on
    // the listener having installed.
    REQUIRE_FALSE(libbsa::tests::system_temp_root().empty());
    REQUIRE_FALSE(libbsa::tests::private_temp_root().empty());
    const auto outside = libbsa::tests::system_temp_root() /
                         (std::string{snapshot_directory_prefix} + "guard-" +
                          libbsa::tests::private_temp_root().filename().string());

    // The directory lives in a root shared with the rest of the machine, so it
    // is removed on every exit path, including an aborted assertion.
    struct removing_scope {
        std::filesystem::path path;
        ~removing_scope() {
            std::error_code fs_error;
            std::filesystem::remove_all(path, fs_error);
        }
    } const scope{outside};

    // Clears a leftover from a previous run that died before its scope ran, so
    // the create below is the one that reports. The error is dropped on purpose:
    // nothing is normally here, and if the removal genuinely failed then
    // create_directories reports it.
    std::error_code fs_error;
    std::filesystem::remove_all(outside, fs_error);
    REQUIRE(std::filesystem::create_directories(outside));
    const auto occupant = outside / "entry-0-mip0.bin";
    const std::vector<std::byte> occupant_bytes{std::byte{0x44}, std::byte{0x44}, std::byte{0x53}};
    write_binary_file(occupant, occupant_bytes);

    remove_snapshot_directory_if_owned(outside);

    INFO("snapshot directory outside the private temp root: " << outside.string());
    CHECK(std::filesystem::is_directory(outside));
    CHECK(read_binary_file(occupant) == occupant_bytes);

    // The scan must not offer it up either. A helper that refuses to delete only
    // what it was handed, while still enumerating other people's directories, is
    // one careless caller away from deleting them.
    CHECK_FALSE(snapshot_directories().contains(outside));
}

TEST_CASE("BA2 DX10 writer is consumed after successful write attempts",
          "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    REQUIRE(writer.add_file(source_case.at("archive_path").get<std::string>(), source_path)
                .has_value());
    REQUIRE(writer.write_to(unique_output_path("dx10-success-consumed").string()).has_value());

    auto later_add = writer.add_file("textures/after-success.dds", source_path);
    REQUIRE_FALSE(later_add.has_value());
    CHECK(later_add.error().code == libbsa::error_code::invalid_argument);
    auto later_write = writer.write_to(unique_output_path("dx10-success-consumed-again").string());
    REQUIRE_FALSE(later_write.has_value());
    CHECK(later_write.error().code == libbsa::error_code::invalid_argument);
}

TEST_CASE(
    "ba2_dx10_writer::add_file accepts duplicate canonical archive paths "
    "for write-time validation",
    "[unit][ba2_dx10_writer][add]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto source_path =
        (generated_source_dir() / source_case.at("file").get<std::string>()).string();
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    auto first = writer.add_file("Textures/Duplicate.dds", source_path);
    auto second = writer.add_file("textures/duplicate.dds", source_path);

    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
}

TEST_CASE(
    "ba2_dx10_writer reopens fo4 deflate compression archives through "
    "archive_reader",
    "[unit][ba2_dx10_writer][fo4][compression]") {
    // DX10 output is compressed-only by public contract; tests intentionally
    // avoid raw per-entry overrides.
    require_writer_round_trip(libbsa::ba2_dx10_target::fallout4, 3U, "fo4-dx10-writer",
                              libbsa::entry_compression::deflate);
}

TEST_CASE(
    "ba2_dx10_writer reopens starfield v2 deflate compression archives "
    "through archive_reader",
    "[unit][ba2_dx10_writer][starfield][compression]") {
    require_writer_round_trip(libbsa::ba2_dx10_target::starfield_v2, 99U,
                              "starfield-v2-dx10-writer", libbsa::entry_compression::deflate);
}

TEST_CASE(
    "ba2_dx10_writer reopens starfield method 3 raw LZ4 compression "
    "archives through archive_reader",
    "[unit][ba2_dx10_writer][starfield][compression]") {
    libbsa::ba2_dx10_writer_options options;
    options.starfield_compression_method = 3U;
    CHECK(options.starfield_compression_method == 3U);
    require_writer_round_trip(libbsa::ba2_dx10_target::starfield_v3,
                              options.starfield_compression_method, "starfield-v3-dx10-writer",
                              libbsa::entry_compression::lz4_block);
}

TEST_CASE(
    "ba2_dx10_writer reopens starfield method 0 deflate compression "
    "archives through archive_reader",
    "[unit][ba2_dx10_writer][starfield][compression]") {
    libbsa::ba2_dx10_writer_options options;
    options.starfield_compression_method = 0U;
    CHECK(options.starfield_compression_method == 0U);
    require_writer_round_trip(
        libbsa::ba2_dx10_target::starfield_v3, options.starfield_compression_method,
        "starfield-v3-dx10-deflate-writer", libbsa::entry_compression::deflate);
}

TEST_CASE(
    "ba2_dx10_writer preserves multi mip array and cubemap image payload "
    "bytes through extraction",
    "[unit][ba2_dx10_writer][starfield][structural]") {
    require_structural_writer_round_trip();
}

TEST_CASE(
    "BA2 DX10 writer keeps duplicate DDS chunk offsets distinct when "
    "deduplicate_payloads = false",
    "[unit][ba2_dx10_writer][dedupe]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    libbsa::ba2_dx10_writer_options options;
    options.deduplicate_payloads = false;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
    add_duplicate_dds_pair(writer, source_case);

    const auto output_path = unique_output_path("dx10-dedupe-disabled-distinct-offsets");
    REQUIRE(writer.write_to(output_path.string()).has_value());

    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    const auto first_chunks = texture_chunks_for(opened.value(), "textures/dedupe/a.dds");
    const auto second_chunks = texture_chunks_for(opened.value(), "textures/dedupe/b.dds");
    REQUIRE(first_chunks.size() == second_chunks.size());
    for (std::size_t index = 0; index < first_chunks.size(); ++index) {
        CHECK(first_chunks[index].payload_offset != second_chunks[index].payload_offset);
        CHECK(first_chunks[index].compression == libbsa::entry_compression::deflate);
        CHECK(second_chunks[index].compression == libbsa::entry_compression::deflate);
    }
    auto extracted_first = opened.value().extract_bytes("textures/dedupe/a.dds");
    REQUIRE(extracted_first.has_value());
    auto extracted_duplicate = opened.value().extract_bytes("textures/dedupe/b.dds");
    REQUIRE(extracted_duplicate.has_value());
    const auto source_bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    const auto source = libbsa::texture::analyze_dds_source(source_bytes);
    REQUIRE(source.has_value());
    CHECK(extracted_first.value() == source_bytes);
    CHECK(extracted_duplicate.value() == source_bytes);
    require_extracted_matches_source(extracted_first.value(), source.value());
    require_extracted_matches_source(extracted_duplicate.value(), source.value());
}

TEST_CASE(
    "BA2 DX10 writer shares duplicate DDS chunk offsets when "
    "deduplicate_payloads = true",
    "[unit][ba2_dx10_writer][dedupe]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    libbsa::ba2_dx10_writer_options options;
    options.deduplicate_payloads = true;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
    add_duplicate_dds_pair(writer, source_case);

    const auto output_path = unique_output_path("dx10-dedupe-enabled-shared-offsets");
    REQUIRE(writer.write_to(output_path.string()).has_value());

    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    const auto first_chunks = texture_chunks_for(opened.value(), "textures/dedupe/a.dds");
    const auto second_chunks = texture_chunks_for(opened.value(), "textures/dedupe/b.dds");
    REQUIRE(first_chunks.size() == second_chunks.size());
    for (std::size_t index = 0; index < first_chunks.size(); ++index) {
        CHECK(first_chunks[index].payload_offset == second_chunks[index].payload_offset);
        CHECK(first_chunks[index].raw_size == second_chunks[index].raw_size);
        CHECK(first_chunks[index].stored_size == second_chunks[index].stored_size);
        CHECK(first_chunks[index].compression == second_chunks[index].compression);
    }
    auto extracted_first = opened.value().extract_bytes("textures/dedupe/a.dds");
    REQUIRE(extracted_first.has_value());
    auto extracted_duplicate = opened.value().extract_bytes("textures/dedupe/b.dds");
    REQUIRE(extracted_duplicate.has_value());
    const auto source_bytes =
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>());
    const auto source = libbsa::texture::analyze_dds_source(source_bytes);
    REQUIRE(source.has_value());
    CHECK(extracted_first.value() == source_bytes);
    CHECK(extracted_duplicate.value() == source_bytes);
    require_extracted_matches_source(extracted_first.value(), source.value());
    require_extracted_matches_source(extracted_duplicate.value(), source.value());
}

TEST_CASE(
    "BA2 DX10 writer refuses to overwrite existing output by default and "
    "preserves bytes",
    "[unit][ba2_dx10_writer][publish][overwrite]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto output = writer_test_dir() / "dx10-overwrite-default.ba2";
    const std::vector<std::byte> sentinel{std::byte{0x4F}, std::byte{0x4C}, std::byte{0x44}};
    write_binary_file(output, sentinel);
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
    REQUIRE(
        writer
            .add_file(source_case.at("archive_path").get<std::string>(),
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());

    auto written = writer.write_to(output.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("BA2 DX10 writer") != std::string::npos);
    CHECK(read_binary_file(output) == sentinel);
}

TEST_CASE(
    "BA2 DX10 writer preserves caller-owned temp-name sibling files "
    "during unique temp publish",
    "[unit][ba2_dx10_writer][publish][temp]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto output = unique_output_path("dx10-safe-temp-collision");
    const auto collision = output.string() + ".tmp";
    const std::vector<std::byte> sentinel{std::byte{0x54}, std::byte{0x4D}, std::byte{0x50}};
    write_binary_file(collision, sentinel);
    libbsa::ba2_dx10_writer_options options;
    options.overwrite_existing = true;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
    REQUIRE(
        writer
            .add_file(source_case.at("archive_path").get<std::string>(),
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());

    auto written = writer.write_to(output.string());

    REQUIRE(written.has_value());
    REQUIRE(std::filesystem::exists(collision));
    CHECK(read_binary_file(collision) == sentinel);
}

TEST_CASE(
    "BA2 DX10 writer rejects non-regular overwrite targets without "
    "replacing them",
    "[unit][ba2_dx10_writer][publish][overwrite]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto directory = writer_test_dir() / "dx10-non-regular-overwrite.ba2";
    std::error_code fs_error;
    std::filesystem::remove_all(directory, fs_error);
    REQUIRE(std::filesystem::create_directory(directory));
    libbsa::ba2_dx10_writer_options options;
    options.overwrite_existing = true;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
    REQUIRE(
        writer
            .add_file(source_case.at("archive_path").get<std::string>(),
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());

    auto written = writer.write_to(directory.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(std::filesystem::is_directory(directory));
}

TEST_CASE(
    "BA2 DX10 writer overwrites existing archives when "
    "overwrite_existing is true",
    "[unit][ba2_dx10_writer][publish][overwrite]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& source_case = valid_source_case(manifest, "bc1_unorm");
    const auto output = unique_output_path("dx10-overwrite-existing");
    const std::vector<std::byte> sentinel{std::byte{0x4F}, std::byte{0x4C}, std::byte{0x44}};
    write_binary_file(output, sentinel);
    libbsa::ba2_dx10_writer_options options;
    options.overwrite_existing = true;
    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
    REQUIRE(
        writer
            .add_file(source_case.at("archive_path").get<std::string>(),
                      (generated_source_dir() / source_case.at("file").get<std::string>()).string())
            .has_value());

    auto written = writer.write_to(output.string());

    REQUIRE(written.has_value());
    CHECK(read_binary_file(output) != sentinel);
    auto opened = libbsa::archive_reader::open(output.string());
    REQUIRE(opened.has_value());
    auto extracted =
        opened.value().extract_bytes(source_case.at("archive_path").get<std::string>());
    REQUIRE(extracted.has_value());
    const auto source = libbsa::texture::analyze_dds_source(
        read_binary_file(generated_source_dir() / source_case.at("file").get<std::string>()));
    REQUIRE(source.has_value());
    require_extracted_matches_source(extracted.value(), source.value());
}

TEST_CASE(
    "BA2 DX10 writer preserves move-assignment snapshot ownership and prior entries after "
    "rejected add_file",
    "[unit][ba2_dx10_writer][bounded_memory_policy]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& valid_case = valid_source_case(manifest, "bc1_unorm");
    const auto valid_bytes =
        read_binary_file(generated_source_dir() / valid_case.at("file").get<std::string>());
    const auto valid_source = libbsa::texture::analyze_dds_source(valid_bytes);
    REQUIRE(valid_source.has_value());
    const auto valid_dds_path =
        (generated_source_dir() / valid_case.at("file").get<std::string>()).string();
    const auto& starfield_only = valid_source_case(manifest, "bc7_unorm_srgb");
    const auto starfield_only_path =
        (generated_source_dir() / starfield_only.at("file").get<std::string>()).string();

    SECTION(
        "move assignment onto a non-empty writer removes the replaced snapshot directory and "
        "self-move stays intact") {
        const auto before = snapshot_directories();
        libbsa::ba2_dx10_writer source_writer{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(source_writer.add_file("textures/ownership/kept.dds", valid_dds_path).has_value());
        const auto source_dirs = new_snapshot_directories_since(before);
        REQUIRE(source_dirs.size() == 1U);
        const auto source_dir = *source_dirs.begin();

        const auto after_source = snapshot_directories();
        libbsa::ba2_dx10_writer replacement{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(
            replacement.add_file("textures/ownership/replaced.dds", valid_dds_path).has_value());
        const auto replaced_dirs = new_snapshot_directories_since(after_source);
        REQUIRE(replaced_dirs.size() == 1U);
        const auto replaced_dir = *replaced_dirs.begin();
        REQUIRE(replaced_dir != source_dir);
        REQUIRE(std::filesystem::exists(replaced_dir));

        // Move assignment must clean up the target's previously owned snapshot directory.
        replacement = std::move(source_writer);
        CHECK_FALSE(std::filesystem::exists(replaced_dir));
        remove_snapshot_directory_if_owned(replaced_dir);
        CHECK(std::filesystem::exists(source_dir));

        // Self-move must leave the owned directory and staged entry intact.
        auto* self_ptr = &replacement;
        replacement = std::move(*self_ptr);
        CHECK(std::filesystem::exists(source_dir));

        const auto output_path = unique_output_path("dx10-move-assignment-ownership");
        REQUIRE(replacement.write_to(output_path.string()).has_value());
        require_snapshot_directories_removed(source_dirs);

        auto opened = libbsa::archive_reader::open(output_path.string());
        REQUIRE(opened.has_value());
        auto has_kept = opened.value().contains("textures/ownership/kept.dds");
        REQUIRE(has_kept.has_value());
        CHECK(has_kept.value());
        auto has_replaced = opened.value().contains("textures/ownership/replaced.dds");
        REQUIRE(has_replaced.has_value());
        CHECK_FALSE(has_replaced.value());
        auto extracted = opened.value().extract_bytes("textures/ownership/kept.dds");
        REQUIRE(extracted.has_value());
        require_extracted_matches_source(extracted.value(), valid_source.value());
        std::filesystem::remove(output_path);
    }

    SECTION("rejected Fallout 4 texture format leaves previously staged entries writable") {
        const auto before = snapshot_directories();
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(writer.add_file("textures/ownership/first.dds", valid_dds_path).has_value());
        const auto created = new_snapshot_directories_since(before);
        REQUIRE(created.size() == 1U);

        auto unsupported =
            writer.add_file("textures/ownership/rejected-srgb.dds", starfield_only_path);
        REQUIRE_FALSE(unsupported.has_value());
        CHECK(unsupported.error().code == libbsa::error_code::format_error);

        const auto output_path = unique_output_path("dx10-rejected-second-add");
        REQUIRE(writer.write_to(output_path.string()).has_value());
        require_snapshot_directories_removed(created);

        auto opened = libbsa::archive_reader::open(output_path.string());
        REQUIRE(opened.has_value());
        auto entries = opened.value().entries();
        REQUIRE(entries.has_value());
        REQUIRE(entries.value().size() == 1U);
        auto extracted = opened.value().extract_bytes("textures/ownership/first.dds");
        REQUIRE(extracted.has_value());
        require_extracted_matches_source(extracted.value(), valid_source.value());
        auto has_rejected = opened.value().contains("textures/ownership/rejected-srgb.dds");
        REQUIRE(has_rejected.has_value());
        CHECK_FALSE(has_rejected.value());
        std::filesystem::remove(output_path);
    }
}

TEST_CASE(
    "BA2 DX10 writer defers snapshot directory reservation until add_file validation succeeds",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto temp_root = libbsa::tests::private_temp_root();
    const auto before = snapshot_directories();
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& valid_case = valid_source_case(manifest, "bc1_unorm");
    const auto valid_dds_path =
        (generated_source_dir() / valid_case.at("file").get<std::string>()).string();
    const auto& starfield_only = valid_source_case(manifest, "bc7_unorm_srgb");
    const auto starfield_only_path =
        (generated_source_dir() / starfield_only.at("file").get<std::string>()).string();
    const auto malformed_dds_path =
        (generated_source_dir() / "ba2_dx10_malformed_truncated.dds").string();
    const auto missing_dds_path =
        (writer_test_dir() / "does-not-exist-deferred-reservation.dds").string();
    std::filesystem::remove(missing_dds_path);

    // Point TMP/TEMP beneath an existing regular file so any attempt to locate or
    // reserve a snapshot directory during validation fails immediately with io_error.
    const auto blocking_file = writer_test_dir() / "dx10-deferred-blocking-file.tmp";
    write_binary_file(blocking_file, bytes_from_text("block"));
    const auto uncreatable_temp_root = blocking_file / "uncreatable-temp-root";

    libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};

    {
        scoped_temp_redirect redirect{uncreatable_temp_root};

        auto empty_host_path = writer.add_file("textures/empty-host.dds", "");
        REQUIRE_FALSE(empty_host_path.has_value());
        CHECK(empty_host_path.error().code == libbsa::error_code::invalid_argument);
        CHECK(empty_host_path.error().message == "BA2 DX10 DDS source host path must not be empty");

        auto invalid_archive_path = writer.add_file("", valid_dds_path);
        REQUIRE_FALSE(invalid_archive_path.has_value());
        CHECK(invalid_archive_path.error().code == libbsa::error_code::invalid_argument);
        CHECK(invalid_archive_path.error().message == "invalid archive virtual path");

        auto missing_source = writer.add_file("textures/missing.dds", missing_dds_path);
        REQUIRE_FALSE(missing_source.has_value());
        CHECK(missing_source.error().code == libbsa::error_code::io_error);
        CHECK(missing_source.error().message == "BA2 DX10 writer failed to open DDS source");

        auto malformed_dds = writer.add_file("textures/malformed.dds", malformed_dds_path);
        REQUIRE_FALSE(malformed_dds.has_value());
        CHECK(malformed_dds.error().code == libbsa::error_code::format_error);

        auto rejected_format = writer.add_file("textures/rejected-srgb.dds", starfield_only_path);
        REQUIRE_FALSE(rejected_format.has_value());
        CHECK(rejected_format.error().code == libbsa::error_code::format_error);

        // Confirm the uncreatable temp root genuinely rejects reservation once validation passes.
        auto blocked_reservation =
            writer.add_file("textures/blocked-reservation.dds", valid_dds_path);
        REQUIRE_FALSE(blocked_reservation.has_value());
        CHECK(blocked_reservation.error().code == libbsa::error_code::io_error);
        CHECK(blocked_reservation.error().message ==
              "BA2 DX10 writer failed to locate snapshot temp root");
    }

    CHECK(snapshot_directories() == before);

    // Once TMP/TEMP points at a valid root again, a valid call reserves the directory and succeeds.
    REQUIRE(writer.add_file("textures/valid.dds", valid_dds_path).has_value());
    const auto created = new_snapshot_directories_since(before);
    REQUIRE(created.size() == 1U);
    const auto snapshot_dir = *created.begin();
    CHECK(std::filesystem::equivalent(snapshot_dir.parent_path(), temp_root));
    CHECK(std::filesystem::exists(snapshot_dir));

    const auto output_path = unique_output_path("dx10-deferred-reservation");
    REQUIRE(writer.write_to(output_path.string()).has_value());
    require_snapshot_directories_removed(created);
    CHECK(snapshot_directories() == before);

    auto opened = libbsa::archive_reader::open(output_path.string());
    REQUIRE(opened.has_value());
    auto extracted = opened.value().extract_bytes("textures/valid.dds");
    REQUIRE(extracted.has_value());
    const auto valid_source = libbsa::texture::analyze_dds_source(
        read_binary_file(generated_source_dir() / valid_case.at("file").get<std::string>()));
    REQUIRE(valid_source.has_value());
    require_extracted_matches_source(extracted.value(), valid_source.value());
    std::filesystem::remove(output_path);
}

TEST_CASE(
    "BA2 DX10 writer rolls back partial snapshot files and newly reserved directories on failed "
    "staging",
    "[unit][ba2_dx10_writer][bounded_memory_policy][cleanup]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& single_case = valid_source_case(manifest, "bc1_unorm");
    const auto single_dds_path =
        (generated_source_dir() / single_case.at("file").get<std::string>()).string();
    const auto& multi_case = valid_source_case(manifest, "multi_mip_bc7_unorm");
    const auto multi_dds_path =
        (generated_source_dir() / multi_case.at("file").get<std::string>()).string();

    SECTION("second-call mid-entry failure removes partial files and avoids later collisions") {
        const auto before = snapshot_directories();
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(writer.add_file("textures/first.dds", single_dds_path).has_value());
        const auto created = new_snapshot_directories_since(before);
        REQUIRE(created.size() == 1U);

        const auto snapshot_dir = *created.begin();
        const auto first_snapshot_path = snapshot_dir / "entry-0-subresource-0.bin";
        REQUIRE(std::filesystem::exists(first_snapshot_path));
        const auto first_snapshot_bytes = read_binary_file(first_snapshot_path);

        // Block subresource 2 of entry 1 with a non-empty directory so subresources
        // 0 and 1 are written first and then must be rolled back on failure.
        const auto obstacle_dir = snapshot_dir / "entry-1-subresource-2.bin";
        std::filesystem::create_directories(obstacle_dir);
        write_binary_file(obstacle_dir / "keep.txt", bytes_from_text("block"));

        auto failed = writer.add_file("textures/second-fails.dds", multi_dds_path);
        REQUIRE_FALSE(failed.has_value());
        CHECK(failed.error().code == libbsa::error_code::io_error);

        CHECK_FALSE(std::filesystem::exists(snapshot_dir / "entry-1-subresource-0.bin"));
        CHECK_FALSE(std::filesystem::exists(snapshot_dir / "entry-1-subresource-1.bin"));
        CHECK(std::filesystem::exists(first_snapshot_path));
        CHECK(read_binary_file(first_snapshot_path) == first_snapshot_bytes);

        // Even with the failed call's obstacle left in place, a later staging call
        // must advance to a fresh entry index and succeed without colliding.
        auto recovered = writer.add_file("textures/third-succeeds.dds", multi_dds_path);
        REQUIRE(recovered.has_value());
        for (std::size_t index = 0; index < 5U; ++index) {
            CHECK(std::filesystem::exists(
                snapshot_dir / ("entry-2-subresource-" + std::to_string(index) + ".bin")));
        }

        const auto output_path = unique_output_path("dx10-staging-rollback-recovery");
        REQUIRE(writer.write_to(output_path.string()).has_value());
        require_snapshot_directories_removed(created);

        auto opened = libbsa::archive_reader::open(output_path.string());
        REQUIRE(opened.has_value());
        auto has_failed = opened.value().contains("textures/second-fails.dds");
        REQUIRE(has_failed.has_value());
        CHECK_FALSE(has_failed.value());

        const auto single_source = libbsa::texture::analyze_dds_source(
            read_binary_file(generated_source_dir() / single_case.at("file").get<std::string>()));
        REQUIRE(single_source.has_value());
        auto extracted_first = opened.value().extract_bytes("textures/first.dds");
        REQUIRE(extracted_first.has_value());
        require_extracted_matches_source(extracted_first.value(), single_source.value());

        const auto multi_source = libbsa::texture::analyze_dds_source(
            read_binary_file(generated_source_dir() / multi_case.at("file").get<std::string>()));
        REQUIRE(multi_source.has_value());
        auto extracted_third = opened.value().extract_bytes("textures/third-succeeds.dds");
        REQUIRE(extracted_third.has_value());
        require_extracted_matches_source(extracted_third.value(), multi_source.value());
        std::filesystem::remove(output_path);
    }

    SECTION("first-call snapshot write failure removes the newly reserved directory") {
        const auto restricted_root = writer_test_dir() / "dx10-rollback-restricted-root";
        std::error_code fs_error;
        std::filesystem::remove_all(restricted_root, fs_error);
        std::filesystem::create_directories(restricted_root);

        struct root_cleanup_guard {
            std::filesystem::path root;
            ~root_cleanup_guard() {
                std::error_code cleanup_error;
                std::filesystem::remove_all(root, cleanup_error);
            }
        } cleanup{restricted_root};

        deny_inherited_file_creation(restricted_root);
        scoped_temp_redirect redirect{restricted_root};

        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
        auto failed = writer.add_file("textures/first-fails.dds", single_dds_path);
        REQUIRE_FALSE(failed.has_value());
        CHECK(failed.error().code == libbsa::error_code::io_error);
        CHECK(failed.error().message == "BA2 DX10 writer failed to create snapshot temp file");
        CHECK(snapshot_directories_under(restricted_root).empty());
    }
}

TEST_CASE(
    "BA2 DX10 writer splits multi-mip textures by max_decoded_chunk_bytes and rejects undersized "
    "caps",
    "[unit][ba2_dx10_writer][structural]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& multi_case = valid_source_case(manifest, "multi_mip_bc7_unorm");
    const auto multi_dds_path =
        (generated_source_dir() / multi_case.at("file").get<std::string>()).string();
    const auto multi_source = libbsa::texture::analyze_dds_source(
        read_binary_file(generated_source_dir() / multi_case.at("file").get<std::string>()));
    REQUIRE(multi_source.has_value());

    // 128x128 BC7_UNORM with 5 mips has mip byte sizes 16384, 4096, 1024, 256, 64.
    SECTION("positive cap groups contiguous mips within the decoded byte limit and round-trips") {
        libbsa::ba2_dx10_writer_options options;
        options.max_decoded_chunk_bytes = 16384U;
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
        REQUIRE(writer.add_file("textures/capped/multi.dds", multi_dds_path).has_value());

        const auto output_path = unique_output_path("dx10-capped-chunks");
        REQUIRE(writer.write_to(output_path.string()).has_value());

        auto opened = libbsa::archive_reader::open(output_path.string());
        REQUIRE(opened.has_value());
        const auto chunks = texture_chunks_for(opened.value(), "textures/capped/multi.dds");
        REQUIRE(chunks.size() == 2U);
        CHECK(chunks[0].start_mip == 0U);
        CHECK(chunks[0].end_mip == 0U);
        CHECK(chunks[0].raw_size == 16384U);
        CHECK(chunks[1].start_mip == 1U);
        CHECK(chunks[1].end_mip == 4U);
        CHECK(chunks[1].raw_size == 5440U);

        auto extracted = opened.value().extract_bytes("textures/capped/multi.dds");
        REQUIRE(extracted.has_value());
        require_extracted_matches_source(extracted.value(), multi_source.value());
        std::filesystem::remove(output_path);
    }

    SECTION("cap smaller than mip 0 fails closed and preserves existing destination") {
        const auto output_path = unique_output_path("dx10-undersized-cap");
        const auto sentinel = bytes_from_text("existing BA2 DX10 sentinel");
        write_binary_file(output_path, sentinel);

        libbsa::ba2_dx10_writer_options options;
        options.overwrite_existing = true;
        options.max_decoded_chunk_bytes = 16383U;
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
        REQUIRE(writer.add_file("textures/capped/too-small.dds", multi_dds_path).has_value());

        auto written = writer.write_to(output_path.string());
        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::format_error);
        CHECK(written.error().message == "DDS layout max_decoded_chunk_bytes cannot fit one mip");
        CHECK(read_binary_file(output_path) == sentinel);
        std::filesystem::remove(output_path);
    }
}

TEST_CASE(
    "BA2 DX10 writer emits exact physical layout across v1, v2, and v3 and shares by canonical "
    "first occurrence",
    "[unit][ba2_dx10_writer][physical-layout][payload_placement]") {
    constexpr std::size_t ba2_dx10_record_bytes = 24U;
    constexpr std::size_t ba2_dx10_chunk_header_bytes = 24U;

    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& shared_case = valid_source_case(manifest, "bc1_unorm");
    const auto shared_dds_path =
        (generated_source_dir() / shared_case.at("file").get<std::string>()).string();
    const auto shared_source = libbsa::texture::analyze_dds_source(
        read_binary_file(generated_source_dir() / shared_case.at("file").get<std::string>()));
    REQUIRE(shared_source.has_value());

    const auto& unique_case = valid_source_case(manifest, "bc3_unorm");
    const auto unique_dds_path =
        (generated_source_dir() / unique_case.at("file").get<std::string>()).string();
    const auto unique_source = libbsa::texture::analyze_dds_source(
        read_binary_file(generated_source_dir() / unique_case.at("file").get<std::string>()));
    REQUIRE(unique_source.has_value());

    struct target_header_case {
        libbsa::ba2_dx10_target target;
        std::uint32_t expected_version;
        std::size_t expected_header_size;
        std::string_view label;
    };
    constexpr auto targets = std::to_array<target_header_case>({
        {libbsa::ba2_dx10_target::fallout4, 1U, 24U, "fo4-v1"},
        {libbsa::ba2_dx10_target::starfield_v2, 2U, 32U, "sf-v2"},
        {libbsa::ba2_dx10_target::starfield_v3, 3U, 36U, "sf-v3"},
    });

    // Reference DX10 order is header -> records -> payloads -> names, so the
    // payload area starts right after the record table and FileTableOffset lands
    // past the last unique payload.
    SECTION("non-sharing places every chunk consecutively past header and record table") {
        for (const auto& target_case : targets) {
            INFO("target: " << target_case.label);
            libbsa::ba2_dx10_writer_options options;
            options.deduplicate_payloads = false;
            libbsa::ba2_dx10_writer writer{target_case.target, options};
            REQUIRE(writer.add_file("textures/layout/z.dds", shared_dds_path).has_value());
            REQUIRE(writer.add_file("textures/layout/a.dds", shared_dds_path).has_value());

            const auto output_path = unique_output_path(std::string{"dx10-physical-distinct-"} +
                                                        std::string{target_case.label});
            REQUIRE(writer.write_to(output_path.string()).has_value());

            const auto layout = read_ba2_dx10_physical_layout(output_path);
            CHECK(layout.version == target_case.expected_version);
            CHECK(layout.header_size == target_case.expected_header_size);
            REQUIRE(layout.records.size() == 2U);
            REQUIRE(layout.names ==
                    std::vector<std::string>{"textures/layout/a.dds", "textures/layout/z.dds"});
            REQUIRE(layout.records[0].chunks.size() == 1U);
            REQUIRE(layout.records[1].chunks.size() == 1U);

            const auto expected_base =
                static_cast<std::uint64_t>(target_case.expected_header_size) +
                (2U * ba2_dx10_record_bytes) + (2U * ba2_dx10_chunk_header_bytes);
            const auto& first_chunk = layout.records[0].chunks[0];
            const auto& second_chunk = layout.records[1].chunks[0];
            CHECK(first_chunk.payload_offset == expected_base);
            CHECK(second_chunk.payload_offset == expected_base + first_chunk.packed_size);
            CHECK(layout.file_table_offset ==
                  expected_base + first_chunk.packed_size + second_chunk.packed_size);

            std::filesystem::remove(output_path);
        }
    }

    SECTION("enabled sharing selects canonical first occurrence regardless of add order") {
        for (const auto& target_case : targets) {
            INFO("target: " << target_case.label);
            libbsa::ba2_dx10_writer_options options;
            options.deduplicate_payloads = true;
            libbsa::ba2_dx10_writer writer{target_case.target, options};
            // Add unique z first and shared b before shared a so canonical order
            // (a, b, z) differs from add order.
            REQUIRE(writer.add_file("textures/layout/z_unique.dds", unique_dds_path).has_value());
            REQUIRE(writer.add_file("textures/layout/b_shared.dds", shared_dds_path).has_value());
            REQUIRE(writer.add_file("textures/layout/a_shared.dds", shared_dds_path).has_value());

            const auto output_path = unique_output_path(std::string{"dx10-physical-shared-"} +
                                                        std::string{target_case.label});
            REQUIRE(writer.write_to(output_path.string()).has_value());

            const auto layout = read_ba2_dx10_physical_layout(output_path);
            CHECK(layout.version == target_case.expected_version);
            CHECK(layout.header_size == target_case.expected_header_size);
            REQUIRE(layout.records.size() == 3U);
            REQUIRE(layout.names == std::vector<std::string>{"textures/layout/a_shared.dds",
                                                             "textures/layout/b_shared.dds",
                                                             "textures/layout/z_unique.dds"});
            REQUIRE(layout.records[0].chunks.size() == 1U);
            REQUIRE(layout.records[1].chunks.size() == 1U);
            REQUIRE(layout.records[2].chunks.size() == 1U);

            const auto expected_base =
                static_cast<std::uint64_t>(target_case.expected_header_size) +
                (3U * ba2_dx10_record_bytes) + (3U * ba2_dx10_chunk_header_bytes);
            const auto& a_chunk = layout.records[0].chunks[0];
            const auto& b_chunk = layout.records[1].chunks[0];
            const auto& z_chunk = layout.records[2].chunks[0];
            CHECK(a_chunk.payload_offset == expected_base);
            CHECK(b_chunk.payload_offset == expected_base);
            CHECK(z_chunk.payload_offset == expected_base + a_chunk.packed_size);
            CHECK(layout.file_table_offset ==
                  expected_base + a_chunk.packed_size + z_chunk.packed_size);

            auto opened = libbsa::archive_reader::open(output_path.string());
            REQUIRE(opened.has_value());
            auto extracted_a = opened.value().extract_bytes("textures/layout/a_shared.dds");
            REQUIRE(extracted_a.has_value());
            require_extracted_matches_source(extracted_a.value(), shared_source.value());
            auto extracted_b = opened.value().extract_bytes("textures/layout/b_shared.dds");
            REQUIRE(extracted_b.has_value());
            require_extracted_matches_source(extracted_b.value(), shared_source.value());
            auto extracted_z = opened.value().extract_bytes("textures/layout/z_unique.dds");
            REQUIRE(extracted_z.has_value());
            require_extracted_matches_source(extracted_z.value(), unique_source.value());
            std::filesystem::remove(output_path);
        }
    }
}

TEST_CASE("BA2 DX10 writer rejects reachable texture chunk count and filename-table length limits",
          "[unit][ba2_dx10_writer][validation]") {
    const auto manifest =
        read_json_file(generated_source_dir() / "ba2_dx10_writer_sources_manifest.json");
    const auto& valid_case = valid_source_case(manifest, "bc1_unorm");
    const auto valid_dds_path =
        (generated_source_dir() / valid_case.at("file").get<std::string>()).string();

    SECTION("chunk count exceeding UInt8 fails closed and preserves existing destination") {
        const auto dds_path = writer_test_dir() / "dx10-256-slice-bc1.dds";
        write_binary_file(dds_path, build_synthetic_256_slice_bc1_dds());

        const auto output_path = unique_output_path("dx10-too-many-chunks");
        const auto sentinel = bytes_from_text("existing BA2 DX10 sentinel");
        write_binary_file(output_path, sentinel);

        const auto before = snapshot_directories();
        libbsa::ba2_dx10_writer_options options;
        options.overwrite_existing = true;
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4, options};
        REQUIRE(writer.add_file("textures/too-many-chunks.dds", dds_path.string()).has_value());
        const auto created = new_snapshot_directories_since(before);
        REQUIRE(created.size() == 1U);

        auto written = writer.write_to(output_path.string());
        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::format_error);
        CHECK(written.error().message == "BA2 DX10 chunk count exceeds UInt8 range");
        CHECK(read_binary_file(output_path) == sentinel);
        require_snapshot_directories_removed(created);
        std::filesystem::remove(output_path);
        std::filesystem::remove(dds_path);
    }

    SECTION(
        "archive path exceeding UInt16 fails before Finalization Workspace reservation and DDS "
        "compression") {
        const std::string overlong_path = "textures/" + std::string(65523U, 'a') + ".dds";
        REQUIRE(overlong_path.size() ==
                static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()) + 1U);

        // Existing destination with overwrite_existing == false plus a removed
        // snapshot file proves write-time entry validation rejects the overlong
        // path before publish_writer_output checks the destination, reserves a
        // Finalization Workspace, or reads snapshots for DDS compression.
        const auto existing_output = unique_output_path("dx10-overlong-path-existing");
        const auto sentinel = bytes_from_text("existing BA2 DX10 sentinel");
        write_binary_file(existing_output, sentinel);

        const auto before_existing = snapshot_directories();
        libbsa::ba2_dx10_writer writer{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(writer.add_file(overlong_path, valid_dds_path).has_value());
        const auto created_existing = new_snapshot_directories_since(before_existing);
        REQUIRE(created_existing.size() == 1U);
        std::filesystem::remove(first_snapshot_file(created_existing));

        auto written_existing = writer.write_to(existing_output.string());
        REQUIRE_FALSE(written_existing.has_value());
        CHECK(written_existing.error().code == libbsa::error_code::format_error);
        CHECK(written_existing.error().message ==
              "BA2 DX10 filename-table entry length exceeds UInt16 range");
        CHECK(read_binary_file(existing_output) == sentinel);
        require_snapshot_directories_removed(created_existing);
        auto consumed_add = writer.add_file("textures/after-overlong.dds", valid_dds_path);
        REQUIRE_FALSE(consumed_add.has_value());
        CHECK(consumed_add.error().code == libbsa::error_code::invalid_argument);
        std::filesystem::remove(existing_output);

        // Repeat against a fresh destination with the snapshot removed to prove
        // rejection still precedes DDS snapshot reading and compression.
        const auto fresh_output = unique_output_path("dx10-overlong-path-fresh");
        const auto before_fresh = snapshot_directories();
        libbsa::ba2_dx10_writer fresh_writer{libbsa::ba2_dx10_target::fallout4};
        REQUIRE(fresh_writer.add_file(overlong_path, valid_dds_path).has_value());
        const auto created_fresh = new_snapshot_directories_since(before_fresh);
        REQUIRE(created_fresh.size() == 1U);
        std::filesystem::remove(first_snapshot_file(created_fresh));

        auto written_fresh = fresh_writer.write_to(fresh_output.string());
        REQUIRE_FALSE(written_fresh.has_value());
        CHECK(written_fresh.error().code == libbsa::error_code::format_error);
        CHECK(written_fresh.error().message ==
              "BA2 DX10 filename-table entry length exceeds UInt16 range");
        CHECK_FALSE(std::filesystem::exists(fresh_output));
        require_snapshot_directories_removed(created_fresh);
    }
}

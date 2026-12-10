#include <catch2/catch_test_macros.hpp>

#include <libbsa/libbsa.hpp>

#include <detail/bethesda_hash.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr auto non_ascii_path_token_wide = L"libbsa-Angstrom-日本語";

class native_handle_guard final {
   public:
    explicit native_handle_guard(HANDLE handle) noexcept : handle_{handle} {}
    ~native_handle_guard() noexcept { reset(); }

    native_handle_guard(const native_handle_guard&) = delete;
    native_handle_guard& operator=(const native_handle_guard&) = delete;

    [[nodiscard]] bool valid() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

    void reset() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

   private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
};

std::filesystem::path writer_test_dir() {
    auto path = std::filesystem::temp_directory_path() / "libbsa_tes4_bsa_writer_tests";
    std::filesystem::create_directories(path);
    return path;
}

std::filesystem::path generated_source_dir() {
    return std::filesystem::path{LIBBSA_SOURCE_DIR} / "tests" / "fixtures" / "generated" / "source";
}

std::filesystem::path output_path(std::string name) { return writer_test_dir() / std::move(name); }

std::filesystem::path non_ascii_output_path(std::string_view name) {
    auto path = writer_test_dir() / std::filesystem::path{std::wstring{non_ascii_path_token_wide}} /
                "outputs";
    std::filesystem::create_directories(path);
    return path / std::string{name};
}

std::filesystem::path non_ascii_source_dir(std::string_view name) {
    auto path = writer_test_dir() / std::filesystem::path{std::wstring{non_ascii_path_token_wide}} /
                std::string{name};
    std::filesystem::create_directories(path);
    return path;
}

std::string utf8_string_from_path(const std::filesystem::path& path) {
    // The public writer API takes UTF-8 host text, so the regression must avoid
    // ACP-dependent narrow conversions.
    const auto utf8 = path.u8string();
    return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
}

void write_binary_file(const std::filesystem::path& path, std::vector<std::byte> bytes) {
    std::ofstream output{path, std::ios::binary | std::ios::trunc};
    REQUIRE(output.good());
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& path) {
    std::ifstream input{path, std::ios::binary};
    REQUIRE(input.good());

    std::vector<std::byte> bytes;
    for (char ch = 0; input.get(ch);) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

std::vector<std::byte> read_generated_dds(std::string_view file_name) {
    return read_binary_file(generated_source_dir() / std::string{file_name});
}

/// Reuses a same-layout DXT10 fixture to cover BSA-compatible formats that the
/// BA2 source fixture generator intentionally does not emit.
std::vector<std::byte> read_generated_dds_as_format(std::string_view file_name,
                                                    std::uint32_t dxgi_format) {
    auto bytes = read_generated_dds(file_name);
    constexpr std::size_t dxt10_format_offset = 128U;
    REQUIRE(dxt10_format_offset + sizeof(dxgi_format) <= bytes.size());
    for (std::size_t byte_index = 0U; byte_index < sizeof(dxgi_format); ++byte_index) {
        bytes[dxt10_format_offset + byte_index] =
            static_cast<std::byte>((dxgi_format >> (byte_index * 8U)) & 0xFFU);
    }
    return bytes;
}

std::uint32_t read_u32_le_at(const std::vector<std::byte>& bytes, std::size_t offset) {
    REQUIRE(offset + 4U <= bytes.size());
    return static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset + 1U])) << 8U) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset + 2U])) << 16U) |
           (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[offset + 3U])) << 24U);
}

std::uint64_t read_u64_le_at(const std::vector<std::byte>& bytes, std::size_t offset) {
    REQUIRE(offset + 8U <= bytes.size());
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < 8U; ++index) {
        value |= static_cast<std::uint64_t>(std::to_integer<unsigned char>(bytes[offset + index]))
                 << (index * 8U);
    }
    return value;
}

std::vector<std::uint64_t> sorted_hashes(std::vector<std::string_view> names) {
    std::vector<std::uint64_t> hashes;
    hashes.reserve(names.size());
    for (const auto name : names) {
        hashes.push_back(libbsa::detail::hash_tes4(name));
    }
    std::sort(hashes.begin(), hashes.end());
    return hashes;
}

void append_u32_le(std::vector<std::byte>& bytes, std::uint32_t value) {
    for (std::size_t index = 0; index < 4U; ++index) {
        bytes.push_back(static_cast<std::byte>((value >> (index * 8U)) & 0xFFU));
    }
}

void append_u64_le(std::vector<std::byte>& bytes, std::uint64_t value) {
    for (std::size_t index = 0; index < 8U; ++index) {
        bytes.push_back(static_cast<std::byte>((value >> (index * 8U)) & 0xFFU));
    }
}

std::vector<std::string> sort_names_by_tes4_hash(std::vector<std::string> names) {
    std::sort(names.begin(), names.end(), [](const std::string& lhs, const std::string& rhs) {
        return libbsa::detail::hash_tes4(lhs) < libbsa::detail::hash_tes4(rhs);
    });
    for (std::size_t index = 1U; index < names.size(); ++index) {
        REQUIRE(libbsa::detail::hash_tes4(names[index - 1U]) <
                libbsa::detail::hash_tes4(names[index]));
    }
    return names;
}

class collecting_sink final : public libbsa::payload_sink {
   public:
    libbsa::result<std::size_t> write(std::span<const std::byte> bytes) override {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
        return bytes.size();
    }

    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return bytes_; }

   private:
    std::vector<std::byte> bytes_;
};

std::vector<std::byte> sample_bytes() {
    return {std::byte{0x42}, std::byte{0x53}, std::byte{0x41}, std::byte{0x21}};
}

std::vector<std::byte> bytes_from_text(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char ch : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

std::uint32_t expected_version(libbsa::tes4_bsa_target target) {
    switch (target) {
        case libbsa::tes4_bsa_target::oblivion:
            return 103;
        case libbsa::tes4_bsa_target::fallout3:
            return 104;
        case libbsa::tes4_bsa_target::skyrim_se:
            return 105;
    }
    return 0;
}

libbsa::entry_compression expected_target_default_compression(libbsa::tes4_bsa_target target) {
    switch (target) {
        case libbsa::tes4_bsa_target::oblivion:
        case libbsa::tes4_bsa_target::fallout3:
            return libbsa::entry_compression::deflate;
        case libbsa::tes4_bsa_target::skyrim_se:
            return libbsa::entry_compression::lz4_frame;
    }
    return libbsa::entry_compression::none;
}

libbsa::entry_compression compressed_entry_method(libbsa::tes4_bsa_target target) {
    switch (target) {
        case libbsa::tes4_bsa_target::oblivion:
        case libbsa::tes4_bsa_target::fallout3:
            return libbsa::entry_compression::deflate;
        case libbsa::tes4_bsa_target::skyrim_se:
            return libbsa::entry_compression::lz4_frame;
    }
    return libbsa::entry_compression::none;
}

std::string target_name(libbsa::tes4_bsa_target target) {
    switch (target) {
        case libbsa::tes4_bsa_target::oblivion:
            return "oblivion";
        case libbsa::tes4_bsa_target::fallout3:
            return "fallout3";
        case libbsa::tes4_bsa_target::skyrim_se:
            return "skyrim-se";
    }
    return "unknown";
}

libbsa::entry_metadata require_entry(const libbsa::archive_reader& reader, std::string_view path) {
    auto found = reader.find(path);
    REQUIRE(found.has_value());
    REQUIRE(found.value().has_value());
    return *found.value();
}

void require_extracted_bytes(const libbsa::archive_reader& reader, std::string_view path,
                             const std::vector<std::byte>& expected) {
    auto extracted = reader.extract_bytes(path);
    REQUIRE(extracted.has_value());
    CHECK(extracted.value() == expected);
}

}  // namespace

TEST_CASE("TES4 BSA writer raw output reopens for every target profile",
          "[unit][tes4_bsa_writer]") {
    constexpr std::uint32_t include_directory_names = 0x0001U;
    constexpr std::uint32_t include_file_names = 0x0002U;
    constexpr std::uint32_t archive_compress_by_default = 0x0004U;
    constexpr std::uint32_t archive_embed_names = 0x0100U;
    const std::array targets{libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
                             libbsa::tes4_bsa_target::skyrim_se};

    for (const auto target : targets) {
        const auto root = writer_test_dir() / target_name(target);
        std::filesystem::create_directories(root / "sources");
        const auto non_ascii_sources = non_ascii_source_dir(target_name(target));
        const auto output = root / "raw-round-trip.bsa";
        std::filesystem::remove(output);

        const std::vector<std::pair<std::string, std::vector<std::byte>>> expected_entries{
            {"Meshes/Upper/Model.NIF", bytes_from_text("NIF model payload")},
            {"textures/lower/diffuse.dds", bytes_from_text("DDS texture payload")},
            {"Scripts/Quest/Stage.PEX", bytes_from_text("PEX script payload")},
            {"Interface/Menu.XML", bytes_from_text("XML menu payload")},
            {"Empty/Zero.txt", {}}};

        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        libbsa::tes4_bsa_writer writer{target, options};

        const auto model_source = non_ascii_sources / "model.nif";
        const auto diffuse_source = non_ascii_sources / "diffuse.dds";
        write_binary_file(model_source, expected_entries[0].second);
        write_binary_file(diffuse_source, expected_entries[1].second);

        REQUIRE(writer.add_file(expected_entries[0].first, utf8_string_from_path(model_source))
                    .has_value());
        REQUIRE(writer.add_file(expected_entries[1].first, utf8_string_from_path(diffuse_source))
                    .has_value());
        REQUIRE(
            writer.add_bytes(expected_entries[2].first, expected_entries[2].second).has_value());
        REQUIRE(
            writer.add_bytes(expected_entries[3].first, expected_entries[3].second).has_value());
        REQUIRE(
            writer.add_bytes(expected_entries[4].first, expected_entries[4].second).has_value());

        auto copied = bytes_from_text("copied before caller mutation");
        const auto original_copy = copied;
        REQUIRE(writer.add_bytes("Meshes/Copy.nif", copied).has_value());
        copied.assign({std::byte{0x00}, std::byte{0x01}});
        copied.clear();

        auto written = writer.write_to(output.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(output.string());
        REQUIRE(opened.has_value());

        auto metadata = opened.value().metadata();
        REQUIRE(metadata.has_value());
        CHECK(metadata.value().type == libbsa::archive_type::bsa);
        CHECK(metadata.value().variant == libbsa::archive_variant::tes4);
        CHECK(metadata.value().version == expected_version(target));
        CHECK(metadata.value().file_count == expected_entries.size() + 1U);
        CHECK(metadata.value().default_compression == expected_target_default_compression(target));
        CHECK((metadata.value().archive_flags & include_directory_names) != 0U);
        CHECK((metadata.value().archive_flags & include_file_names) != 0U);
        CHECK((metadata.value().archive_flags & archive_compress_by_default) == 0U);
        CHECK((metadata.value().archive_flags & archive_embed_names) == 0U);

        auto entries = opened.value().entries();
        REQUIRE(entries.has_value());
        REQUIRE(entries.value().size() == expected_entries.size() + 1U);

        for (const auto& [path, expected] : expected_entries) {
            auto contained = opened.value().contains(path);
            REQUIRE(contained.has_value());
            CHECK(contained.value());

            auto found = opened.value().find(path);
            REQUIRE(found.has_value());
            REQUIRE(found.value().has_value());
            // TES4 stores the folder and file names separately and natively with
            // `\`; display joins them the same way (issue #54). The lookup above
            // still uses the caller's `/` spelling, which canonicalizes the same.
            auto expected_display = path;
            std::replace(expected_display.begin(), expected_display.end(), '/', '\\');
            CHECK(found.value()->original_path == expected_display);
            CHECK(found.value()->compression == libbsa::entry_compression::none);

            auto upper_lookup = opened.value().find("MESHES/UPPER/MODEL.NIF");
            if (path == "Meshes/Upper/Model.NIF") {
                REQUIRE(upper_lookup.has_value());
                REQUIRE(upper_lookup.value().has_value());
            }

            auto extracted = opened.value().extract_bytes(path);
            REQUIRE(extracted.has_value());
            CHECK(extracted.value() == expected);

            collecting_sink sink;
            auto streamed = opened.value().extract(path, sink);
            REQUIRE(streamed.has_value());
            CHECK(sink.bytes() == expected);
        }

        auto copied_extracted = opened.value().extract_bytes("Meshes/Copy.nif");
        REQUIRE(copied_extracted.has_value());
        CHECK(copied_extracted.value() == original_copy);
    }
}

TEST_CASE("TES4 BSA writer resolves non-ASCII UTF-8 output host paths", "[unit][tes4_bsa_writer]") {
    const auto archive = non_ascii_output_path("tes4-output.bsa");
    const auto payload = bytes_from_text("tes4 utf8 output payload");

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};
    REQUIRE(writer.add_bytes("Meshes/Utf8Output.NIF", payload).has_value());

    REQUIRE(writer.write_to(utf8_string_from_path(archive)).has_value());
    auto opened = libbsa::archive_reader::open(utf8_string_from_path(archive));
    REQUIRE(opened.has_value());
    require_extracted_bytes(opened.value(), "Meshes/Utf8Output.NIF", payload);
}

TEST_CASE("TES4 BSA writer serializes derived file flags and hash-sorted tables",
          "[unit][tes4_bsa_writer]") {
    constexpr std::uint32_t expected_v103_file_flags =
        0x0001U | 0x0002U | 0x0008U | 0x0010U | 0x0100U;
    constexpr std::size_t header_size = 36U;
    constexpr std::size_t legacy_folder_record_size = 16U;

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::oblivion, options};

    REQUIRE(writer.add_bytes("Scripts/Beta/Quest.pex", bytes_from_text("script")).has_value());
    REQUIRE(writer.add_bytes("Meshes/Alpha/Model.nif", bytes_from_text("model")).has_value());
    REQUIRE(writer.add_bytes("Docs/Misc/Readme.txt", bytes_from_text("misc")).has_value());
    REQUIRE(writer.add_bytes("Textures/Zeta/Diffuse.dds", bytes_from_text("texture")).has_value());
    REQUIRE(writer.add_bytes("Meshes/Alpha/Anim.kf", bytes_from_text("animation")).has_value());
    REQUIRE(writer.add_bytes("Interface/Gamma/Menu.xml", bytes_from_text("menu")).has_value());

    const auto archive = output_path("byte-level-flags-and-sort-order.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    const auto bytes = read_binary_file(archive);
    REQUIRE(bytes.size() >= header_size);
    CHECK(read_u32_le_at(bytes, 32U) == expected_v103_file_flags);

    const auto folder_count = read_u32_le_at(bytes, 16U);
    REQUIRE(folder_count == 5U);

    std::vector<std::uint64_t> actual_folder_hashes;
    actual_folder_hashes.reserve(folder_count);
    std::size_t cursor = header_size;
    for (std::uint32_t index = 0; index < folder_count; ++index) {
        actual_folder_hashes.push_back(read_u64_le_at(bytes, cursor));
        cursor += legacy_folder_record_size;
    }
    CHECK(actual_folder_hashes == sorted_hashes({"Docs\\Misc", "Interface\\Gamma", "Meshes\\Alpha",
                                                 "Scripts\\Beta", "Textures\\Zeta"}));

    for (std::uint32_t folder_index = 0; folder_index < folder_count; ++folder_index) {
        REQUIRE(cursor < bytes.size());
        const auto encoded_name_size = std::to_integer<unsigned char>(bytes[cursor]);
        REQUIRE(encoded_name_size > 0U);
        ++cursor;
        REQUIRE(cursor + encoded_name_size <= bytes.size());
        std::string folder_name;
        folder_name.reserve(encoded_name_size - 1U);
        for (std::size_t index = 0; index + 1U < encoded_name_size; ++index) {
            folder_name.push_back(
                static_cast<char>(std::to_integer<unsigned char>(bytes[cursor + index])));
        }
        cursor += encoded_name_size;

        const auto file_count_for_folder =
            read_u32_le_at(bytes, header_size + folder_index * legacy_folder_record_size + 8U);
        std::vector<std::uint64_t> actual_file_hashes;
        actual_file_hashes.reserve(file_count_for_folder);
        for (std::uint32_t file_index = 0; file_index < file_count_for_folder; ++file_index) {
            actual_file_hashes.push_back(read_u64_le_at(bytes, cursor));
            cursor += 16U;
        }

        CHECK(folder_name.find('/') == std::string::npos);

        if (folder_name == "Meshes\\Alpha") {
            CHECK(actual_file_hashes == sorted_hashes({"Model.nif", "Anim.kf"}));
        } else {
            CHECK(std::is_sorted(actual_file_hashes.begin(), actual_file_hashes.end()));
        }
    }
}

TEST_CASE("TES4 BSA writer preserves each TES4 BSA Profile's aggregate file flags and payloads",
          "[unit][tes4_bsa_writer][file-flags]") {
    struct target_expectation {
        libbsa::tes4_bsa_target target;
        std::uint32_t file_flags;
    };
    constexpr std::array targets{
        target_expectation{libbsa::tes4_bsa_target::oblivion, 0x011FU},
        target_expectation{libbsa::tes4_bsa_target::fallout3, 0x010FU},
        target_expectation{libbsa::tes4_bsa_target::skyrim_se, 0x000FU},
    };
    const std::array entries{
        std::pair{std::string_view{"Meshes/Flags/Model.NIF"}, bytes_from_text("mesh")},
        std::pair{std::string_view{"Textures/Flags/Diffuse.DDS"}, bytes_from_text("texture")},
        std::pair{std::string_view{"Sound/Flags/Voice.WAV"}, bytes_from_text("sound")},
        std::pair{std::string_view{"Scripts/Flags/Quest.PEX"}, bytes_from_text("script")},
        std::pair{std::string_view{"Interface/Flags/Menu.XML"}, bytes_from_text("menu")},
        std::pair{std::string_view{"Docs/Flags/Readme.TXT"}, bytes_from_text("misc")},
        std::pair{std::string_view{"Unknown/Flags/Payload.BIN"}, bytes_from_text("unclassified")},
    };

    for (const auto& expected : targets) {
        INFO("target: " << target_name(expected.target));
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{expected.target, options};
        for (const auto& [path, payload] : entries) {
            REQUIRE(writer.add_bytes(path, payload).has_value());
        }

        const auto archive = output_path(target_name(expected.target) + "-aggregate-flags.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        CHECK(read_u32_le_at(bytes, 32U) == expected.file_flags);

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());
        for (const auto& [path, payload] : entries) {
            require_extracted_bytes(opened.value(), path, payload);
        }
    }
}

TEST_CASE("TES4 BSA writer copies memory entries into writer-owned state",
          "[unit][tes4_bsa_writer]") {
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::oblivion};
    auto bytes = sample_bytes();

    auto added = writer.add_bytes("Meshes/Copy.nif", bytes);
    REQUIRE(added.has_value());

    bytes.clear();
    bytes.shrink_to_fit();

    auto duplicate = writer.add_bytes("meshes/copy.nif", std::vector<std::byte>{std::byte{0x00}});
    REQUIRE(duplicate.has_value());

    auto written = writer.write_to(output_path("copied-memory-duplicate.bsa").string());

    REQUIRE_FALSE(written.has_value());
    REQUIRE(written.error().code == libbsa::error_code::format_error);
}

TEST_CASE("TES4 BSA writer rejects duplicate canonical archive paths at write time",
          "[unit][tes4_bsa_writer]") {
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3};

    REQUIRE(writer.add_bytes("Meshes/Foo.nif", sample_bytes()).has_value());
    REQUIRE(
        writer.add_bytes("meshes/foo.nif", std::vector<std::byte>{std::byte{0x24}}).has_value());

    auto written = writer.write_to(output_path("duplicate-canonical-path.bsa").string());

    REQUIRE_FALSE(written.has_value());
    REQUIRE(written.error().code == libbsa::error_code::format_error);
}

TEST_CASE("TES4 BSA writer groups mixed-case folder spellings by canonical path",
          "[unit][tes4_bsa_writer]") {
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    const auto upper_payload = bytes_from_text("upper folder spelling");
    const auto lower_payload = bytes_from_text("lower folder spelling");
    REQUIRE(writer.add_bytes("Meshes/Mixed/A.nif", upper_payload).has_value());
    REQUIRE(writer.add_bytes("meshes/mixed/B.nif", lower_payload).has_value());

    const auto archive = output_path("mixed-case-folder-grouping.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    const auto bytes = read_binary_file(archive);
    REQUIRE(read_u32_le_at(bytes, 16U) == 1U);
    CHECK(read_u64_le_at(bytes, 36U) == libbsa::detail::hash_tes4("Meshes\\Mixed", {}));

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    require_extracted_bytes(opened.value(), "meshes/mixed/a.nif", upper_payload);
    require_extracted_bytes(opened.value(), "Meshes/Mixed/B.nif", lower_payload);
}

TEST_CASE("TES4 BSA writer reports invalid archive paths as invalid arguments",
          "[unit][tes4_bsa_writer]") {
    for (const std::string invalid_path :
         {"/rooted/file.txt", "C:/drive/file.txt", "folder/../file.txt", ""}) {
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::oblivion};

        auto added = writer.add_bytes(invalid_path, sample_bytes());

        REQUIRE_FALSE(added.has_value());
        REQUIRE(added.error().code == libbsa::error_code::invalid_argument);
    }
}

TEST_CASE("TES4 BSA writer resolves invalid targets at the finalization policy seam",
          "[unit][tes4_bsa_writer]") {
    const auto invalid_target = static_cast<libbsa::tes4_bsa_target>(0xFFFFU);

    SECTION("worker count validation precedes output path validation") {
        libbsa::tes4_bsa_writer writer{invalid_target};
        libbsa::write_execution_options execution;
        execution.worker_count = 0U;

        auto written = writer.write_to("", execution);

        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::invalid_argument);
        CHECK(written.error().message == "TES4 BSA writer worker_count must be positive");
    }

    SECTION("output path validation precedes target resolution") {
        libbsa::tes4_bsa_writer writer{invalid_target};

        auto written = writer.write_to("");

        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::invalid_argument);
        CHECK(written.error().message == "TES4 BSA output host path must not be empty");
    }

    SECTION("entry validation precedes target resolution") {
        libbsa::tes4_bsa_writer writer{invalid_target};

        auto written = writer.write_to(output_path("invalid-target-empty-writer.bsa").string());

        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::invalid_argument);
        CHECK(written.error().message == "TES4 BSA writer requires at least one file entry");
    }

    SECTION("validated finalization reports the established target diagnostic") {
        libbsa::tes4_bsa_writer writer{invalid_target};
        REQUIRE(writer.add_bytes("Meshes/InvalidTarget.nif", sample_bytes()).has_value());

        auto written = writer.write_to(output_path("invalid-target-profile.bsa").string());

        REQUIRE_FALSE(written.has_value());
        CHECK(written.error().code == libbsa::error_code::invalid_argument);
        CHECK(written.error().message == "TES4 BSA writer target profile is not supported");
    }
}

TEST_CASE(
    "TES4 BSA writer refuses to overwrite existing output when "
    "overwrite_existing is false",
    "[unit][tes4_bsa_writer]") {
    auto existing = output_path("overwrite-default.bsa");
    const std::vector<std::byte> sentinel{std::byte{0x01}};
    write_binary_file(existing, sentinel);

    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::oblivion};
    REQUIRE(writer.add_bytes("Meshes/Unique.nif", sample_bytes()).has_value());

    auto written = writer.write_to(existing.string());

    REQUIRE_FALSE(written.has_value());
    REQUIRE(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("TES4 BSA writer") != std::string::npos);
    CHECK(read_binary_file(existing) == sentinel);
}

TEST_CASE("TES4 BSA writer reports missing disk sources as I/O errors", "[unit][tes4_bsa_writer]") {
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::skyrim_se};
    const auto missing_source = output_path("missing-source-input.dds");
    std::filesystem::remove(missing_source);

    auto added = writer.add_file("Textures/Disk.dds", missing_source.string());
    REQUIRE(added.has_value());

    auto written = writer.write_to(output_path("missing-source-output.bsa").string());

    REQUIRE_FALSE(written.has_value());
    REQUIRE(written.error().code == libbsa::error_code::io_error);
}

TEST_CASE(
    "TES4 BSA writer rejects disk sources already open for writing through "
    "stable preparation",
    "[unit][tes4_bsa_writer][writer-source-io][stable-session]") {
    const auto source = output_path("stable-session-write-sharing-source.nif");
    const auto archive = output_path("stable-session-write-sharing-output.bsa");
    const auto payload = bytes_from_text("stable session source bytes");
    write_binary_file(source, payload);
    std::error_code fs_error;
    std::filesystem::remove(archive, fs_error);

    // This permissive writer proves the TES4 worker denies write-sharing for
    // its complete size/probe/snapshot observation rather than using CRT reads.
    native_handle_guard existing_writer{::CreateFileW(
        source.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    REQUIRE(existing_writer.valid());

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};
    REQUIRE(writer.add_file("Meshes/Stable/Source.nif", source.string()).has_value());

    auto denied = writer.write_to(archive.string());

    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code == libbsa::error_code::io_error);
    CHECK_FALSE(std::filesystem::exists(archive));

    existing_writer.reset();
    REQUIRE(writer.write_to(archive.string()).has_value());
    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    require_extracted_bytes(opened.value(), "Meshes/Stable/Source.nif", payload);
}

TEST_CASE("TES4 BSA writer validates the destination before opening disk sources",
          "[unit][tes4_bsa_writer][publish][workspace]") {
    const auto missing_source = output_path("destination-first-missing-source.dds");
    const auto archive = output_path("destination-first-existing.bsa");
    const auto sentinel = bytes_from_text("existing archive");
    std::error_code fs_error;
    std::filesystem::remove(missing_source, fs_error);
    write_binary_file(archive, sentinel);

    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::skyrim_se};
    REQUIRE(writer.add_file("Textures/DestinationFirst.dds", missing_source.string()).has_value());

    auto written = writer.write_to(archive.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("output host path already exists") != std::string::npos);
    CHECK(read_binary_file(archive) == sentinel);
}

TEST_CASE("TES4 BSA writer validates the destination before an unusable disk source",
          "[unit][tes4_bsa_writer][publish][workspace][stable-session]") {
    const auto source = output_path("destination-first-locked-source.nif");
    const auto archive = output_path("destination-first-locked-existing.bsa");
    const auto sentinel = bytes_from_text("existing archive");
    write_binary_file(source, sample_bytes());
    write_binary_file(archive, sentinel);

    // This handle makes the source unusable if preparation starts, so the
    // destination diagnostic proves finalization never attempted source I/O.
    native_handle_guard existing_writer{
        ::CreateFileW(source.c_str(), GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    REQUIRE(existing_writer.valid());

    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3};
    REQUIRE(writer.add_file("Meshes/DestinationFirst.nif", source.string()).has_value());

    auto written = writer.write_to(archive.string());

    REQUIRE_FALSE(written.has_value());
    CHECK(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("output host path already exists") != std::string::npos);
    CHECK(read_binary_file(archive) == sentinel);
}

TEST_CASE("TES4 BSA writer requires explicit archive paths for disk entries",
          "[unit][tes4_bsa_writer]") {
    const auto source = output_path("disk-source.dds");
    write_binary_file(source, sample_bytes());

    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::skyrim_se};

    auto added = writer.add_file("Textures/Disk.dds", source.string());

    REQUIRE(added.has_value());
}

TEST_CASE("TES4 BSA writer gates parseable DDS texture formats by target profile",
          "[unit][tes4_bsa_writer][dds]") {
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;

    SECTION(
        "DX9 BC3 DDS payloads remain valid for Skyrim LE and earlier target "
        "profiles") {
        const auto bc3_dds = read_generated_dds("ba2_dx10_bc3_unorm.dds");
        const std::array targets{libbsa::tes4_bsa_target::oblivion,
                                 libbsa::tes4_bsa_target::fallout3,
                                 libbsa::tes4_bsa_target::skyrim_se};

        for (const auto target : targets) {
            INFO("target: " << target_name(target));
            libbsa::tes4_bsa_writer writer{target, options};
            REQUIRE(writer.add_bytes("Textures/Formats/BC3.dds", bc3_dds).has_value());

            const auto archive = output_path(target_name(target) + "-bc3-texture.bsa");
            auto written = writer.write_to(archive.string());

            REQUIRE(written.has_value());
            auto opened = libbsa::archive_reader::open(archive.string());
            REQUIRE(opened.has_value());
            require_extracted_bytes(opened.value(), "Textures/Formats/BC3.dds", bc3_dds);
        }

        const auto disk_source = output_path("bc3-texture-disk-source.dds");
        write_binary_file(disk_source, bc3_dds);
        libbsa::tes4_bsa_writer disk_writer{libbsa::tes4_bsa_target::fallout3, options};
        REQUIRE(
            disk_writer.add_file("Textures/Formats/DiskBC3.dds", disk_source.string()).has_value());
        const auto disk_archive = output_path("fallout3-bc3-texture-disk.bsa");
        REQUIRE(disk_writer.write_to(disk_archive.string()).has_value());
        auto disk_opened = libbsa::archive_reader::open(disk_archive.string());
        REQUIRE(disk_opened.has_value());
        require_extracted_bytes(disk_opened.value(), "Textures/Formats/DiskBC3.dds", bc3_dds);
    }

    SECTION("DX10 BC4 BC5 and BC7 DDS payloads require the Skyrim SE BSA target") {
        const std::array extended_formats{
            std::pair{std::string_view{"ba2_dx10_bc4_unorm.dds"},
                      std::string_view{"Textures/Formats/BC4.dds"}},
            std::pair{std::string_view{"ba2_dx10_bc5_unorm.dds"},
                      std::string_view{"Textures/Formats/BC5.dds"}},
            std::pair{std::string_view{"ba2_dx10_bc7_unorm.dds"},
                      std::string_view{"Textures/Formats/BC7.dds"}},
        };
        constexpr std::string_view legacy_diagnostic =
            "TES4-family BSA target supports only DX9 DDS texture formats before Skyrim SE";

        for (const auto& [fixture_name, archive_path] : extended_formats) {
            const auto dds = read_generated_dds(fixture_name);
            for (const auto target :
                 {libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3}) {
                INFO("target: " << target_name(target));
                INFO("source DDS: " << fixture_name);
                libbsa::tes4_bsa_writer writer{target, options};
                REQUIRE(writer.add_bytes(archive_path, dds).has_value());

                const auto archive =
                    output_path(target_name(target) + "-" + std::string{fixture_name} + ".bsa");
                auto written = writer.write_to(archive.string());

                REQUIRE_FALSE(written.has_value());
                CHECK(written.error().code == libbsa::error_code::format_error);
                CHECK(written.error().message == legacy_diagnostic);
            }

            libbsa::tes4_bsa_writer skyrim_se_writer{libbsa::tes4_bsa_target::skyrim_se, options};
            REQUIRE(skyrim_se_writer.add_bytes(archive_path, dds).has_value());

            const auto archive = output_path("skyrim-se-" + std::string{fixture_name} + ".bsa");
            REQUIRE(skyrim_se_writer.write_to(archive.string()).has_value());

            auto opened = libbsa::archive_reader::open(archive.string());
            REQUIRE(opened.has_value());
            require_extracted_bytes(opened.value(), archive_path, dds);
        }

        const auto bc7_source = generated_source_dir() / "ba2_dx10_bc7_unorm.dds";
        libbsa::tes4_bsa_writer disk_writer{libbsa::tes4_bsa_target::fallout3, options};
        REQUIRE(
            disk_writer.add_file("Textures/Formats/DiskBC7.dds", bc7_source.string()).has_value());

        auto disk_written =
            disk_writer.write_to(output_path("fallout3-disk-bc7-texture.bsa").string());

        REQUIRE_FALSE(disk_written.has_value());
        CHECK(disk_written.error().code == libbsa::error_code::format_error);
        CHECK(disk_written.error().message == legacy_diagnostic);
    }

    SECTION("Skyrim SE rejects DDS formats outside the Fallout 4-compatible set") {
        constexpr std::string_view skyrim_se_diagnostic =
            "Skyrim SE BSA target supports the same DDS texture format set as Fallout 4";
        for (const auto& source : {std::pair{"ba2_dx10_bc6h_uf16.dds", "Textures/Formats/BC6.dds"},
                                   std::pair{"ba2_dx10_unsupported_r32g32b32a32_float.dds",
                                             "Textures/Formats/R32G32B32A32.dds"}}) {
            INFO("source DDS: " << source.first);
            libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::skyrim_se, options};
            REQUIRE(writer.add_bytes(source.second, read_generated_dds(source.first)).has_value());

            const auto archive = output_path("skyrim-se-unsupported-texture.bsa");
            auto written = writer.write_to(archive.string());

            REQUIRE_FALSE(written.has_value());
            CHECK(written.error().code == libbsa::error_code::format_error);
            CHECK(written.error().message == skyrim_se_diagnostic);
        }
    }

    SECTION("uncompressed DX9 DDS payloads remain valid for every target profile") {
        struct uncompressed_format_case {
            std::string_view fixture_name;
            std::string_view archive_path;
            std::uint32_t dxgi_format;
        };
        constexpr std::array uncompressed_formats{
            uncompressed_format_case{"ba2_dx10_r8g8b8a8_unorm.dds", "Textures/Formats/R8G8B8A8.dds",
                                     28U},
            uncompressed_format_case{"ba2_dx10_r8_unorm.dds", "Textures/Formats/R8.dds", 61U},
            uncompressed_format_case{"ba2_dx10_r8_unorm.dds", "Textures/Formats/A8.dds", 65U},
            uncompressed_format_case{"ba2_dx10_b8g8r8a8_unorm.dds", "Textures/Formats/B8G8R8A8.dds",
                                     87U},
            uncompressed_format_case{"ba2_dx10_b8g8r8a8_unorm.dds", "Textures/Formats/B8G8R8X8.dds",
                                     88U},
        };
        for (const auto& format : uncompressed_formats) {
            const auto uncompressed_dds =
                read_generated_dds_as_format(format.fixture_name, format.dxgi_format);
            for (const auto target :
                 {libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
                  libbsa::tes4_bsa_target::skyrim_se}) {
                INFO("target: " << target_name(target));
                INFO("DXGI format: " << format.dxgi_format);
                libbsa::tes4_bsa_writer writer{target, options};
                REQUIRE(writer.add_bytes(format.archive_path, uncompressed_dds).has_value());

                const auto archive = output_path(target_name(target) + "-dxgi-" +
                                                 std::to_string(format.dxgi_format) + ".bsa");
                REQUIRE(writer.write_to(archive.string()).has_value());

                auto opened = libbsa::archive_reader::open(archive.string());
                REQUIRE(opened.has_value());
                require_extracted_bytes(opened.value(), format.archive_path, uncompressed_dds);
            }
        }
    }

    SECTION("malformed DDS bytes remain arbitrary payloads for every target") {
        const auto malformed_dds = read_generated_dds("ba2_dx10_malformed_truncated.dds");
        for (const auto target :
             {libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
              libbsa::tes4_bsa_target::skyrim_se}) {
            INFO("target: " << target_name(target));
            libbsa::tes4_bsa_writer writer{target, options};
            REQUIRE(writer.add_bytes("Textures/Formats/Malformed.dds", malformed_dds).has_value());

            const auto archive = output_path(target_name(target) + "-malformed-texture.bsa");
            REQUIRE(writer.write_to(archive.string()).has_value());

            auto opened = libbsa::archive_reader::open(archive.string());
            REQUIRE(opened.has_value());
            require_extracted_bytes(opened.value(), "Textures/Formats/Malformed.dds",
                                    malformed_dds);
        }
    }
}

TEST_CASE(
    "TES4 BSA writer compresses inherited entries and preserves raw "
    "overrides under all-compressed policy",
    "[unit][tes4_bsa_writer]") {
    const std::array targets{libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
                             libbsa::tes4_bsa_target::skyrim_se};

    const auto inherited_bytes = bytes_from_text("compress me according to the target profile");
    const auto raw_override_bytes =
        bytes_from_text("keep this entry raw even though the archive default is compressed");
    const std::vector<std::byte> zero_byte_payload;

    for (const auto target : targets) {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_compressed;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{target, options};

        REQUIRE(writer.add_bytes("Meshes/Compressed.nif", inherited_bytes).has_value());
        REQUIRE(writer
                    .add_bytes("Meshes/RawOverride.nif", raw_override_bytes,
                               libbsa::entry_compression_policy::raw)
                    .has_value());
        REQUIRE(writer.add_bytes("Meshes/ZeroByte.nif", zero_byte_payload).has_value());

        const auto archive = output_path(target_name(target) + "-all-compressed-overrides.bsa");
        auto written = writer.write_to(archive.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto& compressed = require_entry(opened.value(), "Meshes/Compressed.nif");
        CHECK(compressed.compression == compressed_entry_method(target));
        require_extracted_bytes(opened.value(), "Meshes/Compressed.nif", inherited_bytes);

        const auto& raw_override = require_entry(opened.value(), "Meshes/RawOverride.nif");
        CHECK(raw_override.compression == libbsa::entry_compression::none);
        require_extracted_bytes(opened.value(), "Meshes/RawOverride.nif", raw_override_bytes);

        const auto& zero_byte = require_entry(opened.value(), "Meshes/ZeroByte.nif");
        CHECK(zero_byte.compression == libbsa::entry_compression::none);
        require_extracted_bytes(opened.value(), "Meshes/ZeroByte.nif", zero_byte_payload);
    }
}

TEST_CASE(
    "TES4 BSA writer records compressed override metadata while archive "
    "default remains raw",
    "[unit][tes4_bsa_writer]") {
    constexpr std::uint32_t archive_compress_by_default = 0x0004U;
    const std::array targets{libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
                             libbsa::tes4_bsa_target::skyrim_se};

    const auto raw_bytes = bytes_from_text("raw archive default entry");
    const auto compressed_override_bytes =
        bytes_from_text("compressed per-entry override from all-raw archive");

    for (const auto target : targets) {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{target, options};

        REQUIRE(writer.add_bytes("Textures/RawDefault.dds", raw_bytes).has_value());
        REQUIRE(writer
                    .add_bytes("Textures/CompressedOverride.dds", compressed_override_bytes,
                               libbsa::entry_compression_policy::compressed)
                    .has_value());

        const auto archive = output_path(target_name(target) + "-all-raw-compressed-override.bsa");
        auto written = writer.write_to(archive.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        auto metadata = opened.value().metadata();
        REQUIRE(metadata.has_value());
        CHECK((metadata.value().archive_flags & archive_compress_by_default) == 0U);

        const auto& raw_default = require_entry(opened.value(), "Textures/RawDefault.dds");
        CHECK(raw_default.compression == libbsa::entry_compression::none);
        require_extracted_bytes(opened.value(), "Textures/RawDefault.dds", raw_bytes);

        const auto& compressed_override =
            require_entry(opened.value(), "Textures/CompressedOverride.dds");
        CHECK(compressed_override.compression == compressed_entry_method(target));
        require_extracted_bytes(opened.value(), "Textures/CompressedOverride.dds",
                                compressed_override_bytes);
    }
}

TEST_CASE(
    "TES4 BSA writer keeps compressed disk entries byte-stable with "
    "memory entries",
    "[unit][tes4_bsa_writer][writer-source-io]") {
    const auto source_bytes =
        bytes_from_text("compressed disk source bytes should match memory output");
    const auto source = output_path("compressed-disk-source.nif");
    write_binary_file(source, source_bytes);

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;

    libbsa::tes4_bsa_writer disk_writer{libbsa::tes4_bsa_target::fallout3, options};
    REQUIRE(disk_writer
                .add_file("Meshes/CompressedDisk.nif", source.string(),
                          libbsa::entry_compression_policy::compressed)
                .has_value());
    const auto disk_archive = output_path("compressed-disk-entry.bsa");
    REQUIRE(disk_writer.write_to(disk_archive.string()).has_value());

    libbsa::tes4_bsa_writer memory_writer{libbsa::tes4_bsa_target::fallout3, options};
    REQUIRE(memory_writer
                .add_bytes("Meshes/CompressedDisk.nif", source_bytes,
                           libbsa::entry_compression_policy::compressed)
                .has_value());
    const auto memory_archive = output_path("compressed-memory-entry.bsa");
    REQUIRE(memory_writer.write_to(memory_archive.string()).has_value());

    CHECK(read_binary_file(disk_archive) == read_binary_file(memory_archive));

    auto opened = libbsa::archive_reader::open(disk_archive.string());
    REQUIRE(opened.has_value());
    const auto& entry = require_entry(opened.value(), "Meshes/CompressedDisk.nif");
    CHECK(entry.compression == libbsa::entry_compression::deflate);
    require_extracted_bytes(opened.value(), "Meshes/CompressedDisk.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer target-default compression round-trips inherited entries",
          "[unit][tes4_bsa_writer]") {
    constexpr std::uint32_t archive_compress_by_default = 0x0004U;
    const std::array targets{libbsa::tes4_bsa_target::oblivion, libbsa::tes4_bsa_target::fallout3,
                             libbsa::tes4_bsa_target::skyrim_se};
    const auto inherited_bytes =
        bytes_from_text("target default inherited bytes must survive extraction");

    for (const auto target : targets) {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::target_default;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{target, options};

        REQUIRE(writer.add_bytes("Meshes/TargetDefault.nif", inherited_bytes).has_value());

        const auto archive = output_path(target_name(target) + "-target-default-compression.bsa");
        auto written = writer.write_to(archive.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        auto metadata = opened.value().metadata();
        REQUIRE(metadata.has_value());
        const auto& entry = require_entry(opened.value(), "Meshes/TargetDefault.nif");

        if (target == libbsa::tes4_bsa_target::oblivion) {
            CHECK((metadata.value().archive_flags & archive_compress_by_default) == 0U);
            CHECK(entry.compression == libbsa::entry_compression::none);
        } else {
            CHECK((metadata.value().archive_flags & archive_compress_by_default) != 0U);
            CHECK(entry.compression == compressed_entry_method(target));
        }
        require_extracted_bytes(opened.value(), "Meshes/TargetDefault.nif", inherited_bytes);
    }
}

TEST_CASE(
    "TES4 BSA writer overwrites existing archives when "
    "overwrite_existing is true",
    "[unit][tes4_bsa_writer]") {
    const auto archive = output_path("overwrite-explicit-success.bsa");
    write_binary_file(archive, bytes_from_text("pre-existing non-archive bytes"));

    const auto source_bytes = bytes_from_text("replacement archive payload");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer.add_bytes("Meshes/Overwrite/Replacement.nif", source_bytes).has_value());

    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    require_extracted_bytes(opened.value(), "Meshes/Overwrite/Replacement.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer rejects overwrite targets that are existing directories",
          "[unit][tes4_bsa_writer][publish][overwrite]") {
    const auto directory = output_path("overwrite-directory.bsa");
    std::error_code fs_error;
    std::filesystem::remove_all(directory, fs_error);
    REQUIRE(std::filesystem::create_directory(directory));
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};
    REQUIRE(writer.add_bytes("Meshes/DirectoryTarget.nif", sample_bytes()).has_value());

    auto written = writer.write_to(directory.string());

    REQUIRE_FALSE(written.has_value());
    REQUIRE(written.error().code == libbsa::error_code::io_error);
    CHECK(written.error().message.find("TES4 BSA writer") != std::string::npos);
    CHECK(std::filesystem::is_directory(directory));
}

TEST_CASE(
    "TES4 BSA writer leaves embedded names absent by default and when "
    "explicitly disabled",
    "[unit][tes4_bsa_writer]") {
    const std::array targets{libbsa::tes4_bsa_target::fallout3, libbsa::tes4_bsa_target::skyrim_se};
    const auto source_bytes = bytes_from_text("payload without an embedded name prefix");

    for (const auto target : targets) {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.overwrite_existing = true;
        options.embed_file_names = false;
        libbsa::tes4_bsa_writer writer{target, options};

        REQUIRE(writer.add_bytes("Meshes/Embedded/Model.nif", source_bytes).has_value());

        const auto archive = output_path(target_name(target) + "-embedded-disabled.bsa");
        auto written = writer.write_to(archive.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto& entry = require_entry(opened.value(), "Meshes/Embedded/Model.nif");
        CHECK_FALSE(entry.has_embedded_name);
        CHECK(entry.embedded_name_prefix_size == 0U);
        require_extracted_bytes(opened.value(), "Meshes/Embedded/Model.nif", source_bytes);
    }
}

TEST_CASE(
    "TES4 BSA writer emits opt-in embedded name prefixes for v104 and "
    "v105 targets",
    "[unit][tes4_bsa_writer]") {
    const std::array cases{
        std::pair{libbsa::tes4_bsa_target::fallout3, std::string{"Meshes/Embedded/Model.nif"}},
        std::pair{libbsa::tes4_bsa_target::skyrim_se, std::string{"Scripts/Embedded/Quest.pex"}}};
    const auto source_bytes =
        bytes_from_text("consumer visible bytes must not include the embedded name");

    for (const auto& [target, archive_path] : cases) {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.overwrite_existing = true;
        options.embed_file_names = true;
        libbsa::tes4_bsa_writer writer{target, options};

        REQUIRE(writer.add_bytes(archive_path, source_bytes).has_value());

        const auto archive = output_path(target_name(target) + "-embedded-enabled.bsa");
        auto written = writer.write_to(archive.string());
        REQUIRE(written.has_value());

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto& entry = require_entry(opened.value(), archive_path);
        auto expected_embedded_name = archive_path;
        std::replace(expected_embedded_name.begin(), expected_embedded_name.end(), '/', '\\');
        const auto expected_prefix_size = expected_embedded_name.length() + 1U;
        CHECK(entry.has_embedded_name);
        CHECK(entry.embedded_name_prefix_size == expected_prefix_size);

        const auto archive_bytes = read_binary_file(archive);
        REQUIRE(static_cast<std::size_t>(entry.payload_offset) + expected_prefix_size <=
                archive_bytes.size());
        CHECK(std::to_integer<unsigned char>(archive_bytes[entry.payload_offset]) ==
              expected_embedded_name.length());
        for (std::size_t index = 0; index < expected_embedded_name.length(); ++index) {
            CHECK(static_cast<char>(std::to_integer<unsigned char>(
                      archive_bytes[entry.payload_offset + 1U + index])) ==
                  expected_embedded_name[index]);
        }

        require_extracted_bytes(opened.value(), archive_path, source_bytes);
    }
}

TEST_CASE(
    "TES4 BSA writer ignores embedded name option for v103 target "
    "compatibility",
    "[unit][tes4_bsa_writer]") {
    const auto source_bytes = bytes_from_text("oblivion payload remains prefix-free");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.overwrite_existing = true;
    options.embed_file_names = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::oblivion, options};

    REQUIRE(writer.add_bytes("Meshes/Embedded/Model.nif", source_bytes).has_value());

    const auto archive = output_path("oblivion-embedded-compatibility.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& entry = require_entry(opened.value(), "Meshes/Embedded/Model.nif");
    CHECK_FALSE(entry.has_embedded_name);
    CHECK(entry.embedded_name_prefix_size == 0U);
    require_extracted_bytes(opened.value(), "Meshes/Embedded/Model.nif", source_bytes);
}

TEST_CASE(
    "TES4 BSA writer leaves duplicate stored bytes at distinct offsets "
    "by default",
    "[unit][tes4_bsa_writer]") {
    const auto source_bytes = bytes_from_text("identical source bytes stored twice without dedupe");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = false;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer.add_bytes("Meshes/Dedupe/First.nif", source_bytes).has_value());
    REQUIRE(writer.add_bytes("Meshes/Dedupe/Second.nif", source_bytes).has_value());

    const auto archive = output_path("dedupe-disabled-distinct-offsets.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& first = require_entry(opened.value(), "Meshes/Dedupe/First.nif");
    const auto& second = require_entry(opened.value(), "Meshes/Dedupe/Second.nif");
    CHECK(first.payload_offset != second.payload_offset);
    CHECK(first.stored_size == second.stored_size);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/First.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Second.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer shares offsets for opt-in identical final stored bytes",
          "[unit][tes4_bsa_writer]") {
    const auto source_bytes =
        bytes_from_text("identical source bytes stored twice with opt-in dedupe");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer.add_bytes("Meshes/Dedupe/First.nif", source_bytes).has_value());
    REQUIRE(writer.add_bytes("Meshes/Dedupe/Second.nif", source_bytes).has_value());

    const auto archive = output_path("dedupe-enabled-shared-offsets.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& first = require_entry(opened.value(), "Meshes/Dedupe/First.nif");
    const auto& second = require_entry(opened.value(), "Meshes/Dedupe/Second.nif");
    CHECK(first.payload_offset == second.payload_offset);
    CHECK(first.stored_size == second.stored_size);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/First.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Second.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer dedupes matching disk-backed raw payloads",
          "[unit][tes4_bsa_writer][writer-source-io]") {
    const auto source_bytes =
        bytes_from_text("identical disk-backed bytes dedupe without full duplicate buffers");
    const auto first_source = output_path("dedupe-disk-first.nif");
    const auto second_source = output_path("dedupe-disk-second.nif");
    write_binary_file(first_source, source_bytes);
    write_binary_file(second_source, source_bytes);

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer.add_file("Meshes/Dedupe/DiskFirst.nif", first_source.string()).has_value());
    REQUIRE(writer.add_file("Meshes/Dedupe/DiskSecond.nif", second_source.string()).has_value());

    const auto archive = output_path("dedupe-disk-backed-shared-offsets.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& first = require_entry(opened.value(), "Meshes/Dedupe/DiskFirst.nif");
    const auto& second = require_entry(opened.value(), "Meshes/Dedupe/DiskSecond.nif");
    CHECK(first.payload_offset == second.payload_offset);
    CHECK(first.stored_size == second.stored_size);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/DiskFirst.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/DiskSecond.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer dedupes equal owned and snapshot-backed Stored Payloads",
          "[unit][tes4_bsa_writer][writer-source-io]") {
    const auto source_bytes =
        bytes_from_text("equal memory and disk bytes become one physical placement");
    const auto disk_source = output_path("dedupe-owned-snapshot-source.nif");
    write_binary_file(disk_source, source_bytes);

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer.add_file("Meshes/Dedupe/Disk.nif", disk_source.string()).has_value());
    REQUIRE(writer.add_bytes("Meshes/Dedupe/Memory.nif", source_bytes).has_value());

    const auto archive = output_path("dedupe-owned-snapshot-shared-offset.bsa");
    REQUIRE(writer.write_to(archive.string()).has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    const auto& disk = require_entry(opened.value(), "Meshes/Dedupe/Disk.nif");
    const auto& memory = require_entry(opened.value(), "Meshes/Dedupe/Memory.nif");
    CHECK(disk.payload_offset == memory.payload_offset);
    CHECK(disk.stored_size == memory.stored_size);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Disk.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Memory.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer dedupes matching compressed disk and memory entries",
          "[unit][tes4_bsa_writer][writer-source-io]") {
    const std::vector<std::byte> source_bytes(32U * 1024U, std::byte{0x41});
    const auto disk_source = output_path("dedupe-compressed-owned-source.nif");
    write_binary_file(disk_source, source_bytes);

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(writer
                .add_file("Meshes/Dedupe/CompressedDisk.nif", disk_source.string(),
                          libbsa::entry_compression_policy::compressed)
                .has_value());
    REQUIRE(writer
                .add_bytes("Meshes/Dedupe/CompressedMemory.nif", source_bytes,
                           libbsa::entry_compression_policy::compressed)
                .has_value());

    const auto archive = output_path("dedupe-compressed-disk-memory.bsa");
    REQUIRE(writer.write_to(archive.string()).has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    const auto& disk = require_entry(opened.value(), "Meshes/Dedupe/CompressedDisk.nif");
    const auto& memory = require_entry(opened.value(), "Meshes/Dedupe/CompressedMemory.nif");
    CHECK(disk.compression == libbsa::entry_compression::deflate);
    CHECK(memory.compression == libbsa::entry_compression::deflate);
    CHECK(disk.payload_offset == memory.payload_offset);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/CompressedDisk.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/CompressedMemory.nif", source_bytes);
}

TEST_CASE(
    "TES4 BSA writer does not dedupe matching source bytes with "
    "different compression encodings",
    "[unit][tes4_bsa_writer]") {
    const auto source_bytes =
        bytes_from_text("same source but raw and compressed stored bytes differ");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    REQUIRE(
        writer
            .add_bytes("Meshes/Dedupe/Raw.nif", source_bytes, libbsa::entry_compression_policy::raw)
            .has_value());
    REQUIRE(writer
                .add_bytes("Meshes/Dedupe/Compressed.nif", source_bytes,
                           libbsa::entry_compression_policy::compressed)
                .has_value());

    const auto archive = output_path("dedupe-compression-mismatch.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& raw = require_entry(opened.value(), "Meshes/Dedupe/Raw.nif");
    const auto& compressed = require_entry(opened.value(), "Meshes/Dedupe/Compressed.nif");
    CHECK(raw.payload_offset != compressed.payload_offset);
    CHECK(raw.compression == libbsa::entry_compression::none);
    CHECK(compressed.compression == libbsa::entry_compression::deflate);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Raw.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Compressed.nif", source_bytes);
}

TEST_CASE(
    "TES4 BSA writer does not dedupe matching source bytes with "
    "different embedded-name prefixes",
    "[unit][tes4_bsa_writer]") {
    const auto source_bytes =
        bytes_from_text("same source but embedded prefixes include file names");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.embed_file_names = true;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    const auto first_source = output_path("dedupe-embedded-prefix-disk-source.nif");
    write_binary_file(first_source, source_bytes);
    REQUIRE(writer.add_file("Meshes/Dedupe/First.nif", first_source.string()).has_value());
    REQUIRE(writer.add_bytes("Meshes/Dedupe/Second.nif", source_bytes).has_value());

    const auto archive = output_path("dedupe-embedded-name-mismatch.bsa");
    auto written = writer.write_to(archive.string());
    REQUIRE(written.has_value());

    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());

    const auto& first = require_entry(opened.value(), "Meshes/Dedupe/First.nif");
    const auto& second = require_entry(opened.value(), "Meshes/Dedupe/Second.nif");
    CHECK(first.payload_offset != second.payload_offset);
    CHECK(first.has_embedded_name);
    CHECK(second.has_embedded_name);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/First.nif", source_bytes);
    require_extracted_bytes(opened.value(), "Meshes/Dedupe/Second.nif", source_bytes);
}

TEST_CASE("TES4 BSA writer places payloads after header, records, folder blocks, and file names",
          "[unit][tes4_bsa_writer][physical-layout][payload_placement]") {
    constexpr std::size_t header_size = 36U;
    constexpr std::size_t folder_record_size = 16U;
    constexpr std::size_t file_record_size = 16U;

    const auto payload = bytes_from_text("shared");
    const auto ordered_names = sort_names_by_tes4_hash({"A.nif", "B.nif"});
    const auto first_path = "Meshes/" + ordered_names[0];
    const auto second_path = "Meshes/" + ordered_names[1];

    // One "Meshes" folder block: bzstring folder name (length prefix + name +
    // terminator) followed by one 16-byte file record per entry.
    const std::size_t folder_block_size =
        std::string_view{"Meshes"}.size() + 2U + (2U * file_record_size);
    const std::size_t total_file_name_length =
        (ordered_names[0].size() + 1U) + (ordered_names[1].size() + 1U);
    const auto expected_base_offset = static_cast<std::uint64_t>(
        header_size + folder_record_size + folder_block_size + total_file_name_length);

    SECTION("deduplicate_payloads disabled advances sequentially from exact base offset") {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = false;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(second_path, payload).has_value());
        REQUIRE(writer.add_bytes(first_path, payload).has_value());

        const auto archive = output_path("wire-layout-base-offset-distinct.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());
        const auto metadata = opened.value().metadata();
        REQUIRE(metadata.has_value());
        CHECK(metadata.value().file_count == 2U);

        const auto first = require_entry(opened.value(), first_path);
        const auto second = require_entry(opened.value(), second_path);
        CHECK(first.payload_offset == expected_base_offset);
        CHECK(second.payload_offset == expected_base_offset + payload.size());
        CHECK(bytes.size() == expected_base_offset + (2U * payload.size()));
        require_extracted_bytes(opened.value(), first_path, payload);
        require_extracted_bytes(opened.value(), second_path, payload);
    }

    SECTION("deduplicate_payloads enabled shares base offset while keeping both file records") {
        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = true;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(second_path, payload).has_value());
        REQUIRE(writer.add_bytes(first_path, payload).has_value());

        const auto archive = output_path("wire-layout-base-offset-shared.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());
        const auto metadata = opened.value().metadata();
        REQUIRE(metadata.has_value());
        // Sharing must not change record geometry: both entries remain files.
        CHECK(metadata.value().file_count == 2U);

        const auto first = require_entry(opened.value(), first_path);
        const auto second = require_entry(opened.value(), second_path);
        CHECK(first.payload_offset == expected_base_offset);
        CHECK(second.payload_offset == expected_base_offset);
        CHECK(bytes.size() == expected_base_offset + payload.size());
        require_extracted_bytes(opened.value(), first_path, payload);
        require_extracted_bytes(opened.value(), second_path, payload);
    }
}

TEST_CASE("TES4 BSA writer preserves first-occurrence shared placement across hash-sorted entries",
          "[unit][tes4_bsa_writer][physical-layout][dedupe]") {
    constexpr std::size_t header_size = 36U;
    constexpr std::size_t folder_record_size = 16U;
    constexpr std::size_t file_record_size = 16U;

    const auto shared = bytes_from_text("shared");
    const auto unique = bytes_from_text("different");
    const auto ordered_names = sort_names_by_tes4_hash({"A.nif", "B.nif", "C.nif"});
    const auto first_path = "Meshes/" + ordered_names[0];
    const auto second_path = "Meshes/" + ordered_names[1];
    const auto third_path = "Meshes/" + ordered_names[2];

    const std::size_t folder_block_size =
        std::string_view{"Meshes"}.size() + 2U + (3U * file_record_size);
    const std::size_t total_file_name_length = (ordered_names[0].size() + 1U) +
                                               (ordered_names[1].size() + 1U) +
                                               (ordered_names[2].size() + 1U);
    const auto expected_base_offset = static_cast<std::uint64_t>(
        header_size + folder_record_size + folder_block_size + total_file_name_length);

    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.deduplicate_payloads = true;
    options.overwrite_existing = true;
    libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

    // Add out of hash order to prove hash-sorted record order drives placement:
    // ordered_names[0] ("shared") owns the shared location that ordered_names[2]
    // ("shared") reuses, while ordered_names[1] ("different") trails immediately.
    REQUIRE(writer.add_bytes(third_path, shared).has_value());
    REQUIRE(writer.add_bytes(second_path, unique).has_value());
    REQUIRE(writer.add_bytes(first_path, shared).has_value());

    const auto archive = output_path("wire-layout-first-occurrence-shared.bsa");
    REQUIRE(writer.write_to(archive.string()).has_value());

    const auto bytes = read_binary_file(archive);
    auto opened = libbsa::archive_reader::open(archive.string());
    REQUIRE(opened.has_value());
    const auto metadata = opened.value().metadata();
    REQUIRE(metadata.has_value());
    CHECK(metadata.value().file_count == 3U);

    const auto first = require_entry(opened.value(), first_path);
    const auto second = require_entry(opened.value(), second_path);
    const auto third = require_entry(opened.value(), third_path);

    CHECK(first.stored_size == shared.size());
    CHECK(second.stored_size == unique.size());
    CHECK(third.stored_size == shared.size());
    CHECK(first.payload_offset == expected_base_offset);
    CHECK(third.payload_offset == first.payload_offset);
    CHECK(second.payload_offset == first.payload_offset + shared.size());
    CHECK(bytes.size() == second.payload_offset + unique.size());

    require_extracted_bytes(opened.value(), first_path, shared);
    require_extracted_bytes(opened.value(), second_path, unique);
    require_extracted_bytes(opened.value(), third_path, shared);
}

TEST_CASE("TES4 BSA writer emits profile-selected header, flags, folder record bytes, and offsets",
          "[unit][tes4_bsa_writer][physical-layout]") {
    constexpr std::size_t header_size = 36U;
    const auto meshes_hash = libbsa::detail::hash_tes4("Meshes", {});

    auto make_legacy_folder_record = [meshes_hash](std::uint32_t offset) {
        std::vector<std::byte> record;
        record.reserve(16U);
        append_u64_le(record, meshes_hash);
        append_u32_le(record, 1U);
        append_u32_le(record, offset);
        return record;
    };
    auto make_sse_folder_record = [meshes_hash](std::uint64_t offset) {
        std::vector<std::byte> record;
        record.reserve(24U);
        append_u64_le(record, meshes_hash);
        append_u32_le(record, 1U);
        append_u32_le(record, 0U);
        append_u64_le(record, offset);
        return record;
    };

    struct profile_expectation {
        libbsa::tes4_bsa_target target;
        std::uint32_t version;
        std::uint32_t archive_flags;
        std::vector<std::byte> folder_record;
        std::uint64_t payload_offset;
    };

    const std::array expectations{
        profile_expectation{libbsa::tes4_bsa_target::oblivion, 103U, 0x0003U,
                            make_legacy_folder_record(58U), 82U},
        profile_expectation{libbsa::tes4_bsa_target::fallout3, 104U, 0x0103U,
                            make_legacy_folder_record(58U), 82U},
        profile_expectation{libbsa::tes4_bsa_target::skyrim_se, 105U, 0x0103U,
                            make_sse_folder_record(66U), 90U},
    };

    const auto payload = bytes_from_text("data");
    libbsa::tes4_bsa_writer_options options;
    options.compression_policy = libbsa::archive_compression_policy::all_raw;
    options.embed_file_names = true;
    options.overwrite_existing = true;

    for (const auto& expected : expectations) {
        libbsa::tes4_bsa_writer writer{expected.target, options};
        REQUIRE(writer.add_bytes("Meshes/A.nif", payload).has_value());

        const auto archive =
            output_path("wire-layout-profile-v" + std::to_string(expected.version) + ".bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        REQUIRE(bytes.size() >= header_size + expected.folder_record.size());
        CHECK(read_u32_le_at(bytes, 4U) == expected.version);
        CHECK(read_u32_le_at(bytes, 12U) == expected.archive_flags);
        CHECK(read_u32_le_at(bytes, 24U) == 7U);  // "Meshes\0" (bzstring prefix excluded)
        CHECK(read_u32_le_at(bytes, 28U) == 6U);  // "A.nif\0"
        CHECK(std::vector<std::byte>{
                  bytes.begin() + static_cast<std::ptrdiff_t>(header_size),
                  bytes.begin() +
                      static_cast<std::ptrdiff_t>(header_size + expected.folder_record.size())} ==
              expected.folder_record);

        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());
        const auto entry = require_entry(opened.value(), "Meshes/A.nif");
        CHECK(entry.payload_offset == expected.payload_offset);
        require_extracted_bytes(opened.value(), "Meshes/A.nif", payload);
    }
}

TEST_CASE("TES4 BSA writer applies the zero-length Payload Placement cursor matrix",
          "[unit][tes4_bsa_writer][physical-layout][payload_placement]") {
    constexpr std::size_t header_size = 36U;
    constexpr std::size_t folder_record_size = 16U;
    constexpr std::size_t file_record_size = 16U;

    const auto non_empty = bytes_from_text("payload");
    const std::vector<std::byte> empty{};

    SECTION("mixed {empty, non-empty, empty} without sharing follows cursor without advancing") {
        const auto ordered_names =
            sort_names_by_tes4_hash({"EmptyA.nif", "Middle.nif", "EmptyB.nif"});
        const auto leading_path = "Meshes/" + ordered_names[0];
        const auto middle_path = "Meshes/" + ordered_names[1];
        const auto trailing_path = "Meshes/" + ordered_names[2];

        const std::size_t folder_block_size =
            std::string_view{"Meshes"}.size() + 2U + (3U * file_record_size);
        const std::size_t total_file_name_length = (ordered_names[0].size() + 1U) +
                                                   (ordered_names[1].size() + 1U) +
                                                   (ordered_names[2].size() + 1U);
        const auto expected_base_offset = static_cast<std::uint64_t>(
            header_size + folder_record_size + folder_block_size + total_file_name_length);

        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = false;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(leading_path, empty).has_value());
        REQUIRE(writer.add_bytes(middle_path, non_empty).has_value());
        REQUIRE(writer.add_bytes(trailing_path, empty).has_value());

        const auto archive = output_path("wire-layout-zero-mixed-no-dedupe.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto leading = require_entry(opened.value(), leading_path);
        const auto middle = require_entry(opened.value(), middle_path);
        const auto trailing = require_entry(opened.value(), trailing_path);

        CHECK(leading.stored_size == 0U);
        CHECK(middle.stored_size == non_empty.size());
        CHECK(trailing.stored_size == 0U);
        CHECK(leading.payload_offset == expected_base_offset);
        CHECK(middle.payload_offset == expected_base_offset);
        CHECK(trailing.payload_offset == expected_base_offset + non_empty.size());
        CHECK(bytes.size() == expected_base_offset + non_empty.size());

        require_extracted_bytes(opened.value(), leading_path, empty);
        require_extracted_bytes(opened.value(), middle_path, non_empty);
        require_extracted_bytes(opened.value(), trailing_path, empty);
    }

    SECTION("mixed {empty, non-empty, empty} with sharing lets sharing outrank the cursor") {
        const auto ordered_names =
            sort_names_by_tes4_hash({"EmptyA.nif", "Middle.nif", "EmptyB.nif"});
        const auto leading_path = "Meshes/" + ordered_names[0];
        const auto middle_path = "Meshes/" + ordered_names[1];
        const auto trailing_path = "Meshes/" + ordered_names[2];

        const std::size_t folder_block_size =
            std::string_view{"Meshes"}.size() + 2U + (3U * file_record_size);
        const std::size_t total_file_name_length = (ordered_names[0].size() + 1U) +
                                                   (ordered_names[1].size() + 1U) +
                                                   (ordered_names[2].size() + 1U);
        const auto expected_base_offset = static_cast<std::uint64_t>(
            header_size + folder_record_size + folder_block_size + total_file_name_length);

        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = true;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(leading_path, empty).has_value());
        REQUIRE(writer.add_bytes(middle_path, non_empty).has_value());
        REQUIRE(writer.add_bytes(trailing_path, empty).has_value());

        const auto archive = output_path("wire-layout-zero-mixed-dedupe.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto leading = require_entry(opened.value(), leading_path);
        const auto middle = require_entry(opened.value(), middle_path);
        const auto trailing = require_entry(opened.value(), trailing_path);

        CHECK(leading.stored_size == 0U);
        CHECK(middle.stored_size == non_empty.size());
        CHECK(trailing.stored_size == 0U);
        CHECK(leading.payload_offset == expected_base_offset);
        CHECK(middle.payload_offset == expected_base_offset);
        CHECK(trailing.payload_offset == expected_base_offset);
        CHECK(bytes.size() == expected_base_offset + non_empty.size());

        require_extracted_bytes(opened.value(), leading_path, empty);
        require_extracted_bytes(opened.value(), middle_path, non_empty);
        require_extracted_bytes(opened.value(), trailing_path, empty);
    }

    SECTION("empty-only {empty, empty} without sharing keeps both at base offset (EOF)") {
        const auto ordered_names = sort_names_by_tes4_hash({"EmptyA.nif", "EmptyB.nif"});
        const auto first_path = "Meshes/" + ordered_names[0];
        const auto second_path = "Meshes/" + ordered_names[1];

        const std::size_t folder_block_size =
            std::string_view{"Meshes"}.size() + 2U + (2U * file_record_size);
        const std::size_t total_file_name_length =
            (ordered_names[0].size() + 1U) + (ordered_names[1].size() + 1U);
        const auto expected_base_offset = static_cast<std::uint64_t>(
            header_size + folder_record_size + folder_block_size + total_file_name_length);

        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = false;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(first_path, empty).has_value());
        REQUIRE(writer.add_bytes(second_path, empty).has_value());

        const auto archive = output_path("wire-layout-zero-only-no-dedupe.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto first = require_entry(opened.value(), first_path);
        const auto second = require_entry(opened.value(), second_path);

        CHECK(first.stored_size == 0U);
        CHECK(second.stored_size == 0U);
        CHECK(first.payload_offset == expected_base_offset);
        CHECK(second.payload_offset == expected_base_offset);
        CHECK(bytes.size() == expected_base_offset);

        require_extracted_bytes(opened.value(), first_path, empty);
        require_extracted_bytes(opened.value(), second_path, empty);
    }

    SECTION("empty-only {empty, empty} with sharing keeps both at base offset (EOF)") {
        const auto ordered_names = sort_names_by_tes4_hash({"EmptyA.nif", "EmptyB.nif"});
        const auto first_path = "Meshes/" + ordered_names[0];
        const auto second_path = "Meshes/" + ordered_names[1];

        const std::size_t folder_block_size =
            std::string_view{"Meshes"}.size() + 2U + (2U * file_record_size);
        const std::size_t total_file_name_length =
            (ordered_names[0].size() + 1U) + (ordered_names[1].size() + 1U);
        const auto expected_base_offset = static_cast<std::uint64_t>(
            header_size + folder_record_size + folder_block_size + total_file_name_length);

        libbsa::tes4_bsa_writer_options options;
        options.compression_policy = libbsa::archive_compression_policy::all_raw;
        options.deduplicate_payloads = true;
        options.overwrite_existing = true;
        libbsa::tes4_bsa_writer writer{libbsa::tes4_bsa_target::fallout3, options};

        REQUIRE(writer.add_bytes(first_path, empty).has_value());
        REQUIRE(writer.add_bytes(second_path, empty).has_value());

        const auto archive = output_path("wire-layout-zero-only-dedupe.bsa");
        REQUIRE(writer.write_to(archive.string()).has_value());

        const auto bytes = read_binary_file(archive);
        auto opened = libbsa::archive_reader::open(archive.string());
        REQUIRE(opened.has_value());

        const auto first = require_entry(opened.value(), first_path);
        const auto second = require_entry(opened.value(), second_path);

        CHECK(first.stored_size == 0U);
        CHECK(second.stored_size == 0U);
        CHECK(first.payload_offset == expected_base_offset);
        CHECK(second.payload_offset == expected_base_offset);
        CHECK(bytes.size() == expected_base_offset);

        require_extracted_bytes(opened.value(), first_path, empty);
        require_extracted_bytes(opened.value(), second_path, empty);
    }
}

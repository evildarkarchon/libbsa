#pragma once

/// Shared RAII temporary-archive fixture for reader unit tests.
///
/// Header-only because `copy_generated` and `write` invoke Catch2 `REQUIRE`
/// macros inside an active test body.

#include "unit/test_source_root.hpp"

#include <catch2/catch_test_macros.hpp>

#include <process.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace libbsa::tests {

/// Owns one temporary archive file inside the test process's private temp root.
///
/// Committed generated fixtures and local retail archives are never modified;
/// tests copy or write synthetic bytes into this private host file and the
/// destructor removes only this fixture on scope exit, including after failed
/// assertions.
class scoped_temp_archive final {
   public:
    /// Allocates a path unique across concurrent test processes and fixture
    /// instances under `std::filesystem::temp_directory_path()`.
    ///
    /// @param stem Filename prefix identifying the test family.
    /// @param extension File extension including the leading dot (e.g. ".bsa", ".ba2").
    scoped_temp_archive(std::string_view stem, std::string_view extension) {
        static std::atomic_uint64_t sequence{0U};
        path_ = std::filesystem::temp_directory_path() /
                (std::string{stem} + "-" + std::to_string(static_cast<std::uint64_t>(::_getpid())) +
                 "-" + std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) +
                 std::string{extension});
    }

    /// Removes only this temporary fixture on scope exit, ignoring errors if
    /// the test already deleted it.
    ~scoped_temp_archive() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    scoped_temp_archive(const scoped_temp_archive&) = delete;
    scoped_temp_archive& operator=(const scoped_temp_archive&) = delete;
    scoped_temp_archive(scoped_temp_archive&&) = delete;
    scoped_temp_archive& operator=(scoped_temp_archive&&) = delete;

    /// Returns the host path owned by this fixture.
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    /// Returns the host path encoded as UTF-8 for public `libbsa` string APIs.
    [[nodiscard]] std::string utf8_path() const {
        const auto utf8 = path_.u8string();
        return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
    }

    /// Copies a committed generated archive fixture to this private mutable host file.
    void copy_generated(std::string_view filename) const {
        const auto source =
            source_root() / "tests" / "fixtures" / "generated" / "archives" / filename;
        REQUIRE(std::filesystem::copy_file(source, path_));
    }

    /// Replaces this fixture's contents with exactly `bytes`.
    void write(std::span<const std::byte> bytes) const {
        std::ofstream output{path_, std::ios::binary | std::ios::trunc};
        REQUIRE(output.is_open());
        output.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size()));
        REQUIRE(output.good());
    }

   private:
    std::filesystem::path path_;
};

}  // namespace libbsa::tests

#include "formats/bsa/bsa_archive_opening.hpp"

#include "formats/bsa/tes3_bsa_parser.hpp"
#include "formats/bsa/tes4_bsa_constants.hpp"
#include "formats/bsa/tes4_bsa_parser.hpp"
#include "formats/bsa/tes4_bsa_profile.hpp"

#include <detail/binary_io.hpp>

#include <array>
#include <cstddef>
#include <span>
#include <utility>

namespace libbsa::formats::bsa {
namespace {

constexpr std::uint32_t tes3_magic_version = 0x00000100U;

detail::host_file_context bsa_archive_observation_context() noexcept {
    return {"failed to open BSA archive observation",
            "failed to determine BSA archive observation size",
            "failed while reading BSA archive metadata",
            "BSA archive changed during metadata reading", "BSA archive metadata"};
}

}  // namespace

result<opened_bsa_archive> open_bsa_archive(detail::host_file_observation observation) {
    // The earlier BSA/BA2 probe only selects a candidate family. Resolve the
    // authoritative magic/version here, from the same observation as all tables.
    std::array<std::byte, 8U> prefix{};
    auto prefix_size = observation.read_prefix_into(prefix);
    if (!prefix_size) {
        return prefix_size.error();
    }
    detail::binary_reader reader{std::span<const std::byte>{prefix}.first(prefix_size.value())};
    auto magic = reader.read_u32_le();
    if (!magic) {
        return magic.error();
    }
    if (magic.value() == tes3_magic_version) {
        return materialize_tes3_bsa_archive(observation);
    }
    if (magic.value() != tes4_bsa_magic) {
        return error{error_code::unsupported, "archive bytes do not start with BSA magic"};
    }
    auto version = reader.read_u32_le();
    if (!version) {
        return version.error();
    }
    // Unsupported versions must still win over truncation of the remaining
    // TES4 fixed header, matching the previous file-parser ordering.
    auto profile = make_tes4_bsa_profile_from_header(version.value());
    if (!profile) {
        return profile.error();
    }
    return materialize_tes4_bsa_archive(observation, profile.value());
}

result<opened_bsa_archive> open_bsa_archive(const detail::host_file_path& host_path) {
    // The reference observes metadata through one fmShareDenyWrite stream
    // (wbBSArchive.pas:1077). Our Host File Observation also denies delete
    // access; ownership ends at materialization, rather than the public reader
    // lifetime.
    auto observation =
        detail::host_file_observation::open(host_path, bsa_archive_observation_context());
    if (!observation) {
        return observation.error();
    }
    return open_bsa_archive(std::move(observation).value());
}

}  // namespace libbsa::formats::bsa

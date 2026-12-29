#include "formats/ba2/ba2_archive_opening.hpp"

#include "formats/ba2/ba2_archive_header.hpp"
#include "formats/ba2/ba2_constants.hpp"
#include "formats/ba2/ba2_dx10_parser.hpp"
#include "formats/ba2/ba2_gnrl_parser.hpp"

#include <detail/host_file.hpp>

#include <array>
#include <cstddef>
#include <span>

namespace libbsa::formats::ba2 {
namespace {

/// Reads the bounded fixed-header prefix needed by every supported BA2 version.
result<ba2_archive_header> read_authoritative_header(
    const detail::host_file_observation& observation) {
    std::array<std::byte, ba2_starfield_v3_header_size> header_buffer{};
    auto read_count = observation.read_prefix_into(header_buffer);
    if (!read_count) {
        return read_count.error();
    }
    return decode_ba2_archive_header(
        std::span<const std::byte>{header_buffer.data(), read_count.value()}, observation.size());
}

}  // namespace

result<opened_ba2_archive> open_ba2_archive(detail::host_file_observation observation) {
    auto header = read_authoritative_header(observation);
    if (!header) {
        return header.error();
    }

    if (header.value().profile().is_dx10()) {
        return materialize_ba2_dx10_archive(observation, header.value());
    }

    return materialize_ba2_gnrl_archive(observation, header.value());
}

}  // namespace libbsa::formats::ba2

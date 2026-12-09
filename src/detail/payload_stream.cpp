#include <detail/payload_stream.hpp>

#include <detail/byte_vector.hpp>

#include <libbsa/archive.hpp>

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

namespace libbsa::detail {

namespace {

result<std::size_t> checked_payload_size(std::uint64_t value, std::string_view description) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return libbsa::error{libbsa::error_code::format_error,
                             std::string{description} + " exceeds platform limits"};
    }
    return static_cast<std::size_t>(value);
}

}  // namespace

result<std::size_t> checked_materialized_payload_size(std::uint64_t value,
                                                      std::string_view description) {
    auto checked = checked_payload_size(value, description);
    if (!checked) {
        return checked.error();
    }
    if (checked.value() > std::vector<std::byte>{}.max_size()) {
        return byte_vector_allocation_error(description);
    }
    return checked.value();
}

result<void> write_payload_exact(libbsa::payload_sink& sink, std::span<const std::byte> bytes,
                                 std::string_view description) {
    auto written = sink.write(bytes);
    if (!written) {
        return written.error();
    }
    if (written.value() != bytes.size()) {
        return libbsa::error{libbsa::error_code::io_error,
                             std::string{description} + " sink accepted a partial chunk"};
    }
    return {};
}

result<void> write_payload_chunks(libbsa::payload_sink& sink, std::span<const std::byte> bytes,
                                  std::size_t chunk_size, std::string_view description) {
    if (chunk_size == 0) {
        return libbsa::error{libbsa::error_code::invalid_argument,
                             std::string{description} + " chunk size must be nonzero"};
    }

    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = std::min(chunk_size, bytes.size() - offset);
        auto written = write_payload_exact(sink, bytes.subspan(offset, count), description);
        if (!written) {
            return written.error();
        }
        offset += count;
    }
    return {};
}

}  // namespace libbsa::detail

#include "formats/ba2/ba2_gnrl_reader.hpp"

#include "formats/ba2/ba2_profile.hpp"

#include <detail/compression_router.hpp>
#include <detail/host_file.hpp>
#include <detail/payload_stream.hpp>

namespace libbsa::formats::ba2 {
namespace {

detail::host_file_context ba2_gnrl_extraction_host_context() noexcept {
    return detail::host_file_context{"failed to open BA2 archive host path for extraction",
                                     "failed to inspect BA2 archive host path for extraction",
                                     "failed while reading BA2 archive payload",
                                     "BA2 archive host path changed while reading payload",
                                     "BA2 archive payload bytes"};
}

result<void> stream_raw_payload(const detail::host_file_path& host_path,
                                const entry_metadata& entry, payload_sink& sink) {
    if (entry.raw_size != entry.stored_size) {
        return error{error_code::format_error,
                     "BA2 GNRL raw payload size does not match stored size"};
    }

    auto observation =
        detail::host_file_observation::open(host_path, ba2_gnrl_extraction_host_context());
    if (!observation) {
        return observation.error();
    }
    return observation.value().stream(
        detail::observed_range{entry.payload_offset, entry.stored_size, "BA2 GNRL entry payload"},
        detail::payload_sink_consumer{sink, "BA2 GNRL entry payload"});
}

result<void> extract_compressed_payload(const detail::host_file_path& host_path,
                                        const entry_metadata& entry, payload_sink& sink) {
    auto observation =
        detail::host_file_observation::open(host_path, ba2_gnrl_extraction_host_context());
    if (!observation) {
        return observation.error();
    }

    auto method = ba2_compressed_payload_method(ba2_subtype::gnrl, entry.compression);
    if (!method) {
        return method.error();
    }
    // Corrupt BA2 compressed payloads are malformed archive bytes, so preserve
    // the codec's stable format_error result instead of attempting partial
    // extraction.
    return detail::decompress_payload_exact_to_sink(
        method.value(), observation.value(),
        detail::observed_range{entry.payload_offset, entry.stored_size,
                               "BA2 GNRL compressed payload"},
        entry.raw_size, sink);
}

}  // namespace

result<void> extract_ba2_gnrl_payload(const detail::host_file_path& host_path,
                                      const entry_metadata& entry, payload_sink& sink) {
    if (entry.has_embedded_name || entry.embedded_name_prefix_size != 0U) {
        return error{error_code::format_error,
                     "BA2 GNRL entries must not carry embedded-name prefixes"};
    }
    if (entry.compression == entry_compression::none) {
        return stream_raw_payload(host_path, entry, sink);
    }
    return extract_compressed_payload(host_path, entry, sink);
}

}  // namespace libbsa::formats::ba2

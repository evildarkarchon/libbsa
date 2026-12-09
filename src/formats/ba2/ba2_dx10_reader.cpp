#include "formats/ba2/ba2_dx10_reader.hpp"

#include "formats/ba2/ba2_profile.hpp"

#include <detail/compression_router.hpp>
#include <detail/host_file.hpp>
#include <detail/payload_stream.hpp>

#include "texture/dds_layout.hpp"

namespace libbsa::formats::ba2 {
namespace {

detail::host_file_context ba2_dx10_extraction_host_context() noexcept {
    return detail::host_file_context{
        "failed to open BA2 archive host path for DX10 extraction",
        "failed to inspect BA2 archive host path for DX10 extraction",
        "failed while reading BA2 DX10 chunk payload",
        "BA2 archive host path changed while reading DX10 chunk payload", "BA2 DX10 payload bytes"};
}

result<void> stream_raw_chunk(const detail::host_file_observation& observation,
                              const texture_chunk_metadata& chunk, payload_sink& sink) {
    if (chunk.raw_size != chunk.stored_size) {
        return error{error_code::format_error,
                     "BA2 DX10 raw chunk size does not match stored size"};
    }
    return observation.stream(
        detail::observed_range{chunk.payload_offset, chunk.stored_size, "BA2 DX10 chunk payload"},
        detail::payload_sink_consumer{sink, "BA2 DX10 chunk payload"});
}

result<void> extract_compressed_chunk(const detail::host_file_observation& observation,
                                      const texture_chunk_metadata& chunk, payload_sink& sink) {
    auto method = ba2_compressed_payload_method(ba2_subtype::dx10, chunk.compression);
    if (!method) {
        return method.error();
    }
    // D-32: every compressed texture chunk must decode to exactly the
    // parser-declared raw size.
    return detail::decompress_payload_exact_to_sink(
        method.value(), observation,
        detail::observed_range{chunk.payload_offset, chunk.stored_size,
                               "BA2 DX10 compressed chunk"},
        chunk.raw_size, sink);
}

}  // namespace

result<void> extract_ba2_dx10_payload(const detail::host_file_path& host_path,
                                      const entry_metadata& entry, payload_sink& sink) {
    if (!entry.texture.has_value()) {
        return error{error_code::format_error, "BA2 DX10 extraction requires texture metadata"};
    }
    if (entry.has_embedded_name || entry.embedded_name_prefix_size != 0U) {
        return error{error_code::format_error,
                     "BA2 DX10 entries must not carry embedded-name prefixes"};
    }

    texture::dds_texture_layout layout{entry.texture->width,      entry.texture->height,
                                       entry.texture->mip_count,  entry.texture->dxgi_format,
                                       entry.texture->array_size, entry.texture->is_cubemap};
    auto header = texture::build_dds_dxt10_header(layout);
    if (!header) {
        return header.error();
    }

    // D-13/D-30: write the reconstructed DDS header first and keep later work
    // bounded to one chunk.
    auto wrote_header = detail::write_payload_exact(sink, header.value(), "BA2 DX10 DDS header");
    if (!wrote_header) {
        return wrote_header.error();
    }

    auto observation =
        detail::host_file_observation::open(host_path, ba2_dx10_extraction_host_context());
    if (!observation) {
        return observation.error();
    }

    // D-12: DirectXTex validation is intentionally not called here; tests
    // validate returned DDS bytes. D-15: entry.texture->chunks is already ordered
    // by the parser's logical_texture_segment/ source_chunk_index mapping, so
    // extraction reads parser-validated source chunks instead of raw order. D-31:
    // chunk compression comes from parsed metadata, never the texture's archive
    // path or extension.
    for (const auto& chunk : entry.texture->chunks) {
        if (chunk.compression == entry_compression::none) {
            auto streamed = stream_raw_chunk(observation.value(), chunk, sink);
            if (!streamed) {
                return streamed.error();
            }
            continue;
        }
        auto extracted = extract_compressed_chunk(observation.value(), chunk, sink);
        if (!extracted) {
            return extracted.error();
        }
    }
    return {};
}

}  // namespace libbsa::formats::ba2

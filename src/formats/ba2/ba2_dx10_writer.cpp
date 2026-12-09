#include "formats/ba2/ba2_dx10_writer.hpp"

#include "formats/ba2/ba2_archive_serialization.hpp"
#include "formats/ba2/ba2_dx10_layout.hpp"
#include "formats/ba2/ba2_dx10_prepare.hpp"
#include "formats/ba2/ba2_profile.hpp"

#include <detail/host_file_path.hpp>
#include <detail/writer_publish.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace libbsa {

struct ba2_dx10_writer::state {
    ba2_dx10_target target;
    ba2_dx10_writer_options options;
    std::vector<formats::ba2::ba2_dx10_writer_entry> entries;
    std::filesystem::path snapshot_dir;
    bool consumed{false};

    state(ba2_dx10_target selected_target, ba2_dx10_writer_options selected_options)
        : target(selected_target), options(selected_options) {}

    /// Removes the writer-owned snapshot directory without changing the primary
    /// result that triggered cleanup.
    void cleanup_snapshot_dir() noexcept {
        std::error_code fs_error;
        // D-10 keeps cleanup best-effort so validation, write, or publish failures
        // remain visible to callers.
        if (!snapshot_dir.empty()) {
            std::filesystem::remove_all(snapshot_dir, fs_error);
            snapshot_dir.clear();
        }
    }

    ~state() {
        // Destruction remains a safety net for abandoned writers that never reached
        // write_to cleanup.
        cleanup_snapshot_dir();
    }
};

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_target target)
    : ba2_dx10_writer(target, ba2_dx10_writer_options{}) {}

ba2_dx10_writer::~ba2_dx10_writer() = default;

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_writer&&) noexcept = default;

ba2_dx10_writer& ba2_dx10_writer::operator=(ba2_dx10_writer&&) noexcept = default;

ba2_dx10_writer::ba2_dx10_writer(ba2_dx10_target target, ba2_dx10_writer_options options)
    : state_(std::make_unique<state>(target, options)) {}

ba2_dx10_target ba2_dx10_writer::target() const noexcept { return state_->target; }

const ba2_dx10_writer_options& ba2_dx10_writer::options() const noexcept { return state_->options; }

result<void> ba2_dx10_writer::add_file(std::string_view archive_path,
                                       std::string_view dds_host_path) {
    if (state_->consumed) {
        return error{error_code::invalid_argument, "BA2 DX10 writer has already been consumed"};
    }
    if (dds_host_path.empty()) {
        return error{error_code::invalid_argument,
                     "BA2 DX10 DDS source host path must not be empty"};
    }

    auto profile = formats::ba2::make_ba2_profile_for_dx10_writer(state_->target, state_->options);
    if (!profile) {
        return profile.error();
    }

    const bool snapshot_dir_was_empty = state_->snapshot_dir.empty();
    auto snapshot_dir = formats::ba2::ba2_dx10_ensure_snapshot_directory(state_->snapshot_dir);
    if (!snapshot_dir) {
        return snapshot_dir.error();
    }

    auto entry = formats::ba2::ba2_dx10_make_writer_entry(
        archive_path, dds_host_path, profile.value(), state_->snapshot_dir, state_->entries.size());
    if (!entry) {
        if (snapshot_dir_was_empty) {
            state_->cleanup_snapshot_dir();
        }
        return entry.error();
    }

    // D-17 keeps add-time ownership while avoiding a long-lived full DDS byte
    // vector in writer state.
    state_->entries.push_back(std::move(entry.value()));
    return {};
}

result<void> ba2_dx10_writer::write_to(std::string_view host_path) const {
    return write_to(host_path, write_execution_options{});
}

result<void> ba2_dx10_writer::write_to(std::string_view host_path,
                                       write_execution_options execution) const {
    if (state_->consumed) {
        return error{error_code::invalid_argument, "BA2 DX10 writer has already been consumed"};
    }
    if (execution.worker_count == 0U) {
        return error{error_code::invalid_argument, "BA2 DX10 writer worker_count must be positive"};
    }
    // D-03 keeps one-shot semantics local to BA2 DX10 because snapshot files are
    // discarded after an attempt.
    state_->consumed = true;
    auto written = formats::ba2::write_ba2_dx10_archive(
        state_->target, state_->options, state_->entries, host_path, execution.worker_count);
    state_->cleanup_snapshot_dir();
    if (!written) {
        return written.error();
    }
    return {};
}

}  // namespace libbsa

namespace libbsa::formats::ba2 {

result<void> write_ba2_dx10_archive(ba2_dx10_target target, const ba2_dx10_writer_options& options,
                                    std::span<const ba2_dx10_writer_entry> entries,
                                    std::string_view output_host_path, std::uint32_t worker_count) {
    if (output_host_path.empty()) {
        return error{error_code::invalid_argument, "BA2 DX10 output host path must not be empty"};
    }

    auto profile = make_ba2_profile_for_dx10_writer(target, options);
    if (!profile) {
        return profile.error();
    }

    auto output_path = detail::resolve_host_file_path(output_host_path);
    if (!output_path) {
        return output_path.error();
    }

    auto validated = ba2_dx10_validate_entries(profile.value(), entries);
    if (!validated) {
        return validated.error();
    }

    const ba2_stored_header_fields stored_header_fields{
        options.starfield_unknown1,
        options.starfield_unknown2,
        options.starfield_compression_method,
    };

    return detail::publish_writer_output(
        output_path.value().resolved, options.overwrite_existing, "BA2 DX10 writer",
        [&](const detail::finalization_workspace& workspace) -> result<void> {
            auto prepared = ba2_dx10_prepare_entries(
                profile.value(), options.max_decoded_chunk_bytes, entries, worker_count);
            if (!prepared) {
                return prepared.error();
            }

            auto plan = ba2_dx10_plan_placements(std::move(prepared).value(), profile.value(),
                                                 options.deduplicate_payloads);
            if (!plan) {
                return plan.error();
            }

            return serialize_ba2_archive(profile.value(), stored_header_fields, plan.value(),
                                         workspace.temporary_archive_path());
        });
}

}  // namespace libbsa::formats::ba2

#include <detail/writer_publish.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <system_error>
#include <utility>

namespace libbsa::detail {
namespace {

std::string prefixed_message(std::string_view diagnostic_prefix, std::string_view message) {
    std::string composed{diagnostic_prefix};
    composed += ' ';
    composed += message;
    return composed;
}

result<bool> path_exists_noexcept(const std::filesystem::path& path,
                                  std::string_view diagnostic_prefix) {
    std::error_code fs_error;
    const bool exists = std::filesystem::exists(path, fs_error);
    if (fs_error) {
        return error{error_code::io_error,
                     prefixed_message(diagnostic_prefix, "failed to inspect output host path")};
    }
    return exists;
}

result<bool> path_is_reparse_point_noexcept(const std::filesystem::path& path,
                                            std::string_view diagnostic_prefix) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto last_error = GetLastError();
        if (last_error == ERROR_FILE_NOT_FOUND || last_error == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        return error{error_code::io_error,
                     prefixed_message(diagnostic_prefix, "failed to inspect output host path")};
    }

    // Symlinks to files can still look regular through std::filesystem, so check
    // the Windows path itself.
    return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

/// Publishes a completed temporary regular file to its final host path without
/// replacing an existing path. The operation fails if another actor already
/// owns the destination at publish time.
bool publish_file_without_replace(const std::filesystem::path& temp_path,
                                  const std::filesystem::path& output_path) {
    // MoveFileEx without MOVEFILE_REPLACE_EXISTING gives Windows' atomic
    // no-replace publish semantics.
    return MoveFileExW(temp_path.c_str(), output_path.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
}

/// Replaces an existing host file with a completed temporary regular file using
/// the platform's atomic replacement primitive. If the primitive fails, the
/// destination name remains owned by the original file.
bool replace_file_atomically(const std::filesystem::path& temp_path,
                             const std::filesystem::path& output_path) {
    return MoveFileExW(temp_path.c_str(), output_path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

result<void> validate_writer_output_path_before_publish(const std::filesystem::path& output_path,
                                                        bool overwrite_existing,
                                                        std::string_view diagnostic_prefix) {
    auto output_exists = path_exists_noexcept(output_path, diagnostic_prefix);
    if (!output_exists) {
        return output_exists.error();
    }

    if (!overwrite_existing) {
        if (output_exists.value()) {
            return error{error_code::io_error,
                         prefixed_message(diagnostic_prefix, "output host path already exists")};
        }
        return {};
    }

    auto output_is_reparse_point = path_is_reparse_point_noexcept(output_path, diagnostic_prefix);
    if (!output_is_reparse_point) {
        return output_is_reparse_point.error();
    }
    if (output_is_reparse_point.value()) {
        return error{error_code::io_error,
                     prefixed_message(diagnostic_prefix,
                                      "refuses to replace reparse-point output host path")};
    }

    if (output_exists.value()) {
        std::error_code fs_error;
        const bool is_regular = std::filesystem::is_regular_file(output_path, fs_error);
        if (fs_error || !is_regular) {
            return error{error_code::io_error,
                         prefixed_message(diagnostic_prefix,
                                          "refuses to replace non-regular output host path")};
        }
    }

    return {};
}

result<void> publish_completed_writer_output(const std::filesystem::path& temp_path,
                                             const std::filesystem::path& output_path,
                                             bool overwrite_existing,
                                             std::string_view diagnostic_prefix) {
    if (overwrite_existing) {
        auto output_is_reparse_point =
            path_is_reparse_point_noexcept(output_path, diagnostic_prefix);
        if (!output_is_reparse_point) {
            return output_is_reparse_point.error();
        }
        if (output_is_reparse_point.value()) {
            return error{error_code::io_error,
                         prefixed_message(diagnostic_prefix,
                                          "refuses to replace reparse-point output host path")};
        }

        if (!replace_file_atomically(temp_path, output_path)) {
            return error{error_code::io_error,
                         prefixed_message(diagnostic_prefix, "failed to publish output host path")};
        }
        return {};
    }

    if (!publish_file_without_replace(temp_path, output_path)) {
        return error{error_code::io_error,
                     prefixed_message(diagnostic_prefix,
                                      "failed to publish output host path without overwrite")};
    }
    return {};
}

}  // namespace

result<finalization_workspace> finalization_workspace::reserve(
    const std::filesystem::path& output_path, std::string_view diagnostic_prefix) {
    const auto parent = output_path.parent_path();
    const auto filename = output_path.filename();
    for (std::uint32_t counter = 0; counter < 64U; ++counter) {
        auto candidate_name = filename;
        candidate_name += ".libbsa-tmp-" + std::to_string(counter);
        const auto candidate = parent.empty() ? candidate_name : parent / candidate_name;
        std::error_code fs_error;
        // Isolated directories keep cleanup from touching caller-owned
        // deterministic siblings like `<archive>.tmp`.
        if (std::filesystem::create_directory(candidate, fs_error)) {
            return finalization_workspace{candidate};
        }
        if (fs_error) {
            return error{error_code::io_error,
                         prefixed_message(diagnostic_prefix,
                                          "failed to reserve temporary output directory")};
        }
    }

    return error{error_code::io_error,
                 prefixed_message(diagnostic_prefix, "exhausted temporary output directory names")};
}

finalization_workspace::finalization_workspace(std::filesystem::path workspace_path)
    : workspace_path_(std::move(workspace_path)),
      temporary_archive_path_(workspace_path_ / "archive") {}

finalization_workspace::~finalization_workspace() noexcept { cleanup(); }

finalization_workspace::finalization_workspace(finalization_workspace&& other) noexcept
    : workspace_path_(std::exchange(other.workspace_path_, {})),
      temporary_archive_path_(std::exchange(other.temporary_archive_path_, {})) {}

const std::filesystem::path& finalization_workspace::temporary_archive_path() const noexcept {
    return temporary_archive_path_;
}

std::filesystem::path finalization_workspace::snapshot_path(
    std::size_t stable_preparation_identity) const {
    return workspace_path_ / ("snapshot-" + std::to_string(stable_preparation_identity) + ".bin");
}

void finalization_workspace::cleanup() noexcept {
    if (workspace_path_.empty()) {
        return;
    }

    std::error_code fs_error;
    // Destruction runs after callback or publication outcome selection, so a
    // cleanup problem must never replace that primary result.
    std::filesystem::remove_all(workspace_path_, fs_error);
    workspace_path_.clear();
    temporary_archive_path_.clear();
}

result<void> publish_writer_output(
    const std::filesystem::path& output_path, bool overwrite_existing,
    std::string_view diagnostic_prefix,
    const std::function<result<void>(const finalization_workspace&)>& finalize) {
    if (!finalize) {
        return error{
            error_code::invalid_argument,
            prefixed_message(diagnostic_prefix, "finalization callback must not be empty")};
    }

    auto validated_output = validate_writer_output_path_before_publish(
        output_path, overwrite_existing, diagnostic_prefix);
    if (!validated_output) {
        return validated_output.error();
    }

    auto reserved_workspace = finalization_workspace::reserve(output_path, diagnostic_prefix);
    if (!reserved_workspace) {
        return reserved_workspace.error();
    }

    auto workspace = std::move(reserved_workspace).value();
    auto finalized = finalize(workspace);
    if (!finalized) {
        return finalized.error();
    }

    auto published = publish_completed_writer_output(
        workspace.temporary_archive_path(), output_path, overwrite_existing, diagnostic_prefix);
    if (!published) {
        return published.error();
    }

    return {};
}

}  // namespace libbsa::detail

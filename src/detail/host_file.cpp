#include <detail/host_file.hpp>

#include <detail/byte_vector.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace libbsa::detail {

static_assert(!std::is_copy_constructible_v<host_file_observation>);
static_assert(!std::is_copy_assignable_v<host_file_observation>);
static_assert(std::is_nothrow_move_constructible_v<host_file_observation>);
static_assert(std::is_nothrow_move_assignable_v<host_file_observation>);

namespace {

error io_error(std::string_view message) {
    return error{error_code::io_error, std::string{message}};
}

error not_open_error() {
    return error{error_code::invalid_argument, "host file observation is not open"};
}

error out_of_range_error(std::string_view description) {
    return error{error_code::format_error,
                 std::string{description} + " is outside the observed host file"};
}

}  // namespace

result<host_file_observation> host_file_observation::open(const host_file_path& host_path,
                                                          const host_file_context& context) {
    return open_native(host_path.resolved, context);
}

result<host_file_observation> host_file_observation::open_native(
    const std::filesystem::path& native_path, const host_file_context& context) {
    observation_diagnostics diagnostics{std::string{context.read_error},
                                        std::string{context.changed_error},
                                        std::string{context.allocation_description}};

    // FILE_SHARE_READ is deliberately the only sharing permission: Windows
    // applies share compatibility for the handle lifetime, which stabilizes
    // both file contents and path identity without excluding other readers.
    const auto handle = ::CreateFileW(native_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return io_error(context.open_error);
    }

    // Reject non-disk handles (such as pipes or console devices) whose sizes
    // and explicit-offset OVERLAPPED reads are not regular file observations.
    if (::GetFileType(handle) != FILE_TYPE_DISK) {
        ::CloseHandle(handle);
        return io_error(context.inspect_error);
    }

    LARGE_INTEGER size{};
    if (::GetFileSizeEx(handle, &size) == FALSE || size.QuadPart < 0) {
        // Best-effort close must not replace the more useful sizing failure.
        ::CloseHandle(handle);
        return io_error(context.inspect_error);
    }

    return host_file_observation{handle, static_cast<std::uint64_t>(size.QuadPart),
                                 std::move(diagnostics)};
}

host_file_observation::host_file_observation(void* native_handle, std::uint64_t size,
                                             observation_diagnostics diagnostics) noexcept
    : native_handle_{native_handle}, size_{size}, diagnostics_{std::move(diagnostics)} {}

host_file_observation::~host_file_observation() noexcept { close(); }

host_file_observation::host_file_observation(host_file_observation&& other) noexcept
    : native_handle_{std::exchange(other.native_handle_, nullptr)},
      size_{std::exchange(other.size_, 0U)},
      diagnostics_{std::move(other.diagnostics_)} {}

host_file_observation& host_file_observation::operator=(host_file_observation&& other) noexcept {
    if (this == &other) {
        return *this;
    }

    close();
    native_handle_ = std::exchange(other.native_handle_, nullptr);
    size_ = std::exchange(other.size_, 0U);
    diagnostics_ = std::move(other.diagnostics_);
    return *this;
}

std::uint64_t host_file_observation::size() const noexcept { return size_; }

result<std::vector<std::byte>> host_file_observation::read(observed_range range) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    if (range.offset > size_ || range.size > size_ - range.offset) {
        return out_of_range_error(range.description);
    }

    auto checked = checked_materialized_payload_size(range.size, range.description);
    if (!checked) {
        return checked.error();
    }
    auto bytes = make_byte_vector(checked.value(), range.description);
    if (!bytes) {
        return bytes.error();
    }
    if (checked.value() != 0U) {
        auto read_res = read_exact_at_offset(range.offset, bytes.value());
        if (!read_res) {
            return read_res.error();
        }
    }
    return std::move(bytes).value();
}

result<std::vector<std::byte>> host_file_observation::read(whole_file target) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    if (target.expected_size.has_value() && *target.expected_size != size_) {
        // Size changes are surfaced through caller-supplied diagnostics so each
        // archive flow keeps its existing attribution when mutable host files
        // are detected mid-operation.
        return io_error(diagnostics_.changed_error);
    }

    auto checked = checked_materialized_payload_size(size_, diagnostics_.allocation_description);
    if (!checked) {
        return checked.error();
    }
    auto bytes = make_byte_vector(checked.value(), diagnostics_.allocation_description);
    if (!bytes) {
        return bytes.error();
    }
    if (checked.value() != 0U) {
        auto read_res = read_exact_at_offset(0U, bytes.value());
        if (!read_res) {
            return read_res.error();
        }
    }
    auto exact = reject_trailing_byte_at(size_);
    if (!exact) {
        return exact.error();
    }
    return std::move(bytes).value();
}

result<void> host_file_observation::read_into(std::uint64_t offset,
                                              std::span<std::byte> destination,
                                              std::string_view description) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    const auto count = static_cast<std::uint64_t>(destination.size());
    if (offset > size_ || count > size_ - offset) {
        return out_of_range_error(description);
    }
    if (destination.empty()) {
        return {};
    }
    return read_exact_at_offset(offset, destination);
}

result<std::size_t> host_file_observation::read_prefix_into(
    std::span<std::byte> destination) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    const auto count = static_cast<std::size_t>(
        std::min<std::uint64_t>(size_, static_cast<std::uint64_t>(destination.size())));
    if (count == 0U) {
        return 0U;
    }
    auto read_res = read_exact_at_offset(0U, destination.first(count));
    if (!read_res) {
        return read_res.error();
    }
    return count;
}

result<void> host_file_observation::stream(observed_range range, chunk_consumer_ref consumer,
                                           std::size_t chunk_size) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    if (chunk_size == 0U) {
        return error{error_code::invalid_argument, "host file chunk size must be non-zero"};
    }
    if (!consumer) {
        return error{error_code::invalid_argument, "host file chunk consumer must not be empty"};
    }
    if (range.offset > size_ || range.size > size_ - range.offset) {
        return out_of_range_error(range.description);
    }
    if (range.size == 0U) {
        return {};
    }
    return stream_checked_range(range.offset, range.size, range.description, consumer, chunk_size);
}

result<void> host_file_observation::stream(whole_file target, chunk_consumer_ref consumer,
                                           std::size_t chunk_size) const {
    if (native_handle_ == nullptr) {
        return not_open_error();
    }
    if (chunk_size == 0U) {
        return error{error_code::invalid_argument, "host file chunk size must be non-zero"};
    }
    if (!consumer) {
        return error{error_code::invalid_argument, "host file chunk consumer must not be empty"};
    }
    if (target.expected_size.has_value() && *target.expected_size != size_) {
        return io_error(diagnostics_.changed_error);
    }
    if (size_ != 0U) {
        auto streamed = stream_checked_range(0U, size_, diagnostics_.allocation_description,
                                             consumer, chunk_size);
        if (!streamed) {
            return streamed.error();
        }
    }
    return reject_trailing_byte_at(size_);
}

void host_file_observation::close() noexcept {
    const auto handle = std::exchange(native_handle_, nullptr);
    size_ = 0U;
    if (handle != nullptr) {
        // Once ownership is released there is no safe retry or error channel.
        ::CloseHandle(static_cast<HANDLE>(handle));
    }
}

result<std::size_t> host_file_observation::read_at_most(std::uint64_t offset,
                                                        std::span<std::byte> output) const {
    const auto requested = static_cast<DWORD>(std::min<std::size_t>(
        output.size(), static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset & 0xFFFF'FFFFULL);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32U);
    DWORD read_count = 0U;
    if (::ReadFile(static_cast<HANDLE>(native_handle_), output.data(), requested, &read_count,
                   &position) == FALSE) {
        // Explicit-offset reads on synchronous disk handles report an EOF probe
        // as ERROR_HANDLE_EOF rather than a successful zero-byte read.
        if (::GetLastError() == ERROR_HANDLE_EOF) {
            return 0U;
        }
        return io_error(diagnostics_.read_error);
    }
    return static_cast<std::size_t>(read_count);
}

result<void> host_file_observation::read_exact_at_offset(std::uint64_t offset,
                                                         std::span<std::byte> output) const {
    while (!output.empty()) {
        auto read_res = read_at_most(offset, output);
        if (!read_res) {
            return read_res.error();
        }
        if (read_res.value() == 0U) {
            return io_error(diagnostics_.changed_error);
        }
        offset += static_cast<std::uint64_t>(read_res.value());
        output = output.subspan(read_res.value());
    }
    return {};
}

result<void> host_file_observation::stream_checked_range(std::uint64_t offset, std::uint64_t count,
                                                         std::string_view allocation_description,
                                                         chunk_consumer_ref consumer,
                                                         std::size_t chunk_size) const {
    const auto scratch_size = static_cast<std::size_t>(
        std::min<std::uint64_t>(count, static_cast<std::uint64_t>(chunk_size)));
    auto scratch = make_byte_vector(scratch_size, allocation_description);
    if (!scratch) {
        return scratch.error();
    }

    std::uint64_t current_offset = offset;
    std::uint64_t remaining = count;
    while (remaining > 0U) {
        const auto requested = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(scratch.value().size())));
        auto read_res = read_exact_at_offset(
            current_offset, std::span<std::byte>{scratch.value().data(), requested});
        if (!read_res) {
            return read_res.error();
        }
        auto handled = consumer(std::span<const std::byte>{scratch.value().data(), requested});
        if (!handled) {
            return handled.error();
        }
        current_offset += static_cast<std::uint64_t>(requested);
        remaining -= static_cast<std::uint64_t>(requested);
    }
    return {};
}

result<void> host_file_observation::reject_trailing_byte_at(std::uint64_t offset) const {
    std::byte trailing{};
    auto read_res = read_at_most(offset, std::span<std::byte>{&trailing, 1U});
    if (!read_res) {
        return read_res.error();
    }
    if (read_res.value() != 0U) {
        return io_error(diagnostics_.changed_error);
    }
    return {};
}

}  // namespace libbsa::detail

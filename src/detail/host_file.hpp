#pragma once

#include <libbsa/result.hpp>

#include <detail/host_file_path.hpp>
#include <detail/payload_stream.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace libbsa::detail {

/// Diagnostics supplied by archive-family code for shared host-file reads.
struct host_file_context {
    std::string_view open_error;
    std::string_view inspect_error;
    std::string_view read_error;
    std::string_view changed_error;
    std::string_view allocation_description;
};

/// Default scratch-buffer size used when internal code streams host-file bytes.
inline constexpr std::size_t host_file_chunk_size = 64U * 1024U;

/// Explicit byte range within an open `host_file_observation`.
struct observed_range {
    std::uint64_t offset;
    std::uint64_t size;
    std::string_view description;
};

/// Tag selecting a full-file read or stream over `[0, size())`, with an
/// optional expected-size assertion and a mandatory end-of-file probe.
struct whole_file {
    /// Selects the entire observed file without an expected-size precondition.
    constexpr whole_file() noexcept = default;

    /// Selects the entire observed file, optionally requiring that the
    /// observed size matches `expected`.
    explicit constexpr whole_file(std::optional<std::uint64_t> expected) noexcept
        : expected_size{expected} {}

    std::optional<std::uint64_t> expected_size{std::nullopt};
};

/// Owns one stateless, stable Windows observation of a disk host file.
///
/// The observation opens with `GENERIC_READ` and `FILE_SHARE_READ` only, so
/// concurrent readers remain compatible while writers and delete-capable
/// handles are excluded for the observation lifetime. Every read carries an
/// explicit 64-bit offset rather than mutating a shared file cursor.
class host_file_observation final {
   public:
    /// Opens, verifies as a disk file, and sizes one resolved host path.
    static result<host_file_observation> open(const host_file_path& host_path,
                                              const host_file_context& context);

    /// Opens, verifies as a disk file, and sizes one already-native filesystem
    /// path (such as an internal workspace path).
    static result<host_file_observation> open_native(const std::filesystem::path& native_path,
                                                     const host_file_context& context);

    /// Rejects implicit conversions from narrow or raw strings to avoid the
    /// Windows ANSI code-page trap; callers must resolve UTF-8 text via
    /// `resolve_host_file_path` or pass a `std::filesystem::path` explicitly.
    template <typename T>
    static result<host_file_observation> open_native(const T&, const host_file_context&) = delete;

    /// Releases the owned Windows handle exactly once.
    ~host_file_observation() noexcept;

    /// Host file observations cannot share ownership of one native handle.
    host_file_observation(const host_file_observation&) = delete;

    /// Host file observations cannot copy-assign native handle ownership.
    host_file_observation& operator=(const host_file_observation&) = delete;

    /// Transfers the host file observation from `other`.
    host_file_observation(host_file_observation&& other) noexcept;

    /// Releases the current observation, then transfers `other` into this one.
    host_file_observation& operator=(host_file_observation&& other) noexcept;

    /// Returns the byte size observed through the owned handle at open time,
    /// or zero if moved-from.
    [[nodiscard]] std::uint64_t size() const noexcept;

    /// Materializes an explicit byte range within the observed file.
    ///
    /// Out-of-bounds spans and unallocatable sizes return `format_error`
    /// mentioning `range.description`. OS read failures return `io_error` with
    /// `read_error`, and in-bounds short reads return `io_error` with
    /// `changed_error`.
    [[nodiscard]] result<std::vector<std::byte>> read(observed_range range) const;

    /// Materializes the entire observed file `[0, size())` and proves no
    /// trailing byte exists at offset `size()`.
    ///
    /// An `expected_size` mismatch, short read, or trailing byte returns
    /// `io_error` with `changed_error`.
    [[nodiscard]] result<std::vector<std::byte>> read(whole_file target = {}) const;

    /// Reads an exact explicit byte range directly into `destination`.
    ///
    /// Out-of-bounds spans return `format_error` mentioning `description`.
    /// Zero-length spans validate `offset <= size()` and perform no I/O.
    [[nodiscard]] result<void> read_into(std::uint64_t offset, std::span<std::byte> destination,
                                         std::string_view description) const;

    /// Reads `min(size(), destination.size())` bytes from offset 0 into
    /// `destination` and returns the byte count read.
    [[nodiscard]] result<std::size_t> read_prefix_into(std::span<std::byte> destination) const;

    /// Streams an explicit byte range to `consumer` in chunks bounded by
    /// `chunk_size`.
    ///
    /// Zero-length ranges validate `range.offset <= size()`, perform no I/O,
    /// and do not invoke `consumer`. Consumer errors propagate unchanged.
    [[nodiscard]] result<void> stream(observed_range range, chunk_consumer_ref consumer,
                                      std::size_t chunk_size = host_file_chunk_size) const;

    /// Streams the entire observed file `[0, size())` to `consumer` in chunks
    /// bounded by `chunk_size`, then probes offset `size()` for trailing bytes.
    ///
    /// Consumer errors propagate unchanged immediately. Even for 0-byte files,
    /// the trailing-byte probe is executed.
    [[nodiscard]] result<void> stream(whole_file target, chunk_consumer_ref consumer,
                                      std::size_t chunk_size = host_file_chunk_size) const;

   private:
    /// Owns the diagnostics needed after the caller's context leaves scope.
    struct observation_diagnostics {
        std::string read_error;
        std::string changed_error;
        std::string allocation_description;
    };

    /// Takes ownership of an already-opened, verified, and sized Windows handle.
    host_file_observation(void* native_handle, std::uint64_t size,
                          observation_diagnostics diagnostics) noexcept;

    /// Releases the current handle, if any, and leaves the observation moved-from.
    ///
    /// A close failure is intentionally ignored because ownership cannot be
    /// restored and destructors or move replacement have no useful recovery.
    void close() noexcept;

    /// Reads at most one `DWORD`-bounded span at an explicit 64-bit offset.
    result<std::size_t> read_at_most(std::uint64_t offset, std::span<std::byte> output) const;

    /// Fills `output` completely starting at `offset`, failing on OS error or
    /// unexpected short read.
    result<void> read_exact_at_offset(std::uint64_t offset, std::span<std::byte> output) const;

    /// Streams a pre-validated byte range in bounded chunks.
    result<void> stream_checked_range(std::uint64_t offset, std::uint64_t count,
                                      std::string_view allocation_description,
                                      chunk_consumer_ref consumer, std::size_t chunk_size) const;

    /// Probes offset `offset` to prove that no trailing byte exists beyond the
    /// observed size.
    result<void> reject_trailing_byte_at(std::uint64_t offset) const;

    void* native_handle_{nullptr};
    std::uint64_t size_{0U};
    observation_diagnostics diagnostics_;
};

}  // namespace libbsa::detail

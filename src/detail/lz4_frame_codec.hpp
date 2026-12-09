#pragma once

#include <libbsa/result.hpp>

#include <detail/payload_stream.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace libbsa {

class payload_sink;

}  // namespace libbsa

namespace libbsa::detail {

/// Concept satisfied by any callable that feeds compressed LZ4 frame byte
/// chunks into a `chunk_consumer_ref` and reports completion or failure via
/// `result<void>`.
template <typename Feeder>
concept lz4_frame_chunk_feeder = requires(Feeder& feeder, chunk_consumer_ref consume) {
    { std::invoke(feeder, consume) } -> std::convertible_to<result<void>>;
};

/// Trivially copyable, zero-allocation, non-owning reference to an
/// `lz4_frame_chunk_feeder`.
///
/// The referenced callable must outlive every invocation through this
/// reference. A default-constructed or null-function-pointer reference is empty
/// and reports `error_code::invalid_argument` if invoked.
class lz4_frame_chunk_feeder_ref final {
   public:
    using function_pointer = result<void> (*)(chunk_consumer_ref);

    /// Constructs an empty feeder reference.
    constexpr lz4_frame_chunk_feeder_ref() noexcept = default;

    /// Binds a non-owning reference to a callable object satisfying
    /// `lz4_frame_chunk_feeder`.
    template <typename Feeder>
        requires(!std::same_as<std::remove_cvref_t<Feeder>, lz4_frame_chunk_feeder_ref> &&
                 !std::is_function_v<std::remove_reference_t<Feeder>> &&
                 !(std::is_pointer_v<std::remove_cvref_t<Feeder>> &&
                   std::is_function_v<std::remove_pointer_t<std::remove_cvref_t<Feeder>>>) &&
                 lz4_frame_chunk_feeder<std::remove_reference_t<Feeder>>)
    constexpr lz4_frame_chunk_feeder_ref(Feeder&& feeder) noexcept
        : state_{make_object_storage(feeder)},
          invoke_{&invoke_object<std::remove_reference_t<Feeder>>} {}

    /// Binds a free function pointer; a null pointer yields an empty reference.
    constexpr lz4_frame_chunk_feeder_ref(function_pointer fn) noexcept
        : state_{make_function_storage(fn)}, invoke_{fn == nullptr ? nullptr : &invoke_function} {}

    /// Reports whether this reference is bound to a callable target.
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return invoke_ != nullptr; }

    /// Invokes the bound feeder to deliver compressed chunks into `consume`, or
    /// returns `invalid_argument` if this reference is empty.
    result<void> operator()(chunk_consumer_ref consume) const {
        if (invoke_ == nullptr) {
            return libbsa::error{libbsa::error_code::invalid_argument,
                                 "LZ4 frame chunk feeder must not be empty"};
        }
        return invoke_(state_, consume);
    }

   private:
    union storage {
        void* mutable_object;
        const void* const_object;
        function_pointer function;
    };

    using thunk_fn = result<void> (*)(storage, chunk_consumer_ref);

    template <typename Target>
    static constexpr storage make_object_storage(Target& target) noexcept {
        storage result_storage{};
        if constexpr (std::is_const_v<Target>) {
            result_storage.const_object = std::addressof(target);
        } else {
            result_storage.mutable_object = std::addressof(target);
        }
        return result_storage;
    }

    static constexpr storage make_function_storage(function_pointer fn) noexcept {
        storage result_storage{};
        result_storage.function = fn;
        return result_storage;
    }

    template <typename Target>
    static result<void> invoke_object(storage state, chunk_consumer_ref consume) {
        if constexpr (std::is_const_v<Target>) {
            return std::invoke(*static_cast<Target*>(state.const_object), consume);
        } else {
            return std::invoke(*static_cast<Target*>(state.mutable_object), consume);
        }
    }

    static result<void> invoke_function(storage state, chunk_consumer_ref consume) {
        return state.function(consume);
    }

    storage state_{};
    thunk_fn invoke_{nullptr};
};

static_assert(std::is_trivially_copyable_v<lz4_frame_chunk_feeder_ref>);
static_assert(sizeof(lz4_frame_chunk_feeder_ref) == 2U * sizeof(void*));
static_assert(lz4_frame_chunk_feeder<lz4_frame_chunk_feeder_ref>);

/// Compresses bytes as an LZ4 frame payload for Skyrim SE/AE-style archives.
result<std::vector<std::byte>> compress_lz4_frame(std::span<const std::byte> input);

/// Decompresses an LZ4 frame and requires exactly `expected_size` output bytes.
result<std::vector<std::byte>> decompress_lz4_frame_exact(std::span<const std::byte> compressed,
                                                          std::size_t expected_size);

/// Decompresses an LZ4 frame fed via `feed_chunks` and writes exactly
/// `expected_size` bytes to `sink`.
///
/// Decoded scratch output is bounded by `chunk_size`. Malformed frame data,
/// trailing compressed bytes after the endmark, or exact-size mismatches return
/// `format_error`; feeder and sink errors propagate unchanged. A caller sink
/// may have received partial decoded output before a later frame error is
/// detected.
result<void> decompress_lz4_frame_exact_to_sink(std::uint64_t expected_size,
                                                libbsa::payload_sink& sink, std::size_t chunk_size,
                                                std::string_view description,
                                                lz4_frame_chunk_feeder_ref feed_chunks);

}  // namespace libbsa::detail

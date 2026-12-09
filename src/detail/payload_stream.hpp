#pragma once

#include <libbsa/result.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>

namespace libbsa {

class payload_sink;

}  // namespace libbsa

namespace libbsa::detail {

/// Concept satisfied by any callable that consumes one non-owning byte chunk
/// and reports completion or failure via `result<void>`.
template <typename Consumer>
concept byte_chunk_consumer = requires(Consumer& consumer, std::span<const std::byte> chunk) {
    { std::invoke(consumer, chunk) } -> std::convertible_to<result<void>>;
};

/// Trivially copyable, zero-allocation, non-owning reference to a
/// `byte_chunk_consumer`.
///
/// The referenced callable must outlive every invocation through this
/// reference. A default-constructed or null-function-pointer reference is empty
/// and reports `error_code::invalid_argument` if invoked.
class chunk_consumer_ref final {
   public:
    using function_pointer = result<void> (*)(std::span<const std::byte>);

    /// Constructs an empty consumer reference.
    constexpr chunk_consumer_ref() noexcept = default;

    /// Binds a non-owning reference to a callable object satisfying
    /// `byte_chunk_consumer`.
    template <typename Consumer>
        requires(!std::same_as<std::remove_cvref_t<Consumer>, chunk_consumer_ref> &&
                 !std::is_function_v<std::remove_reference_t<Consumer>> &&
                 !(std::is_pointer_v<std::remove_cvref_t<Consumer>> &&
                   std::is_function_v<std::remove_pointer_t<std::remove_cvref_t<Consumer>>>) &&
                 byte_chunk_consumer<std::remove_reference_t<Consumer>>)
    constexpr chunk_consumer_ref(Consumer&& consumer) noexcept
        : state_{make_object_storage(consumer)},
          invoke_{&invoke_object<std::remove_reference_t<Consumer>>} {}

    /// Binds a free function pointer; a null pointer yields an empty reference.
    constexpr chunk_consumer_ref(function_pointer fn) noexcept
        : state_{make_function_storage(fn)}, invoke_{fn == nullptr ? nullptr : &invoke_function} {}

    /// Reports whether this reference is bound to a callable target.
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return invoke_ != nullptr; }

    /// Delivers `chunk` to the bound consumer, or returns `invalid_argument` if
    /// this reference is empty.
    result<void> operator()(std::span<const std::byte> chunk) const {
        if (invoke_ == nullptr) {
            return libbsa::error{libbsa::error_code::invalid_argument,
                                 "chunk consumer must not be empty"};
        }
        return invoke_(state_, chunk);
    }

   private:
    union storage {
        void* mutable_object;
        const void* const_object;
        function_pointer function;
    };

    using thunk_fn = result<void> (*)(storage, std::span<const std::byte>);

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
    static result<void> invoke_object(storage state, std::span<const std::byte> chunk) {
        if constexpr (std::is_const_v<Target>) {
            return std::invoke(*static_cast<Target*>(state.const_object), chunk);
        } else {
            return std::invoke(*static_cast<Target*>(state.mutable_object), chunk);
        }
    }

    static result<void> invoke_function(storage state, std::span<const std::byte> chunk) {
        return state.function(chunk);
    }

    storage state_{};
    thunk_fn invoke_{nullptr};
};

static_assert(std::is_trivially_copyable_v<chunk_consumer_ref>);
static_assert(sizeof(chunk_consumer_ref) == 2U * sizeof(void*));
static_assert(byte_chunk_consumer<chunk_consumer_ref>);

/// Converts an archive-declared payload size to a single-vector allocation
/// size.
result<std::size_t> checked_materialized_payload_size(std::uint64_t value,
                                                      std::string_view description);

/// Writes one payload span and fails if the sink accepts only part of it.
result<void> write_payload_exact(libbsa::payload_sink& sink, std::span<const std::byte> bytes,
                                 std::string_view description);

/// Writes a payload span using bounded chunks.
result<void> write_payload_chunks(libbsa::payload_sink& sink, std::span<const std::byte> bytes,
                                  std::size_t chunk_size, std::string_view description);

/// Adapts a `libbsa::payload_sink` as a `byte_chunk_consumer` enforcing exact
/// per-chunk acceptance.
struct payload_sink_consumer {
    libbsa::payload_sink& sink;
    std::string_view description;

    /// Writes `chunk` completely to `sink` via `write_payload_exact`.
    result<void> operator()(std::span<const std::byte> chunk) const {
        return write_payload_exact(sink, chunk, description);
    }
};

static_assert(byte_chunk_consumer<payload_sink_consumer>);
static_assert(byte_chunk_consumer<const payload_sink_consumer>);

}  // namespace libbsa::detail

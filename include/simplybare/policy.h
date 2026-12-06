#pragma once

// SimplyBare — Garbage collection (GC), event-loop, thread-safe function (TSFN) queue,
// byte-ownership, and cross-thread payload policies.
//
// Encodes lifecycle and threading contracts as distinct types and C++20 concepts rather than
// boolean or integer flags. Each resource wrapper (`sb::closable`) and event pipe (`sb::channel`)
// states its GC behavior, loop-liveness rule, queue backpressure mode, and cross-thread value
// ownership in its type signature so invalid combinations fail at compile time.

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

// Fallback lifetimebound annotation (`[[clang::lifetimebound]]` on Clang,
// `[[msvc::lifetimebound]]` on Microsoft Visual C++ (MSVC)) when `policy.h` is included
// standalone without `simplybare/detail/scope.h`.
#ifndef SB_LIFETIMEBOUND
#if defined(__clang__) && __has_cpp_attribute(clang::lifetimebound)
#define SB_LIFETIMEBOUND [[clang::lifetimebound]]
#elif defined(_MSC_VER) && __has_cpp_attribute(msvc::lifetimebound)
#define SB_LIFETIMEBOUND [[msvc::lifetimebound]]
#else
#define SB_LIFETIMEBOUND
#endif
#endif

namespace sb {

// -----------------------------------------------------------------------------
// Lifecycle and event-loop policies (`sb::gc_policy`, `sb::loop_policy`)
// -----------------------------------------------------------------------------

// GC finalization policy for `sb::closable<Derived, Handle>`:
//   - `sb::close_on_gc`: when the JavaScript (JS) garbage collector finalizes an unreachable
//     wrapper that was never explicitly `destroy()`ed, SimplyBare detaches its event channels
//     and runs the handle's close action (appropriate when each wrapper exclusively owns an
//     active operating system (OS) resource such as a socket, watcher, or scanner).
//   - `sb::release_only_on_gc`: when finalized, SimplyBare detaches its event channels and
//     drops only this wrapper's handle instance (`~Handle()`), without running its close action.
//     Required when multiple JS wrappers can refer to the same underlying OS object (where
//     closing an older collected wrapper would invalidate a live wrapper) or when the handle
//     has no close action.
enum class gc_policy {
  close_on_gc,
  release_only_on_gc
};

// Namespace-scope constants so wrapper definitions read `sb::close_on_gc` / `sb::release_only_on_gc`.
inline constexpr gc_policy close_on_gc = gc_policy::close_on_gc;
inline constexpr gc_policy release_only_on_gc = gc_policy::release_only_on_gc;

// Environment-teardown policy for `sb::closable` (`static constexpr sb::teardown_policy teardown`):
//   - `sb::no_teardown` (the default): the resource does nothing when Bare tears the environment
//     down; its wrapper's finalizer runs as usual.
//   - `sb::close_on_teardown`: `arm(env)` registers a deferred teardown callback. When Bare tears
//     the environment down, the resource is marked exiting (no more calls into JS) and closed,
//     and the teardown is finished only once the close has completed, so an asynchronous close
//     (`close_handle_async`) has finished before the environment goes away. Required for
//     resources with an asynchronous close.
enum class teardown_policy {
  none,
  close_on_teardown
};

inline constexpr teardown_policy no_teardown = teardown_policy::none;
inline constexpr teardown_policy close_on_teardown = teardown_policy::close_on_teardown;

// Event-loop keep-alive policy for `sb::channel`:
//   - `sb::keep_loop_alive`: `subscribe()` calls `js_ref_threadsafe_function` and
//     `unsubscribe()` calls `js_unref_threadsafe_function`, keeping Bare's event loop alive
//     while JS has an active listener attached (typical for lazy `newListener` /
//     `removeListener` hooks).
//   - `sb::manual_loop_ref`: `subscribe()` unreferences a newly created TSFN so an idle
//     subscribed wrapper does not prevent process exit; the C++ owner calls `channel.ref(env)`
//     when an active OS operation starts and `channel.unref(env)` when it finishes.
enum class loop_policy {
  keep_loop_alive,
  manual_loop_ref
};

// Namespace-scope constants for `sb::loop_policy`.
inline constexpr loop_policy keep_loop_alive = loop_policy::keep_loop_alive;
inline constexpr loop_policy manual_loop_ref = loop_policy::manual_loop_ref;

// -----------------------------------------------------------------------------
// Queue policies (`sb::call_mode`, `sb::overflow_mode`, `sb::queue_policy`)
// -----------------------------------------------------------------------------

// Producer call mode mapped to `js_call_threadsafe_function` on background OS threads:
//   - `blocking`: waits when a bounded TSFN queue is full (`js_threadsafe_function_blocking`).
//   - `nonblocking`: fails immediately (`< 0` in `libjs`) when a bounded TSFN queue is full
//     (`js_threadsafe_function_nonblocking`), letting `channel_emitter` free the payload
//     without stalling the producer thread.
enum class call_mode {
  blocking,
  nonblocking
};

// Behavior when a producer emits into a full TSFN queue:
//   - `block`: apply backpressure by blocking the producer thread until the JS thread drains.
//   - `drop_newest`: drop the newly emitted item immediately (freeing its heap allocation) so
//     the OS callback thread never stalls.
enum class overflow_mode {
  block,
  drop_newest
};

// Aggregates TSFN queue capacity (`0` = unbounded in `libjs`, `> 0` = maximum queued calls),
// producer `call_mode`, and `overflow_mode` into one structural value usable as a C++20
// non-type template parameter (NTTP) on `sb::channel`.
struct queue_policy {
  call_mode mode = call_mode::blocking;
  size_t capacity = 0; // 0 = unbounded TSFN queue
  overflow_mode overflow = overflow_mode::block;

  // Compile-time validity check enforced by `sb::channel` and `sb::channel_emitter`:
  //   1. Rejects `capacity == 0` with `call_mode::nonblocking`: in `libjs`, an unbounded TSFN
  //      queue (`queue_limit == 0`) never fills up, so `nonblocking` on an unbounded queue
  //      never drops due to backpressure and would let queued items grow without bound.
  //   2. Requires `mode` and `overflow` to agree (`blocking` <-> `block`,
  //      `nonblocking` <-> `drop_newest`).
  constexpr bool
  is_valid() const noexcept {
    // An unbounded TSFN queue (capacity == 0) never fills up, so pairing it with
    // `call_mode::nonblocking` would silently provide no backpressure or dropping.
    if (capacity == 0 && mode == call_mode::nonblocking) {
      return false;
    }
    if ((mode == call_mode::blocking) != (overflow == overflow_mode::block)) {
      return false;
    }
    return true;
  }
};

// Default `sb::channel` queue policy: unbounded `libjs` TSFN queue (`capacity = 0`) with
// blocking producer calls so state-transition events are not dropped under load.
inline constexpr queue_policy unbounded_blocking{
  call_mode::blocking,
  0,
  overflow_mode::block
};

// Bounded TSFN queue of capacity `N` (`N > 0`) that blocks the producer thread when full.
// `requires (N > 0)` rejects `bounded_blocking<0>` because `0` means unbounded in `libjs`.
template <size_t N>
  requires(N > 0)
inline constexpr queue_policy bounded_blocking{
  call_mode::blocking,
  N,
  overflow_mode::block
};

// Bounded TSFN queue of capacity `N` (`N > 0`) that drops the newest item without blocking the
// producer thread when `N` calls are already queued.
template <size_t N>
  requires(N > 0)
inline constexpr queue_policy bounded_drop_newest{
  call_mode::nonblocking,
  N,
  overflow_mode::drop_newest
};

// -----------------------------------------------------------------------------
// Byte-ownership vocabulary (`sb::borrowed_bytes`, `sb::owned_bytes`)
// -----------------------------------------------------------------------------

// Synchronous, non-owning view over a JS `TypedArray` / `ArrayBuffer` or temporary C++ buffer.
// `libjstl` (`<jstl.h>` at `27cb687`; `<jstl/std.h>` in `d38e6bb`) also provides
// `js_type_info_t<std::span<const uint8_t>>` (marshal-only into a new `Uint8Array`) and
// `js_type_info_t<std::span<uint8_t>>` (which also unmarshals a view).
//
// Lifetime rule: the engine can detach or collect a JS `ArrayBuffer` once the synchronous C++
// call returns, and OS callback buffers expire when the callback returns. `borrowed_bytes` is
// therefore rejected by `sb::thread_safe_payload` and must never be stored across suspension
// points or sent across threads.
using borrowed_bytes = std::span<const uint8_t>;

// Heap-owned byte snapshot safe to store in structs and move across threads via `sb::channel`
// or `sb::async_context`.
//
// Why `owned_bytes` is a dedicated type rather than `std::vector<uint8_t>`:
//   1. `sb::thread_safe_payload` rejects raw `std::vector<uint8_t>` so byte buffers (marshalled
//      to `Uint8Array` via `js_type_info_t<sb::owned_bytes>`) are distinguished at compile time
//      from generic element vectors (`libjstl` has no `js_type_info_t<uint8_t>`).
//   2. `bytes` is private, rvalue `.data() const &&` and `operator borrowed_bytes() const &&`
//      are deleted, and `begin()` / `end()` are omitted so `owned_bytes` is not a range;
//      otherwise `sb::borrowed_bytes{make_bytes()}` would compile and dangle at the semicolon.
struct owned_bytes {
private:
  std::vector<uint8_t> bytes;

public:
  // Constructs an empty owned byte buffer (zero heap allocation).
  owned_bytes() = default;
  // Adopts an existing `std::vector<uint8_t>` in O(1) via move without copying bytes.
  explicit owned_bytes(std::vector<uint8_t> b) noexcept : bytes(std::move(b)) {}
  // Copies a borrowed byte slice (`sb::borrowed_bytes`) into newly owned heap storage.
  explicit owned_bytes(borrowed_bytes span) : bytes(span.begin(), span.end()) {}

  // Returns a pointer to the contiguous byte storage of an lvalue `owned_bytes`.
  // `SB_LIFETIMEBOUND` ties the returned pointer's lifetime to `*this` so Clang's
  // `-Wlifetime-safety` / `-Wdangling` diagnoses pointers that outlive this `owned_bytes`.
  const uint8_t *
  data() const & noexcept SB_LIFETIMEBOUND {
    return bytes.data();
  }

  // Deleted on rvalues so `get_temp_owned_bytes().data()` fails at compile time instead of
  // returning a pointer into a destroyed temporary vector.
  const uint8_t *
  data() const && = delete;

  // Number of bytes stored in this buffer.
  size_t
  size() const noexcept {
    return bytes.size();
  }

  // True when `size() == 0`.
  bool
  empty() const noexcept {
    return bytes.empty();
  }

  // Implicitly borrows an lvalue `owned_bytes` as `sb::borrowed_bytes` (`std::span<const uint8_t>`).
  // `SB_LIFETIMEBOUND` ties the returned span's lifetime to `*this` so Clang diagnoses borrowed
  // views that outlive the owning `owned_bytes` buffer.
  operator borrowed_bytes() const & noexcept SB_LIFETIMEBOUND {
    return borrowed_bytes(bytes);
  }

  // Deleted on rvalues so `sb::borrowed_bytes view = make_owned_bytes();` fails at compile
  // time instead of creating an immediate use-after-free span.
  operator borrowed_bytes() const && = delete;

  // Byte-for-byte value equality check.
  bool
  operator==(owned_bytes const &other) const noexcept {
    return bytes == other.bytes;
  }
};

// -----------------------------------------------------------------------------
// Cross-thread payload safety (`sb::payload_traits`, `sb::thread_safe_payload`)
// -----------------------------------------------------------------------------

// Extension hook for optional platform adapters (such as `<simplybare/winrt.h>`), which
// specialize this variable template to `true` for reference-counted or apartment-affine OS
// handles so they cannot cross `sb::channel` raw while core `policy.h` stays OS-independent.
template <typename T>
inline constexpr bool is_platform_thread_unsafe_v = false;

// Opt-in structural trait for user-defined event payload structs.
// Because C++20 has no compile-time member reflection covering fields and base classes, a struct
// `T` satisfies `sb::thread_safe_payload<T>` by declaring `using payload_members = std::tuple<...>;`
// (or specializing `sb::payload_traits<T>`), and SimplyBare recursively checks the types in that
// declared tuple. Listing every field and base-class subobject completely and accurately is the
// addon author's obligation; omitted fields or mismatched annotations cannot be detected.
template <typename T>
struct payload_traits {};

// Automatically picks up an intrusive `using payload_members = std::tuple<...>;` alias inside `T`.
template <typename T>
  requires requires { typename T::payload_members; }
struct payload_traits<T> {
  using members = typename T::payload_members;
};

namespace detail {

// Detects `std::span<E, Extent>` (always a non-owning view -> unsafe across threads).
template <typename T>
inline constexpr bool is_span_v = false;

template <typename E, size_t Extent>
inline constexpr bool is_span_v<std::span<E, Extent>> = true;

// Detects `std::basic_string_view<CharT, Traits>` (non-owning character view -> unsafe across threads).
template <typename T>
inline constexpr bool is_string_view_v = false;

template <typename CharT, typename Traits>
inline constexpr bool is_string_view_v<std::basic_string_view<CharT, Traits>> = true;

// Detects owning `std::basic_string<...>` (`std::string`, `std::wstring`, `std::u8string`, etc.).
template <typename T>
inline constexpr bool is_basic_string_v = false;

template <typename CharT, typename Traits, typename Alloc>
inline constexpr bool is_basic_string_v<std::basic_string<CharT, Traits, Alloc>> = true;

// Detects pure value-type `<chrono>` durations and time_points.
template <typename T>
inline constexpr bool is_chrono_value_v = false;

template <typename Rep, typename Period>
inline constexpr bool is_chrono_value_v<std::chrono::duration<Rep, Period>> = true;

template <typename Clock, typename Duration>
inline constexpr bool is_chrono_value_v<std::chrono::time_point<Clock, Duration>> = true;

// Detects `std::tuple<Ts...>`.
template <typename T>
inline constexpr bool is_std_tuple_v = false;

template <typename... Ts>
inline constexpr bool is_std_tuple_v<std::tuple<Ts...>> = true;

// True iff `payload_traits<T>::members` exists and is a `std::tuple<...>`.
template <typename T>
inline constexpr bool has_payload_members_v = false;

template <typename T>
  requires requires { typename payload_traits<T>::members; }
inline constexpr bool has_payload_members_v<T> =
  is_std_tuple_v<typename payload_traits<T>::members>;

// Forward declaration enabling mutual recursion between `is_thread_safe_value<T>()` and
// `is_thread_safe_container<T>` for arbitrarily nested containers/tuples/structs.
template <typename T>
constexpr bool
is_thread_safe_value() noexcept;

template <typename T>
inline constexpr bool is_thread_safe_value_v = is_thread_safe_value<T>();

// Whitelist of standard owning value containers whose elements are recursively checked:
//   - `std::optional<E>` (excluding optional references)
//   - `std::vector<E>` (excluding `std::vector<uint8_t>`, which must use `sb::owned_bytes`)
//   - `std::array<E, N>`, `std::pair<A, B>`, `std::tuple<Ts...>`, `std::variant<Ts...>`
template <typename T>
struct is_thread_safe_container : std::false_type {};

template <typename E>
struct is_thread_safe_container<std::optional<E>>
    : std::bool_constant<!std::is_reference_v<E> && is_thread_safe_value_v<E>> {};

template <typename E, typename Alloc>
struct is_thread_safe_container<std::vector<E, Alloc>>
    : std::bool_constant<
        !std::is_same_v<std::remove_cv_t<E>, uint8_t> &&
        is_thread_safe_value_v<E>> {};

template <typename E, size_t N>
struct is_thread_safe_container<std::array<E, N>>
    : std::bool_constant<is_thread_safe_value_v<E>> {};

template <typename A, typename B>
struct is_thread_safe_container<std::pair<A, B>>
    : std::bool_constant<is_thread_safe_value_v<A> && is_thread_safe_value_v<B>> {};

template <typename... Ts>
struct is_thread_safe_container<std::tuple<Ts...>>
    : std::bool_constant<(is_thread_safe_value_v<Ts> && ...)> {};

template <typename... Ts>
struct is_thread_safe_container<std::variant<Ts...>>
    : std::bool_constant<(is_thread_safe_value_v<Ts> && ...)> {};

// Recursive compile-time classifier for `sb::thread_safe_payload`:
//   1. Rejects references (`T &`), raw pointers (`T *`, `const char *`), and function types.
//   2. Rejects C arrays, `std::span` (`borrowed_bytes`), `std::basic_string_view`, and any type
//      marked `is_platform_thread_unsafe_v<V>`.
//   3. Requires `std::move_constructible<V>` and `std::destructible<V>` so `channel_emitter`
//      can move-construct payloads onto the heap and `destroy_payload` can `delete` them.
//   4. Accepts arithmetic scalars, enums, `std::monostate`, `sb::owned_bytes`,
//      `std::basic_string`, `<chrono>` durations and time points, the whitelisted standard
//      containers above, and structs whose `payload_traits<V>::members` tuple recursively passes.
//   5. Rejects all unannotated class types (`else return false`) so a struct holding a hidden
//      non-owning view or OS handle cannot cross threads unchecked.
template <typename T>
constexpr bool
is_thread_safe_value() noexcept {
  if constexpr (std::is_reference_v<T> || std::is_pointer_v<T> || std::is_function_v<T>) {
    return false;
  } else {
    using V = std::remove_cv_t<T>;
    if constexpr (std::is_array_v<V> || is_span_v<V> || is_string_view_v<V> || is_platform_thread_unsafe_v<V>) {
      return false;
    } else if constexpr (!std::move_constructible<V> || !std::destructible<V>) {
      return false;
    } else if constexpr (std::is_arithmetic_v<V> || std::is_enum_v<V> || std::is_same_v<V, std::monostate> || std::is_same_v<V, owned_bytes> || is_basic_string_v<V> || is_chrono_value_v<V>) {
      return true;
    } else if constexpr (is_thread_safe_container<V>::value) {
      return true;
    } else if constexpr (std::is_class_v<V> && has_payload_members_v<V>) {
      return is_thread_safe_container<typename payload_traits<V>::members>::value;
    } else {
      return false;
    }
  }
}

} // namespace detail

// `sb::thread_safe_payload<T>` gates `sb::channel` and `sb::channel_emitter`:
// Accepts `void` (signal-only events with zero heap allocation per emission) or non-reference,
// non-function value types accepted by `detail::is_thread_safe_value_v<T>` (for custom structs,
// checking the types declared in `payload_traits<T>::members`).
template <typename T>
concept thread_safe_payload =
  std::is_void_v<T> ||
  (!std::is_reference_v<T> && !std::is_function_v<T> && detail::is_thread_safe_value_v<T>);

} // namespace sb

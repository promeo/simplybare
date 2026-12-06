#pragma once

// SimplyBare — Error checks, `sb::fail<R>`, Resource Acquisition Is Initialization (RAII)
// handle scopes, and narrow-integer / enum return widening.
//
// `libjs` reports errors as negative `int` return codes (`js_pending_exception = -1` when an
// exception is pending on `js_env_t *`, or `js_uncaught_exception = -2`), while `libjstl`
// catches C++ exceptions at both its typed and untyped callback boundaries (inline at pinned
// `libjstl` `27cb687`; via `js__try` for non-`noexcept` callbacks in `libjstl` `d38e6bb`). This
// header provides the low-level error, scope, and return-type helpers shared by every higher
// SimplyBare layer.

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <js.h>
#include <jstl.h>
#include <string>
#include <type_traits>
#include <utility>

// `SB_LIFETIMEBOUND` expands to Clang's `[[clang::lifetimebound]]` or Microsoft Visual C++
// (MSVC)'s `[[msvc::lifetimebound]]` attribute when supported. Placed on a constructor or
// function parameter, it instructs the compiler to warn at compile time if a returned
// view/wrapper outlives a temporary argument (preventing dangling pointers).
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

namespace detail {

// Checked error policy across SimplyBare (active in both debug and `-DNDEBUG` release builds):
//   1. JavaScript (JS)-thread value and property helpers (`check_js`): when a `js_*` call
//      returns `< 0`, `libjs` has recorded a pending exception on `env` (or the JS stack is
//      empty). Throwing `js_pending_exception` (an enumerator of type `js_pending_exception_t`)
//      unwinds immediately into `libjstl`'s callback `try/catch` (inline at `libjstl` `27cb687`;
//      `js__try` for non-`noexcept` callbacks in `libjstl` `d38e6bb`), leaving the pending JS
//      error on `env` without allocating a wrapper or running follow-up `js_*` Application
//      Programming Interface (API) calls that would fail and rethrow while an exception is
//      pending. `libjstl` itself provides `js_check_exception(env)`, which clears the pending
//      JS error and either rethrows a saved native C++ exception or throws a `js_exception_t`
//      holding a persistent reference to the JS error.
//   2. Heap-ownership handoff (`box::wrap`, `closable::adopt_to_external`,
//      `channel_core::ensure_initialized`, `winrt::detail::run_async`): explicitly frees C++
//      heap allocations, references, and thread-safe functions (TSFNs) in both debug and
//      release builds when registration fails, avoiding leaks on out-of-memory or teardown.
//   3. Non-throwing lifecycle, garbage collection (GC) finalizer, and scope primitives
//      (`check_invariant`): used inside `noexcept` paths where `libjs` only fails on invalid
//      handles or engine misuse. Asserts in debug builds and calls `std::abort()` in release
//      builds, whereas `assert(...)` alone compiles away under `-DNDEBUG`.
inline void
check_js(int err) {
  if (err < 0) throw js_pending_exception;
}

// Verifies an invariant `libjs` status code inside `noexcept` lifecycle paths, aborting even
// when `-DNDEBUG` disables `assert`.
inline void
check_invariant(int err) noexcept {
  assert(err == 0);
  if (err < 0) std::abort();
}

// Release-active check of a lifecycle invariant (a token completed exactly once, a handle armed
// before it is wrapped): asserts in debug builds and calls `std::abort()` in release builds,
// because breaking one corrupts memory or hangs teardown where `assert` alone would vanish.
inline void
require_invariant(bool ok) noexcept {
  assert(ok);
  if (!ok) std::abort();
}

// For native callbacks that call into JS from the bottom of the stack (a loop or thread-safe
// function callback, no JS frame below): if a JS exception is still pending after the call, it
// came from building the arguments (the function itself never ran, or libjs would already have
// reported its throw), so take it off the environment and report it as uncaught, exactly as a
// throw inside the function would be. Left pending, it would make every later libjs call fail.
inline void
report_pending_as_uncaught(js_env_t *env) noexcept {
  bool pending = false;
  check_invariant(js_is_exception_pending(env, &pending));
  if (!pending) return;
  js_value_t *error = nullptr;
  check_invariant(js_get_and_clear_last_exception(env, &error));
  (void) js_fatal_exception(env, error);
}

// Opens a `libjs` handle scope on construction and closes it on destruction (RAII).
//
// Raw `libjs` TSFN callbacks (`channel_core::on_dispatch`, `async_context::on_result`) run on
// the event loop outside `libjstl`'s callback wrappers (which open a handle scope for `scoped`
// typed callbacks taking `js_env_t *`, while the engine provides one for untyped callbacks).
// Opening an RAII scope bounds temporary local handles to a single dispatch turn and closes the
// scope in strict last-in, first-out (LIFO) order on every return or exception path.
// (`libjstl` `d38e6bb` adds `js_scope_t` and `js_escapable_scope_t` as RAII handle scopes.)
class scoped_handle_scope {
public:
  // Opens a handle scope on `env`; `SB_LIFETIMEBOUND` diagnoses binding `env_` to a temporary
  // wrapper that would die before `~scoped_handle_scope()`.
  explicit scoped_handle_scope(js_env_t *env SB_LIFETIMEBOUND) noexcept : env_(env) {
    check_invariant(js_open_handle_scope(env_, &scope_));
  }

  // Closes `scope_` on every exit path, including stack unwinding.
  ~scoped_handle_scope() noexcept {
    check_invariant(js_close_handle_scope(env_, scope_));
  }

  // Non-copyable (and non-movable): handle scopes must close in LIFO order on the opening frame.
  scoped_handle_scope(scoped_handle_scope const &) = delete;
  scoped_handle_scope &
  operator=(scoped_handle_scope const &) = delete;

private:
  js_env_t *env_;
  js_handle_scope_t *scope_ = nullptr;
};

// Detects whether `libjstl` passes `R` across its typed callback Application Binary Interface
// (ABI) as a `js_value_t *` handle (`js_object_t`, `js_external_t<T>`, `std::string`,
// `std::vector<...>`, `js_typedarray_t<...>`) rather than as `void` or an unboxed C++ scalar or
// pointer (`bool`, `int32_t`, `uint32_t`, `int64_t`, `uint64_t`, `double`, `js_bigint64_t`,
// `js_biguint64_t`, `T *`; `libjstl` `d38e6bb` also adds `float`).
//
// Why `sb::fail<R>` branches on this trait:
//   - For handle return types (`is_handle_return_v<R>`), post-call `marshall` on types such as
//     `std::string`, `std::vector<T>`, or `sb::record_type_info<T>` calls `libjs` creation APIs
//     that fail and rethrow if a JS exception is already pending. On both the typed
//     (just-in-time (JIT) fast-call) and untyped entry points (for non-`noexcept` callbacks in
//     `libjstl` `d38e6bb`), `libjstl` catches `js_pending_exception_t`, so throwing
//     `js_pending_exception` exits cleanly before `marshall` runs.
//   - For `void` and unboxed scalar or pointer returns, returning `R{}` (or `void`) after
//     `js_throw_error` avoids stack-unwinding overhead and works even inside `noexcept`
//     callbacks (where `libjstl` `d38e6bb` skips `js__try`): on the typed path the engine throws
//     the pending exception on return, and on the untyped path `libjstl` marshals `R{}` using
//     `libjs` primitive/external constructors (`js_get_boolean`, `js_create_int32`,
//     `js_create_uint32`, `js_create_int64`, `js_create_double`, `js_create_bigint_*`,
//     `js_create_external`) that `libjs` explicitly allows while an exception is pending.
//     (Note that `T *` has `js_type_info_t<T *>::type = T *` even though V8 only fast-calls
//     `js_external` as a parameter, not as a return type.)
template <typename R>
struct is_handle_return : std::false_type {};

template <typename R>
  requires(!std::is_void_v<R>)
struct is_handle_return<R>
    : std::bool_constant<std::is_same_v<typename js_type_info_t<R>::type, js_value_t *>> {};

template <typename R>
inline constexpr bool is_handle_return_v = is_handle_return<R>::value;

// Detects raw `js_value_t *` (stripped of cv/ref qualifiers) so SimplyBare boundaries can
// require typed `libjstl` handles (`js_object_t`, `js_handle_t`, `js_external_t<T>`, etc.).
template <typename T>
inline constexpr bool raw_js_value_v = std::is_same_v<std::remove_cvref_t<T>, js_value_t *>;

// Widens narrow integer types (`uint8_t`, `uint16_t`, `int8_t`, `int16_t`) and `<= 32`-bit
// `enum` / `enum class` values to `uint32_t` or `int32_t`, preserving the signedness of the
// source type (`enum class E : uint32_t` -> `uint32_t`, `enum class E : int32_t` -> `int32_t`).
//
// `libjstl` specializes `js_type_info_t` for 32-bit and 64-bit integers (`int32_t`, `uint32_t`,
// `int64_t`, `uint64_t`), not for 8/16-bit integers or C++ enums that operating system (OS) APIs
// commonly return. Widening in one place avoids repetitive casts in getters, `sb::prop`, and
// event channels while keeping unsigned bitmask enums with bit 31 set non-negative in JS.
// 64-bit enums and 64-bit integers stay explicit because JS `Number` is exact only up to
// `Number.MAX_SAFE_INTEGER` (2^53 - 1) whereas `BigInt` (`js_biguint64_t` / `js_bigint64_t`)
// preserves all 64 bits.
template <typename T>
inline decltype(auto)
normalize_return(T &&value) {
  using Raw = std::decay_t<T>;
  if constexpr (std::is_same_v<Raw, uint8_t> || std::is_same_v<Raw, uint16_t>) {
    return uint32_t(value);
  } else if constexpr (std::is_same_v<Raw, int8_t> || std::is_same_v<Raw, int16_t>) {
    return int32_t(value);
  } else if constexpr (std::is_enum_v<Raw>) {
    using underlying_t = std::underlying_type_t<Raw>;
    static_assert(
      sizeof(underlying_t) <= sizeof(int32_t),
      "64-bit enums must be converted explicitly"
    );
    if constexpr (std::is_signed_v<underlying_t>) {
      return int32_t(value);
    } else {
      return uint32_t(value);
    }
  } else {
    return std::forward<T>(value);
  }
}

// Type-level companion to `normalize_return`: yields the decayed post-widening type (keeping
// `void`) so function signatures and `js_property_t<...>` deduce a `libjstl`-supported type.
template <typename T>
struct normalized_return {
  using type = std::decay_t<decltype(normalize_return(std::declval<T>()))>;
};

template <>
struct normalized_return<void> {
  using type = void;
};

template <typename T>
using normalized_return_t = typename normalized_return<T>::type;

} // namespace detail

// -----------------------------------------------------------------------------
// Error boundary (`sb::fail<R>`)
// -----------------------------------------------------------------------------

// Records a pending JS `Error` on `env` (with an optional `.code` property) and exits the
// current C++ callback for any return type `R`:
//   - If `R` marshals as a `js_value_t *` handle (`is_handle_return_v<R>`), throws
//     `js_pending_exception` so `libjstl`'s callback `try/catch` skips post-call result marshalling.
//   - If `R` is `void` or an unboxed scalar/pointer, returns `R{}` (or `void`) so the pending
//     exception recorded on `env` is raised without stack unwinding (even in `noexcept` functions).
template <typename R>
inline R
fail(js_env_t *env, const char *message, const char *code = nullptr) {
  detail::check_invariant(js_throw_error(env, code, message));

  if constexpr (detail::is_handle_return_v<R>) {
    throw js_pending_exception;
  } else if constexpr (std::is_void_v<R>) {
    return;
  } else {
    return R{};
  }
}

// Convenience overload accepting `std::string` error messages.
template <typename R>
inline R
fail(js_env_t *env, std::string const &message, const char *code = nullptr) {
  return fail<R>(env, message.c_str(), code);
}

} // namespace sb

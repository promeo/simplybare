#pragma once

// SimplyBare — Module export registration (`sb::set_function`, `sb::set_constant`,
// `sb::exports_t`).
//
// Separates compile-time function registration (`exports.fn<Fn>(name)`) from value and enum
// constant registration (`exports.constant(name, val)`), automatically widens narrow integers
// and `<= 32`-bit enums, and aborts via `detail::check_invariant` if registration fails during
// module initialization.
//
// `libjstl` provides the underlying `js_set_property<Fn, Options>(env, target, name)` and
// `js_set_property(env, target, name, value)` helpers directly.

#include <cassert>
#include <js.h>
#include <jstl.h>
#include <simplybare/detail/libjstl_compat.h>
#include <simplybare/detail/scope.h>
#include <simplybare/value.h>
#include <utility>

// Forward-declares the C Application Binary Interface (ABI) entry points emitted by
// `<bare.h>`'s `BARE_MODULE(...)` macro when `<bare.h>` is included before this header,
// preserving `BARE_MODULE_EXPORT` (`__declspec(dllexport)` on Windows), attaching
// `SB_LIFETIMEBOUND` to `exports` so Clang/Microsoft Visual C++ (MSVC) warn if the transient
// `exports` handle is stored past registration, and silencing `-Wmissing-declarations` under
// strict warning flags.
#if defined(BARE_MODULE_EXPORT) && defined(BARE_MODULE_SYMBOL_NAME) && defined(BARE_MODULE_SYMBOL_REGISTER)
extern "C" {
BARE_MODULE_EXPORT const char *
BARE_MODULE_SYMBOL_NAME(void);

BARE_MODULE_EXPORT js_value_t *
BARE_MODULE_SYMBOL_REGISTER(js_env_t *env, js_value_t *exports SB_LIFETIMEBOUND);
}
#endif

namespace sb {

// -----------------------------------------------------------------------------
// Module export helpers (`sb::set_function`, `sb::set_constant`, `sb::exports_t`)
// -----------------------------------------------------------------------------

// Registers stateless compile-time C++ function pointer `Fn` — `(js_env_t *, A...) -> R` or
// `(A...) -> R` (throwing or `noexcept`) — as a JavaScript (JS) function at `target[name]`. Calls
// `libjstl`'s `js_set_property<Fn, Options>` on Clang and MSVC, and routes through
// `detail::gcc_function_registrar` on GNU Compiler Collection (GCC) for GCC Bug 83258 (requires
// `libjstl` `27cb687`). Raw `libjs` `js_function_cb` callbacks are created with `libjs`'s
// `js_create_function` instead; data-bound `js_data_t<T>` registration exists only in newer
// `libjstl` (`d38e6bb`).
template <auto Fn, js_function_options_t Options = js_function_options_t{}>
inline void
  set_function(js_env_t *env, js_value_t *target, const char *name) {
#if defined(__GNUC__) && !defined(__clang__)
  int err = detail::gcc_function_registrar<Fn>::template set<Options>(env, target, name);
#else
  int err = js_set_property<Fn, Options>(env, target, name);
#endif
  detail::check_invariant(err);
}

// Defines `target[name] = value`, widening narrow integers (`uint8_t`, `uint16_t`, `int8_t`,
// `int16_t`) and `<= 32`-bit C++ enums via `detail::normalize_return` before calling `libjstl`.
template <typename T>
inline void
set_constant(js_env_t *env, js_value_t *target, const char *name, T value) {
  // `libjstl` marshals the constant directly; refuse a record whose converter and late
  // hand-written `js_type_info_t` would produce two JS forms (`detail::has_two_js_forms`).
  static_assert(
    !detail::has_two_js_forms<detail::normalized_return_t<T>>(),
    "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>"
  );
  detail::check_invariant(js_set_property(env, target, name, detail::normalize_return(std::move(value))));
}

// Lightweight registration facade constructed once inside an addon's `BARE_MODULE` init
// function (`sb::exports_t exports{env, raw_exports};`) to bind `env` and `target` cleanly.
struct exports_t {
  js_env_t *env;
  js_value_t *target;

  // Binds `env` and `exports` for synchronous use inside module initialization. Keep it inside
  // the init callback; `SB_LIFETIMEBOUND` lets Clang and MSVC warn about some uses that would
  // outlive the arguments, a diagnostic rather than a guarantee.
  constexpr exports_t(js_env_t *e SB_LIFETIMEBOUND, js_value_t *exports SB_LIFETIMEBOUND) noexcept
      : env(e), target(exports) {}

  // Exports C++ function `Fn` on the module object under JS property `name`.
  template <auto Fn, js_function_options_t Options = js_function_options_t{}>
  void
    fn(const char *name) const {
    set_function<Fn, Options>(env, target, name);
  }

  // Exports constant scalar/enum/string `value` on the module object under JS property `name`.
  template <typename T>
  void
  constant(const char *name, T value) const {
    set_constant(env, target, name, std::move(value));
  }
};

} // namespace sb

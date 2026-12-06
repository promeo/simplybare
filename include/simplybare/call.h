#pragma once

// SimplyBare — Synchronous call and event-subscription boundaries (`sb::call`,
// `sb::construct`, `sb::init_closable`, `sb::getter`, `sb::setter`, `sb::method`,
// `sb::subscribe`, `sb::event`, `sb::assert_fast_api`).
//
// Provides platform-neutral function-pointer generators and wrapper guards parameterized by
// `ExceptionPolicy` (`sb::default_exception_policy` by default):
//   1. Unwraps `Wrapper *` externals, checks `is_closed()` before touching handles whose
//      `Traits::invalidates_on_close` is true, widens narrow integers and `<= 32`-bit enums
//      (or routes domain records and ranges through `sb::to_js`), and rolls back partially
//      initialized `sb::closable` wrappers in `sb::init_closable`.
//   2. Catches only `ExceptionPolicy::exception_type` (for example a platform status exception
//      in `<simplybare/winrt.h>`, and none at all in `sb::default_exception_policy`). At both
//      its typed and untyped callback entry points (inline at `libjstl` `27cb687`; via `js__try`
//      for non-`noexcept` callbacks in `libjstl` `d38e6bb`), `libjstl` maps
//      `std::invalid_argument` to JavaScript (JS) `TypeError`, `std::out_of_range` to
//      `RangeError`, and `std::exception` to `Error`, rethrows `js_exception_t` (from
//      `js_check_exception`) as the original JS value, and leaves `js_pending_exception_t`
//      untouched. Because `js_exception_t` derives from `std::runtime_error` at `27cb687` (and
//      `js__exception_t<E>` derives from standard exception classes in `d38e6bb`), catching
//      `std::exception` here would swallow `js_exception_t` — losing original JS error identity
//      — and collapse `TypeError` / `RangeError` into plain `Error`.

#include <cassert>
#include <concepts>
#include <exception>
#include <functional>
#include <js.h>
#include <jstl.h>
#include <simplybare/channel.h>
#include <simplybare/detail/scope.h>
#include <simplybare/policy.h>
#include <simplybare/resource.h>
#include <simplybare/value.h>
#include <type_traits>
#include <utility>

namespace sb {

// -----------------------------------------------------------------------------
// Synchronous call boundary (`sb::default_exception_policy`, `sb::call`, `sb::construct`,
// `sb::init_closable`, `sb::getter`, `sb::setter`, `sb::method`)
// -----------------------------------------------------------------------------

// Default exception policy for `sb::call`, `sb::construct`, `sb::init_closable`, `sb::getter`,
// `sb::setter`, `sb::method`, `sb::subscribe`, and `sb::event`.
// Declares no domain `exception_type`, so all C++ and JS exceptions propagate untouched to
// `libjstl`'s callback exception handler.
struct default_exception_policy {};

namespace detail {

// Detects whether `Policy` declares a domain-specific `exception_type` to catch at `sb::call`
// or `sb::subscribe`.
template <typename Policy>
concept domain_exception_policy = requires {
  typename Policy::exception_type;
};

// Invokes `body()` and, when `ExceptionPolicy` configures a domain `exception_type`, catches
// only `typename ExceptionPolicy::exception_type const &` and delegates to
// `ExceptionPolicy::template on_exception<R>(env, error)`. All other exceptions propagate
// directly to `libjstl`.
template <typename R, typename ExceptionPolicy, typename BodyFn>
inline R
invoke_boundary(js_env_t *env, BodyFn &&body) {
  if constexpr (domain_exception_policy<ExceptionPolicy>) {
    try {
      return std::forward<BodyFn>(body)();
    } catch (typename ExceptionPolicy::exception_type const &error) {
      return ExceptionPolicy::template on_exception<R>(env, error);
    }
  } else {
    (void) env;
    return std::forward<BodyFn>(body)();
  }
}

// Flexible callable dispatcher allowing `getter`, `setter`, and `method` callables to omit
// `js_env_t *` when they only need `(handle, args...)`, or accept `(env, handle, args...)`
// when constructing JS objects/wrappers on `env`. A callable that needs more of the resource
// than its handle (a write request, a buffer next to it) takes the wrapper itself:
// `(env, wrapper &, args...)` or `(wrapper &, args...)`.
template <typename Wrapper, typename Fn, typename... Args>
inline decltype(auto)
invoke_with_handle(js_env_t *env, Wrapper *self, Fn &&fn, Args &&...args) {
  using handle_t = typename Wrapper::handle_type;
  if constexpr (std::invocable<Fn, js_env_t *, handle_t &, Args...>) {
    return std::invoke(std::forward<Fn>(fn), env, self->handle, std::forward<Args>(args)...);
  } else if constexpr (std::invocable<Fn, handle_t &, Args...>) {
    return std::invoke(std::forward<Fn>(fn), self->handle, std::forward<Args>(args)...);
  } else if constexpr (std::invocable<Fn, js_env_t *, Wrapper &, Args...>) {
    return std::invoke(std::forward<Fn>(fn), env, *self, std::forward<Args>(args)...);
  } else if constexpr (std::invocable<Fn, Wrapper &, Args...>) {
    return std::invoke(std::forward<Fn>(fn), *self, std::forward<Args>(args)...);
  } else {
    static_assert(
      sizeof...(Args) == 0 && std::invocable<Fn>,
      "Callable must accept (env, handle, args...), (handle, args...), (env, wrapper, args...), (wrapper, args...), or ()"
    );
    return std::invoke(std::forward<Fn>(fn));
  }
}

// True when a callable's return type `RawR` must go through `sb::to_js(env, ...)` before
// `libjstl` sees it, allowing `sb::call` / `sb::getter` / `sb::method` callables to return
// `RawR` directly:
//   - `RawR` has an `sb::converter<RawR>` (a domain record): always routed, so `sb::to_js`
//     refuses a converter on a type `libjstl` already marshals instead of the call boundary
//     silently ignoring it.
//   - `libjstl` cannot marshal `RawR` even after `detail::normalize_return` widening (a custom
//     range, `std::vector<uint16_t>`, or an unsupported type such as `long double` or `char`):
//     routed, so ranges convert element by element and unsupported types fail with `sb::to_js`'s
//     diagnostic rather than deep inside `jstl.h`.
//   - `RawR` is a `uint8_t *` (`detail::is_byte_pointer_v`): routed, so `sb::to_js` refuses it
//     instead of `libjstl` reading a byte buffer as a null-terminated string.
//   - Otherwise (scalars including `double` — plus `float` in `libjstl` `d38e6bb` — enums,
//     `Wrapper *`, `BigInt`s, strings, and `libjstl` handles and containers): returned directly
//     so `libjstl` preserves its fast-call signature.
template <typename RawR>
consteval bool
needs_call_to_js() noexcept {
  using U = std::remove_cvref_t<RawR>;
  if constexpr (std::is_void_v<U>) {
    return false;
  } else if constexpr (has_converter_to_js<U, RawR>) {
    return true;
  } else if constexpr (is_byte_pointer_v<normalized_return_t<U>>) {
    return true;
  } else {
    return !libjstl_marshals_v<normalized_return_t<U>>;
  }
}

template <typename RawR, bool NeedsToJs = needs_call_to_js<RawR>()>
struct call_return {
  using type = normalized_return_t<RawR>;
  // Returned to `libjstl` as it is: refuse a record (or container of records) whose converter
  // and hand-written `js_type_info_t` would give two JS forms (see value.h).
  static_assert(
    !has_two_js_forms<type>(),
    "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>"
  );
};

template <typename RawR>
struct call_return<RawR, true> {
  using type = decltype(sb::to_js(std::declval<js_env_t *>(), std::declval<RawR>()));
};

template <typename RawR>
using call_return_t = typename call_return<RawR>::type;

} // namespace detail

// Wrapper-free synchronous call boundary (for static factories and constructors):
// Invokes `fn()`, widens narrow int/enum returns via `detail::normalize_return` (or converts
// domain records/ranges via `sb::to_js`), and catches only `ExceptionPolicy::exception_type`
// (if configured), letting all other exceptions reach `libjstl`.
template <typename ExceptionPolicy = default_exception_policy, typename Fn>
inline auto
call(js_env_t *env, Fn &&fn)
  -> detail::call_return_t<decltype(std::forward<Fn>(fn)())> {
  using RawR = decltype(std::forward<Fn>(fn)());
  using R = detail::call_return_t<RawR>;
  return detail::invoke_boundary<R, ExceptionPolicy>(env, [&]() -> R {
    if constexpr (std::is_void_v<RawR>) {
      std::forward<Fn>(fn)();
      return;
    } else if constexpr (detail::needs_call_to_js<RawR>()) {
      return sb::to_js(env, std::forward<Fn>(fn)());
    } else {
      return detail::normalize_return(std::forward<Fn>(fn)());
    }
  });
}

// Wrapper-bound synchronous call boundary:
//   1. If `Wrapper` is a `closable` whose `should_throw_when_closed()` (`Traits::invalidates_on_close`)
//      is true, checks `self->is_closed()` before touching `self->handle` and fails with
//      `"<Name> is destroyed"` on both fast and slow paths.
//   2. Invokes `fn` with `self->handle` (and `env` if requested), normalizes or converts the
//      return value, and catches only `ExceptionPolicy::exception_type` (if configured).
template <typename ExceptionPolicy = default_exception_policy, typename Wrapper, typename Fn>
inline auto
call(js_env_t *env, Wrapper *self, Fn &&fn)
  -> detail::call_return_t<
    decltype(detail::invoke_with_handle(env, self, std::forward<Fn>(fn)))> {
  using RawR = decltype(detail::invoke_with_handle(env, self, std::forward<Fn>(fn)));
  using R = detail::call_return_t<RawR>;

  if constexpr (Wrapper::is_closable_resource) {
    if constexpr (Wrapper::should_throw_when_closed()) {
      if (self->is_closed()) {
        return fail<R>(env, Wrapper::destroyed_message());
      }
    }
  }

  return detail::invoke_boundary<R, ExceptionPolicy>(env, [&]() -> R {
    if constexpr (std::is_void_v<RawR>) {
      detail::invoke_with_handle(env, self, std::forward<Fn>(fn));
      return;
    } else if constexpr (detail::needs_call_to_js<RawR>()) {
      return sb::to_js(
        env,
        detail::invoke_with_handle(env, self, std::forward<Fn>(fn))
      );
    } else {
      return detail::normalize_return(
        detail::invoke_with_handle(env, self, std::forward<Fn>(fn))
      );
    }
  });
}

// Ready-to-export zero-argument constructor (`&sb::construct<Box>`) for default-constructible
// value wrappers (`sb::box<Handle>`).
template <typename Box, typename ExceptionPolicy = default_exception_policy>
inline js_external_t<Box>
construct(js_env_t *env, js_receiver_t) {
  return call<ExceptionPolicy>(env, [&] {
    return Box::wrap(env, typename Box::handle_type());
  });
}

// Exception-safe factory for `sb::closable` wrappers that perform fallible setup (such as
// attaching eager `sb::channel` subscriptions) before returning the JS external:
// if `init(self)` throws, `self->close()` and `self->release()` detach any already-subscribed
// channels and free `self` before `call<ExceptionPolicy>` propagates the error.
template <
  typename Derived,
  typename ExceptionPolicy = default_exception_policy,
  typename MakeHandleFn,
  typename InitFn>
inline js_external_t<Derived>
init_closable(js_env_t *env, MakeHandleFn &&make_handle, InitFn &&init) {
  return call<ExceptionPolicy>(env, [&]() -> js_external_t<Derived> {
    auto *self = new Derived(std::forward<MakeHandleFn>(make_handle)());
    try {
      std::forward<InitFn>(init)(self);
    } catch (...) {
      self->close();
      self->release();
      throw;
    }
    js_external_t<Derived> out;
    Derived::adopt_to_external(env, self, out);
    return out;
  });
}

// In-place variant for handles that must not move once initialized (a libuv handle is linked
// into its loop by address): default-constructs `Derived`, then `init(self)` initializes
// `self->handle` where it lives and calls `self->arm(env)` as soon as the native init call has
// succeeded. If `init` throws, `self->close()` closes the handle only if it was armed
// (asynchronously when `Derived` has `close_handle_async`) and `self->release()` drops the
// caller's hold; any bound `sb::loop_ref` / `sb::loop_callback` slots are released either way.
template <typename Derived, typename ExceptionPolicy = default_exception_policy, typename InitFn>
inline js_external_t<Derived>
init_closable(js_env_t *env, InitFn &&init) {
  return call<ExceptionPolicy>(env, [&]() -> js_external_t<Derived> {
    auto *self = new Derived();
    try {
      std::forward<InitFn>(init)(self);
    } catch (...) {
      self->close();
      self->release();
      throw;
    }
    js_external_t<Derived> out;
    Derived::adopt_to_external(env, self, out);
    return out;
  });
}

// Generates a function pointer `R (*)(js_env_t *, js_receiver_t, Wrapper *)` for `exports.fn<...>`.
// Including `js_receiver_t` places the receiver at `js_callback_signature_t::args[0]` as required
// by `libjs`, keeping the function eligible for V8's fast-call Application Programming Interface
// (API) whenever `R` is `void`, a scalar, or a 64-bit `BigInt`.
template <typename Wrapper, auto Accessor, typename ExceptionPolicy = default_exception_policy>
inline auto
getter(js_env_t *env, js_receiver_t, Wrapper *self)
  -> detail::call_return_t<decltype(detail::invoke_with_handle(env, self, Accessor))> {
  using R = detail::call_return_t<decltype(detail::invoke_with_handle(env, self, Accessor))>;
  static_assert(
    !detail::raw_js_value_v<R>,
    "sb::getter return type must be a typed C++ value or libjstl handle, never raw js_value_t* (which erases type info and disables V8 Fast API)"
  );
  return call<ExceptionPolicy>(env, self, Accessor);
}

// Generates a function pointer `void (*)(js_env_t *, js_receiver_t, Wrapper *, Arg)`, eligible
// for V8's fast-call API when `Arg` is an unboxed scalar, `BigInt`, or external pointer.
template <
  typename Wrapper,
  typename Arg,
  auto Mutator,
  typename ExceptionPolicy = default_exception_policy>
inline void
setter(js_env_t *env, js_receiver_t, Wrapper *self, Arg value) {
  static_assert(
    !detail::raw_js_value_v<Arg>,
    "sb::setter parameter Arg must be a typed C++ value or libjstl handle, never raw js_value_t* (which erases type info and disables V8 Fast API)"
  );
  // `libjstl` unmarshals `Arg` at the call: refuse a type it can only marshal (the input-side
  // counterpart of `sb::from_js`'s `detail::libjstl_unmarshals_v` check).
  static_assert(detail::libjstl_unmarshals_v<std::remove_cvref_t<Arg>>, "sb::setter / sb::method parameter: libjstl cannot unmarshal this type (an output-only type such as std::span<const T>, a pointer to const, or a type without js_type_info_t); take std::span<T> for a TypedArray view, or an owning type");
  // `libjstl` unmarshals `Arg` itself: the input-side counterpart of the output refusals of a
  // record with two JS forms (value.h, `detail::has_two_js_forms`).
  static_assert(!detail::has_two_js_forms<std::remove_cvref_t<Arg>>(), "sb: this parameter type is (or contains) a record with an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so libjstl would unmarshal it with the hand-written form while sb::from_js uses the converter; give a record js_type_info_t only through sb::record_type_info<T>");
  call<ExceptionPolicy>(env, self, [&](js_env_t *e, typename Wrapper::handle_type &) {
    detail::invoke_with_handle(e, self, Mutator, std::move(value));
  });
}

// Policy-parameterized implementation backing both `sb::method` and platform aliases such as
// `sb::winrt::method` while keeping trailing `Args...` packs deducible/specifiable.
template <typename ExceptionPolicy, typename Wrapper, auto Fn, typename... Args>
inline auto
method_with_policy(js_env_t *env, js_receiver_t, Wrapper *self, Args... args)
  -> detail::call_return_t<
    decltype(detail::invoke_with_handle(env, self, Fn, std::declval<Args>()...))> {
  using R = detail::call_return_t<
    decltype(detail::invoke_with_handle(env, self, Fn, std::declval<Args>()...))>;
  static_assert(
    !detail::raw_js_value_v<R> && (!detail::raw_js_value_v<Args> && ...),
    "sb::method parameters and return type must be typed C++ values or libjstl handles, never raw js_value_t* (which erases type info and disables V8 Fast API)"
  );
  // `libjstl` unmarshals each of `Args` itself (see `sb::setter`).
  static_assert((detail::libjstl_unmarshals_v<std::remove_cvref_t<Args>> && ...), "sb::setter / sb::method parameter: libjstl cannot unmarshal this type (an output-only type such as std::span<const T>, a pointer to const, or a type without js_type_info_t); take std::span<T> for a TypedArray view, or an owning type");
  static_assert(!(detail::has_two_js_forms<std::remove_cvref_t<Args>>() || ...), "sb: this parameter type is (or contains) a record with an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so libjstl would unmarshal it with the hand-written form while sb::from_js uses the converter; give a record js_type_info_t only through sb::record_type_info<T>");
  return call<ExceptionPolicy>(
    env,
    self,
    [&](js_env_t *e, typename Wrapper::handle_type &) -> decltype(auto) {
      return detail::invoke_with_handle(e, self, Fn, std::move(args)...);
    }
  );
}

// Generates a real C++ function pointer `R (*)(js_env_t *, js_receiver_t, Wrapper *, Args...)`
// for general synchronous methods taking zero or more arguments beyond `self`.
template <typename Wrapper, auto Fn, typename... Args>
inline auto
method(js_env_t *env, js_receiver_t recv, Wrapper *self, Args... args)
  -> detail::call_return_t<
    decltype(detail::invoke_with_handle(env, self, Fn, std::declval<Args>()...))> {
  return method_with_policy<default_exception_policy, Wrapper, Fn, Args...>(
    env, recv, self, std::move(args)...
  );
}

// -----------------------------------------------------------------------------
// Compile-time V8 fast-call signature check (`sb::is_fast_api_fn_v`, `sb::assert_fast_api`)
// -----------------------------------------------------------------------------

namespace detail {

// True when a `libjstl` `js_type_info_t<R>::signature` value is supported by `libjs`'s V8
// backend as an unboxed fast-call return type (`void`, `bool`, 32/64-bit ints, `double` — plus
// `float` in `libjstl` `d38e6bb` — and 64-bit `BigInt`s; V8 does not support `js_external` as a
// fast-call return type).
consteval bool
is_fast_api_return_sig(int sig) noexcept {
  switch (sig) {
  case js_undefined:
  case js_boolean:
  case js_int32:
  case js_uint32:
  case js_int64:
  case js_uint64:
  case js_float64:
  case js_bigint64:
  case js_biguint64:
    return true;
  default:
    return false;
  }
}

// True when a `libjstl` `js_type_info_t<A>::signature` value is supported by `libjs`'s V8
// backend as an unboxed fast-call parameter after the leading `js_receiver_t` (`js_object`)
// receiver: all fast-call scalar and `BigInt` types plus `js_external` (`Wrapper *`).
consteval bool
is_fast_api_arg_sig(int sig) noexcept {
  switch (sig) {
  case js_boolean:
  case js_int32:
  case js_uint32:
  case js_int64:
  case js_uint64:
  case js_float64:
  case js_bigint64:
  case js_biguint64:
  case js_external:
    return true;
  default:
    return false;
  }
}

// In `libjs`'s V8 backend, a single `v8::CFunction` shares one 64-bit integer representation
// (`Int64Representation::kNumber` vs `kBigInt`) across its entire signature; mixing Number-backed
// 64-bit integers (`int64_t` / `uint64_t`) with 64-bit `BigInt`s (`js_bigint64_t` /
// `js_biguint64_t`) causes `libjs` to fall back to the untyped callback.
consteval bool
is_number_int64_sig(int sig) noexcept {
  return sig == js_int64 || sig == js_uint64;
}

consteval bool
is_bigint64_sig(int sig) noexcept {
  return sig == js_bigint64 || sig == js_biguint64;
}

template <typename... Sigs>
consteval bool
has_consistent_int64_rep(Sigs... sigs) noexcept {
  bool has_num64 = (is_number_int64_sig(sigs) || ...);
  bool has_big64 = (is_bigint64_sig(sigs) || ...);
  return !(has_num64 && has_big64);
}

} // namespace detail

// True when a `(js_env_t *, js_receiver_t, A...) -> R` function pointer (throwing or `noexcept`,
// matching the shape produced by `sb::getter`, `sb::setter`, `sb::method`, `Derived::destroy`,
// `sb::unsubscribe`, and `sb::lease`) has a `libjstl` signature compatible with `libjs`'s V8
// fast-call registration rules (`args[0]` is `js_receiver_t`, remaining parameters satisfy
// `is_fast_api_arg_sig`, `R` satisfies `is_fast_api_return_sig`, and 64-bit `Number` integers
// are not mixed with 64-bit `BigInt`s). Actual JIT fast-call invocation remains a runtime
// property; `libjstl` provides `js_function_statistics_t` to observe runtime call counts.
namespace detail {

// A raw `js_value_t *` is rejected before its metadata is looked at: the pinned `libjstl`'s
// generic `T *` specialization doesn't instantiate for it.
template <typename T>
concept has_fast_api_signature_info =
  !std::is_same_v<std::remove_cv_t<T>, js_value_t *> && requires { js_type_info_t<T>::signature; };

// `false`, not a compile error, when a type has no `libjstl` marshalling metadata.
template <typename R, typename... A>
consteval bool
fast_api_signature_ok() noexcept {
  if constexpr (has_fast_api_signature_info<R> && (has_fast_api_signature_info<A> && ...)) {
    return is_fast_api_return_sig(js_type_info_t<R>::signature) &&
           (is_fast_api_arg_sig(js_type_info_t<A>::signature) && ...) &&
           has_consistent_int64_rep(js_type_info_t<R>::signature, js_type_info_t<A>::signature...);
  } else {
    return false;
  }
}

} // namespace detail

template <typename FnType>
struct is_fast_api_callable : std::false_type {};

template <typename R, typename... A, bool NoExcept>
struct is_fast_api_callable<R (*)(js_env_t *, js_receiver_t, A...) noexcept(NoExcept)>
    : std::bool_constant<detail::fast_api_signature_ok<R, A...>()> {};

template <auto Fn>
inline constexpr bool is_fast_api_fn_v =
  is_fast_api_callable<std::decay_t<decltype(Fn)>>::value;

namespace detail {

// One `static_assert` per function so compiler diagnostics name the specific `Fn` that failed.
template <auto Fn>
consteval void
assert_one_fast_api() noexcept {
  static_assert(
    is_fast_api_fn_v<Fn>,
    "Function signature is not compatible with libjs V8 Fast-API registration (expected void/scalar/BigInt return, Wrapper*/scalar/BigInt parameters, and no mixing of int64_t/uint64_t with BigInt; check that no converter or js_object_t/js_handle_t/js_value_t* erased the fast-call signature)"
  );
}

} // namespace detail

// Fails compilation if any listed export's static signature is incompatible with `libjs`'s V8
// fast-call registration — for example if a return converter, a `js_object_t` parameter, or
// mixed 64-bit `Number`/`BigInt` types would force registration onto the untyped callback.
template <auto... Fns>
consteval void
assert_fast_api() noexcept {
  (detail::assert_one_fast_api<Fns>(), ...);
}

// -----------------------------------------------------------------------------
// Event subscription boundary (`sb::subscribe`, `sb::event`)
// -----------------------------------------------------------------------------

// Subscribes `channel` on `self` with closed-handle and domain-exception boundary guards:
//   - When `Wrapper::should_throw_when_closed()` is true, throws `"<Name> is destroyed"` if
//     `self` is already closed.
//   - Otherwise no-ops if `self->is_closed()`.
//   - Catches only `ExceptionPolicy::exception_type` (if configured) after `channel.subscribe`
//     rolls back its thread-safe function (TSFN) loop reference, letting all other exceptions
//     reach `libjstl`.
template <
  typename ExceptionPolicy = default_exception_policy,
  typename Wrapper,
  typename Channel,
  typename Listener,
  typename AttachFn>
inline void
subscribe(
  js_env_t *env,
  Wrapper *self,
  Channel &channel,
  js_object_t const &receiver,
  Listener const &listener,
  AttachFn &&attach
) {
  if constexpr (Wrapper::is_closable_resource) {
    if constexpr (Wrapper::should_throw_when_closed()) {
      if (self->throw_if_closed(env)) return;
    } else {
      if (self->is_closed()) return;
    }
  }

  detail::invoke_boundary<void, ExceptionPolicy>(env, [&] {
    channel.subscribe(env, receiver, listener, std::forward<AttachFn>(attach));
  });
}

// Overload of `sb::subscribe` accepting a stateless JS-thread `on_deliver` hook.
template <
  typename ExceptionPolicy = default_exception_policy,
  typename Wrapper,
  typename Channel,
  typename Listener,
  typename AttachFn,
  typename OnDeliver>
inline void
subscribe(
  js_env_t *env,
  Wrapper *self,
  Channel &channel,
  js_object_t const &receiver,
  Listener const &listener,
  AttachFn &&attach,
  OnDeliver &&on_deliver
) {
  static_assert(
    detail::stateless_deliver_hook_for<OnDeliver, Wrapper>,
    "sb::subscribe on_deliver hook must be a stateless callable invocable as (sb::env_t, Wrapper&) matching the wrapper type"
  );
  if constexpr (Wrapper::is_closable_resource) {
    if constexpr (Wrapper::should_throw_when_closed()) {
      if (self->throw_if_closed(env)) return;
    } else {
      if (self->is_closed()) return;
    }
  }

  detail::invoke_boundary<void, ExceptionPolicy>(env, [&] {
    channel.subscribe(
      env,
      self,
      receiver,
      listener,
      std::forward<AttachFn>(attach),
      std::forward<OnDeliver>(on_deliver)
    );
  });
}

// Ready-to-export lazy event subscription function pointer (`&sb::event<&W::ch, Attach>`),
// paired with `sb::unsubscribe<&W::ch>` for `sb::keep_loop_alive` channels driven by JS
// `EventEmitter` `newListener` / `removeListener` transitions.
//
// `Attach` runs synchronously on the JS thread and may accept either `Attach(handle, emit)` or
// — when the native callback also needs per-wrapper state such as an `sb::request_table` —
// `Attach(wrapper, emit)`. Anything the operating system (OS) callback retains across threads
// must be copied by value (a shared handle, a `request_table` copy, `emit`), never a pointer or
// reference to `wrapper`, which the garbage collector (GC) can free while OS callbacks run.
template <
  auto ChannelMember,
  auto Attach,
  typename ExceptionPolicy = default_exception_policy>
inline void
event(
  js_env_t *env,
  js_receiver_t,
  typename detail::member_pointer_traits<ChannelMember>::class_type *self,
  js_object_t receiver,
  typename detail::member_pointer_traits<ChannelMember>::member_type::listener_type listener
) {
  using channel_t = typename detail::member_pointer_traits<ChannelMember>::member_type;
  static_assert(
    channel_t::policy == loop_policy::keep_loop_alive,
    "sb::event requires a channel declared with sb::keep_loop_alive"
  );
  using emitter_t = typename channel_t::emitter_type;
  using class_t = typename detail::member_pointer_traits<ChannelMember>::class_type;
  subscribe<ExceptionPolicy>(
    env,
    self,
    self->*ChannelMember,
    receiver,
    listener,
    [&](emitter_t emit) {
      // Handle-first precedence: `(handle, emit)` is checked before `(wrapper, emit)` so an
      // `Attach` whose first parameter is `auto` receives `self->handle`; spell out the wrapper
      // type `class_t &` on the first parameter to receive `*self` instead.
      if constexpr (std::invocable<decltype(Attach), typename class_t::handle_type &, emitter_t>) {
        return Attach(self->handle, std::move(emit));
      } else {
        static_assert(
          std::invocable<decltype(Attach), class_t &, emitter_t>,
          "sb::event: Attach must be invocable as Attach(handle, emit) or Attach(wrapper, emit)"
        );
        return Attach(*self, std::move(emit));
      }
    }
  );
}

} // namespace sb

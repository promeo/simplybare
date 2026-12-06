#pragma once

// SimplyBare — Cross-thread native-to-JavaScript (JS) event channels (`sb::channel`,
// `sb::sources`, `sb::args`, `sb::tsfn_claim`, `sb::channel_emitter`, `sb::unsubscribe`,
// `sb::lease`).
//
// An `sb::channel` is a data member of an `sb::closable` wrapper that bridges one or more
// operating system (OS) event callbacks on background threads to a typed JS prototype method on
// the JS thread:
//   - Single-listener pinning: each channel binds one `(receiver, listener)` pair on its first
//     `subscribe()` (typically `(jsThis, jsThis._onevent)`). Re-subscribing after `unsubscribe()`
//     reuses the existing `libjs` thread-safe function (TSFN) and verifies via `js_strict_equals`
//     (`===`) that the same pair was passed; multi-listener fan-out stays in JS's `EventEmitter`
//     layer so C++ remains single-owner.
//   - Weak receiver reference and temporary lease: `receiver` is stored as a weak `js_ref_t *`
//     (`count = 0`) so subscribing a `manual_loop_ref` wrapper does not form a C++-to-JS cycle
//     that prevents garbage collection (GC). When JS awaits an asynchronous outcome settled
//     through `receiver`, `lease(env, true)` temporarily increments that reference (`0 -> 1`)
//     and `lease(env, false)` restores `0` (`libjstl`'s `js_persistent_t<T>` manages strong
//     `count >= 1` references only and deletes the reference once `count` reaches `0`).
//   - Producer and teardown safety: background callbacks hold only an `sb::channel_emitter`
//     backed by a reference-counted `tsfn_claim` (never a raw wrapper pointer or `js_env_t *`),
//     a Resource Acquisition Is Initialization (RAII) revoker unregisters the OS callback on
//     `unsubscribe()` or `close()`, and a deferred teardown hook (`js_deferred_teardown_t`) plus
//     `closable_base::retain()` / `release()` keep the C++ owner alive until the TSFN drains.

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <js.h>
#include <jstl.h>
#include <memory>
#include <simplybare/detail/scope.h>
#include <simplybare/policy.h>
#include <simplybare/resource.h>
#include <simplybare/value.h>
#include <tuple>
#include <type_traits>
#include <utility>

namespace sb {

// Typed `libjstl` signature for a JS prototype listener method `receiver._onEvent(args...)`
// where `js_receiver_t` binds the JS `this` value and each `Args...` is widened via
// `detail::normalized_return_t`.
template <typename... Args>
using listener_fn_t = js_function_t<void, js_receiver_t, detail::normalized_return_t<Args>...>;

// Multiple native events feeding a single channel: `sb::channel<sb::sources<R1, R2, ...>, ...>`
// stores one revoker slot per distinct revoker type `Rn`, while sharing one TSFN, one pinned
// `(receiver, listener)` pair, one queue, one event-loop hold, and one receiver lease.
//
// Useful when several related OS callbacks (such as read, write, and status events on the same
// server handle) dispatch through a single JS handler `(kind, id, info)` and share a single
// `channel::lease` and loop-reference lifecycle rather than coordinating separate channels by
// hand. `subscribe` selects its revoker slot from `attach`'s return type, `unsubscribe<R>`
// detaches that slot (dropping the `keep_loop_alive` hold only when the last source detaches),
// and closing the owner revokes every slot.
namespace detail {

// How many of `Ts...` are the exact type `T`.
template <typename T, typename... Ts>
inline constexpr size_t type_count_v = (size_t(std::same_as<T, Ts>) + ... + size_t(0));

} // namespace detail

template <typename... Revokers>
struct sources {
  static_assert(
    sizeof...(Revokers) >= 2,
    "sb::sources<...> is for two or more native events; a channel with one event names its revoker type directly"
  );
  static_assert(sizeof...(Revokers) <= 32, "sb::sources<...> takes at most 32 native events (one bit each)");
  // Each source is identified by the revoker type its `attach` returns, so all revoker types
  // must be distinct.
  static_assert(
    ((detail::type_count_v<Revokers, Revokers...> == 1) && ...),
    "sb::sources<...>: each native event needs its own revoker type (sources are told apart by the type their attach returns)"
  );
};

// Positional listener arguments returned by a custom channel `ToJs` converter: returning
// `sb::args<A, B, C>{a, b, c}` invokes the JS listener as `listener(a, b, c)` (typed
// `listener_fn_t<A, B, C>`) instead of passing a single JS `Array`.
//
// Needed when a JS listener takes multiple positional arguments whose conversion depends on the
// payload (for example `(kind, id, info)` where `info` is a converted object for some kinds and
// `null` for others): a default `std::tuple` payload spreads elements without custom conversion,
// while returning `std::tuple` from a custom `ToJs` keeps its standard `libjstl` meaning of a
// single JS `Array`.
template <typename... Ts>
struct args : std::tuple<Ts...> {
  using std::tuple<Ts...>::tuple;
};

template <typename... Ts>
args(Ts...) -> args<Ts...>;

namespace detail {

template <typename T>
inline constexpr bool is_sb_args_v = false;

template <typename... Ts>
inline constexpr bool is_sb_args_v<args<Ts...>> = true;

// The revoker slots of a channel: one slot for a plain `Revoker`, one per type for
// `sb::sources<Rs...>`.
template <typename Revoker>
struct revoker_slots {
  using tuple_type = std::tuple<Revoker>;
  static constexpr size_t count = 1;
};

template <typename... Rs>
struct revoker_slots<sources<Rs...>> {
  // Completes `sources<Rs...>` (a template argument is never instantiated on its own), so its
  // checks (two or more sources, distinct revoker types) run for every channel declared with it.
  static_assert(sizeof(sources<Rs...>) > 0);
  using tuple_type = std::tuple<Rs...>;
  static constexpr size_t count = sizeof...(Rs);
};

// Index of `R` among `Rs...`, or `sizeof...(Rs)` when `R` is not exactly one of them.
template <typename R, typename... Rs>
consteval size_t
source_index() noexcept {
  constexpr bool matches[] = {std::same_as<R, Rs>...};
  size_t found = sizeof...(Rs);
  size_t hits = 0;
  for (size_t i = 0; i < sizeof...(Rs); ++i) {
    if (matches[i]) {
      found = i;
      ++hits;
    }
  }
  return hits == 1 ? found : sizeof...(Rs);
}

template <typename R, typename Tuple>
struct source_index_in;

template <typename R, typename... Rs>
struct source_index_in<R, std::tuple<Rs...>> {
  static constexpr size_t value = source_index<R, Rs...>();
};

// Enforces the single-listener pinning contract on re-subscription (after `unsubscribe()`
// detached the native revoker and unreferenced the loop): reuses the TSFN only when
// `receiver === old_recv` and `listener === old_listener`, throwing a JS `Error` otherwise.
inline void
check_channel_resubscribe(
  js_env_t *env,
  js_ref_t *receiver_ref,
  js_ref_t *listener_ref,
  js_value_t *receiver,
  js_value_t *listener
) {
  js_value_t *old_recv = nullptr;
  check_js(js_get_reference_value(env, receiver_ref, &old_recv));

  js_value_t *old_listener = nullptr;
  check_js(js_get_reference_value(env, listener_ref, &old_listener));

  bool same_recv = false;
  if (old_recv != nullptr) {
    check_js(js_strict_equals(env, old_recv, receiver, &same_recv));
  }

  bool same_listener = false;
  if (old_listener != nullptr) {
    check_js(js_strict_equals(env, old_listener, listener, &same_listener));
  }

  if (!same_recv || !same_listener) {
    check_invariant(
      js_throw_error(
        env, nullptr, "sb::channel cannot be re-subscribed with a different receiver or listener"
      )
    );
    throw js_pending_exception;
  }
}

// Creates weak (`refcount = 0`) persistent references to `receiver` and `listener`.
// A strong reference (`refcount = 1`) from C++ back to the JS `EventEmitter` instance
// (`receiver`) would form a C++-to-JS cycle (`receiver._wrapper -> owner -> channel ->
// receiver_ref -> receiver`), preventing GC from ever collecting a subscribed object when
// `loop_policy` is `manual_loop_ref`. (`listener` itself stays alive while the TSFN is open
// because `js_create_threadsafe_function` holds an internal reference to it; `listener_ref` is
// kept for `===` pinning checks.)
inline void
create_channel_refs(
  js_env_t *env,
  js_value_t *receiver,
  js_value_t *listener,
  js_ref_t *&receiver_ref,
  js_ref_t *&listener_ref
) {
  check_js(js_create_reference(env, receiver, 0, &receiver_ref));

  // Roll back `receiver_ref` if the second `js_create_reference` fails so no table slot leaks.
  int err = js_create_reference(env, listener, 0, &listener_ref);
  if (err < 0) {
    check_invariant(js_delete_reference(env, receiver_ref));
    receiver_ref = nullptr;
    throw js_pending_exception;
  }
}

// Deletes `receiver_ref` and `listener_ref` idempotently during error rollback or `on_finalize`.
inline void
delete_channel_refs(js_env_t *env, js_ref_t *&receiver_ref, js_ref_t *&listener_ref) noexcept {
  if (receiver_ref != nullptr) {
    check_invariant(js_delete_reference(env, receiver_ref));
    receiver_ref = nullptr;
  }
  if (listener_ref != nullptr) {
    check_invariant(js_delete_reference(env, listener_ref));
    listener_ref = nullptr;
  }
}

// -----------------------------------------------------------------------------
// Explicit JS-thread delivery hook (`on_deliver`) traits
// -----------------------------------------------------------------------------

// Type-erased `noexcept` function pointer stored in `channel_core::on_deliver_`.
// Runs on the JS thread inside `on_dispatch` immediately before the JS listener is called (for
// example unreferencing a `manual_loop_ref` channel when a terminal `'stopped'` event arrives so
// user code inside the listener sees the updated loop-reference state).
using deliver_hook_fn = void (*)(js_env_t *, closable_base &) noexcept;

// Extracts the concrete `Owner` parameter type from a function pointer or stateless lambda
// `operator()` signature `(EnvArg, Owner &)` so SimplyBare can reject hooks whose `Owner &`
// parameter does not match the channel's actual owner class.
template <typename T>
struct deliver_hook_owner_traits;

template <typename EnvArg, typename Owner>
struct deliver_hook_owner_traits<void (*)(EnvArg, Owner &)> {
  using owner_type = Owner;
};

template <typename EnvArg, typename Owner>
struct deliver_hook_owner_traits<void (*)(EnvArg, Owner &) noexcept> {
  using owner_type = Owner;
};

template <typename C, typename EnvArg, typename Owner>
struct deliver_hook_owner_traits<void (C::*)(EnvArg, Owner &) const> {
  using owner_type = Owner;
};

template <typename C, typename EnvArg, typename Owner>
struct deliver_hook_owner_traits<void (C::*)(EnvArg, Owner &) const noexcept> {
  using owner_type = Owner;
};

// Validates a stateless callable object (such as `[](sb::env_t, my_wrapper_t &)`) passed as an
// `on_deliver` hook:
//   - Must be empty (`std::is_empty_v`) and default-constructible so `channel_core` stores a
//     plain `deliver_hook_fn` pointer without `std::function` allocation.
//   - Must take the exact `Owner &` by reference (rejecting by-value slicing, `closable_base &`,
//     or an unrelated `closable` subclass).
template <typename F, typename Owner>
concept stateless_deliver_hook_for =
  std::derived_from<Owner, closable_base> &&
  std::is_empty_v<std::decay_t<F>> &&
  std::is_default_constructible_v<std::decay_t<F>> &&
  requires {
    typename deliver_hook_owner_traits<decltype(&std::decay_t<F>::operator())>::owner_type;
  } &&
  std::same_as<
    typename deliver_hook_owner_traits<decltype(&std::decay_t<F>::operator())>::owner_type,
    Owner> &&
  std::invocable<std::decay_t<F>, env_t, Owner &>;

// Synthesizes a `noexcept` C function pointer that downcasts `closable_base &` to `Owner &`
// (verified at `subscribe()` time via `stateless_deliver_hook_for` and `has_owner()`) and
// catches any exception so `on_dispatch` never unwinds into C.
template <typename Owner, stateless_deliver_hook_for<Owner> F>
constexpr deliver_hook_fn
make_deliver_hook(F) noexcept {
  using callable_t = std::decay_t<F>;
  return +[](js_env_t *env, closable_base &base) noexcept {
    try {
      callable_t{}(env_t{env}, static_cast<Owner &>(base));
    } catch (...) {
    }
  };
}

// Compile-time validator for the non-type template parameter (NTTP)
// `channel.subscribe<OnDeliver>(...)` overload, accepting either a free function pointer
// `void (*)(sb::env_t, Owner &)` or a captureless lambda NTTP.
template <auto OnDeliver, typename Owner>
concept valid_deliver_hook_nttp =
  std::derived_from<Owner, closable_base> &&
  ((std::is_pointer_v<std::decay_t<decltype(OnDeliver)>> &&
    requires {
      typename deliver_hook_owner_traits<std::decay_t<decltype(OnDeliver)>>::owner_type;
    } &&
    std::same_as<
      typename deliver_hook_owner_traits<std::decay_t<decltype(OnDeliver)>>::owner_type,
      Owner> &&
    std::invocable<decltype(OnDeliver), env_t, Owner &>) ||
   (!std::is_pointer_v<std::decay_t<decltype(OnDeliver)>> &&
    stateless_deliver_hook_for<decltype(OnDeliver), Owner>) );

// Compile-time (`consteval`) trampoline builder for NTTP `OnDeliver` hooks.
template <typename Owner, auto OnDeliver>
  requires valid_deliver_hook_nttp<OnDeliver, Owner>
consteval deliver_hook_fn
make_deliver_hook_nttp() noexcept {
  using fn_t = std::decay_t<decltype(OnDeliver)>;
  if constexpr (std::is_pointer_v<fn_t>) {
    return +[](js_env_t *env, closable_base &base) noexcept {
      try {
        OnDeliver(env_t{env}, static_cast<Owner &>(base));
      } catch (...) {
      }
    };
  } else {
    return make_deliver_hook<Owner>(OnDeliver);
  }
}

// -----------------------------------------------------------------------------
// Canonical 2-argument converter (`ToJs(env, payload)`) traits
// -----------------------------------------------------------------------------

// Default `ToJs` functor when `sb::channel` omits the 4th template argument:
//   - For `Payload == void`: empty sentinel type (never invoked; `dispatch_payload` calls
//     `listener()` with zero payload arguments).
//   - For `Payload != void` without an `sb::converter<Payload>` specialization: identity
//     pass-through returning `Payload &` so scalar, string, and tuple payloads (`int32_t`,
//     `std::tuple<int32_t, int32_t>`) need no custom converter.
//   - For `Payload != void` with an `sb::converter<Payload>::to_js` specialization: delegates
//     automatically to `sb::to_js(js, value)` so record-payload channels reuse
//     `sb::converter<Payload>` without repeating a `ToJs` template argument.
template <typename Payload>
struct default_channel_to_js {
  static_assert(std::is_void_v<Payload>, "default_channel_to_js<void> is a sentinel only");
};

template <typename Payload>
  requires(!std::is_void_v<Payload> && !has_converter_to_js<Payload, Payload &>)
struct default_channel_to_js<Payload> {
  constexpr Payload &
  operator()(env_t, Payload &value) const noexcept {
    return value;
  }
};

template <typename Payload>
  requires(!std::is_void_v<Payload> && has_converter_to_js<Payload, Payload &>)
struct default_channel_to_js<Payload> {
  auto
  operator()(env_t js, Payload &value) const {
    return sb::to_js(js, value);
  }
};

template <typename Payload>
inline constexpr default_channel_to_js<Payload> default_to_js{};

// True iff `ToJs` is SimplyBare's built-in `default_to_js<Payload>` (used to enable automatic
// positional unpacking when `Payload` is `std::tuple<Args...>` without a custom `ToJs`).
template <typename Payload, auto ToJs>
inline constexpr bool is_default_channel_to_js_v =
  std::same_as<std::remove_cvref_t<decltype(ToJs)>, default_channel_to_js<Payload>>;

// True when no element of an `sb::args<Ts...>` result is a raw `js_value_t *` (any other result
// type: true).
template <typename R>
inline constexpr bool args_elements_typed_v = true;

// True unless `ToJs` returns an `sb::args<Ts...>` with an element `libjstl` cannot marshal.
template <typename Payload, auto ToJs>
consteval bool
args_elements_marshal() {
  if constexpr (std::is_void_v<Payload>) {
    return true;
  } else if constexpr (!std::invocable<decltype(ToJs), env_t, std::add_lvalue_reference_t<Payload>>) {
    return true;
  } else {
    using result_t = std::remove_cvref_t<std::invoke_result_t<decltype(ToJs), env_t, Payload &>>;
    if constexpr (is_sb_args_v<result_t>) {
      return []<typename... Ts>(args<Ts...> *) {
        return (libjstl_marshals_v<normalized_return_t<Ts>> && ...);
      }(static_cast<result_t *>(nullptr));
    } else {
      return true;
    }
  }
}

// `has_two_js_forms` (value.h) for what a channel's `ToJs` returns: each element of an
// `sb::args<Ts...>` is handed to `libjstl` on its own, so each is asked.
template <typename R>
consteval bool
result_has_two_js_forms() {
  if constexpr (is_sb_args_v<R>) {
    return []<typename... Ts>(args<Ts...> *) {
      return (has_two_js_forms<normalized_return_t<Ts>>() || ...);
    }(static_cast<R *>(nullptr));
  } else {
    return has_two_js_forms<normalized_return_t<R>>();
  }
}

template <typename... Ts>
inline constexpr bool args_elements_typed_v<args<Ts...>> = (!raw_js_value_v<Ts> && ...);

// Enforces the 2-argument `ToJs(sb::env_t, Payload &)` converter signature, rejecting `void`
// returns and raw `js_value_t *` (both directly and inside `sb::args<...>`).
template <typename Payload, auto ToJs>
concept valid_channel_to_js =
  (std::is_void_v<Payload> && is_default_channel_to_js_v<void, ToJs>) ||
  (!std::is_void_v<Payload> &&
   std::invocable<decltype(ToJs), env_t, Payload &> &&
   !std::is_void_v<std::invoke_result_t<decltype(ToJs), env_t, Payload &>> &&
   !raw_js_value_v<std::invoke_result_t<decltype(ToJs), env_t, Payload &>> &&
   args_elements_typed_v<std::remove_cvref_t<std::invoke_result_t<decltype(ToJs), env_t, Payload &>>>);

// The listener type for one `ToJs` result: one argument, or the positional `sb::args<Ts...>`.
template <typename Result>
struct listener_for_result {
  using type = listener_fn_t<Result>;
};

template <typename... Ts>
struct listener_for_result<args<Ts...>> {
  using type = listener_fn_t<Ts...>;
};

// Computes the typed JS listener function type `channel::listener_type` across all four modes:
//   1. Custom `ToJs` or single-value default `Payload`: 1 JS argument (`listener_fn_t<js_arg_type>`).
//   2. Custom `ToJs` returning `sb::args<Ts...>`: positional arguments (`listener_fn_t<Ts...>`).
//   3. `Payload == void`: 0 JS arguments (`listener_fn_t<>`).
//   4. `Payload == std::tuple<Args...>` with `default_to_js`: positional arguments
//      `listener_fn_t<Args...>`.
template <typename Payload, auto ToJs, bool IsDefaultTuple = false>
struct channel_listener_traits {
  using js_arg_type = std::invoke_result_t<decltype(ToJs), env_t, Payload &>;
  using type = typename listener_for_result<std::remove_cvref_t<js_arg_type>>::type;
};

template <auto ToJs>
struct channel_listener_traits<void, ToJs, false> {
  using js_arg_type = void;
  using type = listener_fn_t<>;
};

template <typename... Args, auto ToJs>
struct channel_listener_traits<std::tuple<Args...>, ToJs, true> {
  using js_arg_type = std::tuple<Args...>;
  using type = listener_fn_t<Args...>;
};

// -----------------------------------------------------------------------------
// Non-templated channel lifecycle and dispatch core (`detail::channel_core`)
// -----------------------------------------------------------------------------

// Type-erased state machine shared by all `sb::channel<...>` instantiations so TSFN lifecycle,
// weak-ref management, loop refcounting, and environment teardown are implemented in one place
// without per-template code bloat.
class channel_core : public channel_link {
public:
  channel_core(channel_core const &) = delete;
  channel_core &
  operator=(channel_core const &) = delete;

  // True after `ensure_initialized` creates `tsfn_` and before `close_from_owner()` closes it.
  bool
  is_open() const noexcept {
    return tsfn_ != nullptr && !closed_;
  }

  // True while `tsfn_` currently holds an active event-loop reference (`js_ref_threadsafe_function`).
  bool
  is_referenced() const noexcept {
    return referenced_;
  }

  // Detaches the native OS event revoker (`revoke_native()`) and drops the event-loop ref
  // (`unref_loop(env)`) without destroying `tsfn_`. Keeping `tsfn_` alive across `unsubscribe()`
  // and `subscribe()` cycles avoids TSFN teardown and re-creation churn when JS listeners toggle
  // on and off. While no source remains attached (`!any_attached()`), `on_dispatch` discards any
  // queued or racing in-flight emissions; if JS re-subscribes (or another `sb::sources<...>`
  // source stays attached) before the queue drains, an emission already queued by an in-flight
  // callback holding a copied `channel_emitter` can still dispatch.
  void
  unsubscribe(js_env_t *env) {
    if (owner_->is_closed() || closed_ || tsfn_ == nullptr) return;
    revoke_native();
    unref_loop(env);
  }

  // Receiver lease: `lease(env, true)` increments `receiver_ref_` (`0 -> 1`, making it strong)
  // and `lease(env, false)` decrements it back to `0` (weak). Idempotent and balanced so JS may
  // toggle it whenever pending work tied to the receiver starts or finishes.
  //
  // Needed when JS awaits an asynchronous native outcome whose Promise settles through the
  // receiver: holding `receiver` weakly lets idle subscribed wrappers be collected, whereas
  // leasing `receiver_ref_` while outcomes are pending keeps that Promise reachable without
  // maintaining a second `js_ref_t *`.
  //
  // No new lease is taken once the owner or channel is closed, before `subscribe()` creates
  // `receiver_ref_`, or after `receiver` has already been collected (`js_get_reference_value`
  // yields `nullptr` once a weak reference's target is collected, so checking `alive != nullptr`
  // avoids calling `js_reference_ref` on an already-cleared weak handle).
  void
  lease(js_env_t *env, bool hold) {
    if (hold == leased_) return;
    if (receiver_ref_ == nullptr) return;
    if (hold) {
      if (owner_->is_closed() || closed_) return;
      js_value_t *alive = nullptr;
      check_invariant(js_get_reference_value(env, receiver_ref_, &alive));
      if (alive == nullptr) return;
    }
    uint32_t count = 0;
    check_invariant(
      hold ? js_reference_ref(env, receiver_ref_, &count)
           : js_reference_unref(env, receiver_ref_, &count)
    );
    leased_ = hold;
  }

  // True while `lease(env, true)` holds the receiver strongly.
  bool
  is_leased() const noexcept {
    return leased_;
  }

  // Terminal channel shutdown invoked by `closable_base::detach_channels()` (on `destroy()`,
  // `on_teardown`, or GC finalization):
  //   1. Revokes native OS event subscriptions (`revoke_native()`) first so background threads
  //      stop registering new emissions (any in-flight emitter holds its own `tsfn_claim`).
  //   2. Releases `channel_core`'s initial TSFN thread count (`initial_thread_count = 1`); once
  //      any concurrent `channel_emitter` claims also release, `libjs` schedules `on_finalize`.
  //
  // Leaves `referenced_` unchanged until `on_finalize` clears it so `Derived::close_handle()`,
  // which runs immediately after `detach_channels()`, can still inspect `is_referenced()`.
  void
  close_from_owner() noexcept override {
    if (closed_) return;
    closed_ = true;

    revoke_native();

    if (tsfn_ != nullptr) {
      check_invariant(js_release_threadsafe_function(tsfn_));
    }
  }

protected:
  // Registers `this` into `owner->channels_` so `owner->detach_channels()` finds every channel
  // automatically without manual per-field cleanup lists in `Derived`.
  explicit channel_core(closable_base *owner SB_LIFETIMEBOUND) noexcept : owner_(owner) {
    owner_->register_channel(this);
  }

  // Sanity-checks that `owner_->refs_` kept `owner_` (and `this` member) alive until
  // `on_finalize` cleared `tsfn_ = nullptr`.
  ~channel_core() {
    assert(tsfn_ == nullptr && "sb::channel destroyed while TSFN still pending finalization");
  }

  // Implemented by `sb::channel`: unregisters the OS event token (`revoker_.revoke()`).
  virtual void
  revoke_native() noexcept = 0;
  // Implemented by `sb::channel`: `delete`s an undelivered heap `Payload *` when dropped on
  // close or collected receiver.
  virtual void
  destroy_payload(void *data) noexcept = 0;
  // Implemented by `sb::channel`: converts `data` via `ToJs` and invokes the typed JS listener
  // (`noexcept` so exceptions never cross `on_dispatch`).
  virtual void
  dispatch_payload(
    js_env_t *env, js_value_t *listener, js_value_t *receiver, void *data
  ) noexcept = 0;

  // Idempotently marks `tsfn_` as keeping Bare's event loop alive (`js_ref_threadsafe_function`).
  void
  ref_loop(js_env_t *env) {
    if (closed_ || tsfn_ == nullptr || referenced_) return;
    check_invariant(js_ref_threadsafe_function(env, tsfn_));
    referenced_ = true;
  }

  // Idempotently marks `tsfn_` as not keeping Bare's event loop alive (`js_unref_threadsafe_function`).
  void
  unref_loop(js_env_t *env) {
    if (closed_ || tsfn_ == nullptr || !referenced_) return;
    check_invariant(js_unref_threadsafe_function(env, tsfn_));
    referenced_ = false;
  }

  // The attached bit of source `index` (see `attached_mask_`).
  void
  set_attached(size_t index, bool attached) noexcept {
    uint32_t bit = uint32_t(1) << index;
    attached_mask_ = attached ? (attached_mask_ | bit) : (attached_mask_ & ~bit);
  }

  void
  clear_attached() noexcept {
    attached_mask_ = 0;
  }

  bool
  any_attached() const noexcept {
    return attached_mask_ != 0;
  }

  // Accessor used by `sb::channel::subscribe_with_hook` to hand `tsfn_` to `channel_emitter`.
  js_threadsafe_function_t *
  tsfn() const noexcept {
    return tsfn_;
  }

  // Guards against subscribing an already-closed wrapper or channel.
  bool
  can_subscribe() const noexcept {
    return !owner_->is_closed() && !closed_;
  }

  // Runtime check paired with `stateless_deliver_hook_for<OnDeliver, Owner>`: verifies the
  // `Owner *` pointer passed to `subscribe(env, owner, ...)` matches `this->owner_`.
  bool
  has_owner(closable_base const *candidate) const noexcept {
    return candidate != nullptr && candidate == owner_;
  }

  // Lazily allocates `receiver_ref_`, `listener_ref_`, `tsfn_` (via C
  // `js_create_threadsafe_function` so `channel_core` stays type-erased across payload and
  // listener types; `libjstl` also provides typed `js_create_threadsafe_function` templates),
  // `owner_->retain()`, and `teardown_` (`js_add_deferred_teardown_callback` via `libjstl`'s
  // `js_add_teardown_callback`) on first `subscribe()`, or validates `(receiver, listener)` on
  // re-subscribe. Returns whether this call created the TSFN.
  //
  // `on_deliver` belongs to the channel like the pinned `(receiver, listener)`: a subsequent
  // `subscribe` passing `nullptr` keeps an existing hook, while passing a different hook throws
  // a JS `Error`.
  //
  // Partial-failure rollback:
  //   - If `js_create_threadsafe_function` fails, deletes `receiver_ref_` and `listener_ref_`.
  //   - `js_create_threadsafe_function` starts referenced (`referenced_ = true`) with
  //     `initial_thread_count = 1`; `owner_->retain()` pairs with `owner_->release()` in
  //     `on_finalize`.
  //   - If `js_add_teardown_callback` fails, marks `closed_ = true` and releases `tsfn_` so
  //     `on_finalize` cleans up references and balances `owner_->retain()`.
  bool
  ensure_initialized(
    js_env_t *env,
    js_value_t *receiver,
    js_value_t *listener,
    size_t queue_limit,
    deliver_hook_fn on_deliver
  ) {
    if (tsfn_ != nullptr) {
      check_channel_resubscribe(env, receiver_ref_, listener_ref_, receiver, listener);
      if (on_deliver != nullptr) {
        if (on_deliver_ != nullptr && on_deliver_ != on_deliver) {
          check_invariant(
            js_throw_error(env, nullptr, "sb::channel cannot be re-subscribed with a different on_deliver hook")
          );
          throw js_pending_exception;
        }
        on_deliver_ = on_deliver;
      }
      return false;
    }

    create_channel_refs(env, receiver, listener, receiver_ref_, listener_ref_);

    int err = js_create_threadsafe_function(
      env,
      listener,
      queue_limit,
      1,
      js_finalizer_info_t<on_finalize, channel_core>::create(),
      nullptr,
      static_cast<void *>(this),
      on_dispatch,
      &tsfn_
    );
    if (err < 0) {
      delete_channel_refs(env, receiver_ref_, listener_ref_);
      throw js_pending_exception;
    }

    referenced_ = true;
    on_deliver_ = on_deliver;
    owner_->retain();

    err = js_add_teardown_callback<on_teardown>(env, this, teardown_);
    if (err < 0) {
      teardown_ = nullptr;
      closed_ = true;
      referenced_ = false;
      check_invariant(js_release_threadsafe_function(tsfn_));
      throw js_pending_exception;
    }

    return true;
  }

private:
  // Raw C TSFN callback invoked on the JS thread for each queued emission:
  //   1. Frees `data` via `destroy_payload` if the owner or channel closed, or if no native
  //      source is currently attached (`!any_attached()`), while the item was queued.
  //   2. Opens a `scoped_handle_scope` (`libjstl` `d38e6bb` also provides `js_scope_t`) so
  //      temporary JS handles created in `on_deliver_` or `dispatch_payload` are reclaimed on
  //      return.
  //   3. Resolves weak `receiver_ref_`; if GC already collected `receiver` (`recv == nullptr`),
  //      frees `data` and returns.
  //   4. Runs optional `on_deliver_(env, *self->owner_)` before calling the JS listener, then
  //      dispatches the payload via `noexcept` `dispatch_payload(...)`.
  static void
  on_dispatch(js_env_t *env, js_value_t *listener, void *context, void *data) {
    auto *self = static_cast<channel_core *>(context);

    if (self->owner_->is_closed() || self->closed_ || !self->any_attached()) {
      self->destroy_payload(data);
      return;
    }

    scoped_handle_scope scope(env);

    js_value_t *recv = nullptr;
    check_invariant(js_get_reference_value(env, self->receiver_ref_, &recv));

    if (recv == nullptr) {
      self->destroy_payload(data);
      return;
    }

    if (self->on_deliver_ != nullptr) {
      self->on_deliver_(env, *self->owner_);
    }

    self->dispatch_payload(env, listener, recv, data);
  }

  // TSFN finalizer invoked on the JS thread once all TSFN thread counts (`channel_core`'s 1 +
  // every `tsfn_claim` held by OS event callbacks) have been released and the queue is empty:
  // deletes weak JS references, completes Bare's deferred-teardown token, clears `tsfn_`, and
  // finally drops the channel's `owner_->release()` count (which may `delete self->owner_`).
  static void
  on_finalize(js_env_t *env, channel_core *self) {
    // A lease still held ends with the reference itself (`js_delete_reference` drops any count).
    self->leased_ = false;
    delete_channel_refs(env, self->receiver_ref_, self->listener_ref_);

    if (self->teardown_ != nullptr) {
      check_invariant(js_finish_teardown_callback(self->teardown_));
      self->teardown_ = nullptr;
    }

    self->tsfn_ = nullptr;
    self->referenced_ = false;

    // May delete `self->owner_` (and `self` with it) — must be last statement.
    self->owner_->release();
  }

  // Deferred-teardown callback invoked when Bare shuts down `env`: closes the entire owner
  // (`detach_channels()` + `on_close_handle()`), releasing `tsfn_` so `on_finalize` finishes
  // teardown cleanly even if JS never called `destroy()` or `removeListener()`.
  static void
  on_teardown(js_deferred_teardown_t *, channel_core *self) {
    self->owner_->close();
  }

  closable_base *owner_ = nullptr;
  js_ref_t *receiver_ref_ = nullptr;
  js_ref_t *listener_ref_ = nullptr;
  js_threadsafe_function_t *tsfn_ = nullptr;
  js_deferred_teardown_t *teardown_ = nullptr;
  deliver_hook_fn on_deliver_ = nullptr;
  // Which of the channel's native sources are attached, one bit per source (`sb::channel` keeps
  // the revokers; the bits sit here, in the core's padding, so no `sb::channel` grows a padded
  // tail for them).
  uint32_t attached_mask_ = 0;
  bool referenced_ = false;
  bool closed_ = false;
  bool leased_ = false;
};

} // namespace detail

// -----------------------------------------------------------------------------
// Event channel (`sb::tsfn_claim`, `sb::channel_emitter`, `sb::channel`)
// -----------------------------------------------------------------------------

// Reference-counted producer lease on a `js_threadsafe_function_t *`.
//
// OS event Application Programming Interfaces (APIs) often copy callback functors internally.
// Wrapping one `js_acquire_threadsafe_function` claim inside a `std::shared_ptr` custom deleter
// makes `channel_emitter` copyable on any thread without extra `libjs` calls per copy, while
// running `js_release_threadsafe_function` once when the last callback copy is destroyed — even
// if an off-thread callback is mid-flight when `unsubscribe()` or `destroy()` runs on the JS thread.
class tsfn_claim {
public:
  explicit tsfn_claim(js_threadsafe_function_t *tsfn) {
    detail::check_invariant(js_acquire_threadsafe_function(tsfn));

    claim_ = std::shared_ptr<js_threadsafe_function_t>(tsfn, [](js_threadsafe_function_t *fn) {
      detail::check_invariant(js_release_threadsafe_function(fn));
    });
  }

  js_threadsafe_function_t *
  raw() const noexcept {
    return claim_.get();
  }

private:
  std::shared_ptr<js_threadsafe_function_t> claim_;
};

// Thread-safe callable handed to `AttachFn` (`[&](auto emit) { ... }`) for invoking from
// background OS event threads.
//
// Carries only a `tsfn_claim` (never a raw `owner *` or `js_env_t *`), making it structurally
// impossible for background event lambdas to touch JS state or a freed `owner` directly.
template <typename Payload = void, queue_policy QueuePolicy = unbounded_blocking>
  requires thread_safe_payload<Payload> && (QueuePolicy.is_valid())
class channel_emitter {
public:
  explicit channel_emitter(js_threadsafe_function_t *tsfn) : claim_(tsfn) {}

  // Default call operator for value payloads: constructs `new Payload(args...)` and enqueues
  // it according to the channel's `QueuePolicy` (`blocking` or `nonblocking`). Returns `true`
  // if queued, or `false` (after freeing the heap payload) if dropped due to full bounded
  // queue or closing TSFN.
  template <typename... Args>
    requires(!std::is_void_v<Payload> && std::constructible_from<Payload, Args...>)
  bool
  operator()(Args &&...args) const {
    return send(std::forward<Args>(args)...);
  }

  // Default call operator for `void` (signal-only) channels: enqueues a `nullptr` data token
  // with zero heap allocation.
  bool
  operator()() const noexcept
    requires std::is_void_v<Payload>
  {
    return send_void();
  }

  // Explicit `.blocking(...)` call site — constrained to compile only when the channel's
  // `QueuePolicy.mode == call_mode::blocking` so call sites cannot contradict channel policy.
  template <typename... Args>
    requires(
      QueuePolicy.mode == call_mode::blocking &&
      !std::is_void_v<Payload> &&
      std::constructible_from<Payload, Args...>
    )
  bool
  blocking(Args &&...args) const {
    return send(std::forward<Args>(args)...);
  }

  // Explicit `.blocking()` overload for `void`-payload blocking channels.
  bool
  blocking() const noexcept
    requires(QueuePolicy.mode == call_mode::blocking && std::is_void_v<Payload>)
  {
    return send_void();
  }

  // Explicit `.nonblocking(...)` call site — constrained to compile only when the channel's
  // `QueuePolicy.mode == call_mode::nonblocking` (for example `sb::bounded_drop_newest<N>`).
  template <typename... Args>
    requires(
      QueuePolicy.mode == call_mode::nonblocking &&
      !std::is_void_v<Payload> &&
      std::constructible_from<Payload, Args...>
    )
  bool
  nonblocking(Args &&...args) const {
    return send(std::forward<Args>(args)...);
  }

  // Explicit `.nonblocking()` overload for `void`-payload non-blocking bounded channels.
  bool
  nonblocking() const noexcept
    requires(QueuePolicy.mode == call_mode::nonblocking && std::is_void_v<Payload>)
  {
    return send_void();
  }

private:
  // Maps `sb::call_mode` to `libjs`'s `js_threadsafe_function_call_mode_t` enum at compile time.
  static constexpr js_threadsafe_function_call_mode_t
  native_call_mode() noexcept {
    return QueuePolicy.mode == call_mode::blocking
             ? js_threadsafe_function_blocking
             : js_threadsafe_function_nonblocking;
  }

  // Enqueues a `void` event (`data = nullptr`) onto the TSFN.
  bool
  send_void() const noexcept {
    return js_call_threadsafe_function(claim_.raw(), nullptr, native_call_mode()) == 0;
  }

  // Heap-allocates `Payload` and hands ownership to the TSFN queue; if `js_call_threadsafe_function`
  // fails (`< 0` in `libjs`, either because the TSFN was released or because a `bounded_drop_newest<N>`
  // queue is full in `js_threadsafe_function_nonblocking` mode), `delete heap_payload` frees it
  // immediately on the producer thread.
  template <typename... Args>
  bool
  send(Args &&...args) const {
    auto *heap_payload = new Payload(std::forward<Args>(args)...);
    int err = js_call_threadsafe_function(claim_.raw(), heap_payload, native_call_mode());
    if (err < 0) {
      delete heap_payload;
      return false;
    }
    return true;
  }

  tsfn_claim claim_;
};

// Cross-thread native-to-JS event channel embedded as a member of an `sb::closable` resource
// (`sb::channel<Revoker, LoopPolicy, Payload, ToJs, QueuePolicy> ch{this};`).
//
// Template parameters:
//   - `Revoker`: RAII native event token exposing `.revoke()`, or `sb::sources<Revokers...>`.
//   - `LoopPolicy`: `sb::keep_loop_alive` (auto ref on subscribe / unref on unsubscribe) or
//     `sb::manual_loop_ref` (explicit `.ref(env)` / `.unref(env)`).
//   - `Payload`: `void` (signal-only), scalar/string/tuple, or struct with `payload_members`
//     satisfying `sb::thread_safe_payload<Payload>`.
//   - `ToJs`: Optional JS-thread converter `(sb::env_t, Payload &) -> R` (defaulting to
//     pass-through or `sb::to_js` when `sb::converter<Payload>` is specialized).
//   - `QueuePolicy`: `sb::unbounded_blocking` (default), `sb::bounded_blocking<N>`, or
//     `sb::bounded_drop_newest<N>`.
template <
  typename Revoker,
  loop_policy LoopPolicy,
  typename Payload = void,
  auto ToJs = detail::default_to_js<Payload>,
  queue_policy QueuePolicy = unbounded_blocking>
class channel final : public detail::channel_core {
  static_assert(
    thread_safe_payload<Payload>,
    "sb::channel Payload must satisfy sb::thread_safe_payload (owned value types only; declare `using payload_members = std::tuple<...>;` on custom records)"
  );
  static_assert(
    QueuePolicy.is_valid(),
    "sb::channel QueuePolicy is invalid (unbounded + nonblocking is a no-op; use sb::unbounded_blocking, sb::bounded_blocking<N>, or sb::bounded_drop_newest<N>)"
  );
  static_assert(
    detail::valid_channel_to_js<Payload, ToJs>,
    "sb::channel ToJs must be invocable as ToJs(sb::env_t, Payload&) returning a non-void typed handle or C++ value (never raw js_value_t*)"
  );
  // Each element of an `sb::args<...>` result goes to `libjstl` as a listener argument; reject
  // any element lacking `js_type_info_t` (such as `float` at `libjstl` `27cb687` — added in
  // `d38e6bb` — or `long double` or a record without `sb::record_type_info`) here rather than in
  // `jstl.h`.
  static_assert(
    detail::args_elements_marshal<Payload, ToJs>(),
    "sb::channel: an element of ToJs's sb::args<...> has no libjstl js_type_info_t (e.g. float, a record without sb::record_type_info); convert it with sb::to_js or cast it to a libjstl type"
  );

  // When `Payload` is `std::tuple<Args...>` and no custom `ToJs` was provided, unpacks the
  // tuple elements as separate positional arguments to the JS listener.
  static constexpr bool is_default_tuple_payload =
    detail::is_default_channel_to_js_v<Payload, ToJs> && detail::is_std_tuple_v<Payload>;

  using traits_t = detail::channel_listener_traits<Payload, ToJs, is_default_tuple_payload>;

  // One revoker slot per native event (`sb::sources<Rs...>`), or the single `Revoker`.
  using slots_t = detail::revoker_slots<Revoker>;

public:
  static constexpr loop_policy policy = LoopPolicy;
  static constexpr queue_policy queue = QueuePolicy;
  static constexpr size_t source_count = slots_t::count;
  using revoker_type = Revoker;
  using payload_type = Payload;
  using js_arg_type = typename traits_t::js_arg_type;
  using listener_type = typename traits_t::type;
  using emitter_type = channel_emitter<Payload, QueuePolicy>;

  // Links this channel into `owner`'s intrusive channel list (`SB_LIFETIMEBOUND` warns if a
  // temporary owner pointer is ever passed).
  explicit channel(closable_base *owner SB_LIFETIMEBOUND) noexcept : detail::channel_core(owner) {}

  // Explicitly keeps Bare's event loop alive via this channel's TSFN. Restricted at compile
  // time to `sb::manual_loop_ref` channels so `keep_loop_alive` channels cannot have their
  // automatic subscribe/unsubscribe reference balance disturbed.
  void
  ref(js_env_t *env) {
    static_assert(
      LoopPolicy == loop_policy::manual_loop_ref,
      "Manual ref()/unref() is only allowed on channels declared with sb::manual_loop_ref"
    );
    ref_loop(env);
  }

  // Explicitly releases this channel's event-loop keep-alive reference (`sb::manual_loop_ref` only).
  void
  unref(js_env_t *env) {
    static_assert(
      LoopPolicy == loop_policy::manual_loop_ref,
      "Manual ref()/unref() is only allowed on channels declared with sb::manual_loop_ref"
    );
    unref_loop(env);
  }

  // True while at least one native source is attached (between a successful `subscribe` and its
  // matching `unsubscribe`, or until the owner closes). Lets a `manual_loop_ref` owner attach
  // its native handler once and subsequently toggle `.ref(env)` / `.unref(env)` across start/stop
  // cycles without revoking and re-registering the OS callback.
  bool
  is_attached() const noexcept {
    return any_attached();
  }

  // Detaches the native event of a single-source channel and drops its loop hold (the channel
  // stays initialized for a later `subscribe`).
  void
  unsubscribe(js_env_t *env) {
    static_assert(
      source_count == 1,
      "sb::channel<sb::sources<...>>::unsubscribe: name the event to detach, unsubscribe<Revoker>(env) (sb::unsubscribe<&W::ch, Revoker> as an export)"
    );
    detail::channel_core::unsubscribe(env);
  }

  // Detaches one native event of an `sb::sources<...>` channel (`R` is that event's revoker type);
  // the loop hold is dropped only when no source is left attached.
  template <typename R>
  void
  unsubscribe(js_env_t *env) {
    static_assert(
      source_count > 1,
      "sb::channel::unsubscribe<R>: a single-source channel has one event to detach, use unsubscribe(env) (sb::unsubscribe<&W::ch> as an export)"
    );
    constexpr size_t index = detail::source_index_in<R, typename slots_t::tuple_type>::value;
    static_assert(
      index < source_count,
      "sb::channel::unsubscribe<R>: R must be exactly one of the channel's sb::sources<...> revoker types"
    );
    if (!can_subscribe() || tsfn() == nullptr) return;
    std::get<index>(revokers_).revoke();
    set_attached(index, false);
    if (!is_attached()) unref_loop(env);
  }

  // Subscribes `(receiver, listener)` without an `on_deliver` hook, invoking `attach(emitter)`
  // to register the native OS callback and storing the returned `Revoker`.
  template <typename AttachFn>
  void
  subscribe(
    js_env_t *env,
    js_object_t const &receiver,
    listener_type const &listener,
    AttachFn &&attach
  ) {
    subscribe_with_hook(env, receiver, listener, std::forward<AttachFn>(attach), nullptr);
  }

  // Subscribes `(receiver, listener)` with a stateless JS-thread `on_deliver(sb::env_t, Owner &)`
  // hook that runs immediately before each JS listener invocation; verifies both at compile
  // time (`stateless_deliver_hook_for`) and at runtime (`has_owner(owner)`) that `owner` is
  // this channel's actual `closable_base` parent.
  template <
    std::derived_from<closable_base> Owner,
    typename AttachFn,
    typename OnDeliver>
  void
  subscribe(
    js_env_t *env,
    Owner *owner,
    js_object_t const &receiver,
    listener_type const &listener,
    AttachFn &&attach,
    OnDeliver on_deliver
  ) {
    static_assert(
      detail::stateless_deliver_hook_for<OnDeliver, Owner>,
      "sb::channel on_deliver hook must be a stateless callable invocable as (sb::env_t, Owner&) where Owner matches the channel's owner type"
    );
    detail::check_invariant(has_owner(owner) ? 0 : -1);
    subscribe_with_hook(
      env,
      receiver,
      listener,
      std::forward<AttachFn>(attach),
      detail::make_deliver_hook<Owner>(on_deliver)
    );
  }

  // Compile-time NTTP overload `channel.subscribe<on_deliver_fn>(env, owner, receiver, listener, attach)`
  // supporting free function pointers as well as stateless lambdas.
  template <
    auto OnDeliver,
    std::derived_from<closable_base> Owner,
    typename AttachFn>
  void
  subscribe(
    js_env_t *env,
    Owner *owner,
    js_object_t const &receiver,
    listener_type const &listener,
    AttachFn &&attach
  ) {
    static_assert(
      detail::valid_deliver_hook_nttp<OnDeliver, Owner>,
      "sb::channel OnDeliver NTTP must be invocable as (sb::env_t, Owner&) where Owner matches the channel's owner type"
    );
    detail::check_invariant(has_owner(owner) ? 0 : -1);
    subscribe_with_hook(
      env,
      receiver,
      listener,
      std::forward<AttachFn>(attach),
      detail::make_deliver_hook_nttp<Owner, OnDeliver>()
    );
  }

private:
  // Shared implementation of `subscribe(...)`:
  //   1. No-ops if the owner or channel is already closed.
  //   2. Initializes `tsfn_` (or validates `(receiver, listener)` on re-subscribe).
  //   3. Applies `LoopPolicy`: calls `ref_loop` for `keep_loop_alive`; for `manual_loop_ref`,
  //      calls `unref_loop` only when this call created `tsfn_` (since a newly created TSFN
  //      starts referenced in `libjs`), preserving any manual `.ref(env)` hold across subsequent
  //      source attachments on an `sb::sources<...>` channel.
  //   4. Revokes any existing native revoker in the target slot before attaching a new one.
  //   5. Constructs `emitter_type` (acquiring a producer `tsfn_claim`) and calls `attach(emitter)`;
  //      if `attach` throws, rolls back `ref_loop` via `unref_loop` when no other source remains
  //      attached so a failed `subscribe()` never leaves a dangling loop reference.
  template <typename AttachFn>
  void
  subscribe_with_hook(
    js_env_t *env,
    js_object_t const &receiver,
    listener_type const &listener,
    AttachFn &&attach,
    detail::deliver_hook_fn on_deliver
  ) {
    using returned_t = std::remove_cvref_t<std::invoke_result_t<AttachFn, emitter_type>>;
    constexpr size_t index = slot_for<returned_t>();

    if (!can_subscribe()) return;

    bool created = ensure_initialized(
      env,
      static_cast<js_value_t *>(receiver),
      static_cast<js_value_t *>(listener),
      QueuePolicy.capacity,
      on_deliver
    );

    if constexpr (LoopPolicy == loop_policy::keep_loop_alive) {
      ref_loop(env);
    } else {
      if (created) unref_loop(env);
    }

    std::get<index>(revokers_).revoke();
    set_attached(index, false);

    try {
      emitter_type emitter(tsfn());
      std::get<index>(revokers_) = std::forward<AttachFn>(attach)(std::move(emitter));
      set_attached(index, true);
    } catch (...) {
      if constexpr (LoopPolicy == loop_policy::keep_loop_alive) {
        if (!is_attached()) unref_loop(env);
      }
      throw;
    }
  }

  // The slot an `attach` returning `R` fills: the sole slot of a single-source channel (accepting
  // any type assignable to `Revoker`), or the `sb::sources<...>` slot whose type is `R`.
  template <typename R>
  static consteval size_t
  slot_for() noexcept {
    if constexpr (source_count == 1) {
      static_assert(
        std::is_assignable_v<Revoker &, R>,
        "sb::channel: attach must return the channel's Revoker type"
      );
      return 0;
    } else {
      constexpr size_t index = detail::source_index_in<R, typename slots_t::tuple_type>::value;
      static_assert(
        index < source_count,
        "sb::channel<sb::sources<...>>: attach must return exactly one of the channel's sb::sources<...> revoker types"
      );
      return index;
    }
  }

  // Unregisters every native OS callback idempotently (each slot's `.revoke()`).
  void
  revoke_native() noexcept override {
    std::apply([](auto &...revoker) { (revoker.revoke(), ...); }, revokers_);
    clear_attached();
  }

  // Frees a queued `Payload *` without entering JS when an event is dropped during close/GC.
  void
  destroy_payload(void *data) noexcept override {
    if constexpr (!std::is_void_v<Payload>) {
      delete static_cast<Payload *>(data);
    } else {
      (void) data;
    }
  }

  // `noexcept` JS-thread payload dispatcher invoked inside `channel_core::on_dispatch`'s handle
  // scope:
  //   - Adopts `data` into `std::unique_ptr<Payload>` immediately (for non-`void` payloads) so
  //     heap memory is freed even if `ToJs` or `js_call_function` fails.
  //   - Dispatches 0 arguments (`void`), unpacked positional tuple arguments
  //     (`is_default_tuple_payload`), unpacked `sb::args<Ts...>`, or the single normalized
  //     result of `ToJs(env_t{env}, *payload)` (`js_call_function` runs a microtask checkpoint
  //     automatically when the JS stack is empty).
  //   - Catches `js_pending_exception_t` and `...` so C++ exceptions never cross `on_dispatch`.
  void
  dispatch_payload(
    js_env_t *env, js_value_t *listener, js_value_t *receiver, void *data
  ) noexcept override {
    listener_type typed_listener(listener);
    if constexpr (std::is_void_v<Payload>) {
      (void) data;
      try {
        js_call_function(env, typed_listener, js_receiver_t(receiver));
      } catch (js_pending_exception_t const &) {
      } catch (...) {
      }
    } else if constexpr (is_default_tuple_payload) {
      // The tuple's elements go to `libjstl` as they are: refuse a record element whose converter
      // and late hand-written `js_type_info_t` would give two JS forms (value.h,
      // `detail::has_two_js_forms`). Checked in this body, which is instantiated where the channel is
      // used, so a specialization declared after the owning struct is still seen.
      static_assert(
        !detail::has_two_js_forms<Payload>(),
        "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>"
      );
      std::unique_ptr<Payload> payload(static_cast<Payload *>(data));
      try {
        std::apply(
          [&](auto &&...unpacked) {
            js_call_function(
              env,
              typed_listener,
              js_receiver_t(receiver),
              detail::normalize_return(std::forward<decltype(unpacked)>(unpacked))...
            );
          },
          std::move(*payload)
        );
      } catch (js_pending_exception_t const &) {
      } catch (...) {
      }
    } else {
      // Whatever `ToJs` returns goes to `libjstl` as it is (the default `ToJs` returns a payload
      // without a converter unchanged, e.g. `std::vector<record>`): same refusal as above. A
      // payload that *is* a record goes through its converter and is not affected.
      static_assert(
        !detail::result_has_two_js_forms<
          std::remove_cvref_t<std::invoke_result_t<decltype(ToJs), env_t, Payload &>>>(),
        "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>"
      );
      std::unique_ptr<Payload> payload(static_cast<Payload *>(data));
      try {
        using result_t =
          std::remove_cvref_t<std::invoke_result_t<decltype(ToJs), env_t, Payload &>>;
        if constexpr (detail::is_sb_args_v<result_t>) {
          // `sb::args<Ts...>`: each element is one positional listener argument.
          std::apply(
            [&](auto &&...arguments) {
              js_call_function(
                env,
                typed_listener,
                js_receiver_t(receiver),
                detail::normalize_return(std::forward<decltype(arguments)>(arguments))...
              );
            },
            // (A named, non-const copy: `ToJs` may return `const sb::args<...>`.)
            [&]() -> typename tuple_of<result_t>::type {
              auto result = ToJs(env_t{env}, *payload);
              return static_cast<typename tuple_of<result_t>::type &&>(result);
            }()
          );
        } else {
          js_call_function(
            env,
            typed_listener,
            js_receiver_t(receiver),
            detail::normalize_return(ToJs(env_t{env}, *payload))
          );
        }
      } catch (js_pending_exception_t const &) {
      } catch (...) {
      }
    }

    // A failed argument conversion leaves its JS exception pending: report it as uncaught.
    detail::report_pending_as_uncaught(env);
  }

  // The `std::tuple` base of an `sb::args<Ts...>` (what `std::apply` unpacks).
  template <typename T>
  struct tuple_of;

  template <typename... Ts>
  struct tuple_of<args<Ts...>> {
    using type = std::tuple<Ts...>;
  };

  typename slots_t::tuple_type revokers_{};
};

namespace detail {

// Compile-time trait decomposing a pointer-to-data-member `&Class::member` into its enclosing
// `Class` type and `Member` field type (used by `sb::unsubscribe<&W::ch>` and `sb::winrt::event<&W::ch, ...>`).
template <auto MemberPtr>
struct member_pointer_traits;

template <typename Class, typename Member, Member Class::*Ptr>
struct member_pointer_traits<Ptr> {
  using class_type = Class;
  using member_type = Member;
};

} // namespace detail

// Ready-to-export `unsubscribe(wrapper)` function template parameterized by a pointer-to-member
// `&Wrapper::ch` (`exports.fn<sb::unsubscribe<&Wrapper::ch>>(...)`), eligible for V8's fast-call
// path (`void` return, `js_receiver_t`, and `Class *` external parameter).
//
// For an `sb::sources<...>` channel, pass the revoker type of the source to detach:
// `sb::unsubscribe<&Wrapper::ch, SourceRevoker>`.
template <auto ChannelMember, typename... Source>
inline void
unsubscribe(
  js_env_t *env,
  js_receiver_t,
  typename detail::member_pointer_traits<ChannelMember>::class_type *self
) {
  static_assert(sizeof...(Source) <= 1, "sb::unsubscribe names at most one source revoker type");
  using channel_t = typename detail::member_pointer_traits<ChannelMember>::member_type;
  static_assert(
    (sizeof...(Source) == 1) == (channel_t::source_count > 1),
    "sb::unsubscribe: name the source revoker type exactly when the channel has sb::sources<...> (sb::unsubscribe<&W::ch, Revoker>), and not for a single-source channel (sb::unsubscribe<&W::ch>)"
  );
  if constexpr (sizeof...(Source) == 0) {
    (self->*ChannelMember).unsubscribe(env);
  } else {
    (self->*ChannelMember).template unsubscribe<Source...>(env);
  }
}

// Ready-to-export receiver lease `lease(wrapper, hold)` (`exports.fn<sb::lease<&Wrapper::ch>>(...)`),
// toggling `channel_core::lease`: JS calls it with `true` while awaiting native outcomes that
// settle through the receiver and with `false` once none remain. Eligible for V8's fast-call
// path (`void` return, `js_receiver_t`, `Class *`, and `bool` parameters).
template <auto ChannelMember>
inline void
lease(
  js_env_t *env,
  js_receiver_t,
  typename detail::member_pointer_traits<ChannelMember>::class_type *self,
  bool hold
) {
  (self->*ChannelMember).lease(env, hold);
}

} // namespace sb

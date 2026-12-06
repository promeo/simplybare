#pragma once

// SimplyBare — JS references a closable resource holds while its native side runs on the event
// loop (`sb::loop_ref<T>`, `sb::loop_callback<Args...>`).
//
// Native APIs that call back on the loop thread itself (libuv's read, write and close callbacks)
// need to reach JS from there: keep the JS object and its method alive while the native side may
// still call it, call it with the right `this`, never let anything unwind into the native caller,
// stop once the environment is exiting, and let go of every reference when the resource has
// closed. `sb::channel` (`channel.h`) covers callbacks from other threads through a thread-safe
// function; these slots are the loop-thread counterpart, without the extra hop.
//
// Both are data members of a `sb::closable` `Derived`, constructed with `this`. They link
// themselves into their owner, which releases them when its close completes (also when the
// environment is exiting, and when a failed init rolls back), before it finishes the deferred
// teardown. Their references are strong: while a `loop_callback` is bound to a JS object that
// holds the resource's external, the two keep each other alive until the resource is closed
// (or torn down with `sb::close_on_teardown`), as a stream that is reading must.

#include <cassert>
#include <concepts>
#include <js.h>
#include <jstl.h>
#include <simplybare/detail/scope.h>
#include <simplybare/resource.h>
#include <simplybare/value.h>
#include <utility>

namespace sb {

namespace detail {

// Slots release their references when their owner's close completes; the owner must therefore
// close (and so release them) when Bare tears the environment down, not later in a finalizer
// that runs after the environment is gone.
template <typename Derived>
consteval void
check_slot_owner() {
  static_assert(
    Derived::effective_teardown_policy() == teardown_policy::close_on_teardown,
    "A resource owning sb::loop_ref or sb::loop_callback must declare `static constexpr sb::teardown_policy teardown = sb::close_on_teardown` and `static constexpr sb::gc_policy on_gc = sb::close_on_gc`"
  );
}

} // namespace detail

// A strong reference to a JS value the native side uses while the resource is open (a read
// buffer libuv writes into, for example), released when the resource's close completes.
template <typename T>
  requires std::derived_from<T, js_handle_t>
class loop_ref final : public detail::loop_slot {
public:
  template <typename Derived>
    requires std::derived_from<Derived, closable_base>
  explicit loop_ref(Derived *owner SB_LIFETIMEBOUND) noexcept : detail::loop_slot(owner) {
    detail::check_slot_owner<Derived>();
  }

  ~loop_ref() {
    // Released by the owner's close (sb::close_on_teardown guarantees one before teardown ends).
    detail::require_invariant(ref_ == nullptr);
  }

  // JS thread. Replaces any held value. Does nothing once the owner is closed (its slots have
  // been or are being released). Throws `js_pending_exception` if the reference can't be created.
  void
  bind(js_env_t *env, T const &value) {
    if (owner_->is_closed()) return;
    reset();
    detail::check_js(js_create_reference(env, static_cast<js_value_t *>(value), 1, &ref_));
    env_ = env;
  }

  // JS thread, inside a handle scope, while bound: the held value.
  T
  get(js_env_t *env) const noexcept {
    detail::require_invariant(ref_ != nullptr && env == env_);
    js_value_t *value = nullptr;
    detail::check_invariant(js_get_reference_value(env, ref_, &value));
    return T(value);
  }

  void
  reset() noexcept override {
    if (ref_ == nullptr) return;
    detail::check_invariant(js_delete_reference(env_, std::exchange(ref_, nullptr)));
    env_ = nullptr;
  }

  explicit
  operator bool() const noexcept {
    return ref_ != nullptr;
  }

private:
  js_env_t *env_ = nullptr;
  js_ref_t *ref_ = nullptr;
};

namespace detail {

// The JS-side type `sb::to_js` gives a loop-callback argument (`sb::uv::status` -> `js_object_t`,
// `uint16_t` -> `uint32_t`, a record -> its converter's result).
template <typename Arg>
using loop_js_arg_t =
  normalized_return_t<decltype(sb::to_js(std::declval<js_env_t *>(), std::declval<Arg const &>()))>;

} // namespace detail

// A JS method the native side calls on the loop thread, from a native callback such as libuv's
// read callback: never while JS is already on the stack. That includes native callbacks a library
// fires synchronously from inside an export (a TLS or QUIC state machine calling back during a
// `write()` export): there a JS exception would surface in the export's caller, and microtasks
// would not run after the call. Queue such events to a later loop turn instead.
//
// `bind(env, receiver, fn)` keeps both alive; `call(args...)` opens a handle scope, converts each
// argument with `sb::to_js`, and calls `fn` with `receiver` as `this`. It does nothing when
// unbound, before the owner has been handed to JS (a failed init), and once the environment is
// exiting (`closable_base::may_call_js()`). A JS exception thrown by `fn`, or by converting its
// arguments, is reported as uncaught (the call runs at the bottom of the JS stack). Nothing
// unwinds into the native caller.
template <typename... Args>
class loop_callback final : public detail::loop_slot {
public:
  // What the JS function looks like to libjstl: `this` first (`js_receiver_t`), then each
  // argument as `sb::to_js` produces it. Take this type in the init export that receives the
  // function.
  using function_type = js_function_t<void, js_receiver_t, detail::loop_js_arg_t<Args>...>;

  template <typename Derived>
    requires std::derived_from<Derived, closable_base>
  explicit loop_callback(Derived *owner SB_LIFETIMEBOUND) noexcept : detail::loop_slot(owner) {
    detail::check_slot_owner<Derived>();
  }

  ~loop_callback() {
    // Released by the owner's close (sb::close_on_teardown guarantees one before teardown ends).
    detail::require_invariant(fn_ == nullptr);
  }

  // JS thread. Replaces any bound pair. Does nothing once the owner is closed. Throws
  // `js_pending_exception` if a reference can't be created (nothing stays bound then).
  void
  bind(js_env_t *env, js_object_t const &receiver, function_type const &fn) {
    if (owner_->is_closed()) return;
    reset();
    js_ref_t *receiver_ref = nullptr;
    detail::check_js(js_create_reference(env, static_cast<js_value_t *>(receiver), 1, &receiver_ref));
    js_ref_t *fn_ref = nullptr;
    int err = js_create_reference(env, static_cast<js_value_t *>(fn), 1, &fn_ref);
    if (err < 0) {
      detail::check_invariant(js_delete_reference(env, receiver_ref));
      throw js_pending_exception;
    }
    env_ = env;
    receiver_ = receiver_ref;
    fn_ = fn_ref;
  }

  // Loop thread (JS thread, no JS on the stack).
  void
  call(Args const &...args) noexcept {
    if (fn_ == nullptr || !owner_->may_call_js()) return;
    detail::scoped_handle_scope scope(env_);
    js_value_t *receiver = nullptr;
    js_value_t *fn = nullptr;
    detail::check_invariant(js_get_reference_value(env_, receiver_, &receiver));
    detail::check_invariant(js_get_reference_value(env_, fn_, &fn));
    invoke(env_, receiver, fn, args...);
  }

  // Like `call`, but deletes the references before calling (for a last call, such as `onclose`,
  // after which the native side never calls again). When exiting it only deletes them.
  void
  call_and_reset(Args const &...args) noexcept {
    if (fn_ == nullptr) return;
    if (!owner_->may_call_js()) {
      reset();
      return;
    }
    js_env_t *env = env_;
    detail::scoped_handle_scope scope(env);
    js_value_t *receiver = nullptr;
    js_value_t *fn = nullptr;
    detail::check_invariant(js_get_reference_value(env, receiver_, &receiver));
    detail::check_invariant(js_get_reference_value(env, fn_, &fn));
    reset();
    invoke(env, receiver, fn, args...);
  }

  void
  reset() noexcept override {
    if (fn_ != nullptr) detail::check_invariant(js_delete_reference(env_, std::exchange(fn_, nullptr)));
    if (receiver_ != nullptr) detail::check_invariant(js_delete_reference(env_, std::exchange(receiver_, nullptr)));
    env_ = nullptr;
  }

  explicit
  operator bool() const noexcept {
    return fn_ != nullptr;
  }

private:
  static void
  invoke(js_env_t *env, js_value_t *receiver, js_value_t *fn, Args const &...args) noexcept {
    try {
      // A throw inside `fn` is reported by libjs itself; a failure while libjstl marshals the
      // arguments returns before the call and leaves its exception pending (handled below).
      (void) js_call_function(
        env,
        function_type(fn),
        js_receiver_t(receiver),
        detail::loop_js_arg_t<Args>(detail::normalize_return(sb::to_js(env, args)))...
      );
    } catch (...) {
      // `sb::to_js` failed (`js_pending_exception`, with the JS error pending) or allocation did.
    }
    detail::report_pending_as_uncaught(env);
  }

  js_env_t *env_ = nullptr;
  js_ref_t *receiver_ = nullptr;
  js_ref_t *fn_ = nullptr;
};

} // namespace sb

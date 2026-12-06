#pragma once

// SimplyBare — Single-owner native resource wrappers (`sb::handle_traits<Handle>`,
// `sb::box<Handle, Traits>`, `sb::closable_base`, `sb::closable<Derived, Handle, Traits>`).
//
// Wraps C++ or operating system (OS) handles on the heap inside a JavaScript (JS) `external`
// (`js_external_t<W>`) so synchronous methods and getters receive `W *` directly (`js_external`
// in `libjstl`, eligible for V8's fast-call pointer path).
//
// Two invariants shape `sb::closable`:
//   1. Teardown ordering: `close()` detaches every registered `sb::channel` member (revoking
//      OS event callbacks and releasing thread-safe function (TSFN) claims) before closing the
//      underlying `Handle`, so background callbacks are unregistered while the handle is still
//      valid.
//   2. Deferred C++ deletion (`closable_base::refs_`): `libjs` runs a TSFN's `finalize_cb`
//      asynchronously on a later event-loop turn after `js_release_threadsafe_function`.
//      Deleting `Derived` inside the JS external's garbage collection (GC) finalizer while an
//      embedded channel's TSFN is still draining would cause a use-after-free; `refs_` keeps
//      `Derived` alive until the external finalizer and every initialized channel's TSFN
//      finalizer have completed on the JS thread.

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <js.h>
#include <jstl.h>
#include <simplybare/detail/scope.h>
#include <simplybare/policy.h>
#include <simplybare/value.h>
#include <string>
#include <type_traits>
#include <utility>

namespace sb {

// -----------------------------------------------------------------------------
// Handle-traits customization point (`sb::handle_traits<Handle>`)
// -----------------------------------------------------------------------------

// Platform or domain customization point describing how `sb::box` and `sb::closable` interact
// with a strong class/struct `Handle` type (or via an explicit `Traits` policy for arithmetic,
// enum, or pointer handles):
//   - `has_close_action`: true when `Handle` has an intrinsic disposal operation
//     (`Traits::close(h)`) that `sb::closable` runs during `close()` (mutually exclusive with
//     `Derived::close_handle()` so each resource's close has a single owner) and that `sb::box`
//     rejects so closable handles cannot be wrapped without explicit lifecycle tracking.
//   - `invalidates_on_close`: true when `close()` renders the underlying handle unusable so
//     `sb::call`, `sb::getter`, `sb::setter`, `sb::method`, and `sb::subscribe` reject calls
//     after `destroy()` with `"<name> is destroyed"`. Kept separate from `has_close_action`
//     because some resources stop active work on `close()` while their property getters remain
//     readable (`has_close_action == true`, `invalidates_on_close == false`).
//   - `close(Handle &)`: performs the intrinsic close action when `has_close_action` is true.
//   - Optional `is_null(Handle const &) -> bool`: omitted from the primary template on purpose.
//     A blanket `convertible_to<bool>` default would treat valid Unix file descriptor `0` as
//     null, and a single global `handle_traits<int>` or `handle_traits<void *>` cannot serve
//     Application Programming Interfaces (APIs) with different invalid sentinels (`-1` vs `0`,
//     `nullptr` vs `INVALID_HANDLE_VALUE`).
//     Arithmetic, enum, and pointer handles (`!std::is_class_v<Handle>`) must therefore pass an
//     explicit resource-specific `Traits` policy to `sb::box` or `sb::closable` and never
//     consult global `sb::handle_traits<Handle>`.
//   - Strong handle uniqueness: a class/struct `Handle` that specializes global
//     `sb::handle_traits<Handle>` with close or invalidation semantics represents one resource
//     policy (`sb::closable` forbids overriding those global traits per wrapper). For generic
//     wrapper structs shared across different OS resources, leave `sb::handle_traits`
//     unspecialized and pass explicit per-resource `Traits`.
template <typename Handle>
struct handle_traits {
  static constexpr bool has_close_action = false;
  static constexpr bool invalidates_on_close = false;

  static void
  close(Handle &) noexcept {}
};

namespace detail {

// Intrusive singly-linked list node inherited by `detail::channel_core` (`sb::channel`).
// Embedding the list link inside each `sb::channel` member avoids a separate `std::vector`
// heap allocation per resource and lets `closable_base::detach_channels()` walk and close
// every channel attached to an owner in `noexcept` O(channels) time.
struct channel_link {
  channel_link *next = nullptr;
  virtual void
  close_from_owner() noexcept = 0;

protected:
  // Protected non-virtual destructor: `channel_link` is never `delete`d polymorphically
  // (channels are direct data members of `Derived` and die with `Derived`), while `protected`
  // prevents callers from accidentally instantiating or deleting `channel_link` directly.
  ~channel_link() = default;
};

class channel_core;
class loop_slot;

// True only when `Handle` is a class/struct type (`std::is_class_v<Handle>`) and its global
// `sb::handle_traits<Handle>` specialization declares `has_close_action` or
// `invalidates_on_close`.
//
// Gated on `std::is_class_v<Handle>` so arithmetic, enum, and pointer handles (which must
// always supply explicit `Traits`) never instantiate or consult global
// `sb::handle_traits<Handle>`, even if another header in the translation unit specialized it.
template <typename Handle>
consteval bool
has_intrinsic_close_or_invalidation() noexcept {
  if constexpr (std::is_class_v<Handle>) {
    return handle_traits<Handle>::has_close_action ||
           handle_traits<Handle>::invalidates_on_close;
  } else {
    return false;
  }
}

} // namespace detail

// -----------------------------------------------------------------------------
// Non-closable heap wrapper (`sb::box<Handle, Traits>`)
// -----------------------------------------------------------------------------

// Minimal single-owner heap wrapper for value-like or immutable native handles that have no
// close action and no embedded `sb::channel` event streams.
// `libjstl` (`<jstl.h>` at `27cb687`; `<jstl/std.h>` in `d38e6bb`) also marshals
// `std::unique_ptr<T>` and `std::shared_ptr<T>` as heap-backed externals (`signature = js_object`,
// with `unique_ptr` moving out on unmarshal); `sb::box` instead returns `js_external_t<box>` so
// methods borrow `box *` (`signature = js_external`) non-destructively on V8's fast-call path,
// and rejects closable handles at compile time.
template <typename Handle, typename Traits = handle_traits<Handle>>
struct box {
  // Arithmetic, enum, and pointer handles have API-dependent sentinels and disposal rules, so
  // they must pass explicit `Traits` rather than using global `sb::handle_traits<Handle>`.
  static_assert(
    std::is_class_v<Handle> || !std::is_same_v<Traits, handle_traits<Handle>>,
    "Arithmetic, enum, and pointer handles in sb::box must pass explicit resource-specific Traits (never global sb::handle_traits<Handle>)"
  );

  // Rejects any class `Handle` whose global `handle_traits<Handle>` declares `has_close_action`
  // or `invalidates_on_close`, as well as any explicit `Traits` declaring them. Driven by traits
  // rather than a `.close()` member-name check so value types with an unrelated `close()` method
  // can still use `sb::box`.
  static_assert(
    !detail::has_intrinsic_close_or_invalidation<Handle>() &&
      !Traits::has_close_action &&
      !Traits::invalidates_on_close,
    "Closable handles (with Traits::has_close_action or Traits::invalidates_on_close) must use sb::closable (with an explicit on_gc policy), not sb::box"
  );

  using handle_type = Handle;
  using traits_type = Traits;
  static constexpr bool is_closable_resource = false;

  Handle handle;

  // GC finalizer registered by `wrap()`: deletes the heap-allocated `box`, running `~Handle()`.
  static void
  on_finalize(js_env_t *, box *self) {
    delete self;
  }

  // Allocates `box{std::move(value)}` on the C++ heap and hands ownership to a JS external.
  // If `js_create_external` fails (for example on out-of-memory or teardown), `delete ptr` runs
  // immediately before throwing `js_pending_exception` so `value` never leaks.
  static js_external_t<box>
  wrap(js_env_t *env, Handle value) {
    js_external_t<box> out;
    auto *ptr = new box{std::move(value)};
    int err = js_create_external<on_finalize>(env, ptr, out);
    if (err < 0) {
      delete ptr;
      throw js_pending_exception;
    }
    return out;
  }
};

// -----------------------------------------------------------------------------
// Reference-counted closable native resource (`sb::closable_base`,
// `sb::closable<Derived, Handle, Traits>`)
// -----------------------------------------------------------------------------

// Non-templated base for all `sb::closable<Derived, Handle, Traits>` wrappers so
// `detail::channel_core` (`channel.h`) can retain/release its owner, check `is_closed()`,
// register itself in `channels_`, and call `close()` on environment teardown without
// instantiating per-`Derived` or per-`Handle` channel code.
class closable_base;

// Move-only token handed to `Derived::close_handle_async()`: the resource is closed (its slots
// released, its teardown finished, its close-time hold dropped) only once every token for this
// close has completed. `std::move(done).complete()` must run exactly once per token, on the JS
// thread, typically from the native API's close callback (`sb::uv::close` does it for libuv).
// Complete it on a later loop turn, never synchronously inside `close_handle_async`: completing
// runs `Derived::on_closed()`, which usually calls JS (an `onclose` `sb::loop_callback`), and that
// must not happen while `destroy()` is still on the JS stack.
class close_completion {
public:
  close_completion(close_completion &&other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
  close_completion &
  operator=(close_completion &&) = delete;
  close_completion(close_completion const &) = delete;
  close_completion &
  operator=(close_completion const &) = delete;

  // A token that was neither completed nor handed off means the close can never finish.
  ~close_completion() {
    detail::require_invariant(owner_ == nullptr);
  }

  // One more token for the same close, for a resource that closes several native handles (a
  // socket and its timer): the close completes when the last token does.
  close_completion
  split() noexcept;

  // Completes this token (JS thread).
  void
  complete() && noexcept;

  // Hands the token to a C API that carries one pointer through its callback, and takes it back
  // there with `from_owner()`. The owner is the resource as `closable_base *`.
  closable_base *
  into_owner() && noexcept {
    return std::exchange(owner_, nullptr);
  }

  static close_completion
  from_owner(closable_base *owner) noexcept {
    return close_completion(owner);
  }

private:
  friend class closable_base;

  explicit close_completion(closable_base *owner) noexcept : owner_(owner) {}

  closable_base *owner_ = nullptr;
};

namespace detail {

// A JS reference a closable resource owns for as long as its native side may use it
// (`sb::loop_ref`, `sb::loop_callback` in `loop.h`). Slots are data members of `Derived`,
// constructed with `this`; they link themselves into their owner, which releases every slot
// when its close completes (also when the environment is exiting and when a failed init rolls
// back), always before the deferred teardown is finished.
class loop_slot {
public:
  loop_slot(loop_slot const &) = delete;
  loop_slot &
  operator=(loop_slot const &) = delete;

  // Deletes the slot's references (JS thread); idempotent.
  virtual void
  reset() noexcept = 0;

protected:
  explicit loop_slot(closable_base *owner SB_LIFETIMEBOUND) noexcept;
  ~loop_slot() = default;

  closable_base *owner_;

private:
  friend class sb::closable_base;

  loop_slot *next_slot_ = nullptr;
};

} // namespace detail

class closable_base {
public:
  closable_base() = default;
  // Non-copyable and non-movable: embedded `sb::channel` members store raw `owner_` back-pointers
  // and link themselves into `channels_` at construction time, so moving or copying would
  // invalidate both.
  closable_base(closable_base const &) = delete;
  closable_base &
  operator=(closable_base const &) = delete;

  // True after `close()` (from JS `destroy()`, Bare environment `on_teardown`, or `close_on_gc`
  // finalization) has begun.
  bool
  is_closed() const noexcept {
    return closed_;
  }

  // True once Bare has started tearing the environment down (`sb::close_on_teardown`): native
  // callbacks must not call into JS any more (`sb::loop_callback` checks it).
  bool
  exiting() const noexcept {
    return exiting_;
  }

  // True while native callbacks may call into JS for this resource: it was handed to JS (its
  // external exists, so a failed init never calls back into an object JS never received) and the
  // environment isn't exiting. `sb::loop_callback` and `on_closed()` check it.
  bool
  may_call_js() const noexcept {
    return adopted_ && !exiting_;
  }

  // Marks the native handle as live: from now on `close()` closes it (asynchronously when
  // `Derived` has `close_handle_async`), and with `sb::close_on_teardown` a deferred teardown is
  // registered. Call it right after the native init call succeeds (for example `uv_tty_init`), so
  // a failure before it never closes a handle that was never initialized. Resources without an
  // asynchronous close are armed automatically when wrapped. Throws `js_pending_exception` if the
  // teardown can't be registered (the handle is armed by then, so the caller's rollback closes it).
  void
  arm(js_env_t *env);

  // Increments the JS-thread lifetime count (called by `channel_core::ensure_initialized` when
  // a channel creates an active TSFN whose asynchronous `on_finalize` will later touch `this`).
  void
  retain() noexcept {
    assert(refs_ > 0);
    ++refs_;
  }

  // Decrements the JS-thread lifetime count (called once in `on_wrapper_finalize` when GC
  // collects the JS external, and once per initialized channel in `channel_core::on_finalize`).
  // Only when the last holder drops (`--refs_ == 0`) does `delete this` run, so `Derived` and
  // its embedded `sb::channel` members outlive all pending TSFN finalizers.
  void
  release() noexcept {
    assert(refs_ > 0);
    if (--refs_ == 0) delete this;
  }

  // Idempotently revokes native event subscriptions and releases TSFNs on every registered
  // `sb::channel` member without closing the underlying `Handle` (used directly on GC when
  // `on_gc == sb::release_only_on_gc`, and as Step 1 of `close()`).
  void
  detach_channels() noexcept {
    for (auto *ch = channels_; ch != nullptr; ch = ch->next) {
      ch->close_from_owner();
    }
  }

  // Idempotently closes this resource wrapper.
  // `detach_channels()` runs before the handle is closed so native OS event revokers unregister
  // while the OS handle is still valid and before closing the handle can trigger teardown races.
  // A synchronous close then releases the slots and finishes the teardown at once; an
  // asynchronous one (an armed `Derived::close_handle_async`) takes a hold on the resource and
  // does all that when its `sb::close_completion` completes.
  void
  close() noexcept;

protected:
  // Virtual destructor so `delete this` in `release()` destroys the complete `Derived` object
  // (including its `Handle` and embedded `sb::channel` members); `protected` so external code
  // cannot `delete` a `closable_base *` directly bypassing `release()`.
  virtual ~closable_base() = default;
  // Pure virtual hook implemented by `closable<Derived, Handle, Traits>` to run
  // `Derived::close_handle()` or `Traits::close(handle)`, making `closable_base` abstract so it
  // cannot be instantiated alone.
  virtual void
  on_close_handle() noexcept = 0;

  // Asynchronous-close hooks, overridden by `closable<Derived, Handle, Traits>` from what
  // `Derived` declares (`close_handle_async`, `on_closed`, `teardown`).
  virtual bool
  is_async_close() const noexcept {
    return false;
  }

  virtual void
  on_close_handle_async(close_completion done) noexcept {
    std::move(done).complete();
  }

  virtual void
  on_closed_hook() noexcept {}

  virtual bool
  closes_on_teardown() const noexcept {
    return false;
  }

  bool
  is_armed() const noexcept {
    return armed_;
  }

  void
  mark_adopted() noexcept {
    adopted_ = true;
  }

private:
  friend class detail::channel_core;
  friend class detail::loop_slot;
  friend class close_completion;

  void
  register_loop_slot(detail::loop_slot *slot) noexcept {
    slot->next_slot_ = loop_slots_;
    loop_slots_ = slot;
  }

  void
  reset_loop_slots() noexcept {
    for (auto *slot = loop_slots_; slot != nullptr; slot = slot->next_slot_)
      slot->reset();
  }

  void
  finish_teardown() noexcept {
    if (teardown_ != nullptr) {
      detail::check_invariant(js_finish_deferred_teardown_callback(std::exchange(teardown_, nullptr)));
    }
  }

  // The last token of an asynchronous close: JS `on_closed()` unless exiting, then the slots and
  // the teardown unconditionally, then the close-time hold (which may delete the resource).
  void
  complete_close_step() noexcept {
    detail::require_invariant(pending_closes_ > 0);
    if (--pending_closes_ != 0) return;
    if (may_call_js()) on_closed_hook();
    reset_loop_slots();
    finish_teardown();
    release();
  }

  static void
  on_teardown(js_deferred_teardown_t *, void *data) {
    auto *self = static_cast<closable_base *>(data);
    self->exiting_ = true;
    self->close();
  }

  detail::loop_slot *loop_slots_ = nullptr;
  js_deferred_teardown_t *teardown_ = nullptr;
  uint32_t pending_closes_ = 0;
  bool armed_ = false;
  bool exiting_ = false;
  bool adopted_ = false;

  // Prepends `link` onto the intrusive `channels_` list during `Derived` member construction.
  void
  register_channel(detail::channel_link *link) noexcept {
    link->next = channels_;
    channels_ = link;
  }

  detail::channel_link *channels_ = nullptr;
  // Single-threaded JS-loop reference count (non-atomic by design, as mutating `refs_` off the
  // JS thread is invalid): initialized to `1` for the JS external wrapper, incremented by
  // `retain()` when an event channel initializes its TSFN, and decremented only on the JS
  // thread in `on_wrapper_finalize` and `channel_core::on_finalize`.
  int32_t refs_ = 1;
  bool closed_ = false;
};

inline close_completion
close_completion::split() noexcept {
  detail::require_invariant(owner_ != nullptr);
  ++owner_->pending_closes_;
  return close_completion(owner_);
}

inline void
close_completion::complete() && noexcept {
  detail::require_invariant(owner_ != nullptr);
  std::exchange(owner_, nullptr)->complete_close_step();
}

inline detail::loop_slot::loop_slot(closable_base *owner) noexcept : owner_(owner) {
  owner->register_loop_slot(this);
}

inline void
closable_base::arm(js_env_t *env) {
  detail::require_invariant(!armed_ && !closed_);
  armed_ = true;
  if (closes_on_teardown()) {
    detail::check_js(js_add_deferred_teardown_callback(env, on_teardown, this, &teardown_));
  }
}

inline void
closable_base::close() noexcept {
  if (closed_) return;
  closed_ = true;

  // Revoke native event sources and release TSFNs before closing the OS handle.
  detach_channels();

  if (is_async_close() && armed_) {
    // Held until the close completes: the native handle lives inside this object.
    retain();
    pending_closes_ = 1;
    on_close_handle_async(close_completion(this));
    return;
  }

  // Synchronous close, or an asynchronous resource whose handle was never armed (nothing to
  // close natively).
  on_close_handle();
  reset_loop_slots();
  finish_teardown();
}

// Curiously Recurring Template Pattern (CRTP) base class for native resources that support
// `destroy()`, own one or more `sb::channel` event streams, or wrap a handle with
// `Traits::has_close_action` or a custom `close_handle()`.
//
// Declarative members recognized on `Derived`:
//   - `static constexpr const char *name = "...";` — required when `Traits::invalidates_on_close`
//     is true (or when `throw_if_closed` is called), formatting `"<name> is destroyed"`.
//   - `static constexpr sb::gc_policy on_gc = ...;` — required whenever `Traits::has_close_action`
//     or `Derived::close_handle()` is present (no silent default).
//   - Optional `void close_handle() noexcept` — resource-specific close hook for handles whose
//     `Traits::has_close_action` is false (for example calling `.stop()` on an active watcher);
//     mutually exclusive with `Traits::has_close_action`.
//   - Optional `static bool is_null_handle(Handle const &)` — per-resource null check used by
//     `Derived::to_js` and `Derived::external_or_null` when `Traits::is_null` is not defined.
template <typename Derived, typename Handle, typename Traits = handle_traits<Handle>>
class closable : public closable_base {
  // Arithmetic, enum, and pointer handles (`int`, `void *`, enums) have API-specific sentinels
  // and close semantics, so they must pass explicit `Traits` rather than consulting global
  // `sb::handle_traits<Handle>`.
  static_assert(
    std::is_class_v<Handle> || !std::is_same_v<Traits, handle_traits<Handle>>,
    "Arithmetic, enum, and pointer handles in sb::closable must pass explicit resource-specific Traits (never global sb::handle_traits<Handle>)"
  );

  // When `Handle` is a strong class type whose global `sb::handle_traits<Handle>` declares
  // `has_close_action` or `invalidates_on_close`, custom `Traits` cannot override it. When
  // `Handle` is a non-class type, `detail::has_intrinsic_close_or_invalidation<Handle>()`
  // returns `false` without instantiating global `sb::handle_traits<Handle>`.
  static_assert(
    !detail::has_intrinsic_close_or_invalidation<Handle>() ||
      std::is_same_v<Traits, handle_traits<Handle>>,
    "Custom Traits in sb::closable cannot override intrinsic sb::handle_traits<Handle> on a strong class handle with close or invalidation semantics"
  );

public:
  using handle_type = Handle;
  using traits_type = Traits;
  static constexpr bool is_closable_resource = true;

  Handle handle;

  // Moves `h` into `handle`; `closable_base` starts with `refs_ == 1` and `closed_ == false`.
  explicit closable(Handle h) : handle(std::move(h)) {}

  // Value-initializes `handle` in place, for native handles that must not be moved once
  // initialized (a libuv handle is linked into its loop by address): use with the two-argument
  // `sb::init_closable(env, init)`, which initializes the handle inside the new object.
  closable()
    requires std::default_initializable<Handle>
      : handle{} {}

  // True when `Derived` closes its handle asynchronously
  // (`void close_handle_async(sb::close_completion) noexcept`).
  static constexpr bool
  has_async_close() noexcept {
    if constexpr (requires { &Derived::close_handle_async; }) {
      static_assert(
        requires(Derived &d, close_completion done) { d.close_handle_async(std::move(done)); },
        "Derived::close_handle_async must take sb::close_completion by value: void close_handle_async(sb::close_completion done) noexcept"
      );
      return true;
    } else {
      return false;
    }
  }

  // The environment-teardown policy `Derived` declares (`static constexpr sb::teardown_policy
  // teardown`), `sb::no_teardown` when it declares none.
  static constexpr teardown_policy
  effective_teardown_policy() noexcept {
    if constexpr (requires { Derived::teardown; }) {
      static_assert(
        std::is_same_v<std::remove_cv_t<decltype(Derived::teardown)>, teardown_policy>,
        "Derived::teardown must be `static constexpr sb::teardown_policy teardown = sb::close_on_teardown` (or sb::no_teardown)"
      );
      return Derived::teardown;
    } else {
      return teardown_policy::none;
    }
  }

  // True when closing this wrapper performs a handle-level action beyond detaching channels
  // (`Traits::has_close_action` or `Derived::close_handle()`).
  //
  // When `Derived::close_handle()` is declared:
  //   1. `!Traits::has_close_action` must hold so a resource's close has a single owner (since
  //      `handle` is public, running both could either skip `Traits::close` if the hook resets
  //      `handle` or double-close it).
  //   2. `Derived::close_handle()` must be `noexcept` because `closable_base::close()` runs
  //      during GC finalization and environment teardown.
  static constexpr bool
  has_close_action() noexcept {
    if constexpr (has_async_close()) {
      static_assert(
        !Traits::has_close_action && !requires(Derived &d) { d.close_handle(); },
        "Derived::close_handle_async() cannot be combined with Traits::has_close_action or Derived::close_handle() (a resource's close must have a single owner)"
      );
      static_assert(
        requires(Derived &d, close_completion done) {
          { d.close_handle_async(std::move(done)) } noexcept;
        },
        "Derived::close_handle_async() must be declared noexcept because closable_base::close() is noexcept"
      );
      // An asynchronous close has to finish before the environment and its loop go away.
      static_assert(
        effective_teardown_policy() == teardown_policy::close_on_teardown,
        "A resource with close_handle_async() must declare `static constexpr sb::teardown_policy teardown = sb::close_on_teardown`"
      );
      return true;
    } else if constexpr (requires(Derived &d) { d.close_handle(); }) {
      static_assert(
        !Traits::has_close_action,
        "Derived::close_handle() cannot be combined with Traits::has_close_action (a resource's close must have a single owner: either Traits::close(handle) or Derived::close_handle(), never both)"
      );
      static_assert(
        requires(Derived &d) {
          { d.close_handle() } noexcept;
        },
        "Derived::close_handle() must be declared noexcept because closable_base::close() is noexcept"
      );
      return true;
    } else {
      return Traits::has_close_action;
    }
  }

  // Formats `"<name> is destroyed"` for wrappers with `Traits::invalidates_on_close` or
  // explicit `throw_if_closed` checks.
  static std::string
  destroyed_message() {
    static_assert(
      requires { Derived::name; },
      "Derived must define `static constexpr const char *name` when Traits::invalidates_on_close is true or throw_if_closed() is called"
    );
    return std::string(Derived::name) + " is destroyed";
  }

  // If `close()` has already run, sets a pending JS `Error("<name> is destroyed")` on `env`
  // and returns `true` so the caller can return immediately without touching `handle`.
  bool
  throw_if_closed(js_env_t *env) const {
    if (!is_closed()) return false;
    detail::check_invariant(js_throw_error(env, nullptr, destroyed_message().c_str()));
    return true;
  }

  // Validates and returns `Derived`'s GC finalization policy at compile time:
  //   - Rejects a boolean `close_on_gc` member in favor of `sb::gc_policy`.
  //   - When `has_close_action()` is true, requires `Derived::on_gc` to be spelled out:
  //     defaulting silently to `close_on_gc` would close shared OS handles while another JS
  //     wrapper is still live, whereas defaulting to `release_only_on_gc` would leak exclusive
  //     active resources.
  //   - When `has_close_action()` is false, defaults to `release_only_on_gc` and rejects
  //     `close_on_gc`.
  static constexpr gc_policy
  effective_gc_policy() noexcept {
    static_assert(
      !requires { Derived::close_on_gc; },
      "Use `static constexpr sb::gc_policy on_gc = sb::close_on_gc` (or `sb::release_only_on_gc`) instead of boolean `close_on_gc`"
    );
    if constexpr (has_close_action() || effective_teardown_policy() == teardown_policy::close_on_teardown) {
      static_assert(
        requires {
          { Derived::on_gc } -> std::convertible_to<gc_policy>;
        },
        "Closable resources (with Traits::has_close_action, close_handle(), close_handle_async() or `teardown = sb::close_on_teardown`) must explicitly declare `static constexpr sb::gc_policy on_gc = sb::close_on_gc` or `sb::release_only_on_gc` (no silent default)"
      );
      return Derived::on_gc;
    } else {
      if constexpr (requires {
                      { Derived::on_gc } -> std::convertible_to<gc_policy>;
                    }) {
        static_assert(
          Derived::on_gc == gc_policy::release_only_on_gc,
          "Non-closable handles (without Traits::has_close_action, close_handle(), close_handle_async() or `teardown = sb::close_on_teardown`) cannot use sb::close_on_gc"
        );
      }
      return gc_policy::release_only_on_gc;
    }
  }

  // True when GC finalization runs full `close()`.
  static constexpr bool
  should_close_on_gc() noexcept {
    return effective_gc_policy() == gc_policy::close_on_gc;
  }

  // Governs whether `sb::call`, `sb::getter`, `sb::setter`, `sb::method`, and `sb::subscribe`
  // reject calls after `destroy()` with `"<name> is destroyed"`. Derived from
  // `Traits::invalidates_on_close` (independent of `has_close_action` so resources whose
  // `close()` merely stops active work or detaches channels remain readable afterwards).
  static constexpr bool
  should_throw_when_closed() noexcept {
    static_assert(
      !requires { Derived::throw_when_closed; },
      "throw_when_closed is derived automatically from Traits::invalidates_on_close and must not be configured manually"
    );
    return Traits::invalidates_on_close;
  }

  // GC finalizer invoked when the JS `external` becomes unreachable (or during `js_destroy_env`;
  // ignores `js_env_t *`, as `libjs` finalizers cannot assume `env` is usable):
  //   - Instantiates `should_throw_when_closed()` and `Derived::name` checks.
  //   - Runs `close()` under `sb::close_on_gc`, or `detach_channels()` only under
  //     `sb::release_only_on_gc`.
  //   - Drops the JS external's initial `refs_` count via `release()`.
  static void
  on_wrapper_finalize(js_env_t *, Derived *self) {
    (void) should_throw_when_closed();
    if constexpr (should_throw_when_closed()) {
      static_assert(
        requires { Derived::name; },
        "Closable resources with Traits::invalidates_on_close must define `static constexpr const char *name`"
      );
    }
    if constexpr (should_close_on_gc()) {
      self->close();
    } else {
      self->detach_channels();
    }
    self->release();
  }

  // Transfers ownership of an already-constructed `Derived *` into a `js_external_t<Derived>`.
  // On failure, closes channels and handle and drops the wrapper reference so nothing leaks.
  static Derived *
  adopt_to_external(js_env_t *env, Derived *self SB_LIFETIMEBOUND, js_external_t<Derived> &out) {
    if constexpr (has_async_close()) {
      // Only the init code knows when the native handle went live; it must have armed it.
      // (`arm(env)` the resource once its native handle is initialized.)
      detail::require_invariant(self->is_armed());
    } else if constexpr (effective_teardown_policy() == teardown_policy::close_on_teardown) {
      if (!self->is_armed()) {
        try {
          self->arm(env);
        } catch (...) {
          self->close();
          self->release();
          throw;
        }
      }
    }
    int err = js_create_external<on_wrapper_finalize>(env, self, out);
    if (err < 0) {
      self->close();
      self->release();
      throw js_pending_exception;
    }
    self->mark_adopted();
    return self;
  }

  // Constructs `new Derived(args...)` and wraps it in a GC-managed JS external.
  // Not for a resource with `close_handle_async`: its handle is initialized in place and armed by
  // its init code (`sb::init_closable(env, init)`), never copied in.
  template <typename... Args>
    requires(!has_async_close())
  static js_external_t<Derived>
  wrap_external(js_env_t *env, Args &&...args) {
    js_external_t<Derived> out;
    auto *self = new Derived(std::forward<Args>(args)...);
    adopt_to_external(env, self, out);
    return out;
  }

  // Ready-to-use `ToJs` converter (for example on `sb::async_context`): returns JS `null` when
  // `h` is null (`Derived::is_null_handle(h)` or `Traits::is_null(h)`), or `{ wrapper: external }`
  // otherwise. Requires an explicit null predicate rather than `convertible_to<bool>` so integer
  // handles such as Unix file descriptor `0` are never misclassified as null.
  static js_object_t
  to_js(js_env_t *env, Handle const &h)
    requires(!has_async_close())
  {
    env_t js{env};
    if (handle_is_null(h)) return js.null();
    return js.object(prop("wrapper", wrap_external(env, h)));
  }

  // Returns `sb::nullable<js_external_t<Derived>>` — the bare `js_external_t<Derived>` or JS
  // `null` (using the same null predicate as `to_js`) — for APIs where JS constructs the
  // wrapper class from the external directly rather than from `{ wrapper }`.
  static nullable<js_external_t<Derived>>
  external_or_null(js_env_t *env, Handle const &h)
    requires(!has_async_close())
  {
    if (handle_is_null(h)) return {};
    return nullable<js_external_t<Derived>>(wrap_external(env, h));
  }

  // Evaluates the resource's null predicate (`Derived::is_null_handle` or `Traits::is_null`).
  static bool
  handle_is_null(Handle const &h) {
    static_assert(
      requires(Handle const &ch) {
        { Derived::is_null_handle(ch) } -> std::convertible_to<bool>;
      } || requires(Handle const &ch) {
        { Traits::is_null(ch) } -> std::convertible_to<bool>; },
      "sb::closable::to_js requires either Derived::is_null_handle(h) or Traits::is_null(h) (as does external_or_null; no implicit bool fallback on raw handles)"
    );
    if constexpr (requires(Handle const &ch) {
                    { Derived::is_null_handle(ch) } -> std::convertible_to<bool>;
                  }) {
      return static_cast<bool>(Derived::is_null_handle(h));
    } else {
      return static_cast<bool>(Traits::is_null(h));
    }
  }

  // Ready-to-export `destroy(wrapper)` entry point (`exports.fn<Derived::destroy>("...")`),
  // eligible for V8's fast-call path (`void` return, `js_receiver_t`, and `Derived *` external).
  static void
  destroy(js_env_t *, js_receiver_t, Derived *self) {
    self->close();
  }

protected:
  // Step 2 of `closable_base::close()` (invoked strictly after `detach_channels()`):
  //   - Forces compile-time validation of `has_close_action()` (including single-owner
  //     `!Traits::has_close_action` and `noexcept` checks on `Derived::close_handle()`),
  //     `effective_gc_policy()`, and `should_throw_when_closed()` whenever `Derived` is
  //     instantiated (because `on_close_handle()` is a virtual function overridden by
  //     `closable<Derived, Handle, Traits>`).
  //   - Dispatches to the resource's single close owner: `Traits::close(handle)` when
  //     `Traits::has_close_action` is true, or `Derived::close_handle()` when
  //     `Traits::has_close_action` is false and `Derived` defines `close_handle()`.
  void
  on_close_handle() noexcept override {
    (void) has_close_action();
    (void) effective_gc_policy();
    (void) should_throw_when_closed();
    // `on_closed()` runs only after an asynchronous close; on a synchronous resource it would be
    // silently ignored.
    static_assert(
      has_async_close() || !requires { &Derived::on_closed; },
      "Derived::on_closed() is only called after an asynchronous close (close_handle_async()); a synchronous resource does its closing work in close_handle()"
    );
    // A teardown-registered resource must be closed (never only released) when collected, or its
    // registered teardown would outlive it.
    static_assert(
      effective_teardown_policy() != teardown_policy::close_on_teardown || should_close_on_gc(),
      "A resource with `teardown = sb::close_on_teardown` (and so every resource with close_handle_async()) must use `on_gc = sb::close_on_gc`"
    );
    if constexpr (has_async_close()) {
      // Reached only for a handle that was never armed: nothing to close natively.
    } else if constexpr (Traits::has_close_action) {
      try {
        Traits::close(handle);
      } catch (...) {
      }
    } else if constexpr (requires(Derived &d) { d.close_handle(); }) {
      static_cast<Derived *>(this)->close_handle();
    }
  }

  bool
  is_async_close() const noexcept override {
    return has_async_close();
  }

  void
  on_close_handle_async(close_completion done) noexcept override {
    if constexpr (has_async_close()) {
      static_cast<Derived *>(this)->close_handle_async(std::move(done));
    } else {
      std::move(done).complete();
    }
  }

  // `Derived::on_closed()`, after an asynchronous close, unless the environment is exiting.
  void
  on_closed_hook() noexcept override {
    if constexpr (requires { &Derived::on_closed; }) {
      static_assert(
        requires(Derived &d) {
          { d.on_closed() } noexcept;
        },
        "Derived::on_closed must be `void on_closed() noexcept`"
      );
      static_cast<Derived *>(this)->on_closed();
    }
  }

  bool
  closes_on_teardown() const noexcept override {
    return effective_teardown_policy() == teardown_policy::close_on_teardown;
  }
};

} // namespace sb

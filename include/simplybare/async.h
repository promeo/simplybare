#pragma once

// SimplyBare — Cancellable cross-thread async operations (`sb::async_context`,
// `sb::async_callback_t`).
//
// Bridges an off-thread operating system (OS) async operation to a Node-style `(err, value)`
// JavaScript (JS) callback by coordinating three actors:
//   - A one-shot `libjs` thread-safe function (TSFN) (`initial_thread_count = 1`) that keeps
//     the event loop alive while work is in flight, delivers the outcome on the JS thread, and
//     deletes the `async_context` in `on_finalize` once the TSFN finishes draining.
//   - A deferred teardown hook (`js_deferred_teardown_t`, registered via `libjstl`'s
//     `js_add_teardown_callback` over `libjs`'s `js_add_deferred_teardown_callback`) that sets
//     `exiting = true`, invokes `CancelOp` to cancel in-flight OS work when the environment
//     begins shutting down, and holds environment destruction open until `on_finalize` calls
//     `js_finish_teardown_callback` (`js_finish_deferred_teardown_callback` in `libjs`).
//   - A Resource Acquisition Is Initialization (RAII) handle scope and outer `try/catch` inside
//     `on_result` so temporary handles are released and no C++ exception unwinds across the C
//     TSFN Application Binary Interface (ABI).

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <js.h>
#include <jstl.h>
#include <memory>
#include <simplybare/detail/scope.h>
#include <simplybare/value.h>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace sb {

// -----------------------------------------------------------------------------
// Cancellable async operation (`sb::async_callback_t`, `sb::async_error`, `sb::async_context`)
// -----------------------------------------------------------------------------

// Typed `libjstl` signature for the JS completion callback `(error, value) => void`:
//   - `error` is a JS `Error` or JS `null` (`js.null()` is typed `js_object_t`).
//   - `value` is `js_handle_t` (any JS value) so an async operation resolving to an integer,
//     string, boolean, or `BigInt` delivers that primitive directly rather than requiring an
//     object wrapper.
using async_callback_t = js_function_t<void, js_object_t, js_handle_t>;

// Distinct error wrapper so `std::variant<std::monostate, Value, async_error>` stays
// unambiguous even when `Value` itself is `std::string`.
struct async_error {
  std::string message;
};

// Default exception-to-message formatter used when `ToJs` throws a non-JS C++ exception on the
// JS thread; platform adapters (such as `<simplybare/winrt.h>`) can supply a custom formatter
// to include OS status codes alongside `std::exception::what()`.
inline std::string
default_format_current_exception() {
  try {
    throw;
  } catch (std::exception const &e) {
    return e.what();
  } catch (...) {
    return "Unknown native exception";
  }
}

namespace detail {

// Non-templated state block shared by all `async_context` instantiations:
//   - `tsfn`: one-shot thread-safe function (`max_queue_size = 0`, `initial_thread_count = 1`)
//     keeping the JS loop alive until `deliver()` releases it.
//   - `teardown`: Bare deferred-teardown token holding environment destruction open until
//     `on_finalize` confirms the TSFN has finished draining.
//   - `exiting`: set on the JS thread by `on_teardown`; read on the JS thread by `on_result`
//     to suppress calling into user JS callbacks once environment teardown has started.
struct async_core {
  js_threadsafe_function_t *tsfn = nullptr;
  js_deferred_teardown_t *teardown = nullptr;
  bool exiting = false;
};

} // namespace detail

// Self-contained heap context managing one in-flight asynchronous native operation.
//
// Template parameters:
//   - `Value`: Owned C++ result type produced on the background OS thread (need not be
//     default-constructible because `outcome` starts in `std::monostate`).
//   - `Operation`: Native operation handle stored for cancellation.
//   - `ToJs`: JS-thread converter `(sb::env_t, Value &) -> R`, where `R` is any non-`void`
//     type `libjstl` marshals (never raw `js_value_t *`). Defaults to `sb::to_js`.
//   - `CancelOp`: `noexcept` cancellation hook `(Operation &) -> void` invoked on teardown.
//     Defaults to a no-op; callers whose native operation does not self-terminate promptly on
//     shutdown must supply a `CancelOp` (or external close path) that causes the in-flight
//     operation to finish and call `complete_value` or `complete_error` so `tsfn` is released.
//   - `FormatCurrentException`: Re-throws and formats the active C++ exception: one thrown inside
//     `ToJs` (on the JS thread), or one thrown while a `complete_*` call builds its outcome (on the
//     completing thread, so it must be safe to call there).
//
// Caller completion contract: once `tsfn` and `teardown` are armed and the background operation
// has started, the caller must invoke `complete_value` or `complete_error` **exactly once**
// (each call releases the single `initial_thread_count = 1` producer hold on `tsfn`). All four
// `complete_*` forms are `noexcept` and build what they post inside one guard: their argument
// conversion, and with `complete_with` / `complete_error_with` the work that makes the value or
// message (do work that can throw after a claim there, not at the call site). If building
// throws, the error `FormatCurrentException` makes of it is posted instead; if even that can't
// be built, the producer hold is released without an outcome and the JS callback is never called
// (a JS promise waiting on it stays pending). If launching the operation fails synchronously
// before background work starts, the caller must instead release `tsfn` directly without calling
// `complete_*`.
template <
  typename Value,
  typename Operation,
  auto ToJs = to_js,
  auto CancelOp = +[](Operation &) noexcept {},
  auto FormatCurrentException = default_format_current_exception>
struct async_context : detail::async_core {
  // The value `ToJs` receives: `Value &` (the documented contract, which a converter declared
  // as `to_js(sb::env_t, Value &)` relies on), except that the default `sb::to_js` gets
  // `Value &&` when `Value` cannot be copied. A move-only result (`std::unique_ptr<T>`, which
  // `libjstl` marshals as an external) cannot be converted from an lvalue at all, and
  // `on_result` destroys the value right after converting it, so moving is safe there.
  static constexpr bool default_to_js =
    std::same_as<std::remove_cvref_t<decltype(ToJs)>, std::remove_cvref_t<decltype(to_js)>>;
  using to_js_arg_t =
    std::conditional_t<default_to_js && !std::is_copy_constructible_v<Value>, Value &&, Value &>;
  // Enforces the canonical 2-argument `ToJs(sb::env_t, Value &)` contract and forbids
  // untyped `js_value_t *` returns at compile time.
  static_assert(
    std::invocable<decltype(ToJs), env_t, to_js_arg_t> &&
      !detail::raw_js_value_v<std::invoke_result_t<decltype(ToJs), env_t, to_js_arg_t>>,
    "sb::async_context ToJs must be invocable as ToJs(sb::env_t, Value&) and must not return a raw js_value_t*"
  );
  // The result slot of `async_callback_t` takes any JS value, so whatever `ToJs` returns only
  // has to be something `libjstl` can marshal (and not `void`: there must be a value); checked
  // here so a bad `ToJs` result is reported at the `async_context` instead of inside
  // `on_result`'s instantiation. The first assertion names the ordering mistake when the
  // result's `js_type_info_t` exists but was declared after its first conversion (value.h).
  static_assert(
    !detail::js_type_info_declared_late<
      detail::normalized_return_t<std::invoke_result_t<decltype(ToJs), env_t, to_js_arg_t>>>(),
    "sb::async_context: the ToJs result's js_type_info_t was specialized after SimplyBare first converted that type in this translation unit; declare js_type_info_t<T> : sb::record_type_info<T> right after sb::converter<T>, before any code converts T"
  );
  static_assert(
    detail::libjstl_marshals_v<
      detail::normalized_return_t<std::invoke_result_t<decltype(ToJs), env_t, to_js_arg_t>>> ||
      detail::js_type_info_declared_late<
        detail::normalized_return_t<std::invoke_result_t<decltype(ToJs), env_t, to_js_arg_t>>>(),
    "sb::async_context ToJs must return a value libjstl can marshal (a typed handle, scalar, string, BigInt or Wrapper*), never void"
  );

  // Initializes `operation` to an empty state before the native async call starts: uses
  // `Operation{}` when default-constructible, or `Operation{nullptr}` for smart-pointer handle
  // types whose default constructor is deleted.
  static Operation
  empty_operation() {
    if constexpr (std::is_default_constructible_v<Operation>) {
      return Operation{};
    } else {
      static_assert(
        std::is_constructible_v<Operation, std::nullptr_t>,
        "async_context Operation must be default-constructible or constructible from std::nullptr_t"
      );
      return Operation{nullptr};
    }
  }

  // Discriminated union transferred from the OS completion thread to the JS thread:
  //   - Index 0 (`std::monostate`): empty initial state.
  //   - Index 1 (`Value`): successful native result.
  //   - Index 2 (`async_error`): formatted native failure or cancellation message.
  using outcome = std::variant<std::monostate, Value, async_error>;

  Operation operation = empty_operation();

  // Called on any thread when the native operation succeeds: posts `val` (anything `Value` can be
  // built from; the build happens inside the guard).
  template <typename V>
    requires std::is_constructible_v<Value, V &&>
  void
  complete_value(V &&val) noexcept {
    post([&] { return new outcome(std::in_place_index<1>, std::forward<V>(val)); });
  }

  // Like `complete_value`, but makes the value by calling `make()` inside the guard, so work done
  // after a claim (copying into a result, `IAsyncOperation<T>::GetResults()`) can't throw past it.
  template <typename Make>
  void
  complete_with(Make &&make) noexcept {
    post([&] { return new outcome(std::in_place_index<1>, std::forward<Make>(make)()); });
  }

  // Called on any thread when the native operation fails or cancels: posts `message` (anything
  // `std::string` can be built from; the build happens inside the guard).
  template <typename M>
  void
  complete_error(M &&message) noexcept {
    post([&] { return new outcome(std::in_place_index<2>, async_error{std::string(std::forward<M>(message))}); });
  }

  // Like `complete_error`, making the message by calling `make()` inside the guard.
  template <typename Make>
  void
  complete_error_with(Make &&make) noexcept {
    post([&] { return new outcome(std::in_place_index<2>, async_error{std::string(std::forward<Make>(make)())}); });
  }

  // JS-thread TSFN dispatch callback invoked by `libjs` when `deliver()`'s item is dequeued:
  //   1. Adopts `res` into `std::unique_ptr<outcome>` immediately so the heap allocation is
  //      freed on every return path.
  //   2. Drops the outcome without invoking the JS callback if `req->exiting` is already set
  //      (environment teardown intentionally suppresses user JS execution while draining).
  //   3. Opens a `detail::scoped_handle_scope` (`libjstl` `d38e6bb` also offers `js_scope_t`) so
  //      all local handles created for this completion are reclaimed when `on_result` returns.
  //   4. Converts `Value` via `ToJs` and marshals the result into `js_handle_t`:
  //        - If `ToJs` throws `js_pending_exception_t` (for example via `sb::fail`), `libjs`
  //          has a pending exception on `env`: it is cleared with
  //          `js_get_and_clear_last_exception` and becomes the callback's error, so the
  //          operation's promise rejects with it.
  //        - If `ToJs` throws any other C++ exception, no JS exception is pending yet, so
  //          `FormatCurrentException()` converts it into `(js.error(msg), js.null())`.
  //   5. Resets `owned` to release any native handles held by `Value` before calling user JS
  //      (`js_call_function` runs a microtask checkpoint automatically when the JS stack is
  //      empty), and catches any remaining exceptions so nothing unwinds across the C TSFN ABI.
  static void
  on_result(js_env_t *env, async_callback_t callback, async_context *req, outcome *res) {
    std::unique_ptr<outcome> owned(res);
    if (req->exiting) return;

    detail::scoped_handle_scope scope(env);

    try {
      env_t js{env};
      js_object_t error;
      js_handle_t value;

      if (auto *val = std::get_if<1>(owned.get())) {
        try {
          value = detail::marshall_to_handle(env, ToJs(js, static_cast<to_js_arg_t>(*val)));
          error = js.null();
        } catch (js_pending_exception_t const &) {
          // A converter failed with a JS error (`sb::fail`): it becomes the callback's error, so
          // an awaiting promise rejects, as it does for a C++ exception below.
          bool pending = false;
          detail::check_invariant(js_is_exception_pending(env, &pending));
          if (!pending) return;
          js_value_t *thrown = nullptr;
          detail::check_invariant(js_get_and_clear_last_exception(env, &thrown));
          error = js_object_t(thrown);
          value = js.null();
        } catch (...) {
          std::string msg = FormatCurrentException();
          error = js.error(msg);
          value = js.null();
        }
      } else if (auto *err = std::get_if<2>(owned.get())) {
        error = js.error(err->message);
        value = js.null();
      } else {
        return;
      }

      owned.reset();

      js_call_function(env, callback, error, value);
    } catch (js_pending_exception_t const &) {
      // Handle creation failed; reported below. The scope closes via RAII.
    } catch (...) {
      // Never allow C++ exceptions to unwind across the C TSFN ABI.
    }

    // Whatever failed while building the callback's arguments leaves its JS exception pending
    // (a throw inside the callback itself was already reported by libjs): report it as uncaught.
    detail::report_pending_as_uncaught(env);
  }

  // JS-thread TSFN finalizer invoked after `deliver()` (or startup rollback) releases `tsfn`
  // and `libjs` finishes draining `on_result`: completes the deferred teardown handle and
  // deletes this `async_context`.
  static void
  on_finalize(js_env_t *, async_context *req) {
    if (req->teardown != nullptr) {
      detail::check_invariant(js_finish_teardown_callback(req->teardown));
      req->teardown = nullptr;
    }
    delete req;
  }

  // JS-thread deferred-teardown callback invoked when Bare begins destroying `env`: marks
  // `exiting = true` (suppressing any queued `on_result` delivery) and calls `CancelOp` so the
  // OS operation finishes promptly, calls `deliver()`, and lets `on_finalize` unblock teardown.
  static void
  on_teardown(js_deferred_teardown_t *, async_context *req) {
    req->exiting = true;
    CancelOp(req->operation);
  }

private:
  // Enqueues `res` onto `tsfn` (deleting `res` if the TSFN is already closing/aborted so it
  // cannot leak) and releases the single producer thread count (`initial_thread_count = 1`),
  // scheduling `on_finalize` once the queue drains.
  void
  deliver(outcome *res) {
    int err = js_call_threadsafe_function(tsfn, res, js_threadsafe_function_blocking);
    if (err < 0) delete res;

    detail::check_invariant(js_release_threadsafe_function(tsfn));
  }

  // Builds the outcome inside the guard and posts it. If building throws, posts the error
  // `FormatCurrentException` makes of it instead; if even that can't be built, releases the
  // producer hold without an outcome, so `on_finalize` still runs.
  template <typename Build>
  void
  post(Build &&build) noexcept {
    outcome *res = nullptr;
    try {
      res = build();
    } catch (...) {
      try {
        res = new outcome(std::in_place_index<2>, async_error{FormatCurrentException()});
      } catch (...) {
        detail::check_invariant(js_release_threadsafe_function(tsfn));
        return;
      }
    }
    deliver(res);
  }
};

} // namespace sb

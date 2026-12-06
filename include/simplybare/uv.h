#pragma once

// SimplyBare — optional libuv layer (`sb::uv`), included separately like `<simplybare/winrt.h>`.
//
//   - `sb::uv::loop(env)`: the environment's libuv loop.
//   - `sb::uv::check(env, err)`: in an export, turns a failed libuv call into a JS `Error` whose
//     `code` is libuv's error name (`EBADF`, `ENOTTY`, ...) and whose message is libuv's text.
//   - `sb::uv::fail<R>(env, err)`: the same for a status already known to be a failure
//     (`if (err < 0) return sb::uv::fail<R>(env, err);`), returning `R{}` without unwinding when
//     `R` is `void` or a scalar (V8 fast calls) and unwinding when `R` is a handle (see `sb::fail`).
//   - `sb::uv::traits` / `sb::uv::invalidating_traits`: `Traits` for a `sb::closable` around a
//     libuv handle (closed through `close_handle_async`; the second makes exports refuse the
//     resource after close with "<name> is destroyed").
//   - `sb::uv::status`: a libuv status as a callback argument (`sb::loop_callback<sb::uv::status>`):
//     JS `null` when it is `>= 0`, else such an `Error`.
//   - `sb::uv::close(owner, handle, done)`: `uv_close` for a handle that lives inside a
//     `sb::closable` with `close_handle_async`; completes `done` from libuv's close callback.

#include <cassert>
#include <concepts>
#include <js.h>
#include <jstl.h>
#include <simplybare/simplybare.h>
#include <tuple>
#include <type_traits>
#include <utility>
#include <uv.h>

namespace sb::uv {

// A libuv handle type (`uv_tty_t`, `uv_tcp_t`, `uv_timer_t`, ...): the common handle fields, as
// opposed to a request (`uv_write_t`), which also starts with `data` but can't be closed.
template <typename H>
concept handle_type =
  std::is_standard_layout_v<H> &&
  requires(H &h) {
    { h.data } -> std::same_as<void *&>;
    { h.loop } -> std::same_as<uv_loop_t *&>;
    { h.type } -> std::same_as<uv_handle_type &>;
    { h.close_cb } -> std::same_as<uv_close_cb &>;
  };

// `Traits` for a `sb::closable` whose libuv handle is closed by `close_handle_async`.
struct traits {
  static constexpr bool has_close_action = false;
  static constexpr bool invalidates_on_close = false;
};

// The same, with exports refusing the resource after close ("<name> is destroyed").
struct invalidating_traits {
  static constexpr bool has_close_action = false;
  static constexpr bool invalidates_on_close = true;
};

inline uv_loop_t *
loop(js_env_t *env) noexcept {
  uv_loop_t *out = nullptr;
  sb::detail::check_invariant(js_get_env_loop(env, &out));
  return out;
}

// Records a JS `Error` (code `uv_err_name(err)`, message `uv_strerror(err)`) and unwinds with
// `js_pending_exception` when `err < 0`; does nothing otherwise.
inline void
check(js_env_t *env, int err) {
  if (err >= 0) return;
  sb::detail::check_invariant(js_throw_error(env, uv_err_name(err), uv_strerror(err)));
  throw js_pending_exception;
}

// For a status already known to be a failure: records the same `Error` and returns `R{}` (or
// nothing) without unwinding for `void` and scalar `R`, unwinding for a handle `R` (see `sb::fail`).
template <typename R = void>
inline R
fail(js_env_t *env, int err) {
  sb::detail::require_invariant(err < 0);
  return sb::fail<R>(env, uv_strerror(err), uv_err_name(err));
}

// A libuv status passed to JS: `null` when `value >= 0`, else an `Error` with libuv's code and
// message. A plain value: usable in `sb::prop`, as a `sb::loop_callback` argument, and as a
// payload sent through a `sb::channel` from another thread.
struct status {
  int value = 0;

  using payload_members = std::tuple<int>;
};

// Starts `uv_close` on `handle`, a libuv handle that is a member of `owner` (a `sb::closable`
// with `close_handle_async`), and completes `done` from libuv's close callback. `handle->data`
// is set to `owner` (and must be `owner` or null already): requests libuv cancels while closing
// (a pending write gets `UV_ECANCELED` before the close callback) can still find the owner there.
template <typename Derived, typename UvHandle>
  requires std::derived_from<Derived, closable_base> && handle_type<UvHandle>
inline void
close(Derived *owner, UvHandle *handle, close_completion done) noexcept {
  auto *raw = reinterpret_cast<uv_handle_t *>(handle);
  sb::detail::require_invariant(raw->data == nullptr || raw->data == owner);
  raw->data = owner;
  // The token travels as the owner and is rebuilt in the callback.
  closable_base *base = std::move(done).into_owner();
  sb::detail::require_invariant(base == static_cast<closable_base *>(owner));
  uv_close(raw, [](uv_handle_t *closed) {
    auto *self = static_cast<Derived *>(closed->data);
    close_completion::from_owner(static_cast<closable_base *>(self)).complete();
  });
}

} // namespace sb::uv

namespace sb {

template <>
struct converter<uv::status> {
  static js_object_t
  to_js(env_t js, uv::status const &st) {
    if (st.value >= 0) return js.null();
    js_value_t *code = nullptr;
    detail::check_js(js_create_string_utf8(js, reinterpret_cast<const utf8_t *>(uv_err_name(st.value)), -1, &code));
    js_value_t *message = nullptr;
    detail::check_js(js_create_string_utf8(js, reinterpret_cast<const utf8_t *>(uv_strerror(st.value)), -1, &message));
    js_value_t *error = nullptr;
    detail::check_js(js_create_error(js, code, message, &error));
    return js_object_t(error);
  }
};

} // namespace sb

template <>
struct js_type_info_t<sb::uv::status> : sb::record_type_info<sb::uv::status> {};

#pragma once

// SimplyBare Windows Runtime (WinRT) Layer (`sb::winrt`) — Optional C++/WinRT adapter on top of
// `<simplybare/simplybare.h>`.
//
// Connects SimplyBare's platform-neutral hooks to C++/WinRT's Component Object Model (COM)
// projection:
//   - Cross-thread payload safety: marks C++/WinRT `IUnknown` / `IInspectable` handles and
//     `winrt::hstring` thread-unsafe in `sb::is_platform_thread_unsafe_v` so event callbacks
//     snapshot data before crossing threads, while registering `winrt::guid` in
//     `sb::payload_traits`.
//   - Handle and range traits: specializes `sb::handle_traits<Handle>` for C++/WinRT smart
//     pointers (detecting `Windows.Foundation.IClosable`, checking `!static_cast<bool>(h)`, and
//     calling `.Close()` plus `nullptr` reset) and `sb::range_traits<Range>` for WinRT `.Size()`
//     collections.
//   - Error formatting and synchronous call aliases: formats `winrt::hresult_error` as
//     `"<message> (0xXXXXXXXX)"` via `sb::winrt::exception_policy` and provides
//     `sb::winrt::{call, construct, init_closable, getter, setter, method, subscribe, event}`.
//   - Value and async bridges: helpers for globally unique identifiers (GUIDs), `IReference<T>`,
//     `IBuffer`, `DateTime`, COM object identity, `IVector<T>::ReplaceAll`, and
//     `IAsyncOperation<T>` (`sb::winrt::async`) with cooperative `.Cancel()` on Bare teardown.

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <simplybare/simplybare.h>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <winrt/windows.foundation.h>
#include <winrt/windows.storage.streams.h>

namespace sb::winrt {

// True when `T` is a C++/WinRT projected COM interface or runtime class (`IUnknown` / `IInspectable`).
template <typename T>
inline constexpr bool is_winrt_handle_v =
  std::derived_from<std::remove_cvref_t<T>, ::winrt::Windows::Foundation::IUnknown> ||
  std::derived_from<std::remove_cvref_t<T>, ::winrt::Windows::Foundation::IInspectable>;

} // namespace sb::winrt

namespace sb {

// Specializes `sb::is_platform_thread_unsafe_v` for every C++/WinRT projected COM interface and
// runtime class (`IUnknown` / `IInspectable`).
//
// WinRT event arguments (such as `PositionChangedEventArgs` or `IBuffer`) may hold apartment
// proxies or transient driver buffers, and calling COM methods later on the JavaScript (JS)
// thread can fail or race against a closed handle. Rejecting them in `sb::thread_safe_payload`
// requires event callbacks to snapshot data into owned C++ values (`std::string`,
// `sb::owned_bytes`, scalars) on the WinRT callback thread.
template <typename T>
  requires winrt::is_winrt_handle_v<T>
inline constexpr bool is_platform_thread_unsafe_v<T> = true;

// Also rejects `winrt::hstring` in cross-thread payloads so strings are converted once to
// Unicode Transformation Format (8-bit, UTF-8) `std::string` (`winrt::to_string`) on the
// producer thread rather than carrying WinRT `HSTRING` handles across threads.
template <>
inline constexpr bool is_platform_thread_unsafe_v<::winrt::hstring> = true;

// Allows `winrt::guid` inside `sb::thread_safe_payload` structs: `winrt::guid` is a plain
// 16-byte value struct (`uint32_t`, `uint16_t`, `uint16_t`, `uint8_t[8]`) with no COM pointers
// or thread affinity.
template <>
struct payload_traits<::winrt::guid> {
  using members = std::tuple<uint32_t, uint16_t, uint16_t, std::array<uint8_t, 8>>;
};

// Specializes `sb::handle_traits<Handle>` (`resource.h`) for C++/WinRT projected smart-pointer
// handles (`IUnknown` / `IInspectable`):
//   - `has_close_action` and `invalidates_on_close` are both derived from whether `Handle`
//     projects WinRT's `Windows.Foundation.IClosable` (`h.Close()`).
//   - `is_null(h)` checks `!static_cast<bool>(h)` (whether the underlying COM interface pointer
//     is `nullptr`), enabling `sb::closable::to_js` without a blanket `convertible_to<bool>`
//     default on the primary `sb::handle_traits` template.
//   - `close(h)` calls `h.Close()` when non-null and resets `h = nullptr` so the underlying COM
//     reference is released during `destroy()` rather than lingering until garbage collection
//     (GC) collects the JS wrapper.
template <typename Handle>
  requires winrt::is_winrt_handle_v<Handle>
struct handle_traits<Handle> {
  static constexpr bool is_iclosable = requires(Handle &h) { h.Close(); };
  static constexpr bool has_close_action = is_iclosable;
  static constexpr bool invalidates_on_close = is_iclosable;

  static bool
  is_null(Handle const &h) noexcept {
    return !static_cast<bool>(h);
  }

  static void
  close(Handle &h) {
    if constexpr (is_iclosable) {
      if (h) h.Close();
      if constexpr (std::is_assignable_v<Handle &, std::nullptr_t>) {
        h = nullptr;
      }
    }
  }
};

// Specializes `sb::range_traits<Range>` (`value.h`) for WinRT collection views (`IVectorView<T>`,
// `IVector<T>`) that expose PascalCase `.Size()` instead of `.size()`, letting `sb::map_to_vector`
// reserve exact `std::vector` capacity while keeping `value.h` free of WinRT names.
template <typename Range>
  requires(!requires(Range const &r) { r.size(); } && requires(Range const &r) { r.Size(); })
struct range_traits<Range> {
  static constexpr bool has_size = true;

  static size_t
  size(Range const &r) {
    return static_cast<size_t>(r.Size());
  }
};

} // namespace sb

namespace sb::winrt {

// Formats a C++/WinRT `hresult_error` into `"<message> (0xXXXXXXXX)"` (the operating system
// (OS) error message plus uppercase 8-hex-digit unsigned `HRESULT`) so JS callers can inspect
// both the message text and the exact status code.
inline std::string
error_message(::winrt::hresult_error const &error) {
  return std::format(
    "{} (0x{:08X})", ::winrt::to_string(error.message()), uint32_t(error.code().value)
  );
}

// Re-throws the active exception (called inside a `catch` block in `sb::async_context::on_result`)
// and formats `winrt::hresult_error` with its hex `HRESULT` code, falling back to
// `std::exception::what()`.
inline std::string
format_current_exception() {
  try {
    throw;
  } catch (::winrt::hresult_error const &error) {
    return error_message(error);
  } catch (std::exception const &error) {
    return error.what();
  } catch (...) {
    return "Unknown WinRT exception";
  }
}

// WinRT domain exception policy for `sb::call` and `sb::subscribe` (`call.h`).
// Catches only `::winrt::hresult_error` and translates it via `sb::fail<R>(env, error_message(error))`.
// Every other C++ or JS exception (`std::invalid_argument`, `std::out_of_range`,
// `std::exception`, `js_exception_t`, `js_pending_exception_t`) propagates untouched to
// `libjstl`, which preserves its JS error class or identity.
struct exception_policy {
  using exception_type = ::winrt::hresult_error;

  template <typename R>
  static R
  on_exception(js_env_t *env, ::winrt::hresult_error const &error) {
    return sb::fail<R>(env, error_message(error));
  }
};

// Formats a 128-bit `winrt::guid` as a canonical 36-character lowercase universally unique
// identifier (UUID) string (`"xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"`), stripping surrounding
// `{...}` braces and normalizing ASCII hex digits to lowercase.
inline std::string
uuid_to_string(::winrt::guid const &uuid) {
  auto str = ::winrt::to_string(::winrt::to_hstring(uuid));
  if (str.size() >= 2 && str.front() == '{' && str.back() == '}') {
    str.pop_back();
    str.erase(0, 1);
  }
  for (char &ch : str) {
    if (ch >= 'A' && ch <= 'F') {
      ch = char(ch - 'A' + 'a');
    }
  }
  return str;
}

// Converts a nullable WinRT `IReference<T>` into `std::optional<Out>` (casting `ref.Value()`
// to `Out` when `Out` is specified, for example widening `IReference<uint8_t>` or
// `IReference<int16_t>` to `std::optional<int32_t>`).
template <typename Out = void, typename T>
inline auto
to_optional(::winrt::Windows::Foundation::IReference<T> const &ref) {
  using result_type = std::conditional_t<std::is_void_v<Out>, T, Out>;
  if (!ref) return std::optional<result_type>{};
  return std::optional<result_type>{result_type(ref.Value())};
}

// Copies a synchronous `sb::borrowed_bytes` view into a newly allocated WinRT `Buffer`.
// Checks `UINT32_MAX` before narrowing `size_t` to `uint32_t` (WinRT `Buffer` capacities are
// 32-bit), sets `.Length(len)` explicitly (`Buffer(capacity)` leaves `Length() == 0` by
// default), and skips `std::copy_n` when `len == 0`.
inline ::winrt::Windows::Storage::Streams::Buffer
to_buffer(sb::borrowed_bytes bytes) {
  if (bytes.size() > UINT32_MAX) {
    throw std::length_error("Byte array larger than 4 GiB");
  }

  uint32_t len = uint32_t(bytes.size());
  ::winrt::Windows::Storage::Streams::Buffer buffer(len);
  buffer.Length(len);

  if (len > 0) {
    std::copy_n(bytes.data(), len, buffer.data());
  }

  return buffer;
}

// Copies a WinRT `IBuffer` into a fresh JS `Uint8Array`, treating a null `IBuffer` handle as an
// empty 0-byte `Uint8Array`.
inline js_typedarray_t<uint8_t>
to_bytes(js_env_t *env, ::winrt::Windows::Storage::Streams::IBuffer const &buffer) {
  return sb::env_t{env}.bytes(buffer ? buffer.data() : nullptr, buffer ? buffer.Length() : 0);
}

// Like `to_bytes`, except a null `IBuffer` becomes JS `null` rather than an empty `Uint8Array`
// — for WinRT properties where an unset buffer (`nullptr`) is distinct from a 0-byte buffer.
inline js_handle_t
to_bytes_or_null(js_env_t *env, ::winrt::Windows::Storage::Streams::IBuffer const &buffer) {
  sb::env_t js{env};
  if (!buffer) return js_handle_t(static_cast<js_value_t *>(js.null()));
  return to_bytes(env, buffer);
}

// Returns the COM identity of a WinRT object: its canonical `IUnknown` pointer address, which
// COM guarantees is equal for any two references to the same underlying object regardless of
// interface or projection. Lets JS deduplicate wrappers returned by separate lookup or
// collection calls without a C++ registry; comparable only while at least one reference is alive.
template <typename Handle>
  requires is_winrt_handle_v<Handle>
inline uint64_t
identity(Handle const &handle) {
  return uint64_t(reinterpret_cast<uintptr_t>(::winrt::get_abi(handle.template as<::winrt::Windows::Foundation::IUnknown>())));
}

// Snapshots a WinRT `IBuffer` into a `std::vector<uint8_t>` (safe to call off the JS thread).
inline std::vector<uint8_t>
to_vector(::winrt::Windows::Storage::Streams::IBuffer const &buffer) {
  uint32_t len = buffer ? buffer.Length() : 0;
  std::vector<uint8_t> out(len);

  if (len > 0) {
    std::copy_n(buffer.data(), len, out.data());
  }

  return out;
}

// Snapshots a WinRT `IBuffer` into an `sb::owned_bytes` value safe to carry across threads
// inside an `sb::channel` event payload.
inline sb::owned_bytes
to_owned_bytes(::winrt::Windows::Storage::Streams::IBuffer const &buffer) {
  return sb::owned_bytes(to_vector(buffer));
}

// Converts a WinRT `DateTime` (100-nanosecond ticks since 1601-01-01 Coordinated Universal Time
// (UTC)) into Unix-epoch milliseconds as a fast-path `double` matching `Date.now()`.
// (`libjstl` `d38e6bb`'s `<jstl/std.h>` also specializes
// `js_type_info_t<std::chrono::time_point<std::chrono::system_clock, D>>` when a JS `Date`
// object is wanted instead of a numeric timestamp.)
inline double
to_timestamp_ms(::winrt::Windows::Foundation::DateTime const &time) {
  return double(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      ::winrt::clock::to_sys(time).time_since_epoch()
    )
      .count()
  );
}

// Maps `source` elements through `fn` into a contiguous `std::vector` and replaces the contents
// of a mutable WinRT `IVector<T>` (`target`) in a single COM Application Binary Interface (ABI)
// call (`ReplaceAll`), avoiding `N` separate `.Append()` calls and leaving `target` untouched
// if `fn` throws.
template <typename IVec, typename Range, typename Fn>
inline void
replace_all(IVec &&target, Range const &source, Fn &&fn) {
  auto items = sb::map_to_vector(source, std::forward<Fn>(fn));
  target.ReplaceAll(items);
}

// -----------------------------------------------------------------------------
// Synchronous WinRT call & event forwarding wrappers (`call`, `construct`,
// `init_closable`, `getter`, `setter`, `method`, `subscribe`, `event`)
// Delegate to `sb::*` (`simplybare/call.h`) parameterized by `sb::winrt::exception_policy`.
// -----------------------------------------------------------------------------

// Wrapper-free synchronous WinRT call boundary (for static factories/constructors).
template <typename Fn>
inline auto
call(js_env_t *env, Fn &&fn)
  -> sb::detail::call_return_t<decltype(std::forward<Fn>(fn)())> {
  return sb::call<exception_policy>(env, std::forward<Fn>(fn));
}

// Wrapper-bound synchronous WinRT call boundary.
template <typename Wrapper, typename Fn>
inline auto
call(js_env_t *env, Wrapper *self, Fn &&fn)
  -> sb::detail::call_return_t<
    decltype(sb::detail::invoke_with_handle(env, self, std::forward<Fn>(fn)))> {
  return sb::call<exception_policy>(env, self, std::forward<Fn>(fn));
}

// Ready-to-export zero-argument constructor (`&sb::winrt::construct<Box>`) for default-activatable
// WinRT value wrappers (such as `DataWriter` or `Geolocator`).
template <typename Box>
inline js_external_t<Box>
construct(js_env_t *env, js_receiver_t recv) {
  return sb::construct<Box, exception_policy>(env, recv);
}

// Exception-safe factory for `sb::closable` wrappers that perform fallible post-construction
// setup (such as attaching event channels) before returning the JS external.
template <typename Derived, typename MakeHandleFn, typename InitFn>
inline js_external_t<Derived>
init_closable(js_env_t *env, MakeHandleFn &&make_handle, InitFn &&init) {
  return sb::init_closable<Derived, exception_policy>(
    env, std::forward<MakeHandleFn>(make_handle), std::forward<InitFn>(init)
  );
}

// Generates a real C++ function pointer `R (*)(js_env_t *, js_receiver_t, Wrapper *)`
// with `sb::winrt::exception_policy`.
template <typename Wrapper, auto Accessor>
inline auto
getter(js_env_t *env, js_receiver_t recv, Wrapper *self)
  -> sb::detail::call_return_t<decltype(sb::detail::invoke_with_handle(env, self, Accessor))> {
  return sb::getter<Wrapper, Accessor, exception_policy>(env, recv, self);
}

// Generates a real C++ function pointer `void (*)(js_env_t *, js_receiver_t, Wrapper *, Arg)`
// with `sb::winrt::exception_policy`.
template <typename Wrapper, typename Arg, auto Mutator>
inline void
setter(js_env_t *env, js_receiver_t recv, Wrapper *self, Arg value) {
  sb::setter<Wrapper, Arg, Mutator, exception_policy>(env, recv, self, std::move(value));
}

// Generates a real C++ function pointer `R (*)(js_env_t *, js_receiver_t, Wrapper *, Args...)`
// with `sb::winrt::exception_policy`.
template <typename Wrapper, auto Fn, typename... Args>
inline auto
method(js_env_t *env, js_receiver_t recv, Wrapper *self, Args... args)
  -> sb::detail::call_return_t<
    decltype(sb::detail::invoke_with_handle(env, self, Fn, std::declval<Args>()...))> {
  return sb::method_with_policy<exception_policy, Wrapper, Fn, Args...>(
    env, recv, self, std::move(args)...
  );
}

// Subscribes `channel` on `self` with WinRT closed-handle and `exception_policy` guards.
template <typename Wrapper, typename Channel, typename Listener, typename AttachFn>
inline void
subscribe(
  js_env_t *env,
  Wrapper *self,
  Channel &channel,
  js_object_t const &receiver,
  Listener const &listener,
  AttachFn &&attach
) {
  sb::subscribe<exception_policy>(
    env, self, channel, receiver, listener, std::forward<AttachFn>(attach)
  );
}

// Overload of `sb::winrt::subscribe` accepting a stateless JS-thread `on_deliver` hook.
template <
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
  sb::subscribe<exception_policy>(
    env,
    self,
    channel,
    receiver,
    listener,
    std::forward<AttachFn>(attach),
    std::forward<OnDeliver>(on_deliver)
  );
}

// Ready-to-export lazy event subscription function pointer (`&sb::winrt::event<&W::ch, Attach>`)
// paired symmetrically with `sb::unsubscribe<&W::ch>`.
template <auto ChannelMember, auto Attach>
inline void
event(
  js_env_t *env,
  js_receiver_t recv,
  typename sb::detail::member_pointer_traits<ChannelMember>::class_type *self,
  js_object_t receiver,
  typename sb::detail::member_pointer_traits<ChannelMember>::member_type::listener_type listener
) {
  sb::event<ChannelMember, Attach, exception_policy>(
    env, recv, self, std::move(receiver), std::move(listener)
  );
}

// -----------------------------------------------------------------------------
// WinRT `IAsyncOperation<T>` bridge (`sb::winrt::async<ToJs>`)
// -----------------------------------------------------------------------------

namespace detail {

// `noexcept` cancellation hook wired into `sb::async_context` for `IAsyncOperation<T>`:
// Calls `op.Cancel()` on Bare environment teardown, swallowing any `hresult_error` if the
// operation had already completed or closed concurrently.
template <typename Op>
inline void
cancel_winrt_op(Op &op) noexcept {
  try {
    if (op) op.Cancel();
  } catch (::winrt::hresult_error const &) {
  }
}

// Allows `sb::winrt::async` starter lambdas on wrapper methods to take either `(handle)` or `()`.
template <typename Handle, typename StartFn>
inline decltype(auto)
invoke_start(Handle &handle, StartFn &&start) {
  if constexpr (std::invocable<StartFn, Handle &>) {
    return std::forward<StartFn>(start)(handle);
  } else {
    static_assert(std::invocable<StartFn>, "StartFn must accept (handle) or ()");
    return std::forward<StartFn>(start)();
  }
}

// Invoked inside WinRT's `IAsyncOperation<T>::Completed` callback (typically on a Windows
// multithreaded apartment (MTA) worker thread): posts `op.GetResults()` on `Completed`, and on
// `Canceled` / `Error` the message of `hresult_canceled` (`0x800704C7` / `E_ABORT`) or
// `hresult_error(op.ErrorCode())`. Both are made inside `complete_*_with`'s guard: an
// `hresult_error` from `GetResults()` reaches JS formatted by `format_current_exception`, and
// nothing throws out of the callback.
template <typename T, typename Op, typename Ctx>
inline void
complete_winrt_op(Ctx *req, Op const &op, ::winrt::Windows::Foundation::AsyncStatus status) noexcept {
  if (status == ::winrt::Windows::Foundation::AsyncStatus::Completed) {
    req->complete_with([&]() -> T { return op.GetResults(); });
    return;
  }
  req->complete_error_with([&]() -> std::string {
    if (status == ::winrt::Windows::Foundation::AsyncStatus::Canceled) {
      return error_message(::winrt::hresult_canceled());
    }
    return error_message(::winrt::hresult_error(op.ErrorCode()));
  });
}

// Launches a WinRT `IAsyncOperation<T>` and wires its thread-safe function (TSFN) and
// deferred-teardown lifecycle:
//   1. Calls `make_op()` synchronously on the JS thread before creating the TSFN; if `make_op()`
//      throws `::winrt::hresult_error`, translates it via `sb::fail<void>` (while any other
//      exception unwinds `req_guard` via Resource Acquisition Is Initialization (RAII) and
//      reaches `libjstl`) without leaking a TSFN.
//   2. Creates the one-shot TSFN via `libjstl`'s typed `js_create_threadsafe_function`; on
//      failure, cancels `operation` and unwinds via `req_guard`.
//   3. Releases `req_guard` (`req` is now owned by `ctx_t::on_finalize`) and registers
//      `ctx_t::on_teardown` (cancelling and releasing the TSFN if registration fails).
//   4. Attaches `.Completed(...)` last — only after `tsfn` and `teardown` are initialized —
//      because WinRT invokes `.Completed(...)` synchronously before it returns when the
//      `IAsyncOperation<T>` has already completed.
template <auto ToJs, typename Op, typename MakeOp, typename AttachCompleted>
inline void
run_async(
  js_env_t *env,
  sb::async_callback_t callback,
  MakeOp &&make_op,
  AttachCompleted &&attach_completed
) {
  using T = std::decay_t<decltype(std::declval<Op>().GetResults())>;
  using ctx_t = sb::async_context<
    T,
    Op,
    ToJs,
    cancel_winrt_op<Op>,
    format_current_exception>;

  auto req_guard = std::make_unique<ctx_t>();

  try {
    req_guard->operation = std::forward<MakeOp>(make_op)();
  } catch (::winrt::hresult_error const &error) {
    sb::fail<void>(env, error_message(error));
    return;
  }

  int err = js_create_threadsafe_function<
    ctx_t::on_result,
    ctx_t::on_finalize,
    ctx_t,
    typename ctx_t::outcome>(env, callback, 0, 1, req_guard.get(), req_guard->tsfn);
  if (err < 0) {
    cancel_winrt_op(req_guard->operation);
    throw js_pending_exception;
  }

  auto *req = req_guard.release();

  err = js_add_teardown_callback<ctx_t::on_teardown>(env, req, req->teardown);
  if (err < 0) {
    req->teardown = nullptr;
    req->exiting = true;
    cancel_winrt_op(req->operation);
    sb::detail::check_invariant(js_release_threadsafe_function(req->tsfn));
    throw js_pending_exception;
  }

  try {
    std::forward<AttachCompleted>(attach_completed)(req);
  } catch (::winrt::hresult_error const &error) {
    sb::detail::check_invariant(js_release_threadsafe_function(req->tsfn));
    sb::fail<void>(env, error_message(error));
  } catch (...) {
    sb::detail::check_invariant(js_release_threadsafe_function(req->tsfn));
    throw;
  }
}

} // namespace detail

// Static or factory overload of `sb::winrt::async<ToJs>` (no `Wrapper *self`, for example
// `StorageFile::GetFileFromPathAsync(...)` or `Geolocator::RequestAccessAsync()`).
// Defaults `ToJs` to `sb::to_js`, which dispatches to `sb::converter<T>::to_js` when `T`
// (`Op::GetResults()`) specializes `sb::converter<T>`.
template <auto ToJs = sb::to_js, typename StartFn>
inline void
async(js_env_t *env, sb::async_callback_t callback, StartFn &&start) {
  using Op = std::decay_t<std::invoke_result_t<StartFn>>;
  using T = std::decay_t<decltype(std::declval<Op>().GetResults())>;
  detail::run_async<ToJs, Op>(
    env,
    callback,
    [&] { return std::forward<StartFn>(start)(); },
    [](auto *req) {
      req->operation.Completed(
        [req](Op const &op, ::winrt::Windows::Foundation::AsyncStatus status) {
          detail::complete_winrt_op<T>(req, op, status);
        }
      );
    }
  );
}

// Instance overload of `sb::winrt::async<ToJs>` bound to `Wrapper *self`:
//   1. Checks `throw_if_closed(env)` up front when `Wrapper::should_throw_when_closed()` is true.
//   2. Copies `auto handle = self->handle` (incrementing the COM reference count) and captures
//      `handle` by value inside `.Completed(...)` so the underlying WinRT object stays alive
//      until the OS operation finishes even if GC collects the JS wrapper beforehand.
template <auto ToJs = sb::to_js, typename Wrapper, typename StartFn>
inline void
async(js_env_t *env, Wrapper *self, sb::async_callback_t callback, StartFn &&start) {
  if constexpr (Wrapper::is_closable_resource) {
    if constexpr (Wrapper::should_throw_when_closed()) {
      if (self->throw_if_closed(env)) return;
    }
  }

  using handle_t = typename Wrapper::handle_type;
  using Op = std::decay_t<
    decltype(detail::invoke_start(std::declval<handle_t &>(), std::forward<StartFn>(start)))>;
  using T = std::decay_t<decltype(std::declval<Op>().GetResults())>;

  auto handle = self->handle;
  detail::run_async<ToJs, Op>(
    env,
    callback,
    [&] { return detail::invoke_start(handle, std::forward<StartFn>(start)); },
    [handle](auto *req) {
      req->operation.Completed(
        [req, handle](Op const &op, ::winrt::Windows::Foundation::AsyncStatus status) {
          detail::complete_winrt_op<T>(req, op, status);
        }
      );
    }
  );
}

} // namespace sb::winrt

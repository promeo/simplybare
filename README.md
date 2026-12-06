# SimplyBare

SimplyBare (`namespace sb`) is a C++20 header-only library for writing [Bare](https://github.com/holepunchto/bare) native addons on top of [`libjs`](https://github.com/holepunchto/libjs) and [`libjstl`](https://github.com/holepunchto/libjstl).

It serves as an open-source playground for addon-level C++ primitives — resource lifecycle management, cross-thread event channels, cancellable async operations, pending-request tables, and declarative value conversion — so techniques that prove useful in real addons can be evaluated for upstream adoption in `libjstl`.

**Technique pages:** [promeo.github.io/simplybare](https://promeo.github.io/simplybare/) show what SimplyBare changes on real code: the public addon [`bare-tty`](https://github.com/holepunchto/bare-tty), whose native binding is rewritten in [`samples/bare-tty`](samples/bare-tty) while its JavaScript and its tests stay exactly as they are, before and after, side by side.

## What SimplyBare Is — and What It Isn't

**What it is:**

- A set of composable, single-owner C++20 building blocks in `include/simplybare/` that sit directly on `libjs` and `libjstl`.
- A collection of compile-time and runtime guardrails for common native-addon bugs: garbage collection (GC) finalizers racing with thread-safe function (TSFN) teardown, operating system (OS) callbacks outliving closed handles, borrowed byte views crossing threads, accidental loss of V8 fast-call Application Programming Interface (API) signature compatibility, and raced claims on cross-thread requests.

**What it isn't:**

- **Not a replacement for `libjs` or `libjstl`.** SimplyBare uses `libjstl`'s typed handle hierarchy (`js_object_t`, `js_external_t<T>`, `js_typedarray_t<T>`, `js_function_t<R, A...>`) and `js_type_info_t<T>` marshalling directly rather than wrapping them in an alternate handle layer.
- **Not freestanding or exception-free.** Unlike newer `<jstl.h>` (`libjstl` `d38e6bb`), which supports `-fno-exceptions -fno-rtti` and targets without a C++ standard library, SimplyBare (like pinned `libjstl` `27cb687`) requires C++ exceptions and the C++20 standard library.
- **Not a C++ class-binding framework.** JavaScript (JS) classes, `Promise` wrappers, and `EventEmitter` subclasses stay in plain JavaScript (`index.js`). Initializers return a boxed `js_external_t<W>` (`js_object`), while flat C++ instance callbacks receive an unboxed `W *` (`js_external`) parameter compatible with V8's fast-call path.

## Requirements

- **C++ standard:** C++20 (`CXX_STANDARD 20`) with C++ exceptions enabled.
- **Build and runtime tools (for addons and `example/`):** CMake 4.0+, Node.js/npm (for `cmake-bare` and `cmake-fetch`), [`bare`](https://github.com/holepunchto/bare), and [`bare-make`](https://github.com/holepunchto/bare-make).
- **Compilers:**
  - Clang (verified end-to-end on Windows with Bare 1.37.1 using the Clang toolchain `bare-make` provides; also targets Clang and AppleClang on Linux and macOS)
  - GNU Compiler Collection (GCC) (Linux, `-std=c++20`; C++20 compilation verified with GCC 13/14 using `simplybare/detail/libjstl_compat.h` for GCC Bug 83258)
  - Microsoft Visual C++ (MSVC) (Windows, `/std:c++20` with `/EHsc`)
- **`libjstl` commit:** Built and tested against `holepunchto/libjstl` at commit **`27cb687`**.
  - At `27cb687`, `<jstl.h>` is a single header that includes C++ standard-library specializations (`std::string`, `std::vector`, `std::optional`, `std::span`, `std::shared_ptr`, `std::unique_ptr`, etc.) and requires C++ exceptions.
  - Since `27cb687`, `libjstl` (`d38e6bb`) split standard-library specializations out of `<jstl.h>` into `<jstl/std.h>` and refactored the internal callback/marshalling helpers that `simplybare/detail/libjstl_compat.h` calls on GCC (`js_unmarshall_typed_value`, `js_marshall_typed_value`, `js_unmarshall_untyped_value`, `js_marshall_untyped_value`, `js_throw_typed_exception`, `js_throw_exception`, `js_argument_info_t`). Moving `include/simplybare/` to `d38e6bb` requires including `<jstl/std.h>` where standard-library marshalling is used and updating `detail/libjstl_compat.h` (or addressing GCC Bug 83258 upstream in `libjstl`).

## Using SimplyBare in an Addon

Fetch `libjstl` with [`cmake-fetch`](https://github.com/holepunchto/cmake-fetch), add SimplyBare's `include/` directory, enable C++20, and link `jstl`:

```cmake
cmake_minimum_required(VERSION 4.0)

find_package(cmake-bare REQUIRED PATHS node_modules/cmake-bare)
find_package(cmake-fetch REQUIRED PATHS node_modules/cmake-fetch)

project(my_addon C CXX)

fetch_package("github:holepunchto/libjstl#27cb687")

add_bare_module(my_addon)

target_sources(
  ${my_addon}
  PRIVATE
    binding.cc
)

target_include_directories(
  ${my_addon}
  PRIVATE
    path/to/simplybare/include
)

set_target_properties(
  ${my_addon}
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_link_libraries(
  ${my_addon}
  PRIVATE
    jstl
)
```

In `binding.cc`, include `<bare.h>` and `<simplybare/simplybare.h>` (when `<bare.h>` is included first, `simplybare/export.h` forward-declares Bare's module entry points with `BARE_MODULE_EXPORT` and `SB_LIFETIMEBOUND`):

```cpp
#include <bare.h>
#include <simplybare/simplybare.h>
```

Platform-specific adapters live in separate opt-in headers (such as `<simplybare/winrt.h>` for Windows Runtime (WinRT) via C++/WinRT on Windows) so cross-platform addons have no platform header dependencies.

## Walkthrough of `example/`

`example/` is a small, platform-neutral Bare addon (`Processor`) that digests `Uint8Array` frames on a background `std::thread`, streams per-frame digests back to JavaScript over an event channel, and settles asynchronous `flush()` barriers.

### Building and Testing

Ensure CMake 4.0+, Node.js/npm, `bare`, and `bare-make` are installed (`npm i -g bare bare-make`), then run:

```console
cd example
npm install
bare-make generate
bare-make build
bare-make install
npm test
```

### How the Pieces Fit Together

1. **Declarative records, `sb::nullable<T>`, and narrow-type widening (`binding.cc`):**
   `digest_mode` (`enum class : uint8_t`) and `processor_options` (`digest_mode mode`, `uint16_t seed`, `sb::nullable<std::string> label`) are converted between C++ and JS through `sb::converter<processor_options>` and opted into `libjstl` parameter/return marshalling with:
   ```cpp
   template <>
   struct js_type_info_t<processor_options> : sb::record_type_info<processor_options> {};
   ```
   `sb::nullable<T>` accepts both `null` and `undefined` from JS and writes empty values as `null` across supported inner types (`mode`, `seed`, `label`). Each option's JS type is checked before anything converts it (with `NDEBUG` the pinned `libjstl` converts without checking, and `libjs`'s getters require the right type): a non-object options value or a wrong option type records a `TypeError` via `js_throw_type_error`, and an out-of-range `mode` or `seed` (checked as a number, before `mode` narrows to its 8-bit enum) a `RangeError` via `js_throw_range_error`; each option is looked up once, so the value checked is the value converted. Both errors are followed by `throw js_pending_exception` (asserted in `test.js` with `brittle`'s `t.exception.all()`, as `t.exception()` re-throws native `RangeError` and `TypeError` instances).
2. **Closable resource wrapper (`processor_wrap`):**
   `processor_handle` wraps `std::shared_ptr<native_processor>` so background work never holds a raw pointer to the GC-managed JS wrapper. `sb::handle_traits<processor_handle>` sets `has_close_action = true` and `invalidates_on_close = true`, so `processor_wrap : sb::closable<processor_wrap, processor_handle>` defines `name = "Processor"` and elects `on_gc = sb::close_on_gc` (one of the two explicit policies allowed when a close action exists). Calling `destroy()` detaches `on_frame` first, then stops and joins the worker thread, and rejects later calls with `Error("Processor is destroyed")`.
3. **Cross-thread event channel (`on_frame`):**
   `frame_event` declares all of its fields in `using payload_members = std::tuple<uint32_t, uint32_t, sb::owned_bytes>;` so `sb::thread_safe_payload` recursively checks those declared types (`sb::owned_bytes` rather than `std::span`). In `index.js`, `Processor` extends `bare-events` and hooks `_newListener` / `_removeListener` to `sb::event<&processor_wrap::on_frame, attach_on_frame>` and `sb::unsubscribe<&processor_wrap::on_frame>`, keeping Bare's event loop alive (`sb::keep_loop_alive`) only while JS has a `'frame'` listener attached.
4. **Synchronous call boundaries and V8 fast-call signature checking:**
   `processor_init` uses the `sb::init_closable` factory helper to return a boxed `js_external_t<processor_wrap>`, while `sb::getter`, `sb::method`, `processor_wrap::destroy`, and `sb::unsubscribe` generate receiver-first C++ function pointers taking unboxed `processor_wrap *`. `verify_fast_exports()` calls `sb::assert_fast_api<...>()` at compile time to check that `processed`, `mode`, `destroy`, and `unsubscribeFrame` match `libjs`'s V8 fast-call registration rules.
5. **Cancellable async barrier (`processor_flush`):**
   `flush_context_t` (`sb::async_context<flush_summary, flush_op_ptr, sb::to_js, cancel_flush>`) pairs a one-shot TSFN with a Bare deferred-teardown hook (`js_add_teardown_callback`), releasing `tsfn` immediately if queue insertion throws and using an atomic `flush_barrier` once enqueued so whichever path claims it first — worker completion, `processor.destroy()`, or Bare environment teardown (`cancel_flush`, which suppresses the JS callback while letting `on_finalize` finish teardown) — calls `complete_*` once.

---

## Samples

### `samples/bare-tty` — A Public Addon Rewritten

[`bare-tty`](https://github.com/holepunchto/bare-tty) (at commit `5bffc63`, Apache-2.0) is a small Bare addon for terminal streams on libuv. `samples/bare-tty` keeps its `index.js`, `lib/`, `index.d.ts`, `test.js`, `LICENSE` and `NOTICE` byte for byte, and replaces its 569-line `binding.c` with a 199-line `binding.cc` written with SimplyBare (`sb::closable` with an asynchronous close, `sb::loop_callback`, `sb::loop_ref`, `simplybare/uv.h`). Its own test suite passes unchanged with identical results to the original binding (17/17) on Linux and in a Windows console. Build and test it like the example:

```sh
cd samples/bare-tty
npm install
bare-make generate && bare-make build && bare-make install
npm test
```

## Headers and Techniques

### `simplybare/simplybare.h` — Platform-Neutral Umbrella Header

- **Problem:** Addons need a single include that pulls in all core primitives in dependency order without dragging in OS-specific software development kit (SDK) headers.
- **Technique:** Includes the eleven platform-neutral headers in strict layer order while keeping platform layers (`simplybare/uv.h`, `simplybare/winrt.h`) opt-in.
- **In `libjstl` (`d38e6bb`):** `libjstl` `d38e6bb` splits freestanding `<jstl.h>` from standard-library `<jstl/std.h>` (at pinned `27cb687`, `<jstl.h>` includes both).

### `simplybare/detail/scope.h` — Error Checks, `sb::fail<R>`, Resource Acquisition Is Initialization (RAII) Scopes, and Return Widening

- **Problem:**
  1. `libjs` reports errors via negative status codes while leaving a JS exception pending on `js_env_t *`; under `-DNDEBUG`, plain `assert(err == 0)` compiles out on lifecycle paths.
  2. Failing inside a C++ callback needs to work both for handle-returning functions (where post-call marshalling would fail if run with a pending exception) and for `void`/scalar functions.
  3. Raw TSFN callbacks run outside `libjstl`'s function wrappers and must manage their own `js_handle_scope_t *`.
  4. Native APIs routinely return `uint8_t`, `uint16_t`, `int8_t`, `int16_t`, and `<= 32`-bit C++ `enum`s that `libjstl` does not specialize `js_type_info_t` for.
- **Technique:**
  - Splits status checks into `detail::check_js(err)` (throws lightweight `js_pending_exception` to unwind out of JS-thread value builders without allocating a wrapper) and `detail::check_invariant(err)` (`assert(err == 0)` plus `if (err < 0) std::abort()` so release builds still catch broken invariants).
  - `sb::fail<R>(env, message, code)` records the JS error via `js_throw_error`, then throws `js_pending_exception` when `R` marshals as a `js_value_t *` handle (`is_handle_return_v<R>`) and returns `R{}` (or `void`) for unboxed scalar/pointer/`void` returns (avoiding stack unwinding and working in `noexcept` functions).
  - `detail::scoped_handle_scope` wraps `js_open_handle_scope` / `js_close_handle_scope` in a non-copyable RAII guard, annotated with `SB_LIFETIMEBOUND` (`[[clang::lifetimebound]]` on Clang, `[[msvc::lifetimebound]]` on MSVC).
  - `detail::normalize_return` widens 8/16-bit integers and `<= 32`-bit enums to `int32_t` or `uint32_t` preserving signedness, while leaving 64-bit integers and 64-bit enums explicit because JS `Number` is exact only up to `2^53 - 1`.
- **In `libjstl` (`d38e6bb`):**
  - `js_scope_t` and `js_escapable_scope_t` (`jstl.h:376-435`) now provide RAII handle scopes (`assert(err == 0)` on open/close, vs `scoped_handle_scope`'s release-active `check_invariant`; absent at `27cb687`).
  - `js__try` (`jstl.h:2955`) wraps both typed and untyped non-`noexcept` callbacks, catching C++ exceptions and `js_pending_exception_t` (at `27cb687`, callback `try/catch` is inline).
  - `js_check_exception(env)` clears a pending JS exception and either rethrows a saved native C++ exception or throws a `js_exception_t` holding a persistent reference, whereas `check_js` keeps the exception pending on `env`.
  - `libjstl` still has no `js_type_info_t` specializations for 8/16-bit integers or C++ enums.

### `simplybare/detail/libjstl_compat.h` — GCC Bug 83258 Function-Registration Shim

- **Problem:** `libjstl`'s `js_function_info_t<fn>` (and its typed/untyped callback templates) partially specializes on function-pointer non-type template parameter (NTTP) shapes (`R fn(A...)`, `R fn(js_env_t *, A...)`, `R fn(js_env_t *, js_data_t<T>, A...)`, the last only in `libjstl` `d38e6bb`). Due to GCC Bug 83258, GCC fails partial ordering between `R fn(A...)` and `R fn(js_env_t *, A...)` and rejects `js_set_property<Fn>` as ambiguous.
- **Technique:** Parameterizes `gcc_function_registrar<auto Fn, typename FnType = decltype(Fn)>` on a deduced type parameter `FnType` and partially specializes on `(js_env_t *, A...) -> R` and `(A...) -> R` (both throwing and `noexcept`), including `Options.scoped` and `Options.statistics`: the set `libjstl` `27cb687` registers on Clang and MSVC, with the same check that a handle type reports a handle signature, and the same debug-build assertion that JS passed exactly the declared number of arguments (with `NDEBUG`, missing arguments read as `undefined`). Raw `js_function_cb` callbacks are created with `libjs`'s `js_create_function` on every compiler; data-bound `js_data_t<T>` registration exists only in `libjstl` `d38e6bb`. Partial ordering then happens on a type parameter rather than a dependent NTTP signature, sidestepping GCC Bug 83258 while Clang and MSVC call `libjstl`'s `js_set_property<Fn, Options>` directly.
- **In `libjstl` (`d38e6bb`):** `jstl.h` still triggers GCC Bug 83258 on GCC because `js_function_info_t` still partially specializes directly on NTTP function types without a deduced `decltype(fn)` parameter. Adding a defaulted `typename = decltype(fn)` parameter to `libjstl`'s callback/info templates would eliminate the need for a separate GCC shim.

### `simplybare/policy.h` — Type-Encoded Lifecycle, Queue, and Cross-Thread Payload Policies

- **Problem:** Boolean parameters for GC cleanup, loop keep-alive, and TSFN queue bounds are easy to invert or combine nonsensically (such as non-blocking mode on an unbounded `libjs` TSFN queue, which never fills and therefore never drops). Likewise, passing a `std::span`, `std::string_view`, or apartment-affine OS handle across threads causes use-after-free bugs that type marshalling alone does not catch.
- **Technique:**
  - Replaces booleans with self-documenting enums and structural NTTPs: `sb::gc_policy` (`close_on_gc`, `release_only_on_gc`), `sb::loop_policy` (`keep_loop_alive`, `manual_loop_ref`), and `sb::queue_policy` (`unbounded_blocking`, `bounded_blocking<N>`, `bounded_drop_newest<N>`), where `queue_policy::is_valid()` rejects `capacity == 0` with `call_mode::nonblocking` and `requires (N > 0)` rejects zero-capacity bounded queues at compile time.
  - Separates `sb::borrowed_bytes` (`std::span<const uint8_t>`) from `sb::owned_bytes` (heap-owned byte buffer with deleted rvalue `.data() const &&` and `operator borrowed_bytes() const &&` so `sb::borrowed_bytes{make_bytes()}` cannot dangle).
  - Defines the `sb::thread_safe_payload<T>` concept and `sb::payload_traits<T>` (`using payload_members = std::tuple<...>;`), recursively checking the types declared in `payload_members` / `payload_traits<T>` (listing every field and base-class subobject completely and accurately is the addon author's obligation, as C++20 cannot reflect struct members) and consulting an open variable template `sb::is_platform_thread_unsafe_v<T>` so platform headers can ban raw OS handles without coupling `policy.h` to OS SDKs.
- **In `libjstl` (`d38e6bb`):** `<jstl/std.h>` (`<jstl.h>` at `27cb687`) marshals `std::span<const uint8_t>` (marshal-only copy into `Uint8Array`) and `std::span<uint8_t>` (marshal plus borrowed view unmarshal), and `<jstl.h>` provides zero-copy `ArrayBuffer` / `TypedArray` spans (`js_arraybuffer_span_of_t`, `js_typedarray_span_of_t`). `libjstl` has no owned cross-thread byte wrapper, payload thread-safety concept, or TSFN queue-policy types.

### `simplybare/value.h` — Value Builder, `sb::nullable<T>`, and Declarative Record Conversion

- **Problem:**
  1. Constructing JS objects with `libjstl` requires manual `int err` checks on every call, casts for narrow integers/enums, and bespoke `js_type_info_t<T>` boilerplate (`marshall` / `unmarshall` with status codes and `js_value_t *&`) for every C++ struct.
  2. Addon APIs frequently distinguish `T | null` across scalars, strings, records, and externals alike, whereas unmarshalling `uint64_t` / `int64_t` is ambiguous between JS `Number` (exact up to `2^53 - 1`) and `BigInt`.
  3. Specializing `js_type_info_t<T>` *after* `T` was already converted in the same translation unit silently gives `T` two different conversion paths or violates one-definition-rule assumptions.
- **Technique:**
  - `sb::env_t` and `sb::prop(name, val)` wrap `js_env_t *` with checked `object(...)`, `get<T>(...)`, `set(...)`, `bytes(...)` (guarding `len == 0` before `std::copy_n`), `error(...)`, and `null()`.
  - `sb::nullable<T>` models `T | null` for any wrap-eligible `T` whose non-empty value is supported by `sb::to_js` (for marshalling) and/or `sb::from_js<T>` (for unmarshalling): marshals `std::nullopt` as JS `null`, unmarshals both `null` and `undefined` as `std::nullopt`, and routes non-empty values through `sb::to_js` / `sb::from_js<T>`.
  - `sb::converter<T>` lets an addon write `to_js(sb::env_t, T const &)` and/or `from_js(sb::env_t, js_object_t const &)` once, and `struct js_type_info_t<T> : sb::record_type_info<T> {};` bridges that converter into `libjstl`'s marshalling system while refusing primitives, pointers, and resource wrappers that would otherwise lose their V8 fast-call `signature`.
  - Compile-time state probes (`js_type_info_declared_late<T>()` and `has_two_js_forms<T>()`) diagnose out-of-order specializations and conflicting hand-written `js_type_info_t<T>` definitions. `sb::from_js<T>` also statically rejects `uint64_t` / `int64_t` (requiring explicit `double` vs `js_biguint64_t` / `js_bigint64_t`, including inside `sb::nullable<uint64_t>`), `std::optional<T>` (requiring `sb::nullable<T>`), and raw string/byte pointers (`char *`, `uint8_t *`, `utf16_t *`, which allocate an unowned `new[]` buffer for mutable string pointers at `27cb687` and have no `unmarshall` in `d38e6bb`).
  - `sb::map_to_vector(range, fn)` and open `sb::range_traits<Range>` call `reserve(size(range))` to request capacity up front whenever `sb::range_traits<...>::has_size` is true.
- **In `libjstl` (`d38e6bb`):**
  - `<jstl/std.h>`'s `js_type_info_t<std::optional<T>>` (`std.h:466-514`) now marshals `std::nullopt` as `null` and accepts both `null` and `undefined` when `(js_type_info_t<T>::signature & 0xff)` is `js_string`, `js_object`, or `js_function`, while still using `undefined` for booleans, numbers, `BigInt`s, symbols, and `T *` (`js_external`) (at `27cb687`, `std::optional<T>` uses `undefined` for all `T`).
  - `libjstl` `d38e6bb` adds `float` (`jstl.h:1014-1035`), marshal-only `std::string_view` / `std::u16string_view`, `std::pair`, `std::variant`, and `std::chrono::time_point` in `<jstl/std.h>` (alongside `js_create_object`, `js_create_error`, `js_create_typedarray`, and `int64_t` / `uint64_t` range checks against `js_max_safe_integer` = `2^53 - 1` when `options.checked` is active).

### `simplybare/resource.h` — Single-Owner Native Resource Wrappers (`sb::box`, `sb::closable`)

- **Problem:** Wrapping an OS or C++ resource in a JS external (`js_create_external`) introduces two lifetime hazards whenever background threads or TSFNs are involved:
  1. Closing the underlying OS handle *before* revoking native event callbacks lets a final callback fire against an invalidated handle.
  2. Deleting the C++ wrapper inside the JS external's GC finalizer causes a use-after-free if an embedded event channel's TSFN is still queued for asynchronous `finalize_cb` teardown on a later event-loop turn.
- **Technique:**
  - Splits wrappers into `sb::box<Handle, Traits>` (for value-like handles with no close action and no channels, rejecting closable handles at compile time) and `sb::closable<Derived, Handle, Traits>` (Curiously Recurring Template Pattern (CRTP) base inheriting from non-templated `sb::closable_base`).
  - `closable_base` maintains an intrusive singly-linked list of embedded `sb::channel` members (`channels_`, zero extra heap allocation) and a JS-thread reference count (`refs_`, starting at `1` for the JS external and incremented by `retain()` for each initialized channel TSFN).
  - `close()` is idempotent and enforces teardown order: `detach_channels()` revokes native callbacks and releases TSFNs *before* `on_close_handle()` closes `Handle`. `delete this` runs inside the final `release()` call (`--refs_ == 0`) at the end of whichever finalizer (`on_wrapper_finalize` or the last initialized channel's `on_finalize`) drops the last reference.
  - `sb::handle_traits<Handle>` separates `has_close_action` from `invalidates_on_close`, requires explicit `Traits` for arithmetic/enum/pointer handles (avoiding global sentinel collisions such as `-1` vs `0` for Unix file descriptor `0`), requires an explicit `on_gc = sb::close_on_gc` or `sb::release_only_on_gc` choice whenever `has_close_action()` is true, and defaults to `sb::release_only_on_gc` when there is no handle-level close action.
  - **Asynchronous close and environment teardown.** A resource whose handle closes later (a libuv handle: `uv_close` completes on a later loop turn) declares `void close_handle_async(sb::close_completion done) noexcept`, an optional `void on_closed() noexcept`, and `static constexpr sb::teardown_policy teardown = sb::close_on_teardown`. `close()` then takes a hold on the resource and starts the close; completing `done` (from the native close callback) runs `on_closed()` only if the resource reached JS and the environment isn't exiting, releases every `sb::loop_ref` / `sb::loop_callback` slot, finishes the deferred teardown, and drops the hold. `arm(env)`, called right after the native init succeeds, marks the handle live: a failure before it closes nothing, a failure after it closes the handle without calling JS. `sb::init_closable<Derived>(env, init)` builds such a resource in place, since a libuv handle must not move once initialized.
- **In `libjstl` (`d38e6bb`):** `<jstl/std.h>` (`<jstl.h>` at `27cb687`) marshals `std::unique_ptr<T>` and `std::shared_ptr<T>` as heap-backed externals (`signature = js_object`, with `unique_ptr` transferring ownership out on unmarshal), and `<jstl.h>` provides `js_create_external<finalize>` and `js_external_t<T>` (`T *` has `signature = js_external` for non-owning fast-call pointer parameters). `libjstl` has no closable state machine, channel-before-handle teardown ordering, or TSFN-coordinated deferred deletion.

### `simplybare/loop.h` — JS References Held While the Native Side Runs on the Loop (`sb::loop_ref`, `sb::loop_callback`)

- **Problem:** Native APIs that call back on the loop thread itself (libuv's read, write and close callbacks) must keep the JS object and its method alive while a callback can still come, call the method with the right `this` inside a handle scope, turn native statuses into JS values, stay silent once the environment is exiting or for an object whose construction failed, report a JS exception instead of leaving it pending, and release every reference when the resource has closed. Addons write these steps by hand in each callback.
- **Technique:**
  - `sb::loop_callback<Args...>` and `sb::loop_ref<T>` are data members of a `sb::closable` (constructed with `this`); they link into their owner, which releases them when its close completes, always before the deferred teardown is finished. The owner must declare `teardown = sb::close_on_teardown` (checked at compile time).
  - `loop_callback::function_type` is `js_function_t<void, js_receiver_t, ...>`, each argument mapped through `sb::to_js`, so the receiver is passed as `this` and arguments such as `sb::uv::status` need no hand-written marshalling. `call()` does nothing unless the owner may call JS (`closable_base::may_call_js()`: the resource reached JS and the environment isn't exiting); a JS exception from the function or from converting its arguments is reported as uncaught. `call_and_reset()` releases the references before a last call (`onclose`).
  - The references are strong: while a callback is bound to a JS object that holds the resource's external, the two keep each other alive until the resource closes, as a reading stream must. Calls must come from loop callbacks, never synchronously from inside an export.
- **In `libjstl` (`d38e6bb`):** `<jstl.h>` provides `js_persistent_t<T>`, typed `js_call_function` with a leading `js_receiver_t`, and `js_add_deferred_teardown_callback`; it has no owner-linked slots released on close, no exiting or adopted gate, and no reporting of argument-conversion failures.

### `simplybare/channel.h` — Cross-Thread Native-to-JS Event Channels (`sb::channel`)

- **Problem:** Delivering OS callbacks from background threads to a JS object method via raw `js_threadsafe_function_t` requires coordinating six concerns at once: avoiding GC reference cycles on the JS wrapper, keeping the wrapper alive while JS awaits an outcome settled through an event, managing producer TSFN counts when OS APIs copy callback functors, balancing loop `ref`/`unref` across lazy `newListener`/`removeListener` transitions, revoking multiple OS event tokens into one JS callback, and shutting down cleanly on `js_destroy_env`.
- **Technique:**
  - Holds the JS `receiver` in a weak `js_ref_t *` (`count = 0`) so an idle or `manual_loop_ref` channel never creates an immortal GC cycle (`wrapper -> channel -> strong receiver -> external -> wrapper`), while `channel.lease(env, hold)` (`sb::lease<&W::ch>`) toggles the receiver reference between `0` and `1` while JS awaits an event-driven outcome.
  - `sb::tsfn_claim` and `sb::channel_emitter<Payload, QueuePolicy>` call `js_acquire_threadsafe_function` once on construction, share that single producer claim across callback copies via `std::shared_ptr`, and call `js_release_threadsafe_function` once when the last copy is destroyed. If `js_call_threadsafe_function` returns `< 0` (full `bounded_drop_newest<N>` queue or closing TSFN), `channel_emitter` deletes the heap payload immediately on the producer thread.
  - `unsubscribe()` revokes the native callback and drops the loop hold while keeping `tsfn_` initialized for later `subscribe()` calls. `on_dispatch` discards queued items whenever the owner/channel is closed or no source is currently attached (`!any_attached()`); an in-flight off-thread callback holding a copied `channel_emitter` can still enqueue an item that dispatches if another `sb::sources<...>` source stays attached or JS re-subscribes before the queue drains.
  - Supports multi-source channels (`sb::sources<RevokerA, RevokerB>`), multi-argument listener dispatch (`std::tuple<...>` or `sb::args<Ts...>`), optional stateless JS-thread `on_deliver` hooks, and `js_deferred_teardown_t` registration that closes the owner on environment shutdown.
- **In `libjstl` (`d38e6bb`):** `<jstl.h>` provides typed `js_create_threadsafe_function<call, finalize, C, T>` overloads (`jstl.h:4842-4892`), `js_add_teardown_callback<fn>` / `js_finish_teardown_callback`, `js_scope_t`, and `js_call_function` (which performs a microtask checkpoint automatically when the JS stack is empty), plus strong `js_persistent_t<T>` references (`count >= 1`, without weak `count = 0` or `0 <-> 1` lease toggling).

### `simplybare/call.h` — Synchronous Call Boundaries and Fast-Call Signature Checking

- **Problem:** Exporting methods over `Wrapper *` externals requires boilerplate to place `js_receiver_t` in the first callback slot (required by `libjs` for V8 Fast C Calls), check `self->is_closed()` before touching `self->handle`, translate domain C++ exceptions without swallowing `js_exception_t` or breaking `libjstl`'s `std::invalid_argument` -> `TypeError` / `std::out_of_range` -> `RangeError` mapping, and detect when a signature change forces `libjs` onto the untyped callback path.
- **Technique:**
  - Provides export function-pointer templates (`sb::construct`, `sb::getter`, `sb::setter`, `sb::method`, and `sb::event`, producing `(js_env_t *, js_receiver_t, ...)` pointers for `exports.fn<...>`) alongside boundary and factory helpers called inside export bodies (`sb::call`, `sb::init_closable`, and `sb::subscribe`).
  - Checks `self->is_closed()` up front when `Wrapper::should_throw_when_closed()` is true, normalizes narrow/enum returns or invokes `sb::to_js` when needed, and catches only `ExceptionPolicy::exception_type` (`default_exception_policy` catches nothing, letting `libjstl` preserve error classes and `js_exception_t` identity).
  - `sb::is_fast_api_callable` / `sb::assert_fast_api<Fns...>()` check compile-time signature compatibility with `libjs`'s V8 fast-call registration rules: `args[0]` is `js_receiver_t`, remaining parameters are fast-call scalars/`BigInt`s/`js_external` (`Wrapper *`), the return type is `void`/scalar/`BigInt` (V8 does not fast-call `js_external` returns), and 64-bit `Number` integers (`int64_t` / `uint64_t`) are not mixed with 64-bit `BigInt`s in the same signature. Actual just-in-time (JIT) fast-call execution remains a runtime property.
- **In `libjstl` (`d38e6bb`):** `<jstl.h>` generates dual typed/untyped entry points (`js_create_typed_function`), wraps both non-`noexcept` entry points in `js__try` (`jstl.h:2955`), supports `js_receiver_t` and `js_data_t<T>`, and provides `js_function_statistics_t` (`jstl.h:2699-2735`) to observe typed vs untyped call counts at runtime.

### `simplybare/async.h` — Cancellable One-Shot Cross-Thread Async Operations (`sb::async_context`)

- **Problem:** Bridging an off-thread async operation to a Node-style `(err, value)` JS callback must keep the event loop alive while work is in flight, marshal `Value` (including move-only types and primitives) inside a handle scope on the JS thread, cancel the native operation if Bare begins tearing down `js_env_t *`, and hold environment destruction open until the TSFN finishes draining.
- **Technique:**
  - `sb::async_context<Value, Operation, ToJs, CancelOp, FormatCurrentException>` bundles `tsfn` (`initial_thread_count = 1`), `js_deferred_teardown_t *teardown`, `bool exiting`, `Operation operation`, and a `std::variant<std::monostate, Value, async_error>` outcome (using distinct `sb::async_error` so `Value = std::string` stays unambiguous).
  - Once launched, the caller must invoke `complete_value` or `complete_error` **exactly once** (each call enqueues an `outcome` and releases the single producer count; all `complete_*` forms are `noexcept` and build what they post inside one guard, with `complete_with` / `complete_error_with` for work that can throw after a claim; if building throws, the formatted error is posted instead, and only if even that can't be built is the producer count released without calling the JS callback, leaving a waiting JS promise pending; synchronous startup failures before background work begins must instead release `tsfn` directly). The default `CancelOp` is a no-op, so callers needing prompt shutdown must supply a `CancelOp` (or external close path) that causes the operation to finish and call `complete_*`.
  - When `on_teardown` runs, it sets `exiting = true` and invokes `CancelOp(req->operation)` `noexcept`; `on_result` intentionally skips invoking the JS callback when `exiting` is set, destroys `owned`, and lets `on_finalize` call `js_finish_teardown_callback` and `delete req`.
- **In `libjstl` (`d38e6bb`):** `<jstl.h>` provides `js_create_threadsafe_function`, `js_add_teardown_callback`, `js_finish_teardown_callback`, `js_scope_t`, and `js_call_function`, without a packaged one-shot cancellable async context.

### `simplybare/request.h` — Thread-Safe Pending-Request Table (`sb::request_table`)

- **Problem:** When an OS background thread hands an addon a request that JS must answer asynchronously (such as an incoming read/write or permission prompt), the JS reply, a timeout, an OS cancellation, `destroy()`, and environment teardown can all race on different threads to claim the same request, while capturing a raw wrapper pointer on the OS thread risks use-after-free on GC.
- **Technique:**
  - `sb::request_table<Entry>` stores a mutex, monotonic `uint64_t` identifier counter, pending map, and `closed` flag inside a `std::shared_ptr<shared_state>` so OS callbacks copy the lightweight handle by value rather than referencing the JS wrapper.
  - Exposes four atomic operations that guarantee **at-most-once claim** per pending identifier (settling the claimed `Entry` outside the lock is the addon's responsibility): `file(entry, announce)` (assigns an identifier and runs `announce(id)` under the lock, rolling back the entry if `announce` returns `false` or throws), `visit(id, fn)` (in-place inspection under the lock), `claim(id)` (removes and returns `entry_ptr` to at most one caller), and idempotent `close()` (reserves output capacity before marking the table closed and claiming all remaining entries, leaving the table intact if vector allocation fails).
- **In `libjstl` (`d38e6bb`):** Neither `libjs` (whose `js_deferred_t` is JS-thread-only) nor `libjstl` provides a cross-thread pending-request table.

### `simplybare/export.h` — Module Function and Constant Registration (`sb::exports_t`)

- **Problem:** Registering dozens of typed functions and narrow-integer/enum constants in `BARE_MODULE` initialization repeats `env` and `exports`, silently compiles away `assert(err == 0)` checks in release builds, and triggers `-Wmissing-declarations` or lifetime hazards on Bare's C entry points.
- **Technique:**
  - Conditionally forward-declares `BARE_MODULE_SYMBOL_NAME` and `BARE_MODULE_SYMBOL_REGISTER` with `BARE_MODULE_EXPORT` (`__declspec(dllexport)` on Windows) and `SB_LIFETIMEBOUND` on `exports` when `<bare.h>` is included first.
  - `sb::exports_t{env, raw_exports}` provides `exports.fn<Fn, Options>(name)` for stateless functions (`(js_env_t *, A...) -> R` and `(A...) -> R`, throwing or `noexcept`, routing to `gcc_function_registrar` on GCC and `js_set_property<Fn, Options>` on Clang/MSVC; raw `js_function_cb` callbacks go through `libjs`'s `js_create_function`, and data-bound `js_data_t<T>` registration needs `libjstl` `d38e6bb`; as in `libjstl` at the pin, a call with a different number of arguments than declared aborts the process in builds without `NDEBUG`, so give optional parameters their own export or validate `arguments` in JS) and `exports.constant(name, value)` (widening narrow integers and `<= 32`-bit enums via `normalize_return`), checking status codes via `detail::check_invariant`.
- **In `libjstl` (`d38e6bb`):** `<jstl.h>` provides `js_set_property<fn, options>(env, object, name)` and `js_set_property(env, object, name, value)` returning `int` status codes directly, without narrow-integer/enum widening or the GCC Bug 83258 workaround.

### `simplybare/uv.h` — Optional libuv Layer (`sb::uv`)

- **Problem:** Every libuv-based addon turns failed calls into JS errors carrying libuv's error name as `code` (`EBADF`, `ENOTTY`, `ECANCELED`), passes callback statuses to JS as `null` or such an error, and closes handles that live inside a native object through `uv_close`'s single callback.
- **Technique:**
  - `sb::uv::check(env, err)` throws a JS `Error` with `code = uv_err_name(err)` and `message = uv_strerror(err)` from an export; `sb::uv::fail<R>(env, err)` does the same without unwinding for `void` and scalar returns (V8 fast calls).
  - `sb::uv::status` converts to `null` or that `Error` (usable as a `sb::loop_callback` argument, in `sb::prop`, and as a `sb::channel` payload).
  - `sb::uv::close(owner, handle, done)` starts `uv_close` and completes the `sb::close_completion` from libuv's callback, keeping `handle->data` as the owner so requests libuv cancels while closing can still find it; `sb::uv::handle_type` rejects requests (`uv_write_t`) at compile time.
  - `sb::uv::traits` / `sb::uv::invalidating_traits` are ready-made `Traits` for a libuv handle wrapper.
- **In `libjstl` (`d38e6bb`):** libuv is outside `libjstl`'s scope; `js_get_env_loop` gives the loop.

### `simplybare/winrt.h` — Optional Windows Runtime Adapter (`sb::winrt`)

- **Problem:** C++/WinRT APIs expose Component Object Model (COM) apartment-affine smart pointers, `winrt::hresult_error` exceptions, `winrt::hstring`, `winrt::guid`, `IReference<T>` box types, `IBuffer` streams, `DateTime` ticks, `.Size()` collections, and `IAsyncOperation<T>` coroutines that need consistent translation into SimplyBare's error, thread-safety, and async primitives without polluting cross-platform headers.
- **Technique:**
  - Plugs into core extension hooks from an opt-in header: specializes `sb::is_platform_thread_unsafe_v<T>` for `winrt::Windows::Foundation::IUnknown`-derived handles and `IBuffer` so raw COM pointers cannot cross `sb::channel`, and specializes `sb::range_traits<T>` for WinRT collections exposing `.Size()`.
  - `sb::winrt::exception_policy` catches `winrt::hresult_error` (preserving OS message text and formatting the unsigned 32-bit `HRESULT` as 8 uppercase hex digits) while letting `std::exception` and `js_exception_t` reach `libjstl` untouched.
  - Provides value helpers (`from_hstring`, `uuid_to_string` formatting a globally unique identifier (GUID) as a lowercase hyphenated universally unique identifier (UUID) by stripping braces and lowercasing ASCII hex digits, `to_optional`, `to_buffer`, `to_bytes`, `to_bytes_or_null`, `to_vector`, `to_owned_bytes`, `identity`, and `to_timestamp_ms` converting Coordinated Universal Time (UTC) `DateTime` to Unix-epoch milliseconds) plus `sb::winrt::async` / `sb::winrt::event` wiring result-bearing `IAsyncOperation<T>` (not `IAsyncAction`) and WinRT event revokers into `sb::async_context` and `sb::channel`.
- **In `libjstl` (`d38e6bb`):** `<jstl/std.h>` specializes `js_type_info_t<std::chrono::time_point<std::chrono::system_clock, D>>` (`std.h:598-640`) to marshal and unmarshal JS `Date` objects directly (compared to `to_timestamp_ms` returning `double` epoch milliseconds); WinRT/COM adapters remain outside `libjstl`'s scope.

## License

Apache-2.0

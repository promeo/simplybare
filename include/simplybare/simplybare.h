#pragma once

// SimplyBare (`sb`) — Single-owner C++20 building blocks for Bare native addons on top of
// `libjs` and `libjstl`.
//
// This umbrella header includes every platform-neutral SimplyBare header in dependency order.
// Optional platform layers such as `<simplybare/winrt.h>` are kept separate so core addons
// compile on any operating system (OS) without Windows Runtime (WinRT) headers installed.
// SimplyBare includes `<jstl.h>` directly and targets `libjstl` commit `27cb687`, where
// `<jstl.h>` provides C++ standard-library `js_type_info_t` specializations (`std::string`,
// `std::vector`, `std::span`, `std::optional`, etc.) directly (newer `libjstl` `d38e6bb` splits
// freestanding `<jstl.h>` from `<jstl/std.h>`).
//
// Headers in inclusion order:
//   - `simplybare/detail/scope.h`          — Error checks, `sb::fail<R>`, Resource Acquisition
//                                            Is Initialization (RAII) handle scopes, and narrow
//                                            integer / 32-bit enum return widening.
//   - `simplybare/detail/libjstl_compat.h` — GNU Compiler Collection (GCC) Bug 83258 workaround
//                                            for function-pointer non-type template parameter
//                                            (NTTP) registration.
//   - `simplybare/policy.h`                — Garbage collection (GC), event-loop, thread-safe
//                                            function (TSFN) queue, byte-ownership, and
//                                            cross-thread payload policies.
//   - `simplybare/value.h`                 — JavaScript (JS) value construction (`sb::env_t`,
//                                            `sb::prop`), `sb::nullable<T>`, and declarative
//                                            record/range conversion (`sb::converter<T>`,
//                                            `sb::to_js`, `sb::from_js<T>`, `sb::record_type_info<T>`).
//   - `simplybare/resource.h`              — Single-owner native resource wrappers (`sb::handle_traits`,
//                                            `sb::box`, `sb::closable_base`, `sb::closable`).
//   - `simplybare/loop.h`                  — JS references a closable holds while its native side runs on
//                                            the event loop (`sb::loop_ref`, `sb::loop_callback`).
//   - `simplybare/channel.h`               — Cross-thread native-to-JS event channels (`sb::channel`,
//                                            `sb::sources`, `sb::args`, `sb::channel_emitter`,
//                                            `sb::unsubscribe`, `sb::lease`).
//   - `simplybare/call.h`                  — Synchronous call and event boundaries (`sb::call`,
//                                            `sb::construct`, `sb::init_closable`, `sb::getter`,
//                                            `sb::setter`, `sb::method`, `sb::subscribe`,
//                                            `sb::event`, `sb::assert_fast_api`).
//   - `simplybare/async.h`                 — Cancellable cross-thread async operations
//                                            (`sb::async_context`, `sb::async_callback_t`).
//   - `simplybare/request.h`               — Thread-safe table of native requests awaiting a
//                                            single terminal answer (`sb::request_table<Entry>`).
//   - `simplybare/export.h`                — Module function and constant registration (`sb::exports_t`).

// Dependency order, kept as written.
// clang-format off
#include <simplybare/detail/scope.h>
#include <simplybare/detail/libjstl_compat.h>
#include <simplybare/policy.h>
#include <simplybare/value.h>
#include <simplybare/resource.h>
#include <simplybare/loop.h>
#include <simplybare/channel.h>
#include <simplybare/call.h>
#include <simplybare/async.h>
#include <simplybare/request.h>
#include <simplybare/export.h>
// clang-format on

#pragma once

// SimplyBare — GNU Compiler Collection (GCC) compatibility shim for `libjstl` function
// registration.
//
// `libjstl`'s `js_set_property<Fn>` instantiates `js_function_info_t<Fn>` (along with its typed
// and untyped callback templates), which partially specializes on function-pointer non-type
// template parameter (NTTP) shapes: `R fn(A...)`, `R fn(js_env_t *, A...)`, and
// `R fn(js_env_t *, js_data_t<T>, A...)` (the last only in newer `libjstl`, `d38e6bb`). Due to GCC Bug 83258, GCC fails partial ordering
// between `R fn(A...)` and `R fn(js_env_t *, A...)` and rejects `js_set_property<Fn>` as
// ambiguous. Specializing on a deduced type parameter `FnType = decltype(Fn)` avoids that NTTP
// partial-ordering bug on GCC (`!defined(__clang__)`), while Clang and Microsoft Visual C++
// (MSVC) call `libjstl`'s `js_set_property<Fn, Options>` directly.
//
// Supported signatures: stateless free or static functions `(js_env_t *, A...) -> R` and
// `(A...) -> R` (both potentially throwing and `noexcept`), including `Options.scoped` and
// `Options.statistics`, the same set `libjstl` `27cb687` registers on Clang and MSVC. Raw `libjs`
// `js_function_cb` callbacks are not registered through here on any compiler: create them with
// `libjs`'s `js_create_function`. Data-bound `js_data_t<T>` registration exists only in newer
// `libjstl` (`d38e6bb`).
//
// As in `libjstl` `27cb687`'s own untyped callback, the untyped entry point asserts in builds
// without `NDEBUG` that JS passed exactly the declared number of arguments; with `NDEBUG`, missing
// arguments read as `undefined` and extra ones are ignored.
//
// Revision requirement: this shim targets `libjstl` commit `27cb687` (`js_unmarshall_typed_value`,
// `js_marshall_typed_value`, `js_unmarshall_untyped_value`, `js_marshall_untyped_value`,
// `js_throw_typed_exception`, `js_throw_exception`, `js_argument_info_t`). Newer `libjstl`
// (`d38e6bb`) replaces those internals with status-code tuple helpers (`js__unmarshall_typed_values`,
// `js__unmarshall_untyped_values`, `js_type_info_t<R>::marshall`) and double-underscore helpers
// (`js__throw_typed_exception`, `js__throw_exception`, `js__argument_info_t`, `js__try`), so
// GCC builds require `libjstl` `27cb687`.

#include <simplybare/detail/scope.h>

// Active only on GCC (Clang also defines `__GNUC__`, so `!defined(__clang__)` excludes Clang;
// Clang and MSVC call `libjstl`'s `js_set_property<Fn, Options>` directly).
#if defined(__GNUC__) && !defined(__clang__)
namespace sb::detail {

template <typename... A>
inline constexpr bool starts_with_js_env_v = false;

template <typename First, typename... Rest>
inline constexpr bool starts_with_js_env_v<First, Rest...> = std::is_same_v<First, js_env_t *>;

// Shared registration body for typed/untyped C++ callbacks `(js_env_t *, A...) -> R` and
// `(A...) -> R` (parameterized on `PassEnv` so `Fn` is invoked with or without `cb_env`).
template <auto Fn, bool PassEnv, typename R, typename... A>
struct gcc_typed_function_registrar {
  // Creates a typed JavaScript (JS) `Function` wrapping `Fn` and sets `target[name]`.
  // Returns `0` on success or `< 0` if `libjs` fails to create or assign the property.
  template <js_function_options_t Options>
  static int
  set(js_env_t *env, js_value_t *target, const char *name) {
    // The engine is told each value's signature while the thunks below pass
    // `js_type_info_t<T>::type`: a handle type must report a handle signature or the two disagree
    // on the native ABI (the same check `libjstl` `27cb687` makes in `js_function_info_t`).
    static_assert(
      js_has_consistent_signature<R> && (js_has_consistent_signature<A> && ...),
      "A handle type must report a handle signature"
    );

    // 1. Synthesize `typed` — the `noexcept` unwrapped fast-call entry point passed as
    //    `const void *address` to `js_create_typed_function` for just-in-time (JIT) calls.
    //    Wraps unmarshalling, `Fn`, and marshalling in `try { ... } catch (...)` so C++ and JS
    //    exceptions (`std::invalid_argument` -> `TypeError`, `std::out_of_range` ->
    //    `RangeError`, `std::exception` -> `Error`, `js_exception_t` -> original JS value,
    //    `js_pending_exception_t` -> left pending) are caught at the `noexcept` Application
    //    Binary Interface (ABI) boundary rather than calling `std::terminate()`.
    auto typed = [&]() {
      if constexpr (std::is_void_v<R>) {
        return +[](typename js_type_info_t<A>::type... args, js_typed_callback_info_t *info) noexcept -> void {
          if constexpr (Options.statistics != nullptr) {
            Options.statistics->event({js_function_call_t::typed});
          }
          js_env_t *cb_env = nullptr;
          detail::check_invariant(js_get_typed_callback_info(info, &cb_env, nullptr));
          auto call_fn = [&]() noexcept -> void {
            try {
              (void) cb_env;
              if constexpr (PassEnv) {
                Fn(cb_env, js_unmarshall_typed_value<js_type_options_t(Options), A>(cb_env, std::move(args))...);
              } else {
                Fn(js_unmarshall_typed_value<js_type_options_t(Options), A>(cb_env, std::move(args))...);
              }
            } catch (...) {
              js_throw_typed_exception(cb_env);
            }
          };
          if constexpr (PassEnv && Options.scoped) {
            js_handle_scope_t *scope = nullptr;
            detail::check_invariant(js_open_handle_scope(cb_env, &scope));
            call_fn();
            detail::check_invariant(js_close_handle_scope(cb_env, scope));
          } else {
            call_fn();
          }
        };
      } else {
        return +[](typename js_type_info_t<A>::type... args, js_typed_callback_info_t *info) noexcept
                 -> typename js_type_info_t<R>::type {
          if constexpr (Options.statistics != nullptr) {
            Options.statistics->event({js_function_call_t::typed});
          }
          js_env_t *cb_env = nullptr;
          detail::check_invariant(js_get_typed_callback_info(info, &cb_env, nullptr));
          auto call_fn = [&]() noexcept -> typename js_type_info_t<R>::type {
            try {
              if constexpr (PassEnv) {
                return js_marshall_typed_value<js_type_options_t(Options), R>(
                  cb_env,
                  Fn(cb_env, js_unmarshall_typed_value<js_type_options_t(Options), A>(cb_env, std::move(args))...)
                );
              } else {
                return js_marshall_typed_value<js_type_options_t(Options), R>(
                  cb_env,
                  Fn(js_unmarshall_typed_value<js_type_options_t(Options), A>(cb_env, std::move(args))...)
                );
              }
            } catch (...) {
              js_throw_typed_exception(cb_env);
              return {};
            }
          };
          if constexpr (PassEnv && Options.scoped) {
            if constexpr (std::is_same_v<typename js_type_info_t<R>::type, js_value_t *>) {
              js_escapable_handle_scope_t *scope = nullptr;
              detail::check_invariant(js_open_escapable_handle_scope(cb_env, &scope));
              auto res = call_fn();
              if (res) {
                detail::check_invariant(js_escape_handle(cb_env, scope, res, &res));
              }
              detail::check_invariant(js_close_escapable_handle_scope(cb_env, scope));
              return res;
            } else {
              js_handle_scope_t *scope = nullptr;
              detail::check_invariant(js_open_handle_scope(cb_env, &scope));
              auto res = call_fn();
              detail::check_invariant(js_close_handle_scope(cb_env, scope));
              return res;
            }
          } else {
            return call_fn();
          }
        };
      }
    }();

    // 2. Synthesize `untyped` — the standard `libjs` `js_function_cb` entry point.
    //    When the first C++ parameter is `js_receiver_t` (`has_receiver`), the JS `this`
    //    receiver is placed in `argv[0]` and positional arguments in `argv[1..]` to match
    //    `js_callback_signature_t`'s receiver-first convention.
    auto untyped = +[](js_env_t *cb_env, js_callback_info_t *info) noexcept -> js_value_t * {
      if constexpr (Options.statistics != nullptr) {
        Options.statistics->event({js_function_call_t::untyped});
      }
      size_t argc = sizeof...(A);
      js_value_t *argv[sizeof...(A) == 0 ? 1 : sizeof...(A)]{};
      if constexpr (js_argument_info_t<A...>::has_receiver) {
        argc--;
        detail::check_invariant(js_get_callback_info(cb_env, info, &argc, &argv[1], &argv[0], nullptr));
        argc++;
      } else {
        detail::check_invariant(js_get_callback_info(cb_env, info, &argc, argv, nullptr, nullptr));
      }
      // Same arity check as `libjstl` `27cb687`'s untyped callback (see the header comment).
      assert(argc == sizeof...(A));

      // Unpacks `argv[I]...`, invokes `Fn`, and marshals the return value (`undefined` for
      // `void`). Catching `...` intercepts `js_pending_exception_t`, `js_exception_t` (from
      // `js_check_exception`), and standard C++ exceptions thrown during the call so nothing
      // unwinds across the `noexcept` callback ABI.
      return [&]<size_t... I>(std::index_sequence<I...>) noexcept -> js_value_t * {
        try {
          if constexpr (std::is_void_v<R>) {
            if constexpr (PassEnv) {
              Fn(cb_env, js_unmarshall_untyped_value<js_type_options_t(Options), A>(cb_env, argv[I])...);
            } else {
              Fn(js_unmarshall_untyped_value<js_type_options_t(Options), A>(cb_env, argv[I])...);
            }
            js_value_t *undef = nullptr;
            detail::check_invariant(js_get_undefined(cb_env, &undef));
            return undef;
          } else {
            if constexpr (PassEnv) {
              return js_marshall_untyped_value<js_type_options_t(Options), R>(
                cb_env, Fn(cb_env, js_unmarshall_untyped_value<js_type_options_t(Options), A>(cb_env, argv[I])...)
              );
            } else {
              return js_marshall_untyped_value<js_type_options_t(Options), R>(
                cb_env, Fn(js_unmarshall_untyped_value<js_type_options_t(Options), A>(cb_env, argv[I])...)
              );
            }
          }
        } catch (...) {
          js_throw_exception(cb_env);
          return nullptr;
        }
      }(std::index_sequence_for<A...>{});
    };

    // 3. Build `js_callback_signature_t` so the engine can check whether the receiver,
    //    parameters, and result qualify for its unwrapped fast-call entry point.
    int sig_args[sizeof...(A) == 0 ? 1 : sizeof...(A)] = {js_type_info_t<A>::signature...};
    js_callback_signature_t signature{
      .version = 0,
      .result = js_type_info_t<R>::signature,
      .args_len = sizeof...(A),
      .args = sizeof...(A) == 0 ? nullptr : sig_args,
    };

    // 4. Register both entry points with `libjs` (`size_t(-1)` = null-terminated `name`) and
    //    define the resulting JS `Function` on `target`.
    js_value_t *fn_val = nullptr;
    int err = js_create_typed_function(
      env, name, size_t(-1), untyped, &signature, reinterpret_cast<const void *>(typed), nullptr, &fn_val
    );
    if (err < 0) return err;
    return js_set_named_property(env, target, name, fn_val);
  }
};

// Primary template parameterized on both the function-pointer value `Fn` and its deduced type
// `FnType`.
template <auto Fn, typename FnType = decltype(Fn)>
struct gcc_function_registrar;

// Specialization for free or static functions taking `js_env_t *` as their first parameter
// (both throwing and `noexcept`).
template <auto Fn, typename R, typename... A, bool NoExcept>
struct gcc_function_registrar<Fn, R (*)(js_env_t *, A...) noexcept(NoExcept)>
    : gcc_typed_function_registrar<Fn, true, R, A...> {};

// Specialization for free or static functions without a leading `js_env_t *` parameter
// (both throwing and `noexcept`).
template <auto Fn, typename R, typename... A, bool NoExcept>
  requires(!starts_with_js_env_v<A...>)
struct gcc_function_registrar<Fn, R (*)(A...) noexcept(NoExcept)>
    : gcc_typed_function_registrar<Fn, false, R, A...> {};

} // namespace sb::detail
#endif

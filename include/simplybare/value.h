#pragma once

// SimplyBare — JavaScript (JS) value construction and declarative conversion (`sb::env_t`,
// `sb::prop`, `sb::map_to_vector`, `sb::nullable<T>`, `sb::converter<T>`, `sb::to_js`,
// `sb::from_js<T>`, `sb::record_type_info<T>`).
//
// Solves two recurring problems on top of `libjs` and `libjstl`:
//   1. Checked handle builders (`sb::env_t`, `sb::prop`): `libjs` and `libjstl` creation
//      functions return `int` status codes via out-parameters. `sb::env_t` wraps `js_env_t *`
//      on the JS thread, checks every call with `detail::check_js` (throwing
//      `js_pending_exception` on the first failure rather than using uninitialized handles or
//      calling follow-up Application Programming Interfaces (APIs) while an exception is
//      pending), and widens narrow integers and `<= 32`-bit enums automatically.
//   2. Single-source record, nullable, and range conversion: specializing `sb::converter<T>`
//      once teaches `sb::to_js`, `sb::from_js<T>`, `sb::nullable<T>`, `sb::channel`,
//      `sb::async_context`, `sb::call`, and (via opt-in `sb::record_type_info<T>`) `libjstl`'s
//      `js_type_info_t<T>` how to convert `T` and ranges of `T`, while leaving scalars,
//      `BigInt`s, and `Wrapper *` pointers unboxed for V8's fast-call path.
//
// Note on `libjstl` headers: at pinned `libjstl` (`27cb687`), `<jstl.h>` includes both core C
// scalar/handle/pointer/array specializations and C++ standard-library strings, smart pointers,
// containers, spans, and `std::optional` (`libjstl` `d38e6bb` splits freestanding `<jstl.h>`
// from `<jstl/std.h>` and adds `float`, `std::string_view`, `std::pair`, `std::variant`, and
// `std::chrono::time_point`).

#include <algorithm>
#include <array>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <js.h>
#include <jstl.h>
#include <optional>
#include <simplybare/detail/scope.h>
#include <simplybare/policy.h>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace sb {

// Forward declarations for `sb::nullable<T>`, `sb::converter<T>`, and `sb::from_js<T>`.
template <typename T>
struct nullable;

template <typename T>
struct converter;

template <typename T, typename JsVal>
inline T
from_js(js_env_t *env, JsVal const &value);

namespace detail {

template <typename>
inline constexpr bool always_false_v = false;

template <typename T>
inline constexpr bool is_sb_nullable_v = false;

template <typename T>
inline constexpr bool is_sb_nullable_v<nullable<T>> = true;

template <typename T>
inline constexpr bool is_std_optional_v = false;

template <typename T>
inline constexpr bool is_std_optional_v<std::optional<T>> = true;

template <typename T>
inline constexpr bool is_std_vector_v = false;

template <typename T, typename Alloc>
inline constexpr bool is_std_vector_v<std::vector<T, Alloc>> = true;

template <typename T, bool IsEnum = std::is_enum_v<T>>
struct is_small_enum : std::false_type {};

template <typename T>
struct is_small_enum<T, true>
    : std::bool_constant<sizeof(std::underlying_type_t<T>) <= sizeof(uint32_t)> {};

template <typename T>
inline constexpr bool is_small_enum_v = is_small_enum<T>::value;

// -----------------------------------------------------------------------------
// Querying `libjstl` type-marshalling support directly via `js_type_info_t<T>`
// -----------------------------------------------------------------------------
//
// `libjstl` declares the primary `js_type_info_t<T>` without a definition and specializes it
// for every type it marshals: at pinned `libjstl` (`27cb687`), `<jstl.h>` specializes `void`,
// `bool`, `int32_t`, `uint32_t`, `int64_t`, `uint64_t`, `double`, `BigInt`s, handle and
// `ArrayBuffer`/`TypedArray` span types, raw pointers `T *` (`js_external`), C arrays and
// strings (`const char *`, `char[N]`, `utf8_t *`, `utf16_t *`), `std::string`, `std::u16string`,
// `std::shared_ptr<T>`, `std::unique_ptr<T>`, `std::vector<T>`, `std::array<T, N>`,
// `std::tuple<T...>`, `std::span<T>` / `std::span<const T>`, and `std::optional<T>` (`libjstl`
// `d38e6bb` moves standard-library types to `<jstl/std.h>` and adds `float` in `<jstl.h>` plus
// marshal-only `std::string_view` / `std::u16string_view`, `std::pair<A, B>`,
// `std::variant<T...>`, and `std::chrono::time_point<std::chrono::system_clock, D>` in
// `<jstl/std.h>`). Anything without a visible specialization (`float` at `27cb687`, `char`,
// `long double`, `uint8_t`, `uint16_t`, or a domain struct) is an incomplete type. Probing
// `js_type_info_t<T>::signature` directly avoids drift between SimplyBare and `libjstl` and
// ensures `sb::converter<T>` cannot shadow a type `libjstl` already marshals.
//
// Specialization ordering within a translation unit: `has_js_type_info` is a concept (and the
// traits built on it are variable templates), so the compiler memoizes its first answer per
// type. Conversion code (`sb::to_js` and `sb::call`) checks `has_converter` before probing
// `js_type_info_t`, so a recursive record converting `std::vector<X>` inside `converter<X>` —
// before `js_type_info_t<X> : sb::record_type_info<X>` is declared — does not cache a negative
// answer. `has_js_type_info<X>` is queried only when `X` is handed straight to `libjstl`
// (`sb::prop("r", x)`, an async `ToJs` returning `X`, a `std::optional<X>` return). If that
// happens before the `record_type_info<X>` specialization, `detail::js_type_info_declared_late`
// diagnoses the late specialization explicitly; declaring `js_type_info_t<X>` immediately after
// `sb::converter<X>` avoids it completely.

// Marker base of `sb::record_type_info<T>`, distinguishing an addon's record specialization
// from `libjstl`'s built-in `js_type_info_t` specializations.
struct record_type_info_base {};

// True when `js_type_info_t<T>` is complete (defined by `libjstl`, by SimplyBare for
// `sb::nullable<T>` / `sb::owned_bytes`, or via `sb::record_type_info<T>`).
template <typename T>
concept has_js_type_info = requires { js_type_info_t<T>::signature; };

// True when `libjstl` can marshal `T` end to end. `has_js_type_info` alone is true for every
// `std::vector<E>`, even when `E` has no `js_type_info_t` (`std::vector<uint16_t>`,
// `std::vector<MyRecord>`), which would fail inside `libjstl`. The specializations below
// recurse into `std::vector`, `std::array`, `std::tuple`, `std::optional`, `std::span`, and C
// arrays (`libjstl` `d38e6bb`'s `<jstl/std.h>` also specializes `std::pair` and `std::variant`,
// which are not unwrapped here).
template <typename T>
inline constexpr bool libjstl_marshals_v = has_js_type_info<T>;

template <typename E>
inline constexpr bool libjstl_marshals_v<std::vector<E>> =
  has_js_type_info<std::vector<E>> && libjstl_marshals_v<E>;

template <typename E, size_t N>
inline constexpr bool libjstl_marshals_v<std::array<E, N>> =
  has_js_type_info<std::array<E, N>> && libjstl_marshals_v<E>;

template <typename... E>
inline constexpr bool libjstl_marshals_v<std::tuple<E...>> =
  has_js_type_info<std::tuple<E...>> && (libjstl_marshals_v<E> && ...);

template <typename E>
inline constexpr bool libjstl_marshals_v<std::optional<E>> =
  has_js_type_info<std::optional<E>> && libjstl_marshals_v<E>;

// `libjstl`'s `std::span<T>` marshals into a TypedArray, which needs `T` to be one of its own
// `js_typedarray_element` types.
template <typename E>
inline constexpr bool libjstl_marshals_v<std::span<E>> =
  has_js_type_info<std::span<E>> && js_typedarray_element<std::remove_const_t<E>>;

// C arrays: `libjstl`'s `T[N]` marshals element by element (an `Array`), while its character
// arrays (`char[N]`, `utf8_t[N]`, `utf16_t[N]`) marshal as one string. Told apart by the
// signature `libjstl` gives them (`js_string`), not by naming the character types.
template <typename T>
consteval bool
libjstl_array_marshals() {
  if constexpr (!has_js_type_info<T>) {
    return false;
  } else if constexpr (js_type_info_t<T>::signature == js_string) {
    return true;
  } else {
    return libjstl_marshals_v<std::remove_cv_t<std::remove_extent_t<T>>>;
  }
}

template <typename E, size_t N>
inline constexpr bool libjstl_marshals_v<E[N]> = libjstl_array_marshals<E[N]>();

template <typename E, size_t N>
inline constexpr bool libjstl_marshals_v<const E[N]> = libjstl_array_marshals<const E[N]>();

// `js_type_info_t<void>` exists only so `libjstl` can return `undefined` from a `void` function;
// there is no value to marshal, so nothing that must produce a value (an async `ToJs`, a
// property) may be `void`.
template <>
inline constexpr bool libjstl_marshals_v<void> = false;

// Pointers: `libjstl`'s `js_type_info_t<T *>` matches `const T *` / `volatile T *` too, but its
// `marshall` does `reinterpret_cast<void *>(value)`, which cannot drop `const` or `volatile`, so a
// `const Wrapper *` fails deep inside `jstl.h`. Only the string pointers (`const char *`,
// signature `js_string`) marshal through `const`.
template <typename E>
inline constexpr bool libjstl_marshals_v<E *> =
  has_js_type_info<E *> && !std::is_volatile_v<E> &&
  (!std::is_const_v<E> || js_type_info_t<E *>::signature == js_string);

// True when `js_type_info_t<T>` exists *now* although the cached probe (`has_js_type_info<T>`)
// said "no" earlier in this translation unit, i.e. the specialization was declared after
// SimplyBare first converted `T` (see the ordering rule above). The requires-expression is
// written out here, not taken from the concept, so it is evaluated afresh. Used only on paths
// that are already failing, to name the real cause.
template <typename T>
consteval bool
js_type_info_declared_late() {
  if constexpr (!has_js_type_info<T> && requires { js_type_info_t<T>::signature; }) {
    return true;
  } else if constexpr (is_std_vector_v<T> || is_std_optional_v<T> || is_sb_nullable_v<T>) {
    // The late type may be an element (`sb::prop("all", std::vector<MyRecord>{...})`).
    return js_type_info_declared_late<typename T::value_type>();
  } else if constexpr (std::is_array_v<T>) {
    return js_type_info_declared_late<std::remove_cv_t<std::remove_extent_t<T>>>();
  } else if constexpr (is_std_tuple_v<T>) {
    return []<typename... E>(std::tuple<E...> *) {
      return (js_type_info_declared_late<E>() || ...);
    }(static_cast<T *>(nullptr));
  } else {
    return false;
  }
}

// True for a C array of `char` (a string literal such as `"abc"` arrives as `const char (&)[4]`).
// `libjstl` gives `char[N]` / `const char[N]` / `const char *` the JS form `string`; treating the
// array as a range of `char` instead would produce an `Array` of `char`, for which `libjstl` has
// no type info at all.
template <typename U>
inline constexpr bool is_char_array_v =
  std::is_array_v<U> && std::same_as<std::remove_cv_t<std::remove_extent_t<U>>, char>;

// True for `std::span<E, N>` with a fixed extent `N` (produced by class template argument
// deduction (CTAD) on `std::span{c_array}`).
template <typename T>
inline constexpr bool is_fixed_extent_span_v = false;

template <typename E, size_t N>
inline constexpr bool is_fixed_extent_span_v<std::span<E, N>> = N != std::dynamic_extent;

// True for `unsigned char *` / `const unsigned char *` (`uint8_t *`). `<jstl.h>` marshals
// `utf8_t *` as a null-terminated Unicode Transformation Format (8-bit, UTF-8) string (`size_t(-1)`).
// Because `uint8_t *` in native addons almost always points to raw bytes without a trailing
// `'\0'`, SimplyBare rejects it in `sb::to_js` (including inside vectors, arrays, and tuples)
// and at the top level of `sb::prop`, async results, and `sb::call` returns; callers pass
// `sb::borrowed_bytes(ptr, len)` for `Uint8Array` or `reinterpret_cast<const char *>(ptr)` for
// an actual null-terminated UTF-8 string.
template <typename T>
inline constexpr bool is_byte_pointer_v =
  std::is_pointer_v<T> &&
  std::same_as<std::remove_cv_t<std::remove_pointer_t<T>>, unsigned char>;

// True when the addon specialized `sb::converter<T>` (a record). Asks only whether
// `sb::converter<T>` is complete, never `js_type_info_t<T>`: a recursive record converts
// `std::vector<T>` inside `sb::converter<T>::to_js`, before `js_type_info_t<T> :
// sb::record_type_info<T>` can be declared, and a cached "no js_type_info_t" for `T` from that
// moment would make every later `sb::prop("root", t)` or `std::optional<T>` getter fail. (Inside
// that member function body `sb::converter<T>` is already complete.)
template <typename T>
concept has_converter = requires { sizeof(converter<T>); };

// True when `libjstl` (or SimplyBare for `sb::nullable<T>` / `sb::owned_bytes`, or a
// hand-written specialization) defines `js_type_info_t<T>`, other than through
// `sb::record_type_info<T>`. Deliberately not built on the cached `has_js_type_info` concept:
// it is asked from the converter branch of `sb::to_js`, which a recursive record reaches before
// its `record_type_info` exists (see `has_converter`). The compiler still memoizes this function
// per `T`, so it answers as of `T`'s first conversion:
//   - For a `sb::record_type_info<T>` record the answer is "no" before and after the
//     specialization, so that is exact.
//   - A hand-written `js_type_info_t<T>` declared *after* the first `sb::to_js(env, t)` is not
//     seen here. Every place that hands a value to `libjstl` as it is (`sb::prop`,
//     `env_t::set`, `sb::exports_t::constant`, channel dispatch, async results via
//     `detail::marshall_to_handle`, call returns) and every `sb::setter` / `sb::method` parameter
//     `libjstl` unmarshals re-asks through `has_two_js_forms<T>()` and refuses it there. (A raw
//     `exports.fn<fn>` that takes such a record directly bypasses SimplyBare entirely.)
template <typename T>
consteval bool
libjstl_builtin() {
  if constexpr (requires { js_type_info_t<T>::signature; }) {
    return !std::derived_from<js_type_info_t<T>, record_type_info_base>;
  } else {
    return false;
  }
}

template <typename T>
inline constexpr bool is_std_array_v = false;

template <typename E, size_t N>
inline constexpr bool is_std_array_v<std::array<E, N>> = true;

// True when `T` (or an element of a vector / array / tuple / optional / nullable / C array in it)
// is a record with an `sb::converter<T>` *and* a hand-written `js_type_info_t<T>` (not from
// `sb::record_type_info<T>`): `sb::to_js` would give the converter's form and `libjstl` the
// hand-written one. `sb::to_js` refuses that pair when the specialization is visible at the
// record's first conversion (`eligible_converter_type`); this re-asks afresh (its own
// requires-expression, never the cached concept, and only for types with a converter, so a
// recursive record's converter is unaffected) at every place `libjstl` would marshal the value
// as it is (see `libjstl_builtin` for the list), which covers a specialization declared after
// the first conversion.
template <typename T>
consteval bool
has_two_js_forms() {
  if constexpr (has_converter<T> && requires { js_type_info_t<T>::signature; }) {
    return !std::derived_from<js_type_info_t<T>, record_type_info_base>;
  } else if constexpr (is_std_vector_v<T> || is_std_optional_v<T> || is_sb_nullable_v<T> || is_std_array_v<T>) {
    return has_two_js_forms<typename T::value_type>();
  } else if constexpr (std::is_array_v<T>) {
    return has_two_js_forms<std::remove_cv_t<std::remove_extent_t<T>>>();
  } else if constexpr (is_std_tuple_v<T>) {
    return []<typename... E>(std::tuple<E...> *) {
      return (has_two_js_forms<E>() || ...);
    }(static_cast<T *>(nullptr));
  } else {
    return false;
  }
}

// True when `sb::to_js` may hand `T` (and every element of a `libjstl` container) to `libjstl`
// unchanged. Refused here:
//   - Types `libjstl` accepts that have two plausible JS representations, so the choice must be
//     explicit at the call site:
//       - `std::optional<V>`: at pinned `libjstl` (`27cb687`), `std::optional<V>` marshals
//         "none" exclusively as `undefined` (`libjstl` `d38e6bb`'s `<jstl/std.h>` uses `null`
//         for string, object, and function types and `undefined` for scalars, `BigInt`s,
//         symbols, and `T *`), whereas `sb::nullable<V>` marshals "none" as `null`.
//       - `uint64_t` / `int64_t`: JS `Number` (`libjstl`: exact up to `2^53 - 1`, throwing
//         `RangeError` above that in checked debug builds and rounding to `double` in release
//         builds) vs 64-bit JS `BigInt` (`js_biguint64_t` / `js_bigint64_t`).
//       - raw `js_value_t *`: erases static handle types (and fast-call parameter types).
//   - `uint8_t *` (`detail::is_byte_pointer_v`): `libjstl` treats `utf8_t *` as a C string.
//   - Addon records (`has_converter`): converted through `sb::converter<T>` whether or not the
//     record also opted into `sb::record_type_info<T>`.
//   - `sb::nullable<E>`: containers of `sb::nullable<E>` map element by element through
//     `sb::to_js` so `E` is validated eagerly (`std::vector<sb::nullable<long double>>` is
//     refused like `long double`).
// Applied recursively across `std::vector`, `std::array`, `std::tuple`, and C arrays.
template <typename T>
inline constexpr bool passes_through_v =
  !is_std_optional_v<T> &&
  !is_sb_nullable_v<T> &&
  !std::same_as<T, uint64_t> &&
  !std::same_as<T, int64_t> &&
  !raw_js_value_v<T> &&
  !is_byte_pointer_v<T> &&
  !has_converter<T>;

template <typename E>
inline constexpr bool passes_through_v<std::vector<E>> = passes_through_v<E>;

template <typename E, size_t N>
inline constexpr bool passes_through_v<std::array<E, N>> = passes_through_v<E>;

template <typename... E>
inline constexpr bool passes_through_v<std::tuple<E...>> = (passes_through_v<E> && ...);

template <typename E, size_t N>
inline constexpr bool passes_through_v<E[N]> = passes_through_v<E>;

template <typename E, size_t N>
inline constexpr bool passes_through_v<const E[N]> = passes_through_v<E>;

// True when `sb::to_js` returns `T` (already normalized by `detail::normalize_return`) as it is,
// for `libjstl` to marshal. A concept so the conjunction short-circuits: `libjstl_marshals_v`
// (which probes `js_type_info_t`) is never instantiated for a type `passes_through_v` already
// refused, such as `std::vector<record>` inside a recursive record's converter.
template <typename T>
concept to_js_direct = passes_through_v<T> && libjstl_marshals_v<T>;

// True for the pointer types `libjstl` treats as strings (`char *`, `utf8_t *`, `utf16_t *`,
// signature `js_string`), told apart by `libjstl`'s own signature.
template <typename T>
consteval bool
is_string_pointer() {
  if constexpr (std::is_pointer_v<T> && has_js_type_info<T>) {
    return js_type_info_t<T>::signature == js_string;
  } else {
    return false;
  }
}

// Unmarshal direction (`sb::from_js`). Several `libjstl` specializations are marshal-only
// (`std::span<const T>`, `const char[N]`, `const T[N]`, and `const char *` / `const utf8_t *` /
// `const utf16_t *` at `27cb687`; `libjstl` `d38e6bb` also makes mutable `char *` / `utf8_t *` /
// `utf16_t *` and `<jstl/std.h>`'s `std::string_view` / `std::u16string_view` marshal-only), so
// `libjstl_marshals_v` cannot decide `sb::from_js`. Leaf types check whether
// `js_type_info_t<T>::unmarshall` is callable; composite types (`std::vector`, `std::array`,
// `std::tuple`, `std::optional`, `std::span`, C arrays), pointers, and `_of_t` buffer views
// are checked structurally so ill-formed element unmarshalling is diagnosed here rather than
// inside `libjstl`.
template <typename T>
consteval bool
libjstl_unmarshals_leaf() {
  if constexpr (has_js_type_info<T>) {
    return requires(js_env_t *e, js_value_t *v, T &out) {
      js_type_info_t<T>::template unmarshall<js_type_options_t{}>(e, v, out);
    };
  } else {
    return false;
  }
}

template <typename T>
inline constexpr bool libjstl_unmarshals_v = libjstl_unmarshals_leaf<T>();

template <typename E>
inline constexpr bool libjstl_unmarshals_v<std::vector<E>> =
  has_js_type_info<std::vector<E>> && libjstl_unmarshals_v<E>;

template <typename E, size_t N>
inline constexpr bool libjstl_unmarshals_v<std::array<E, N>> =
  has_js_type_info<std::array<E, N>> && libjstl_unmarshals_v<E>;

template <typename... E>
inline constexpr bool libjstl_unmarshals_v<std::tuple<E...>> =
  has_js_type_info<std::tuple<E...>> && ((!std::is_array_v<E> && libjstl_unmarshals_v<E>) && ...);

template <typename E>
inline constexpr bool libjstl_unmarshals_v<std::optional<E>> =
  has_js_type_info<std::optional<E>> && libjstl_unmarshals_v<E>;

// `libjstl` unmarshals `std::span<T>` (a view of a TypedArray) only for a mutable `T` among its
// TypedArray element types; `std::span<const T>` has `marshall` only.
template <typename E>
inline constexpr bool libjstl_unmarshals_v<std::span<E>> =
  has_js_type_info<std::span<E>> && !std::is_const_v<E> && js_typedarray_element<E>;

// Pointers: `libjstl`'s `T *` unmarshall (`reinterpret_cast<void **>(&result)`) is ill-formed for
// a pointer to const or volatile, so it is answered from the type, never by instantiating that body (the
// leaf check would turn the ill-formed body into a hard error inside `jstl.h`).
template <typename E>
inline constexpr bool libjstl_unmarshals_v<E *> =
  has_js_type_info<E *> && !std::is_const_v<E> && !std::is_volatile_v<E>;

// C arrays: a `js_string`-signature array (`char[N]`, `utf8_t[N]`, `utf16_t[N]`) unmarshals as a
// string when mutable; any other `T[N]` element by element; `const T[N]` not at all. Answered
// from the type and the element, again without instantiating `libjstl`'s body.
template <typename T>
consteval bool
libjstl_array_unmarshals() {
  using elem_t = std::remove_extent_t<T>;
  if constexpr (!has_js_type_info<T> || std::is_const_v<elem_t>) {
    return false;
  } else if constexpr (js_type_info_t<T>::signature == js_string) {
    return true;
  } else {
    return libjstl_unmarshals_v<elem_t>;
  }
}

template <typename E, size_t N>
inline constexpr bool libjstl_unmarshals_v<E[N]> = libjstl_array_unmarshals<E[N]>();

// `libjstl`'s typed views over JS memory (`js_arraybuffer_span_of_t<T, N>`,
// `js_typedarray_span_of_t<T, N>`) unmarshal through `reinterpret_cast<void **>(&data_)`, which is
// ill-formed for a `const` or `volatile` `T`; answered from the type like pointers.
template <typename E, size_t N>
inline constexpr bool libjstl_unmarshals_v<js_arraybuffer_span_of_t<E, N>> =
  has_js_type_info<js_arraybuffer_span_of_t<E, N>> && !std::is_const_v<E> && !std::is_volatile_v<E>;

template <typename E, size_t N>
inline constexpr bool libjstl_unmarshals_v<js_typedarray_span_of_t<E, N>> =
  has_js_type_info<js_typedarray_span_of_t<E, N>> && !std::is_const_v<E> && !std::is_volatile_v<E>;

template <typename E, size_t N>
inline constexpr bool libjstl_unmarshals_v<const E[N]> = false;

// `sb::from_js` counterpart of `passes_through_v` for `libjstl`'s element-unmarshalling
// containers (`std::array`, `std::tuple`, C arrays, and `std::vector` nested inside them):
// rejects `std::optional`, 64-bit integers, raw `js_value_t *`, `uint8_t *`, and raw string
// pointers (`char *`, `utf8_t *`, `utf16_t *` — at `27cb687` mutable string pointers allocate
// an unowned `new[]` buffer, and in `libjstl` `d38e6bb` raw string pointers have no `unmarshall`
// at all, while `libjstl_unmarshals_v<E *>` above only checks cv-qualification on `E *`).
// Top-level `std::vector` unmarshals element by element through `sb::from_js`, and
// `sb::nullable<E>` and `sb::record_type_info<T>` delegate back to `sb::from_js`.
template <typename T>
inline constexpr bool from_js_elements_ok_v =
  !is_std_optional_v<T> &&
  !std::same_as<T, uint64_t> &&
  !std::same_as<T, int64_t> &&
  !raw_js_value_v<T> &&
  !is_byte_pointer_v<T> &&
  !is_string_pointer<T>();

template <typename E>
inline constexpr bool from_js_elements_ok_v<std::vector<E>> = from_js_elements_ok_v<E>;

template <typename E, size_t N>
inline constexpr bool from_js_elements_ok_v<std::array<E, N>> = from_js_elements_ok_v<E>;

template <typename... E>
inline constexpr bool from_js_elements_ok_v<std::tuple<E...>> = (from_js_elements_ok_v<E> && ...);

template <typename E, size_t N>
inline constexpr bool from_js_elements_ok_v<E[N]> = from_js_elements_ok_v<E>;

// SimplyBare vocabulary whose JS form is fixed by SimplyBare itself and which a converter must
// never redefine: the null/undefined disambiguation (`std::optional`, `sb::nullable`), byte
// snapshots (`sb::owned_bytes`), string views (refused by `sb::to_js`), and wrapper resources
// (`sb::box`, `sb::closable`, marshalled as `js_external_t<W>`). Checked structurally because
// `sb::record_type_info<T>` cannot probe `js_type_info_t<T>` while `js_type_info_t<T>` is the
// very specialization being defined.
template <typename T>
inline constexpr bool is_sb_vocabulary_v =
  is_std_optional_v<T> ||
  is_sb_nullable_v<T> ||
  std::same_as<T, owned_bytes> ||
  is_string_view_v<T> ||
  requires { T::is_closable_resource; };

// True iff `T` is a user-defined or domain class/struct that `sb::record_type_info<T>` may
// describe: a class (so never a scalar, enum or `Wrapper *`, whose fast-call signatures
// `js_object` would erase) that is not SimplyBare vocabulary.
template <typename T>
concept record_eligible_type =
  std::is_class_v<std::remove_cvref_t<T>> &&
  !is_sb_vocabulary_v<std::remove_cvref_t<T>>;

// True iff `sb::converter<T>` may be used for `T`: a record-eligible class with no
// `js_type_info_t` of its own. A converter for `std::shared_ptr<T>`, `std::vector<T>`,
// `std::string` or a `libjstl` handle would silently replace `libjstl`'s JS form, so
// `sb::to_js` / `sb::from_js` refuse it.
//
// The same holds for an addon record with a hand-written `js_type_info_t<X>` *and* an
// `sb::converter<X>`: getter returns and `sb::prop` would use the hand-written form while
// `sb::to_js`, channels and async results used the converter, two JS forms that can drift apart.
// `sb::record_type_info<X>` is the one supported route for a record to reach `js_type_info_t`,
// because it delegates to the converter and so keeps a single form. (A hand-written
// `js_type_info_t<X>` without a converter is simply a libjstl type to SimplyBare.)
template <typename T>
concept eligible_converter_type =
  record_eligible_type<T> &&
  !libjstl_builtin<std::remove_cvref_t<T>>();

} // namespace detail

// -----------------------------------------------------------------------------
// Explicit nullable wrapper (`sb::nullable<T>`)
// -----------------------------------------------------------------------------

// Explicit wrapper for `T | null` JS values across any wrap-eligible `T` whose non-empty value
// is supported by `sb::to_js` (for marshalling) and/or `sb::from_js<T>` (for unmarshalling).
//
// How `sb::nullable<T>` relates to `libjstl`'s `std::optional<T>`:
//   - At pinned `libjstl` (`27cb687`), `js_type_info_t<std::optional<T>>` marshals `std::nullopt`
//     exclusively as `undefined` and unmarshals only `undefined` as `std::nullopt`.
//   - In `libjstl` `d38e6bb` (`<jstl/std.h>`), `js_type_info_t<std::optional<T>>` reads and
//     writes `null` as "none" (alongside reading `undefined` as "none") when `T` is a string,
//     object, or function type (`js_string`, `js_object`, `js_function`), while still using
//     `undefined` for scalars (`bool`, `int32_t`, `uint32_t`, `double`, `float`), `BigInt`s,
//     symbols, and raw pointers `T *` (`js_external`).
//   - `sb::nullable<T>` marshals `std::nullopt` to JS `null` and unmarshals both `null` and
//     `undefined` as `std::nullopt` regardless of `T`'s JS category, routing non-empty values
//     through `sb::to_js` / `sb::from_js<T>` (so narrow integers, enums, `owned_bytes`, and
//     `sb::converter<T>` records work directly, while ambiguous types rejected there such as
//     `uint64_t` are likewise rejected), and omits implicit conversions to `T` or `bool`.
template <typename T>
struct nullable {
  static_assert(!std::is_void_v<T>, "sb::nullable<T> cannot wrap void");
  static_assert(
    !std::is_reference_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
    "sb::nullable<T> must wrap an unqualified value type T"
  );
  static_assert(
    !detail::is_std_optional_v<T> && !detail::is_sb_nullable_v<T>,
    "sb::nullable<T> must wrap a value type T directly, not a nested std::optional or sb::nullable"
  );
  static_assert(
    !detail::raw_js_value_v<T>,
    "sb::nullable<T> must not wrap a raw js_value_t*"
  );

  using value_type = T;

  std::optional<T> value;

  constexpr nullable() noexcept = default;
  constexpr nullable(std::nullopt_t) noexcept : value(std::nullopt) {}

  constexpr explicit nullable(std::optional<T> v) noexcept(
    std::is_nothrow_move_constructible_v<std::optional<T>>
  )
      : value(std::move(v)) {}

  constexpr explicit nullable(T v) noexcept(std::is_nothrow_move_constructible_v<T>)
      : value(std::move(v)) {}

  constexpr bool
  has_value() const noexcept {
    return value.has_value();
  }
};

template <typename T>
nullable(std::optional<T>) -> nullable<T>;

template <typename T>
nullable(T) -> nullable<T>;

// -----------------------------------------------------------------------------
// Value construction context (`sb::env_t` and `sb::prop`)
// -----------------------------------------------------------------------------

// Constructs a named property descriptor `(name, value)` for `sb::env_t::object(...)`,
// widening narrow integers (`uint8_t`, `uint16_t`, `int8_t`, `int16_t`) and `<= 32`-bit enums
// (preserving signedness) via `detail::normalize_return` so `libjstl`'s `js_create_object` can
// marshal them. Values that `libjstl` still cannot marshal (`long double`, a record without
// `sb::record_type_info`, a custom non-standard range) fail here with a clear diagnostic rather
// than deep inside `jstl.h`.
template <typename T>
inline js_property_t<detail::normalized_return_t<std::decay_t<T>>>
prop(const char *name, T &&value) {
  using norm_t = detail::normalized_return_t<std::decay_t<T>>;
  static_assert(
    !detail::is_byte_pointer_v<norm_t>,
    "sb::prop does not accept a uint8_t pointer: libjstl would read it as a NUL-terminated UTF-8 string and over-read a byte buffer; pass sb::borrowed_bytes(ptr, len) for bytes or reinterpret_cast<const char *>(ptr) for a UTF-8 C string"
  );
  static_assert(
    !std::is_array_v<std::remove_cvref_t<T>> || detail::is_char_array_v<std::remove_cvref_t<T>>,
    "sb::prop does not accept a non-char C array: it would decay to a pointer that libjstl marshals as an opaque external; pass sb::to_js(env, array) (JS Array) or a std::vector / std::span"
  );
  static_assert(!detail::has_two_js_forms<norm_t>(), "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>");
  static_assert(
    !detail::js_type_info_declared_late<norm_t>(),
    "sb::prop: js_type_info_t<T> was specialized after SimplyBare first converted T in this translation unit, so its earlier 'no type info' answer is cached; declare js_type_info_t<T> : sb::record_type_info<T> right after sb::converter<T>, before any code converts T"
  );
  static_assert(
    detail::libjstl_marshals_v<norm_t> || detail::js_type_info_declared_late<norm_t>(),
    "sb::prop: libjstl has no js_type_info_t for this value; pass sb::to_js(env, value) (records, ranges) or cast it to a libjstl type"
  );
  return js_property_t<detail::normalized_return_t<std::decay_t<T>>>(
    name, detail::normalize_return(std::forward<T>(value))
  );
}

// Thin, zero-overhead JS-thread value builder wrapping `js_env_t *`.
//
// Thread-affinity rule: `sb::env_t` may only be constructed and used on the JS thread (inside
// synchronous addon exports, `sb::channel` `ToJs` / `on_deliver` callbacks, or `sb::async_context`
// `ToJs` callbacks). Implicitly converts back to `js_env_t *` for interop with helpers taking
// raw `js_env_t *`.
struct env_t {
  js_env_t *raw;

  // Wraps `env` (`SB_LIFETIMEBOUND` warns if `env_t` outlives a temporary `env` provider).
  constexpr explicit env_t(js_env_t *env SB_LIFETIMEBOUND) noexcept : raw(env) {}

  // Implicit conversion to `js_env_t *` so `sb::env_t` can be passed directly to `libjs` or
  // SimplyBare helpers expecting `js_env_t *`.
  constexpr
  operator js_env_t *() const noexcept {
    return raw;
  }

  // Returns the JS `null` singleton typed as `js_object_t` (`typeof null === 'object'` in JS,
  // allowing functions returning `js_object_t` to return `js.null()` on "not found" outcomes).
  js_object_t
  null() const {
    js_object_t out;
    detail::check_js(js_get_null(raw, out));
    return out;
  }

  // Returns the JS `undefined` singleton wrapped in `js_handle_t`.
  js_handle_t
  undefined() const {
    js_value_t *out = nullptr;
    detail::check_js(js_get_undefined(raw, &out));
    return js_handle_t(out);
  }

  // Allocates a plain JS Object `{ ... }` and populates all `sb::prop(key, val)` properties
  // in one checked `libjstl` call. Throws `js_pending_exception` immediately if allocation or
  // any property marshalling fails.
  template <typename... Props>
  js_object_t
  object(Props &&...props) const {
    js_object_t out;
    detail::check_js(js_create_object(raw, out, std::forward<Props>(props)...));
    return out;
  }

  // Assigns `target[name] = value` with checked error propagation.
  template <typename V>
  void
  set(js_object_t const &target, const char *name, V &&value) const {
    // `libjstl` marshals `value` itself here, so refuse a record whose converter and late
    // hand-written `js_type_info_t` would give two JS forms (see `detail::has_two_js_forms`).
    static_assert(
      !detail::has_two_js_forms<detail::normalized_return_t<std::decay_t<V>>>(),
      "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>"
    );
    detail::check_js(js_set_property(raw, target, name, std::forward<V>(value)));
  }

  // Reads `source[name]` and unmarshals it into `T` via `sb::from_js<T>(raw, prop_val)`.
  template <typename T>
  T
  get(js_object_t const &source, const char *name) const {
    js_value_t *prop_val = nullptr;
    detail::check_js(
      js_get_named_property(raw, static_cast<js_value_t *>(source), name, &prop_val)
    );
    return from_js<T>(raw, prop_val);
  }

  // Constructs a JS `Error` object without throwing it on `env` (used to pass `(err, null)` to
  // Node-style async callbacks in `sb::async_context`; `libjstl` provides `js_create_error`,
  // including a `std::string` overload in `<jstl.h>` at `27cb687` and `<jstl/std.h>` in `d38e6bb`).
  js_object_t
  error(const char *message) const {
    js_object_t out;
    detail::check_js(js_create_error(raw, message, out));
    return out;
  }

  // Convenience `std::string` overload for `error(const char *)`.
  js_object_t
  error(std::string const &message) const {
    return error(message.c_str());
  }

  // Allocates a JS `Uint8Array` of length `len` and copies `[data, data + len)` into it
  // (`libjstl` provides `js_create_typedarray` overloads returning `int` status codes).
  // `detail::check_js` aborts before `std::copy_n` if allocation fails, and `if (len > 0)`
  // avoids passing a null `data` pointer from an empty span or vector to `std::copy_n`
  // (which would be undefined behavior even for zero bytes).
  js_typedarray_t<uint8_t>
  bytes(const uint8_t *data, size_t len) const {
    uint8_t *view = nullptr;
    js_typedarray_t<uint8_t> out;
    detail::check_js(js_create_typedarray(raw, len, view, out));
    if (len > 0) std::copy_n(data, len, view);
    return out;
  }

  // Copies a borrowed byte slice (`std::span<const uint8_t>`) into a fresh JS `Uint8Array`.
  js_typedarray_t<uint8_t>
  bytes(std::span<const uint8_t> span) const {
    return bytes(span.data(), span.size());
  }

  // Copies a `std::vector<uint8_t>` into a fresh JS `Uint8Array`.
  js_typedarray_t<uint8_t>
  bytes(std::vector<uint8_t> const &vec) const {
    return bytes(vec.data(), vec.size());
  }

  // Copies an `sb::owned_bytes` cross-thread byte snapshot into a fresh JS `Uint8Array`.
  js_typedarray_t<uint8_t>
  bytes(owned_bytes const &buf) const {
    return bytes(buf.data(), buf.size());
  }

  // Deliberately omits an `env_t::nullable(...)` helper: `T | null` values are written as
  // `sb::nullable(opt)` (passed to `sb::prop`, `sb::to_js`, or returned directly), so every
  // nullable value goes through `sb::to_js`'s checks (for example rejecting
  // `sb::nullable<uint64_t>` rather than silently rounding values above `2^53 - 1` into `Number`).
};

// Open traits template letting platform adapters teach `sb::map_to_vector` how to query the
// pre-allocation capacity of non-standard range types without hardcoding platform method names
// in `value.h`. By default, any range exposing `.size()` is supported.
template <typename Range>
struct range_traits {
  static constexpr bool has_size = requires(Range const &r) { r.size(); };

  static size_t
  size(Range const &r)
    requires has_size
  {
    return static_cast<size_t>(r.size());
  }
};

namespace detail {

namespace adl_range {

using std::begin;

template <typename Range>
constexpr auto
adl_begin(Range &range) -> decltype(begin(range)) {
  return begin(range);
}

} // namespace adl_range

template <typename Range>
concept has_range_begin =
  requires(Range &r) { *r.begin(); } ||
  requires(Range &r) { *adl_range::adl_begin(r); };

// Obtains the begin iterator of either member-`.begin()` ranges or argument-dependent lookup
// (ADL) / `std::begin` ranges.
template <typename Range>
  requires has_range_begin<Range>
inline auto
range_begin(Range &range) {
  if constexpr (requires { range.begin(); }) {
    return range.begin();
  } else {
    return adl_range::adl_begin(range);
  }
}

} // namespace detail

// Maps every element of `range` through `fn` into a `std::vector<out_t>` (marshalled by
// `libjstl` into a JS `Array`), calling `out.reserve(...)` to request at least `size(range)`
// capacity when `sb::range_traits<std::remove_cvref_t<Range>>::has_size` is true.
template <typename Range, typename Fn>
inline auto
map_to_vector(Range &&range, Fn &&fn) {
  using elem_t = decltype(*detail::range_begin(range));
  using out_t = std::decay_t<std::invoke_result_t<Fn &, elem_t>>;
  using traits_t = range_traits<std::remove_cvref_t<Range>>;
  std::vector<out_t> out;
  if constexpr (traits_t::has_size) {
    out.reserve(traits_t::size(range));
  }
  for (auto &&item : range) {
    out.push_back(fn(std::forward<decltype(item)>(item)));
  }
  return out;
}

// -----------------------------------------------------------------------------
// Declarative conversion extension points (`sb::converter<T>`, `sb::to_js`,
// `sb::from_js<T>`, `sb::record_type_info<T>`)
// -----------------------------------------------------------------------------

namespace detail {

// Detects whether `sb::converter<U>::to_js(env_t, ValRef)` is defined.
template <typename U, typename ValRef = U const &>
concept has_converter_to_js = requires(env_t js, ValRef val) {
  converter<U>::to_js(js, std::forward<ValRef>(val));
};

// Detects whether `sb::converter<U>::from_js` is defined (taking either `js_object_t const &`
// or raw `js_value_t *`).
template <typename U>
concept has_converter_from_js =
  requires(env_t js, js_object_t const &obj) {
    { converter<U>::from_js(js, obj) } -> std::same_as<U>;
  } ||
  requires(env_t js, js_value_t *val) {
    { converter<U>::from_js(js, val) } -> std::same_as<U>;
  };

// True when `T` is a range (iterable via `detail::range_begin`) that `sb::to_js` maps
// element-by-element into a JS `Array` (`std::vector`). String and byte-buffer types are
// excluded because their JS form is a `string` or a `Uint8Array`, not an element array.
// (`std::string`, `std::span<T, N>` of any extent and C `char` arrays never get here: `sb::to_js`
// resolves them earlier through `libjstl`, the fixed-extent-span step or the byte branch; a
// span that is none of those is refused rather than turned into an `Array`.)
template <typename T>
concept is_convertible_range =
  !is_string_view_v<std::remove_cvref_t<T>> &&
  !is_span_v<std::remove_cvref_t<T>> &&
  !std::same_as<std::remove_cvref_t<T>, owned_bytes> &&
  requires(T &r) {
    *detail::range_begin(r);
  };

// Self-contained conversion results. A value produced from `sb::to_js`'s input (a converter's
// record, or an element of a tuple or range) may borrow memory from that input — for example a
// `std::span` over a member vector, a `const char *` into a member string or `char[N]` element,
// or a `libjstl` buffer span (`js_typedarray_span_t`, `js_arraybuffer_span_t`, `_of_t`). When
// the input is a temporary (returned by value from a getter, `sb::call`, or async operation),
// it dies as soon as `sb::to_js` returns, so any non-owning view would dangle before `libjstl`
// marshals it.
//
// Rather than enumerating view types, `is_self_contained` whitelists results known to own their
// data: arithmetic scalars and enums, 64-bit `BigInt`s, `js_handle_t` subclasses,
// `std::basic_string`, `std::shared_ptr` / `std::unique_ptr`, and vectors, arrays, or tuples of
// self-contained elements. Anything else is marshalled into a `js_handle_t` immediately while
// the source object is still alive. Raw object pointers in converter results are rejected
// outright (`has_object_pointer`).
template <typename T>
consteval bool
is_self_contained() {
  if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>) {
    return true;
  } else if constexpr (
    std::same_as<T, js_bigint64_t> || std::same_as<T, js_biguint64_t> ||
    std::derived_from<T, js_handle_t> || is_basic_string_v<T>
  ) {
    return true;
  } else if constexpr (requires { typename T::element_type; } && !is_span_v<T>) {
    // `std::shared_ptr<E>` / `std::unique_ptr<E>`: own their object (`libjstl` wraps the
    // smart pointer on the heap in a JS external with a finalizer).
    return std::same_as<T, std::shared_ptr<typename T::element_type>> ||
           std::same_as<T, std::unique_ptr<typename T::element_type>>;
  } else if constexpr (is_std_vector_v<T> || is_std_array_v<T>) {
    return is_self_contained<typename T::value_type>();
  } else if constexpr (is_std_tuple_v<T>) {
    return []<typename... E>(std::tuple<E...> *) {
      return (is_self_contained<E>() && ...);
    }(static_cast<T *>(nullptr));
  } else {
    return false;
  }
}

// True when `T` holds a raw object pointer anywhere `sb::to_js` visits: directly, or inside
// `sb::nullable`, `std::optional`, a tuple, a C array, a `std::span`, or any range accepted by
// `is_convertible_range`. `libjstl` marshals `E *` as a non-owning `external`; returned from a
// converter, a pointer into the record would dangle once a temporary record is destroyed, and
// types cannot distinguish that from a pointer to a longer-lived object, so converters must
// return a typed JS handle (such as `sb::box::wrap`) instead. String pointers (`char *`,
// `const char *`, `utf8_t *`, `utf16_t *`, `signature == js_string` in `libjstl`) copy text
// rather than wrapping an address and are handled by `is_self_contained`.
template <typename T>
consteval bool
has_object_pointer() {
  if constexpr (std::is_pointer_v<T>) {
    return !is_string_pointer<std::remove_cv_t<T>>() &&
           !std::same_as<std::remove_cv_t<std::remove_pointer_t<T>>, char>;
  } else if constexpr (is_sb_nullable_v<T> || is_std_optional_v<T>) {
    return has_object_pointer<typename T::value_type>();
  } else if constexpr (std::is_array_v<T>) {
    return has_object_pointer<std::remove_cv_t<std::remove_extent_t<T>>>();
  } else if constexpr (is_std_tuple_v<T>) {
    return []<typename... E>(std::tuple<E...> *) {
      return (has_object_pointer<E>() || ...);
    }(static_cast<T *>(nullptr));
  } else if constexpr (is_span_v<T>) {
    return has_object_pointer<std::remove_cv_t<typename T::element_type>>();
  } else if constexpr (is_convertible_range<T>) {
    return has_object_pointer<std::remove_cvref_t<decltype(*range_begin(std::declval<T &>()))>>();
  } else {
    return false;
  }
}

// Marshals any value `libjstl` can marshal into an untyped `js_handle_t` (after
// `detail::normalize_return` widening). Used wherever one slot must hold "any JS value": the
// engaged branch of `sb::nullable<T>`, and the result slot of `sb::async_context`.
template <typename V>
inline js_handle_t
marshall_to_handle(js_env_t *env, V &&value) {
  using norm_t = normalized_return_t<V>;
  static_assert(
    !is_byte_pointer_v<norm_t>,
    "sb: a uint8_t pointer would be read as a NUL-terminated UTF-8 string and over-read a byte buffer; return sb::borrowed_bytes(ptr, len) for bytes or reinterpret_cast<const char *>(ptr) for a UTF-8 C string"
  );
  static_assert(!has_two_js_forms<norm_t>(), "sb: this record has an sb::converter<T> and also a hand-written js_type_info_t<T> (declared after T was first converted), so sb::to_js and libjstl would give it two different JS forms; give a record js_type_info_t only through sb::record_type_info<T>");
  static_assert(
    !js_type_info_declared_late<norm_t>(),
    "sb: js_type_info_t<T> was specialized after SimplyBare first converted T in this translation unit, so its earlier 'no type info' answer is cached; declare js_type_info_t<T> : sb::record_type_info<T> right after sb::converter<T>, before any code converts T"
  );
  static_assert(
    libjstl_marshals_v<norm_t> || js_type_info_declared_late<norm_t>(),
    "sb: this value has no libjstl js_type_info_t, so it has no JS form to marshal; convert it with sb::to_js first or cast it to a libjstl type"
  );
  norm_t normalized = normalize_return(std::forward<V>(value));
  js_value_t *out = nullptr;
  check_js(js_type_info_t<norm_t>::template marshall<js_type_options_t{}>(env, normalized, out));
  return js_handle_t(out);
}

// Callable object implementing `sb::to_js(env, value)`.
//
// Why `sb::to_js` is a stateless `constexpr` function object rather than a function template:
//   1. Can be called directly as `sb::to_js(env, val)` for single records, ranges, byte spans,
//      `owned_bytes`, `nullable<T>`, or fast-call scalars and pointers.
//   2. Can also be passed as a single non-type template argument (`auto ToJs = sb::to_js`) to
//      `sb::async_context`, `sb::winrt::async`, and `sb::channel` without naming `T`.
//   3. Preserves V8 fast-call signatures: when `T` is a fast-call scalar, narrow integer, enum,
//      64-bit `BigInt`, or `Wrapper *` pointer, `sb::to_js(env, val)` returns the unboxed
//      `detail::normalized_return_t<T>` value directly rather than boxing it into `js_handle_t`.
//
// Dispatch order:
//   1. Refused outright: raw `js_value_t *`, `std::optional<T>`, `uint64_t` / `int64_t`,
//      `uint8_t *`, and `std::basic_string_view` (`libjstl` `27cb687` has no `js_type_info_t`
//      for `std::string_view`, while `d38e6bb`'s `<jstl/std.h>` defines a marshal-only one;
//      `sb::to_js` requires an owning `std::string` or null-terminated `const char *`).
//   2. `sb::converter<T>` for an eligible record type: its result is passed back through
//      `sb::to_js`, rejected if it contains a raw object pointer (`has_object_pointer`), and
//      marshalled into `js_handle_t` immediately unless `is_self_contained` holds.
//   3. Byte buffers (`owned_bytes`, `borrowed_bytes`, `std::span<uint8_t>`) -> `Uint8Array`.
//   4. `sb::nullable<T>` -> JS `null` or the converted value.
//   5. C `char` arrays -> `const char *` (null-terminated C-string semantics; pass
//      `std::string(ptr, len)` to preserve embedded `'\0'` bytes). Other C arrays take step 8.
//   6. Anything `libjstl` marshals directly (`detail::to_js_direct` after widening) -> returned
//      unchanged, keeping `libjstl`'s fast-call signature.
//   7. Other `std::tuple`s -> element-wise `sb::to_js` tuple (marshalled in place if not
//      self-contained).
//   8. Other ranges (`std::vector<MyRecord>`, `std::vector<uint16_t>`, custom ranges) ->
//      `std::vector` of converted elements (marshalled in place if not self-contained).
//   9. Everything else fails `static_assert` with a specific reason.
struct to_js_fn {
  template <typename T>
  constexpr auto
  operator()(js_env_t *env, T &&value) const {
    using U = std::remove_cvref_t<T>;

    static_assert(
      !raw_js_value_v<U>,
      "sb::to_js does not accept raw js_value_t*; use typed libjstl handles"
    );
    static_assert(
      !is_std_optional_v<U>,
      "std::optional<T> is ambiguous in sb::to_js (JS undefined vs JS null); wrap in sb::nullable(opt) for JS null or pass std::optional<T> directly to libjstl for JS undefined"
    );
    static_assert(
      !std::same_as<U, uint64_t> && !std::same_as<U, int64_t>,
      "64-bit integers (uint64_t / int64_t) are ambiguous in sb::to_js (53-bit JS Number vs 64-bit BigInt); cast explicitly to double for Number or js_biguint64_t / js_bigint64_t for BigInt"
    );
    static_assert(
      !is_byte_pointer_v<U>,
      "sb::to_js does not accept a uint8_t pointer: libjstl would read it as a NUL-terminated UTF-8 string and over-read a byte buffer; pass sb::borrowed_bytes(ptr, len) for bytes (Uint8Array) or reinterpret_cast<const char *>(ptr) for a UTF-8 C string"
    );
    static_assert(
      !is_string_view_v<U>,
      "sb::to_js does not accept std::string_view: libjstl (27cb687) has no js_type_info_t for it; pass std::string(view) (or a NUL-terminated const char *)"
    );

    if constexpr (is_fixed_extent_span_v<U>) {
      // `std::span<E, N>` (e.g. CTAD `std::span{byte_array}`): `libjstl` and the byte branch take
      // only dynamic-extent spans, so convert as the same view with dynamic extent (a byte span
      // becomes a `Uint8Array`, an `int32_t` span an `Int32Array`), never as a range of numbers.
      return (*this)(env, std::span<typename U::element_type>(value));
    } else if constexpr (has_converter_to_js<U, T>) {
      static_assert(
        eligible_converter_type<U>,
        "sb::converter<T> may only be specialized for user/domain class/struct record types that have no js_type_info_t of their own: never primitives, enums, pointers, std::optional, std::shared_ptr, std::vector, std::string or libjstl handles (whose JS form and V8 Fast-API signature libjstl fixes), and never a record with a hand-written js_type_info_t (a record reaches js_type_info_t only through sb::record_type_info<T>, which delegates to the converter)"
      );
      using conv_ret_t = decltype(converter<U>::to_js(env_t{env}, std::forward<T>(value)));
      static_assert(
        !std::is_void_v<conv_ret_t> && !raw_js_value_v<conv_ret_t>,
        "sb::converter<T>::to_js must return a non-void typed libjstl handle or C++ value, never raw js_value_t*"
      );
      static_assert(
        !std::same_as<std::remove_cvref_t<conv_ret_t>, U>,
        "sb::converter<T>::to_js must return the JS-facing value (a handle, scalar, string, range...), not T itself"
      );
      // The converter's result goes through `sb::to_js` again so narrow integers and enums are
      // widened, nested record ranges are mapped, and disallowed types (`long double`,
      // `uint64_t`, `std::optional`) are diagnosed at the converter rather than at marshalling.
      using converted_t =
        decltype((*this)(env, converter<U>::to_js(env_t{env}, std::forward<T>(value))));
      // Asked of the converter's own result (before the `sb::nullable` branch could turn a
      // pointer into an external) and of the converted one.
      static_assert(
        !has_object_pointer<std::remove_cvref_t<conv_ret_t>>() &&
          !has_object_pointer<std::remove_cvref_t<converted_t>>(),
        "sb::converter<T>::to_js must not return a raw object pointer (libjstl would make it an external pointing into the record, which dangles once a temporary record is destroyed); return a wrapper handle (e.g. sb::box::wrap) or an owning value"
      );
      if constexpr (is_self_contained<converted_t>()) {
        return (*this)(env, converter<U>::to_js(env_t{env}, std::forward<T>(value)));
      } else {
        // Possibly a view into the record (`detail::is_self_contained`): marshal it into a JS
        // value now, while `value` (maybe a temporary that dies when this call returns) is alive.
        return marshall_to_handle(
          env, (*this)(env, converter<U>::to_js(env_t{env}, std::forward<T>(value)))
        );
      }
    } else if constexpr (
      std::same_as<U, owned_bytes> ||
      std::same_as<U, borrowed_bytes> ||
      std::same_as<U, std::span<uint8_t>>
    ) {
      return env_t{env}.bytes(value);
    } else if constexpr (is_sb_nullable_v<U>) {
      if (!value.value.has_value()) {
        return js_handle_t(static_cast<js_value_t *>(env_t{env}.null()));
      }
      return marshall_to_handle(env, (*this)(env, *std::forward<T>(value).value));
    } else if constexpr (is_char_array_v<U>) {
      // C-string semantics for every `char` array, const or not: the string ends at the first
      // `'\0'`. A `const char[N]` cannot be told apart from a fixed-size `char` member buffer
      // accessed through `const &`, where `<jstl.h>`'s `N - 1` length would pad with trailing
      // `'\0'` characters; callers needing embedded `'\0'` bytes pass `std::string(ptr, len)`.
      (void) env;
      return static_cast<const char *>(value);
    } else if constexpr (!std::is_array_v<U> && to_js_direct<normalized_return_t<U>>) {
      // (Other C arrays are excluded: `normalized_return_t` decays them to `E *`, which `libjstl`
      // would marshal as an opaque `external` pointing at the caller's array; they take the
      // range branch below and become a JS `Array`.)
      static_assert(
        std::is_constructible_v<normalized_return_t<U>, decltype(normalize_return(std::declval<T>()))>,
        "sb::to_js: this value is move-only (e.g. std::unique_ptr) and was passed as an lvalue; pass std::move(value)"
      );
      (void) env;
      return normalize_return(std::forward<T>(value));
    } else if constexpr (is_std_tuple_v<U>) {
      // A tuple `libjstl` cannot take as it is (an addon record or a `uint16_t` inside):
      // convert each element, keeping the positions, so it still becomes a JS `Array`. An element
      // result may point into the tuple (a `char[N]` element becomes a `const char *` into it), so
      // unless every result is self-contained the converted tuple is marshalled here, while a
      // temporary tuple is still alive.
      auto convert = [env](auto &&...items) {
        return std::tuple<std::decay_t<decltype(to_js_fn{}(env, std::forward<decltype(items)>(items)))>...>(
          to_js_fn{}(env, std::forward<decltype(items)>(items))...
        );
      };
      // (No object-pointer refusal here, unlike the converter branch: a pointer element is copied
      // out of the tuple by value and points wherever it pointed before, never into the tuple.
      // Only a converter can hand back a pointer into memory that `sb::to_js` is about to drop.)
      using converted_t = decltype(std::apply(convert, std::forward<T>(value)));
      if constexpr (is_self_contained<converted_t>()) {
        return std::apply(convert, std::forward<T>(value));
      } else {
        return marshall_to_handle(env, std::apply(convert, std::forward<T>(value)));
      }
    } else if constexpr (is_convertible_range<T>) {
      // Same rule as for tuples: element results that may point into the (possibly temporary)
      // range are marshalled while it is alive.
      auto convert_all = [env](auto &&range) {
        return map_to_vector(std::forward<decltype(range)>(range), [env](auto &&item) {
          return to_js_fn{}(env, std::forward<decltype(item)>(item));
        });
      };
      using converted_t = decltype(convert_all(std::forward<T>(value)));
      if constexpr (is_self_contained<converted_t>()) {
        return convert_all(std::forward<T>(value));
      } else {
        return marshall_to_handle(env, convert_all(std::forward<T>(value)));
      }
    } else if constexpr (
      std::is_pointer_v<U> &&
      (std::is_const_v<std::remove_pointer_t<U>> || std::is_volatile_v<std::remove_pointer_t<U>>)
    ) {
      static_assert(
        always_false_v<U>,
        "sb::to_js: libjstl marshals a T * as an external through reinterpret_cast<void *>, which a pointer to const cannot do (nor one to volatile); pass a non-const Wrapper * (or a const char * for a string)"
      );
    } else if constexpr (std::is_arithmetic_v<U>) {
      static_assert(
        always_false_v<U>,
        "sb::to_js: libjstl has no js_type_info_t for this arithmetic type (e.g. float, long double, char, char16_t, or long long where int64_t is long); cast explicitly to double, int32_t, uint32_t, js_bigint64_t or js_biguint64_t"
      );
    } else {
      static_assert(
        always_false_v<U>,
        "Type T is not convertible by sb::to_js; specialize sb::converter<T> for custom record types"
      );
    }
  }
};

} // namespace detail

// Unified C++ -> JS converter callable (`sb::to_js(env, val)` and `auto ToJs = sb::to_js`).
inline constexpr detail::to_js_fn to_js{};

// Unified JS -> C++ converter function (`sb::from_js<T>(env, js_val)`).
//
// Supports:
//   - Any custom record `T` with `sb::converter<T>::from_js(sb::env_t, js_object_t const &)`
//     (automatically validating `js_is_object` before invoking `converter<T>::from_js`).
//   - `sb::owned_bytes` (copied from a JS `Uint8Array`) and `sb::nullable<U>` (`null` or
//     `undefined` -> `std::nullopt`, otherwise `sb::from_js<U>`).
//   - `std::vector<E>` for any element type `E` supported by `sb::from_js<E>`.
//   - All `libjstl`-unmarshallable scalars, strings, spans, tuples, and `Wrapper *` pointers,
//     plus <=32-bit C++ enums.
template <typename T, typename JsVal>
inline T
from_js(js_env_t *env, JsVal const &value) {
  static_assert(
    !std::is_void_v<T> && !std::is_reference_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
    "sb::from_js<T> requires a non-void, non-reference, unqualified target type T"
  );
  static_assert(
    !detail::raw_js_value_v<T>,
    "sb::from_js<T> must not target raw js_value_t*; use typed libjstl handles"
  );
  static_assert(
    !detail::is_std_optional_v<T>,
    "std::optional<T> is ambiguous in sb::from_js<T> (JS undefined vs JS null); use sb::from_js<sb::nullable<T>> for JS null|undefined or libjstl parameter unmarshalling for JS undefined"
  );
  static_assert(
    !std::same_as<T, uint64_t> && !std::same_as<T, int64_t>,
    "64-bit integers (uint64_t / int64_t) are ambiguous in sb::from_js<T> (53-bit JS Number vs 64-bit BigInt); use double for Number or js_biguint64_t / js_bigint64_t for BigInt"
  );
  // Raw string pointers (`char *`, `utf8_t *` = `uint8_t *`, `utf16_t *` — Unicode
  // Transformation Format (16-bit, UTF-16)): SimplyBare intentionally rejects unmarshalling raw
  // string pointers (pinned `libjstl` `27cb687` unmarshals mutable `char *` / `utf8_t *` /
  // `utf16_t *` into an unowned `new[]` buffer, `libjstl` `d38e6bb` omits `unmarshall` on all raw string pointers,
  // and `uint8_t *` in an addon usually means raw bytes); callers unmarshal text as
  // `std::string` / `std::u16string` and bytes as `sb::owned_bytes`.
  static_assert(
    !detail::is_string_pointer<T>(),
    "sb::from_js<T> does not return raw string pointers (char *, uint8_t *, utf16_t *): libjstl would allocate an unowned new[] buffer; use std::string for text or sb::owned_bytes for bytes"
  );

  js_value_t *raw_val = static_cast<js_value_t *>(value);

  if constexpr (detail::has_converter_from_js<T>) {
    static_assert(
      detail::eligible_converter_type<T>,
      "sb::converter<T> may only be specialized for user/domain class/struct record types that have no js_type_info_t of their own: never primitives, enums, pointers, std::optional, std::shared_ptr, std::vector, std::string or libjstl handles (whose JS form and V8 Fast-API signature libjstl fixes), and never a record with a hand-written js_type_info_t (a record reaches js_type_info_t only through sb::record_type_info<T>, which delegates to the converter)"
    );
    if constexpr (requires(env_t js, js_object_t const &obj) {
                    { converter<T>::from_js(js, obj) } -> std::same_as<T>;
                  }) {
      js_object_t obj;
      detail::check_js(
        js_type_info_t<js_object_t>::template unmarshall<js_type_options_t{}>(env, raw_val, obj)
      );
      return converter<T>::from_js(env_t{env}, obj);
    } else {
      return converter<T>::from_js(env_t{env}, raw_val);
    }
  } else if constexpr (std::same_as<T, owned_bytes>) {
    std::span<uint8_t> view;
    detail::check_js(
      js_type_info_t<std::span<uint8_t>>::template unmarshall<js_type_options_t{}>(
        env, raw_val, view
      )
    );
    return owned_bytes(borrowed_bytes(view.data(), view.size()));
  } else if constexpr (detail::is_sb_nullable_v<T>) {
    bool is_null = false;
    detail::check_js(js_is_null(env, raw_val, &is_null));
    if (is_null) return T{std::nullopt};

    bool is_undef = false;
    detail::check_js(js_is_undefined(env, raw_val, &is_undef));
    if (is_undef) return T{std::nullopt};

    using inner_t = typename T::value_type;
    return T{from_js<inner_t>(env, raw_val)};
  } else if constexpr (detail::is_std_vector_v<T>) {
    using elem_t = typename T::value_type;
    detail::check_js(js_check_value<js_is_array>(env, raw_val, "array"));

    uint32_t len = 0;
    detail::check_js(js_get_array_length(env, raw_val, &len));

    std::vector<js_value_t *> elements(len);
    detail::check_js(js_get_array_elements(env, raw_val, elements.data(), len, 0, &len));

    std::vector<elem_t> out;
    out.reserve(len);
    for (uint32_t i = 0; i < len; ++i) {
      out.push_back(from_js<elem_t>(env, elements[i]));
    }
    return out;
  } else if constexpr (detail::is_small_enum_v<T>) {
    using raw_int_t = std::conditional_t<std::is_signed_v<std::underlying_type_t<T>>, int32_t, uint32_t>;
    raw_int_t raw_int{};
    detail::check_js(
      js_type_info_t<raw_int_t>::template unmarshall<js_type_options_t{}>(env, raw_val, raw_int)
    );
    return static_cast<T>(raw_int);
  } else if constexpr (!detail::from_js_elements_ok_v<T>) {
    // `libjstl`'s `std::array` and `std::tuple` `unmarshall` recurse directly into element
    // types without SimplyBare's disambiguation rules and fail inside `libjstl` when an
    // element lacks `unmarshall`. Checked up front (`std::array<uint64_t, 2>` and
    // `std::tuple<std::optional<int32_t>>` are rejected like their elements, and
    // `std::array<long double, 2>` or `std::span<const T>` via `detail::libjstl_unmarshals_v`).
    static_assert(
      detail::from_js_elements_ok_v<T>,
      "sb::from_js<T>: T contains a type with two JS forms (std::optional, uint64_t / int64_t) or a raw string / byte pointer (char *, uint8_t *, utf16_t *: libjstl would allocate an unowned new[] buffer); use sb::nullable<V>, double / js_biguint64_t / js_bigint64_t, std::string or sb::owned_bytes for that element"
    );
    return T{};
  } else if constexpr (!detail::libjstl_unmarshals_v<T>) {
    // Separate branch so `libjstl_unmarshals_v<T>` is never even instantiated for a `T` refused
    // above.
    static_assert(
      detail::libjstl_unmarshals_v<T>,
      "sb::from_js<T>: libjstl cannot unmarshal T or one of its elements (no js_type_info_t, or an output-only type such as std::span<const T>, const char[N] or const T[N])"
    );
    return T{};
  } else if constexpr (requires(T &out) {
                         js_type_info_t<T>::template unmarshall<js_type_options_t{}>(
                           env, raw_val, out
                         );
                       }) {
    T out{};
    detail::check_js(
      js_type_info_t<T>::template unmarshall<js_type_options_t{}>(env, raw_val, out)
    );
    return out;
  } else {
    static_assert(
      detail::always_false_v<T>,
      "Type T cannot be unmarshalled by sb::from_js<T>; specialize sb::converter<T>::from_js for custom record types"
    );
  }
}

// Opt-in base struct bridging a custom record `T` (with `sb::converter<T>`) into `libjstl`'s
// `js_type_info_t<T>`:
//   template <>
//   struct js_type_info_t<MyRecord> : sb::record_type_info<MyRecord> {};
//
// Why `record_type_info<T>` is explicitly opt-in per record type:
//   1. `libjstl` reads `js_type_info_t<T>::signature` to emit fast-call signatures (`js_int32`,
//      `js_uint32`, `js_boolean`, `js_float64`, `js_biguint64`, `js_external` for `Wrapper *`).
//      A blanket partial specialization of `js_type_info_t<T>` could introduce partial-ordering
//      ambiguities or downgrade fast-call types to `signature = js_object`.
//   2. `record_type_info<T>` enforces `detail::record_eligible_type<T>` so it cannot be applied
//      to scalars, enums, pointers (`Wrapper *`), `sb::box`, `sb::closable`, `sb::nullable`,
//      `sb::owned_bytes`, or `std::optional`.
//   3. It derives from `detail::record_type_info_base`, letting `sb::to_js` distinguish addon
//      records from types `libjstl` marshals itself.
//
// Note: while an explicit specialization `js_type_info_t<X> : record_type_info<X>` is being
// defined, nothing can ask whether `libjstl` already had a partial specialization for `X`
// (such as `std::vector<Foo>` or `std::shared_ptr<Foo>`), and probing `js_type_info_t<X>` here
// would violate GNU Compiler Collection (GCC)'s point-of-instantiation rules. Overriding one of
// `libjstl`'s own container/pointer partial specializations remains the addon's responsibility;
// non-class types are always rejected here.
template <typename T>
struct record_type_info : detail::record_type_info_base {
  static_assert(
    detail::record_eligible_type<T>,
    "sb::record_type_info<T> may only be used for user/domain class/struct record types, never primitives, enums, pointers, std::optional, sb::nullable, sb::owned_bytes or wrapper resources (which would override their signature with js_object and lose V8 Fast API)"
  );
  static_assert(
    detail::has_converter_to_js<T> || detail::has_converter_from_js<T>,
    "sb::record_type_info<T> requires sb::converter<T> to define to_js and/or from_js"
  );

  using type = js_value_t *;

  static constexpr auto signature = js_object;

  template <js_type_options_t options, typename U>
    requires std::same_as<std::remove_cvref_t<U>, T>
  static int
  marshall(js_env_t *env, U &&value, js_value_t *&result) {
    static_assert(
      detail::has_converter_to_js<T, U>,
      "sb::record_type_info<T>::marshall requires sb::converter<T>::to_js"
    );
    try {
      auto converted = sb::to_js(env, std::forward<U>(value));
      using conv_t = std::decay_t<decltype(converted)>;
      return js_type_info_t<conv_t>::template marshall<options>(env, converted, result);
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }

  template <js_type_options_t options>
  static int
  unmarshall(js_env_t *env, js_value_t *value, T &result) {
    static_assert(
      detail::has_converter_from_js<T>,
      "sb::record_type_info<T>::unmarshall requires sb::converter<T>::from_js"
    );
    try {
      result = sb::from_js<T>(env, value);
      return 0;
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }
};

} // namespace sb

// `libjstl` `js_type_info_t` specialization for `sb::nullable<T>` (`T | null` in JS):
// Marshals `std::nullopt` as JS `null` and unmarshals both JS `null` and `undefined` as
// `sb::nullable<T>{std::nullopt}`, delegating non-empty values to `sb::to_js` / `sb::from_js<T>`
// (pinned `libjstl` `27cb687`'s `std::optional<T>` uses `undefined` only; `libjstl` `d38e6bb`'s
// `<jstl/std.h>` uses `null` when `T` is a string, object, or function type and `undefined`
// otherwise).
template <typename T>
struct js_type_info_t<sb::nullable<T>> {
  using type = js_value_t *;

  static constexpr auto signature = js_object;

  template <js_type_options_t options, typename U>
    requires std::same_as<std::remove_cvref_t<U>, sb::nullable<T>>
  static int
  marshall(js_env_t *env, U &&wrapper, js_value_t *&result) {
    if (!wrapper.value.has_value()) {
      return js_get_null(env, &result);
    }
    try {
      auto converted = sb::to_js(env, *std::forward<U>(wrapper).value);
      using conv_t = std::decay_t<decltype(converted)>;
      return js_type_info_t<conv_t>::template marshall<options>(env, converted, result);
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }

  template <js_type_options_t options>
  static int
  unmarshall(js_env_t *env, js_value_t *value, sb::nullable<T> &result) {
    try {
      result = sb::from_js<sb::nullable<T>>(env, value);
      return 0;
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }
};

// `libjstl` type-info specialization for `sb::owned_bytes` (`Uint8Array` in JS):
// Allows `sb::owned_bytes` to be passed directly to `sb::prop`, `std::vector`, or `sb::getter`
// / `sb::setter` / `sb::method` signatures.
template <>
struct js_type_info_t<sb::owned_bytes> {
  using type = js_value_t *;

  static constexpr auto signature = js_object;

  template <js_type_options_t options>
  static int
  marshall(js_env_t *env, sb::owned_bytes const &buf, js_value_t *&result) {
    try {
      auto ta = sb::env_t{env}.bytes(buf);
      return js_type_info_t<js_typedarray_t<uint8_t>>::template marshall<options>(env, ta, result);
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }

  template <js_type_options_t options>
  static int
  unmarshall(js_env_t *env, js_value_t *value, sb::owned_bytes &result) {
    try {
      result = sb::from_js<sb::owned_bytes>(env, value);
      return 0;
    } catch (js_pending_exception_t const &) {
      return -1;
    }
  }
};

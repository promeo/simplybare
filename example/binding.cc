// Platform-neutral SimplyBare example addon: a background byte-frame processor.
//
// Demonstrates SimplyBare's main building blocks working together:
//   - Declarative record conversion (`sb::converter`, `sb::record_type_info`),
//     uniform `T | null` nullability (`sb::nullable`), and narrow integer/enum widening.
//   - Single-owner closable resource lifecycle (`sb::handle_traits`, `sb::closable`,
//     `sb::close_on_gc`) with deterministic teardown ordering.
//   - Cross-thread native-to-JavaScript (JS) event delivery (`sb::channel`, `sb::event`,
//     `sb::unsubscribe`, `sb::owned_bytes`) driven by lazy listener subscription.
//   - Synchronous call boundaries (`sb::init_closable`, `sb::getter`, `sb::method`,
//     `sb::call`) and compile-time V8 fast-call Application Programming Interface (API)
//     signature checking (`sb::assert_fast_api`).
//   - Cancellable one-shot cross-thread async completion (`sb::async_context`) wired to
//     Bare's deferred environment teardown.

#include <atomic>
#include <bare.h>
#include <cassert>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <simplybare/simplybare.h>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>

namespace {

// 8-bit enum widened automatically to `uint32_t` by SimplyBare in constants, properties,
// and V8 fast-call getters, and unmarshalled by `sb::from_js<digest_mode>`.
enum class digest_mode : uint8_t {
  fnv1a = 1,
  xor_fold = 2
};

// Computes a deterministic 32-bit digest using either the FNV-1a non-cryptographic hash
// (with a seed-adjusted offset basis) or a shift-add-exclusive-OR (XOR) fold.
uint32_t
compute_digest(digest_mode mode, uint16_t seed, sb::borrowed_bytes bytes) noexcept {
  if (mode == digest_mode::xor_fold) {
    uint32_t acc = 5381u + seed;
    for (uint8_t b : bytes) {
      acc = ((acc << 5) + acc) ^ b;
    }
    return acc;
  }

  uint32_t hash = 2166136261u ^ seed;
  for (uint8_t b : bytes) {
    hash ^= b;
    hash *= 16777619u;
  }
  return hash;
}

// Options record converted in both directions between JS `{ mode, seed, label }` and C++.
struct processor_options {
  digest_mode mode = digest_mode::fnv1a;
  uint16_t seed = 0;
  sb::nullable<std::string> label{};
};

// Event payload moved from the worker thread to the JS thread via `sb::channel`.
// Declaring all three fields in `payload_members` lets `sb::thread_safe_payload` recursively
// check those declared types at compile time (`sb::owned_bytes` rather than a borrowed span).
struct frame_event {
  uint32_t seq = 0;
  uint32_t digest = 0;
  sb::owned_bytes data{};

  using payload_members = std::tuple<uint32_t, uint32_t, sb::owned_bytes>;
};

// Result record delivered on the JS thread when an async `flush()` barrier completes.
struct flush_summary {
  uint32_t processed = 0;
  uint32_t rolling_digest = 0;
  sb::nullable<std::string> label{};
};

} // namespace

template <>
struct sb::converter<processor_options> {
  static js_object_t
  to_js(sb::env_t js, processor_options const &opts) {
    return js.object(
      sb::prop("mode", opts.mode),
      sb::prop("seed", opts.seed),
      sb::prop("label", opts.label)
    );
  }

  static processor_options
  from_js(sb::env_t js, js_object_t const &obj) {
    // `null` and `undefined` never get here (`sb::nullable` gives the defaults); anything else
    // must be an object before a property is looked up on it: with `NDEBUG` the pinned `libjstl`
    // wraps the value without checking, and `libjs`'s lookup casts it to an object.
    js_value_type_t obj_type;
    sb::detail::check_invariant(js_typeof(js, static_cast<js_value_t *>(obj), &obj_type));
    if (obj_type != js_object) throw_option_error(js, js_throw_type_error, "options must be an object");

    // Each option's JS type is checked before anything converts it: with `NDEBUG` the pinned
    // `libjstl` converts without checking, and `libjs`'s getters require the right type (a
    // number for `js_get_value_double`, a `uint32_t`-representable one for
    // `js_get_value_uint32`). Numbers are read as doubles and range-checked before narrowing.
    double mode_number = double(digest_mode::fnv1a);
    if (read_number_option(js, obj, "mode", mode_number) && mode_number != double(digest_mode::fnv1a) && mode_number != double(digest_mode::xor_fold)) {
      throw_option_error(js, js_throw_range_error, "Invalid digest mode");
    }
    auto mode = digest_mode(uint8_t(mode_number));

    double seed_number = 0;
    if (read_number_option(js, obj, "seed", seed_number) && !(seed_number >= 0 && seed_number <= UINT16_MAX && seed_number == std::trunc(seed_number))) {
      throw_option_error(js, js_throw_range_error, "seed must fit in uint16");
    }
    auto seed = uint16_t(seed_number);

    // One lookup: the value that was checked is the value converted (a getter could return
    // something else the second time).
    js_value_t *label_value;
    js_value_type_t label_type = option_type(js, obj, "label", &label_value);
    sb::nullable<std::string> label{};
    if (label_type == js_string) {
      label.value = sb::from_js<std::string>(js, js_string_t(label_value));
    } else if (label_type != js_undefined && label_type != js_null) {
      throw_option_error(js, js_throw_type_error, "label must be a string");
    }
    return processor_options{mode, seed, std::move(label)};
  }

private:
  [[noreturn]] static void
  throw_option_error(sb::env_t js, int (*thrower)(js_env_t *, const char *, const char *), const char *message) {
    int err = thrower(js, nullptr, message);
    (void) err;
    throw js_pending_exception;
  }

  // The JS type of option `name` (`js_undefined` when it is absent).
  static js_value_type_t
  option_type(sb::env_t js, js_object_t const &obj, const char *name, js_value_t **value = nullptr) {
    js_value_t *v;
    if (js_get_named_property(js, static_cast<js_value_t *>(obj), name, &v) < 0) throw js_pending_exception;
    js_value_type_t type;
    sb::detail::check_invariant(js_typeof(js, v, &type));
    if (value != nullptr) *value = v;
    return type;
  }

  // Reads number option `name` into `result`: `false` (result untouched) when it is `undefined`
  // or `null`, a `TypeError` when it is anything but a number.
  static bool
  read_number_option(sb::env_t js, js_object_t const &obj, const char *name, double &result) {
    js_value_t *value;
    js_value_type_t type = option_type(js, obj, name, &value);
    if (type == js_undefined || type == js_null) return false;
    if (type != js_number) throw_option_error(js, js_throw_type_error, "mode and seed must be numbers");
    sb::detail::check_invariant(js_get_value_double(js, value, &result));
    return true;
  }
};

template <>
struct js_type_info_t<processor_options> : sb::record_type_info<processor_options> {};

template <>
struct sb::converter<frame_event> {
  static js_object_t
  to_js(sb::env_t js, frame_event const &ev) {
    return js.object(
      sb::prop("seq", ev.seq),
      sb::prop("digest", ev.digest),
      sb::prop("data", ev.data)
    );
  }
};

template <>
struct sb::converter<flush_summary> {
  static js_object_t
  to_js(sb::env_t js, flush_summary const &sum) {
    return js.object(
      sb::prop("processed", sum.processed),
      sb::prop("rollingDigest", sum.rolling_digest),
      sb::prop("label", sum.label)
    );
  }
};

namespace {

using frame_emitter_t = sb::channel_emitter<frame_event, sb::unbounded_blocking>;

struct flush_barrier;
using flush_op_ptr = std::shared_ptr<flush_barrier>;

void
cancel_flush(flush_op_ptr &op) noexcept;

using flush_context_t = sb::async_context<flush_summary, flush_op_ptr, sb::to_js, cancel_flush>;

// Lock-free claim token shared between the worker queue, `stop()`, and Bare's teardown hook:
// once enqueued, whichever path claims `pending` first calls `complete_*` on the `async_context`.
struct flush_barrier {
  std::atomic<flush_context_t *> pending{nullptr};

  flush_context_t *
  claim() noexcept {
    return pending.exchange(nullptr, std::memory_order_acq_rel);
  }
};

void
cancel_flush(flush_op_ptr &op) noexcept {
  if (!op) return;
  if (auto *req = op->claim()) {
    req->complete_error("Operation cancelled");
  }
}

class native_processor;

// Resource Acquisition Is Initialization (RAII) revoker stored by `sb::channel` to detach the
// worker thread's frame listener on `removeListener`, `destroy()`, or garbage collection (GC).
class callback_revoker {
public:
  callback_revoker() = default;

  callback_revoker(
    std::weak_ptr<native_processor> owner,
    std::shared_ptr<frame_emitter_t> slot
  ) noexcept
      : owner_(std::move(owner)), slot_(std::move(slot)) {}

  callback_revoker(callback_revoker const &) = delete;
  callback_revoker &
  operator=(callback_revoker const &) = delete;

  callback_revoker(callback_revoker &&other) noexcept
      : owner_(std::move(other.owner_)), slot_(std::move(other.slot_)) {}

  callback_revoker &
  operator=(callback_revoker &&other) noexcept {
    if (this != &other) {
      revoke();
      owner_ = std::move(other.owner_);
      slot_ = std::move(other.slot_);
    }
    return *this;
  }

  ~callback_revoker() {
    revoke();
  }

  void
  revoke() noexcept;

private:
  std::weak_ptr<native_processor> owner_;
  std::shared_ptr<frame_emitter_t> slot_;
};

// Background worker owning a `std::thread` that digests queued byte frames and settles
// queued `flush` barriers in first-in, first-out order.
class native_processor : public std::enable_shared_from_this<native_processor> {
public:
  explicit native_processor(processor_options opts)
      : options_(std::move(opts)), worker_([this] { run(); }) {}

  ~native_processor() {
    stop();
  }

  processor_options const &
  options() const noexcept {
    return options_;
  }

  uint32_t
  processed() const noexcept {
    return processed_.load(std::memory_order_relaxed);
  }

  bool
  enqueue_frame(sb::owned_bytes frame) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) return false;
      queue_.emplace_back(std::move(frame));
    }
    cv_.notify_one();
    return true;
  }

  bool
  enqueue_flush(flush_op_ptr op) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) return false;
      queue_.emplace_back(std::move(op));
    }
    cv_.notify_one();
    return true;
  }

  callback_revoker
  subscribe_frames(frame_emitter_t emit) {
    auto slot = std::make_shared<frame_emitter_t>(std::move(emit));
    {
      std::lock_guard<std::mutex> lock(mu_);
      listener_ = slot;
    }
    return callback_revoker{weak_from_this(), std::move(slot)};
  }

  void
  unsubscribe_slot(std::shared_ptr<frame_emitter_t> const &slot) noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    if (listener_ == slot) {
      listener_.reset();
    }
  }

  void
  stop() noexcept {
    std::deque<work_item> drained;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) return;
      stopping_ = true;
      listener_.reset();
      cv_.notify_all();
    }
    if (worker_.joinable()) {
      worker_.join();
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      drained.swap(queue_);
    }
    for (auto &item : drained) {
      if (auto *op = std::get_if<flush_op_ptr>(&item)) {
        if (*op) {
          if (auto *req = (*op)->claim()) {
            req->complete_error("Processor closed");
          }
        }
      }
    }
  }

private:
  using work_item = std::variant<sb::owned_bytes, flush_op_ptr>;

  void
  run() {
    for (;;) {
      std::optional<work_item> next;
      std::shared_ptr<frame_emitter_t> emit;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
        if (stopping_) return;
        next.emplace(std::move(queue_.front()));
        queue_.pop_front();
        emit = listener_;
      }

      if (auto *bytes = std::get_if<sb::owned_bytes>(&*next)) {
        uint32_t digest = compute_digest(options_.mode, options_.seed, *bytes);
        uint32_t seq = ++seq_;
        rolling_digest_ = (rolling_digest_ * 31u) ^ digest;
        processed_.fetch_add(1, std::memory_order_relaxed);
        if (emit) {
          (*emit)(frame_event{seq, digest, std::move(*bytes)});
        }
      } else if (auto *op = std::get_if<flush_op_ptr>(&*next)) {
        if (*op) {
          if (auto *req = (*op)->claim()) {
            // `complete_with` builds the summary (copying the label) inside the completion guard.
            req->complete_with([&] {
              return flush_summary{processed_.load(std::memory_order_relaxed), rolling_digest_, options_.label};
            });
          }
        }
      }
    }
  }

  processor_options options_;
  std::atomic<uint32_t> processed_{0};
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<work_item> queue_;
  std::shared_ptr<frame_emitter_t> listener_;
  uint32_t seq_ = 0;
  uint32_t rolling_digest_ = 0;
  bool stopping_ = false;
  std::thread worker_;
};

void
callback_revoker::revoke() noexcept {
  if (!slot_) return;
  if (auto locked = owner_.lock()) {
    locked->unsubscribe_slot(slot_);
  }
  slot_.reset();
}

// Strong handle type wrapping `std::shared_ptr<native_processor>` so background tasks never
// retain a raw pointer to the GC-managed `processor_wrap` external.
struct processor_handle {
  std::shared_ptr<native_processor> impl;
};

} // namespace

template <>
struct sb::handle_traits<processor_handle> {
  static constexpr bool has_close_action = true;
  static constexpr bool invalidates_on_close = true;

  static void
  close(processor_handle &h) noexcept {
    if (h.impl) h.impl->stop();
  }
};

namespace {

// Closable JS external wrapper: elects `on_gc = sb::close_on_gc` so unreferenced wrappers stop
// their worker thread on GC, `close()` detaches `on_frame` before stopping `processor_handle`,
// and `refs_` defers `delete this` to the final `release()` across the external and TSFN
// finalizers (TSFN = thread-safe function).
struct processor_wrap : sb::closable<processor_wrap, processor_handle> {
  static constexpr const char *name = "Processor";
  static constexpr sb::gc_policy on_gc = sb::close_on_gc;

  using closable::closable;

  sb::channel<callback_revoker, sb::keep_loop_alive, frame_event> on_frame{this};
};

js_external_t<processor_wrap>
processor_init(js_env_t *env, js_receiver_t, sb::nullable<processor_options> opts) {
  return sb::init_closable<processor_wrap>(
    env,
    [&] {
      processor_options resolved = opts.value.value_or(processor_options{});
      return processor_handle{std::make_shared<native_processor>(std::move(resolved))};
    },
    [](processor_wrap *) {}
  );
}

uint32_t
processor_processed_impl(processor_handle const &h) noexcept {
  return h.impl->processed();
}

digest_mode
processor_mode_impl(processor_handle const &h) noexcept {
  return h.impl->options().mode;
}

processor_options
processor_options_impl(processor_handle const &h) {
  return h.impl->options();
}

void
processor_push_impl(js_env_t *env, processor_handle &h, std::span<uint8_t> bytes) {
  sb::owned_bytes copy(sb::borrowed_bytes(bytes.data(), bytes.size()));
  if (!h.impl->enqueue_frame(std::move(copy))) {
    sb::fail<void>(env, "Processor is closed");
  }
}

callback_revoker
attach_on_frame(processor_handle &h, frame_emitter_t emit) {
  return h.impl->subscribe_frames(std::move(emit));
}

void
processor_flush(
  js_env_t *env,
  js_receiver_t,
  processor_wrap *self,
  sb::async_callback_t callback
) {
  sb::call(env, self, [&](js_env_t *e, processor_handle &h) {
    auto op = std::make_shared<flush_barrier>();
    auto req_guard = std::make_unique<flush_context_t>();
    req_guard->operation = op;

    int err = js_create_threadsafe_function<
      flush_context_t::on_result,
      flush_context_t::on_finalize,
      flush_context_t,
      flush_context_t::outcome>(e, callback, 0, 1, req_guard.get(), req_guard->tsfn);
    if (err < 0) throw js_pending_exception;

    auto *req = req_guard.release();
    op->pending.store(req, std::memory_order_release);

    err = js_add_teardown_callback<flush_context_t::on_teardown>(e, req, req->teardown);
    if (err < 0) {
      req->teardown = nullptr;
      req->exiting = true;
      if (op->claim() != nullptr) {
        sb::detail::check_invariant(js_release_threadsafe_function(req->tsfn));
      }
      throw js_pending_exception;
    }

    bool enqueued = false;
    try {
      enqueued = h.impl->enqueue_flush(op);
    } catch (...) {
      if (op->claim() != nullptr) {
        req->exiting = true;
        sb::detail::check_invariant(js_release_threadsafe_function(req->tsfn));
      }
      throw;
    }

    if (!enqueued) {
      if (auto *claimed = op->claim()) {
        claimed->complete_error("Processor closed");
      }
    }
  });
}

// Check at compile time that hot scalar/void exports match libjs's V8 fast-call signature rules.
consteval void
verify_fast_exports() {
  sb::assert_fast_api<
    sb::getter<processor_wrap, processor_processed_impl>,
    sb::getter<processor_wrap, processor_mode_impl>,
    processor_wrap::destroy,
    sb::unsubscribe<&processor_wrap::on_frame>>();
}

} // namespace

static js_value_t *
simplybare_example_exports(js_env_t *env, js_value_t *raw_exports) {
  verify_fast_exports();

  sb::exports_t exports{env, raw_exports};

  exports.constant("MODE_FNV1A", digest_mode::fnv1a);
  exports.constant("MODE_XOR", digest_mode::xor_fold);

  exports.fn<processor_init>("init");
  exports.fn<sb::getter<processor_wrap, processor_processed_impl>>("processed");
  exports.fn<sb::getter<processor_wrap, processor_mode_impl>>("mode");
  exports.fn<sb::getter<processor_wrap, processor_options_impl>>("options");
  exports.fn<sb::method<processor_wrap, processor_push_impl, std::span<uint8_t>>>("push");
  exports.fn<processor_flush>("flush");
  exports.fn<sb::event<&processor_wrap::on_frame, attach_on_frame>>("subscribeFrame");
  exports.fn<sb::unsubscribe<&processor_wrap::on_frame>>("unsubscribeFrame");
  exports.fn<processor_wrap::destroy>("destroy");

  return raw_exports;
}

BARE_MODULE(simplybare_example, simplybare_example_exports)

#pragma once

// SimplyBare — Thread-safe table of native requests awaiting an answer from JavaScript (JS)
// (`sb::request_table<Entry>`).
//
// Some operating system (OS) callbacks hand an addon a request on a background thread that must
// be answered at most once — for example, a permission prompt or an incoming connection or
// read/write request whose answer is computed asynchronously on the JS thread. Meanwhile, the JS
// answer, a timeout, an OS cancellation, wrapper destruction, and environment teardown can all
// race to end the same request on different threads.
//
// `sb::request_table<Entry>` packages the mutex, monotonic identifier generator, pending map,
// and closed state into four operations that guarantee at-most-once claim per pending identifier:
//   - `file(entry, announce)`: assigns a fresh id unless closed and runs `announce(id)` while
//     holding the lock, so no racing thread can claim `id` before JS has been notified of it.
//   - `visit(id, fn)`: inspects or updates a pending entry in place under the lock without
//     claiming it.
//   - `claim(id)`: atomically removes and returns the entry; at most one caller receives a
//     non-null pointer for a given `id`, and every other racer receives `nullptr`.
//   - `close()`: refuses future filings and atomically claims all remaining entries so the
//     owner can settle or cancel them on teardown (preserving the table if result-vector
//     allocation fails).
// Settling a claimed `Entry` outside the lock is the addon's responsibility: the table never
// touches `Entry` itself. Neither `libjs` (whose `js_deferred_t` is JS-thread-only) nor
// `libjstl` provides a cross-thread pending-request table.
//
// Threading: copies of a `request_table` share one underlying state block via `std::shared_ptr`,
// so OS callbacks capture a copy of the table rather than a raw wrapper pointer that the garbage
// collector (GC) could free while callbacks are in flight. Because `announce` and `visit`'s `fn`
// run under the table's mutex, they must not re-enter the same table and should do minimal work.

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sb {

template <typename Entry>
class request_table {
  static_assert(
    std::is_class_v<Entry> && !std::is_const_v<Entry>,
    "sb::request_table<Entry>: Entry is the addon's per-request record (a non-const class)"
  );

public:
  using id_type = uint64_t;
  using entry_ptr = std::shared_ptr<Entry>;

  request_table() : shared_(std::make_shared<shared_state>()) {}

  // Files `entry` under a fresh id (ids start at 1 and are never reused) and calls
  // `announce(id)` under the lock. Returns the id, or `std::nullopt` when the table is closed or
  // `announce` returned `false` (the entry is then not in the table, and the caller ends it). If
  // `announce` throws, the entry is taken out again and the exception propagates.
  template <typename Announce>
  std::optional<id_type>
  file(entry_ptr entry, Announce &&announce) const {
    static_assert(
      std::is_invocable_r_v<bool, Announce &, id_type>,
      "sb::request_table::file: announce must be callable as announce(id) -> bool (whether JS will hear of the request)"
    );
    std::lock_guard<std::mutex> guard(shared_->lock);
    if (shared_->closed || entry == nullptr) return std::nullopt;
    id_type id = shared_->next_id++;
    auto [it, inserted] = shared_->pending.emplace(id, std::move(entry));
    (void) inserted;
    bool announced = false;
    try {
      announced = announce(id);
    } catch (...) {
      // An `announce` that throws did not notify JS either; erase the entry before propagating
      // so no unannounced id remains pending until `close()`.
      shared_->pending.erase(it);
      throw;
    }
    if (!announced) {
      shared_->pending.erase(it);
      return std::nullopt;
    }
    return id;
  }

  // Calls `fn(Entry &)` under the lock while `id` is pending; returns whether it was.
  template <typename Fn>
  bool
  visit(id_type id, Fn &&fn) const {
    static_assert(
      std::is_invocable_v<Fn &, Entry &>,
      "sb::request_table::visit: fn must be callable as fn(Entry &)"
    );
    std::lock_guard<std::mutex> guard(shared_->lock);
    auto it = shared_->pending.find(id);
    if (it == shared_->pending.end()) return false;
    fn(*it->second);
    return true;
  }

  // The one terminal transition: removes `id` and returns its entry, or `nullptr` when another
  // path already ended it (or it never existed). Call the entry's ending code outside the lock,
  // on the returned pointer.
  [[nodiscard]] entry_ptr
  claim(id_type id) const {
    std::lock_guard<std::mutex> guard(shared_->lock);
    auto it = shared_->pending.find(id);
    if (it == shared_->pending.end()) return nullptr;
    auto entry = std::move(it->second);
    shared_->pending.erase(it);
    return entry;
  }

  // Closes the table for good (later `file` calls return `std::nullopt`) and claims every pending
  // entry, returned with its id for the owner to end. Reserves result capacity before mutating
  // table state so an allocation failure leaves the table open with all entries intact.
  // Idempotent: a second call returns nothing.
  [[nodiscard]] std::vector<std::pair<id_type, entry_ptr>>
  close() const {
    std::vector<std::pair<id_type, entry_ptr>> claimed;
    std::lock_guard<std::mutex> guard(shared_->lock);
    claimed.reserve(shared_->pending.size());
    shared_->closed = true;
    for (auto &[id, entry] : shared_->pending) {
      claimed.emplace_back(id, std::move(entry));
    }
    shared_->pending.clear();
    return claimed;
  }

  // True once `close()` ran.
  bool
  is_closed() const {
    std::lock_guard<std::mutex> guard(shared_->lock);
    return shared_->closed;
  }

  // Number of pending entries (for tests and diagnostics; it may change right after).
  size_t
  size() const {
    std::lock_guard<std::mutex> guard(shared_->lock);
    return shared_->pending.size();
  }

private:
  struct shared_state {
    std::mutex lock;
    std::unordered_map<id_type, entry_ptr> pending;
    id_type next_id = 1;
    bool closed = false;
  };

  std::shared_ptr<shared_state> shared_;
};

} // namespace sb

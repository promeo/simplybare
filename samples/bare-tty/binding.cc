// bare-tty's native binding, written with SimplyBare.
//
// The JS side (index.js, lib/, index.d.ts) and the tests (test.js) are bare-tty's own, unchanged
// (https://github.com/holepunchto/bare-tty at 5bffc63, Apache-2.0); this file replaces its
// binding.c and keeps the same exports, arguments and behaviour.

#include <array>
#include <bare.h>
#include <cstddef>
#include <cstdint>
#include <simplybare/simplybare.h>
#include <simplybare/uv.h>
#include <span>
#include <uv.h>
#include <vector>

namespace {

// A TTY handle closes asynchronously (`close_handle_async` below), and after close the exports
// refuse it ("TTY is destroyed") instead of reaching libuv with a closing handle.
struct tty : sb::closable<tty, uv_tty_t, sb::uv::invalidating_traits> {
  static constexpr const char *name = "TTY";
  static constexpr sb::gc_policy on_gc = sb::close_on_gc;
  static constexpr sb::teardown_policy teardown = sb::close_on_teardown;

  // The stream object and its _onwrite / _onread / _onclose, held until the close completes.
  sb::loop_callback<sb::uv::status> on_write{this};
  sb::loop_callback<sb::uv::status, int32_t> on_read{this};
  sb::loop_callback<> on_close{this};

  using on_write_fn = decltype(on_write)::function_type;
  using on_read_fn = decltype(on_read)::function_type;
  using on_close_fn = decltype(on_close)::function_type;

  // The JS buffer libuv reads into, held as long as reads can happen.
  sb::loop_ref<js_typedarray_t<uint8_t>> read_buffer{this};
  uv_buf_t read_view{};

  // One write in flight at a time: index.js waits for _onwrite before the next writev.
  uv_write_t write_request{};

  void
  close_handle_async(sb::close_completion done) noexcept {
    // Resetting the mode won't always work, in particular on Windows when we close an output
    // stream. During teardown the mode is left as it is.
    if (!exiting()) (void) uv_tty_set_mode(&handle, UV_TTY_MODE_NORMAL);

    sb::uv::close(this, &handle, std::move(done));
  }

  // After the close, unless the environment is exiting: references go first, then _onclose.
  void
  on_closed() noexcept {
    read_buffer.reset();
    on_write.reset();
    on_read.reset();
    on_close.call_and_reset();
  }

  static void
  on_alloc(uv_handle_t *handle, size_t, uv_buf_t *buf) {
    *buf = static_cast<tty *>(handle->data)->read_view;
  }

  static void
  on_read_done(uv_stream_t *stream, ssize_t nread, const uv_buf_t *) {
    if (nread == UV_EOF) nread = 0;
    else if (nread == 0) return;

    auto *self = static_cast<tty *>(stream->data);

    if (nread < 0) self->on_read.call(sb::uv::status{int(nread)}, 0);
    else self->on_read.call(sb::uv::status{0}, int32_t(nread));
  }

  static void
  on_write_done(uv_write_t *req, int status) {
    static_cast<tty *>(req->data)->on_write.call(sb::uv::status{status});
  }
};

js_external_t<tty>
tty_init(
  js_env_t *env,
  uint32_t fd,
  js_typedarray_t<uint8_t> buffer,
  js_object_t ctx,
  tty::on_write_fn on_write,
  tty::on_read_fn on_read,
  tty::on_close_fn on_close,
  bool blocking
) {
  return sb::init_closable<tty>(env, [&](tty *self) {
    sb::uv::check(env, uv_tty_init(sb::uv::loop(env), &self->handle, int(fd), 1));
    self->handle.data = self;
    self->arm(env);

    // Not all platforms support blocking TTY handles.
    if (blocking) (void) uv_stream_set_blocking(reinterpret_cast<uv_stream_t *>(&self->handle), 1);

    void *data = nullptr;
    size_t len = 0;
    sb::detail::check_js(js_get_typedarray_info(env, static_cast<js_value_t *>(buffer), nullptr, &data, &len, nullptr, nullptr));
    self->read_view = uv_buf_init(static_cast<char *>(data), static_cast<unsigned int>(len));
    self->read_buffer.bind(env, buffer);

    self->on_write.bind(env, ctx, on_write);
    self->on_read.bind(env, ctx, on_read);
    self->on_close.bind(env, ctx, on_close);
  });
}

// The chunks stay alive in index.js until _onwrite, as upstream relies on.
void
tty_writev(js_env_t *env, tty &self, std::vector<std::span<uint8_t>> chunks) {
  std::array<uv_buf_t, 16> stack_bufs;
  std::vector<uv_buf_t> heap_bufs;
  uv_buf_t *bufs = stack_bufs.data();
  if (chunks.size() > stack_bufs.size()) {
    heap_bufs.resize(chunks.size());
    bufs = heap_bufs.data();
  }

  for (size_t i = 0; i < chunks.size(); i++) {
    bufs[i] = uv_buf_init(reinterpret_cast<char *>(chunks[i].data()), static_cast<unsigned int>(chunks[i].size()));
  }

  self.write_request.data = &self;

  sb::uv::check(env, uv_write(&self.write_request, reinterpret_cast<uv_stream_t *>(&self.handle), bufs, static_cast<unsigned int>(chunks.size()), tty::on_write_done));
}

void
tty_resume(js_env_t *env, uv_tty_t &handle) {
  sb::uv::check(env, uv_read_start(reinterpret_cast<uv_stream_t *>(&handle), tty::on_alloc, tty::on_read_done));
}

void
tty_pause(js_env_t *env, uv_tty_t &handle) {
  sb::uv::check(env, uv_read_stop(reinterpret_cast<uv_stream_t *>(&handle)));
}

void
tty_set_mode(js_env_t *env, uv_tty_t &handle, uint32_t mode) {
  sb::uv::check(env, uv_tty_set_mode(&handle, static_cast<uv_tty_mode_t>(mode)));
}

std::array<int32_t, 2>
tty_get_window_size(js_env_t *env, uv_tty_t &handle) {
  int width = 0, height = 0;
  sb::uv::check(env, uv_tty_get_winsize(&handle, &width, &height));
  return {width, height};
}

bool
tty_is_tty(js_env_t *, js_receiver_t, int32_t fd) noexcept {
  return uv_guess_handle(fd) == UV_TTY;
}

// The exports that take and return only scalars (and the TTY as an external) qualify for V8's
// fast calls: fail the build if a change ever takes one off that path.
consteval void
verify_fast_exports() {
  sb::assert_fast_api<
    sb::method<tty, tty_resume>,
    sb::method<tty, tty_pause>,
    tty::destroy,
    sb::method<tty, tty_set_mode, uint32_t>,
    tty_is_tty>();
}

js_value_t *
bare_tty_exports(js_env_t *env, js_value_t *raw_exports) {
  verify_fast_exports();

  sb::exports_t exports{env, raw_exports};

  exports.fn<tty_init>("init");
  exports.fn<sb::method<tty, tty_writev, std::vector<std::span<uint8_t>>>>("writev");
  exports.fn<sb::method<tty, tty_resume>>("resume");
  exports.fn<sb::method<tty, tty_pause>>("pause");
  exports.fn<tty::destroy>("close");
  exports.fn<sb::method<tty, tty_set_mode, uint32_t>>("setMode");
  exports.fn<sb::method<tty, tty_get_window_size>>("getWindowSize");
  exports.fn<tty_is_tty>("isTTY");

  exports.constant("MODE_NORMAL", UV_TTY_MODE_NORMAL);
  exports.constant("MODE_RAW", UV_TTY_MODE_RAW);
  exports.constant("MODE_RAW_VT", UV_TTY_MODE_RAW_VT);
#ifndef _WIN32
  exports.constant("MODE_IO", UV_TTY_MODE_IO);
#endif

  return raw_exports;
}

} // namespace

BARE_MODULE(bare_tty, bare_tty_exports)

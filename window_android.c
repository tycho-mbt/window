// Android window backend for laplaceliu/tycho_window (NativeActivity host).
//
// Exports the same `tycho_win_*` C ABI the desktop backends export, so
// `plat/backend/native` forwards unchanged. The OS owns the render surface:
// `tycho_win_create` adopts the host `ANativeWindow*` instead of creating a
// window, and lifecycle/input arrive through android_native_app_glue's
// ALooper on the single native thread that also runs MoonBit and Vulkan.
//
// Event codes match tycho/plat/input.mbt:
//   1 CloseRequested, 2 Resized, 3/4 Key, 15/16/17 Touch,
//   18 SurfaceCreated, 19 SurfaceDestroyed, 20 AppSuspended, 21 AppResumed.
#if defined(__ANDROID__)

#include "moonbit.h"
// Android needs more room than desktop: one finger drag produces a touch *and*
// a mouse event pair per frame.
#define TYCHO_EVENT_CAPACITY 256
#include "window_common.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <android/choreographer.h>
#include <android/configuration.h>
#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <pthread.h>
#include <stdatomic.h>

#ifdef TYCHO_GAMEACTIVITY
// androidx.games GameActivity host (M3 evolution): same tycho_win_* ABI, but the
// glue buffers input (motion/key event arrays) instead of an AInputEvent callback.
#include "game-activity/native_app_glue/android_native_app_glue.h"
#include "game-activity/GameActivity.h"
#else
#include "android/android_native_app_glue.h"
#endif

#define TYCHO_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "tycho", __VA_ARGS__)

static struct android_app *g_app = NULL;
static ANativeWindow *g_window = NULL; // acquired reference; host owns it
static int g_should_close = 0;
static double g_start_time = 0.0;

// Single-producer/single-consumer event ring, all on the native thread.
// The shared ring coalesces moves/resizes and -- unlike the old plain overwrite
// -- never evicts a lifecycle event (SurfaceDestroyed/AppSuspended) to make
// room for input.
static TychoEventRing g_ev;

// Pointer state, mirrored from the touch stream so mouse_pos()/is_mouse_down()
// answer something instead of the hard-coded 0 the stubs used to return.
static double g_mouse_x = 0.0;
static double g_mouse_y = 0.0;
static uint32_t g_mouse_buttons = 0;
static int g_resized = 0;
static int32_t g_last_w = 0;
static int32_t g_last_h = 0;

static void push_event(int32_t kind, int32_t a, int32_t b, int32_t c) {
  tycho_ring_push(&g_ev, kind, a, b, c);
}

// Only reports a resize when the surface size actually changed: CONFIG_CHANGED
// fires for unrelated configuration (keyboard, locale) and used to queue a
// Resized event every time.
static void push_resized(int32_t w, int32_t h) {
  if (w <= 0 || h <= 0) return;
  if (w == g_last_w && h == g_last_h) return;
  g_last_w = w;
  g_last_h = h;
  g_resized = 1;
  push_event(TYCHO_EV_RESIZED, w, h, 0);
}

static double now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void window_size(int32_t *w, int32_t *h) {
  if (g_window) {
    *w = ANativeWindow_getWidth(g_window);
    *h = ANativeWindow_getHeight(g_window);
  } else {
    *w = 0;
    *h = 0;
  }
}

// ---------------------------------------------------------------- lifecycle

#ifdef TYCHO_GAMEACTIVITY
static void tycho_ga_process_input(struct android_app *app);
#endif

// AChoreographer clock control (defined with the vsync thread below).
static void tycho_choreo_set_paused(int paused);

// The glue registers its poll sources with callback=NULL, so ALooper_pollOnce
// hands the source back in outData and the app must dispatch it itself.
static int pump_looper(int timeout_ms) {
  void *data = NULL;
  int r = ALooper_pollOnce(timeout_ms, NULL, NULL, &data);
  if (data != NULL) {
    struct android_poll_source *src = (struct android_poll_source *)data;
    src->process(g_app, src);
  }
#ifdef TYCHO_GAMEACTIVITY
  if (g_app) tycho_ga_process_input(g_app);
#endif
  return r;
}

static void tycho_android_cmd(struct android_app *app, int32_t cmd) {
  int32_t w, h;
  switch (cmd) {
  case APP_CMD_INIT_WINDOW:
    if (app->window) {
      if (g_window) ANativeWindow_release(g_window);
      ANativeWindow_acquire(app->window);
      g_window = app->window;
      window_size(&w, &h);
      TYCHO_LOGI("surface created %dx%d", w, h);
      push_event(TYCHO_EV_SURFACE_CREATED, 0, 0, 0);
      // A new surface always reports its size, even if it matches the old one.
      g_last_w = 0;
      g_last_h = 0;
      push_resized(w, h);
    }
    break;
  case APP_CMD_TERM_WINDOW:
    TYCHO_LOGI("surface destroyed");
    push_event(TYCHO_EV_SURFACE_DESTROYED, 0, 0, 0);
    if (g_window) {
      ANativeWindow_release(g_window);
      g_window = NULL;
    }
    break;
  case APP_CMD_WINDOW_RESIZED:
  case APP_CMD_CONTENT_RECT_CHANGED:
  case APP_CMD_CONFIG_CHANGED:
    window_size(&w, &h);
    push_resized(w, h);
    break;
  case APP_CMD_STOP:
  case APP_CMD_PAUSE:
    // Stop waking up for vsync while the app is in the background.
    tycho_choreo_set_paused(1);
    push_event(TYCHO_EV_APP_SUSPENDED, 0, 0, 0);
    break;
  case APP_CMD_SAVE_STATE:
    push_event(TYCHO_EV_APP_SUSPENDED, 0, 0, 0);
    break;
  case APP_CMD_START:
  case APP_CMD_RESUME:
    tycho_choreo_set_paused(0);
    push_event(TYCHO_EV_APP_RESUMED, 0, 0, 0);
    break;
  case APP_CMD_DESTROY:
    push_event(TYCHO_EV_CLOSE, 0, 0, 0);
    g_should_close = 1;
    break;
  default:
    break;
  }
}

// Minimal keycode -> X11-keysym table (plat.KeyCode::from_keysym decodes it).
static int32_t keysym_of(int32_t keycode) {
  switch (keycode) {
  case AKEYCODE_BACK: return 0xff1b;    // Escape
  case AKEYCODE_ENTER: return 0xff0d;
  case AKEYCODE_TAB: return 0xff09;
  case AKEYCODE_DEL: return 0xff08;     // Backspace
  case AKEYCODE_SPACE: return 0x0020;
  case AKEYCODE_DPAD_LEFT: return 0xff51;
  case AKEYCODE_DPAD_UP: return 0xff52;
  case AKEYCODE_DPAD_RIGHT: return 0xff53;
  case AKEYCODE_DPAD_DOWN: return 0xff54;
  case AKEYCODE_MOVE_HOME: return 0xff50;
  case AKEYCODE_MOVE_END: return 0xff57;
  case AKEYCODE_PAGE_UP: return 0xff55;
  case AKEYCODE_PAGE_DOWN: return 0xff56;
  case AKEYCODE_FORWARD_DEL: return 0xffff;
  default:
    if (keycode >= AKEYCODE_0 && keycode <= AKEYCODE_9)
      return 0x0030 + (keycode - AKEYCODE_0);
    if (keycode >= AKEYCODE_A && keycode <= AKEYCODE_Z)
      return 0x0061 + (keycode - AKEYCODE_A);
    return keycode; // Unknown(sym) preserves it
  }
}

static int tycho_android_input(struct android_app *app, AInputEvent *event) {
  int32_t type = AInputEvent_getType(event);
  if (type == AINPUT_EVENT_TYPE_MOTION) {
    int32_t action = AMotionEvent_getAction(event);
    int32_t masked = action & AMOTION_EVENT_ACTION_MASK;
    int32_t idx =
        (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    size_t count = AMotionEvent_getPointerCount(event);
    switch (masked) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN: {
      int32_t id = AMotionEvent_getPointerId(event, idx);
      int32_t x = (int32_t)AMotionEvent_getX(event, idx);
      int32_t y = (int32_t)AMotionEvent_getY(event, idx);
      push_event(TYCHO_EV_TOUCH_DOWN, id, x, y);
      // Primary-pointer mouse compatibility: camera/gesture scenes consume
      // mouse events, so a one-finger drag also reads as a left-button drag.
      if (id == 0) {
        g_mouse_x = (double)x;
        g_mouse_y = (double)y;
        g_mouse_buttons |= (1u << 1);
        push_event(TYCHO_EV_MOUSE_DOWN, 1, x, y);
      }
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE:
      for (size_t i = 0; i < count; i++) {
        int32_t id = AMotionEvent_getPointerId(event, i);
        int32_t x = (int32_t)AMotionEvent_getX(event, i);
        int32_t y = (int32_t)AMotionEvent_getY(event, i);
        push_event(TYCHO_EV_TOUCH_MOVE, id, x, y);
        if (id == 0) {
          g_mouse_x = (double)x;
          g_mouse_y = (double)y;
          push_event(TYCHO_EV_MOUSE_MOVE, x, y, 0);
        }
      }
      break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
    case AMOTION_EVENT_ACTION_CANCEL: {
      int32_t id = AMotionEvent_getPointerId(event, idx);
      int32_t x = (int32_t)AMotionEvent_getX(event, idx);
      int32_t y = (int32_t)AMotionEvent_getY(event, idx);
      push_event(TYCHO_EV_TOUCH_UP, id, x, y);
      if (id == 0) {
        g_mouse_x = (double)x;
        g_mouse_y = (double)y;
        g_mouse_buttons &= ~(1u << 1);
        push_event(TYCHO_EV_MOUSE_UP, 1, x, y);
      }
      break;
    }
    default:
      break;
    }
    return 1;
  }
  if (type == AINPUT_EVENT_TYPE_KEY) {
    int32_t action = AKeyEvent_getAction(event);
    int32_t sym = keysym_of(AKeyEvent_getKeyCode(event));
    int32_t meta = AKeyEvent_getMetaState(event);
    int32_t mods = 0;
    if (meta & (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON | AMETA_SHIFT_RIGHT_ON))
      mods |= 1;
    if (meta & (AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON | AMETA_CTRL_RIGHT_ON))
      mods |= 4;
    if (meta & (AMETA_ALT_ON | AMETA_ALT_LEFT_ON | AMETA_ALT_RIGHT_ON))
      mods |= 8;
    if (meta & (AMETA_META_ON | AMETA_META_LEFT_ON | AMETA_META_RIGHT_ON))
      mods |= 64;
    if (action == AKEY_EVENT_ACTION_DOWN)
      push_event(TYCHO_EV_KEY_DOWN, sym, mods, 0);
    else if (action == AKEY_EVENT_ACTION_UP)
      push_event(TYCHO_EV_KEY_UP, sym, mods, 0);
    // Let the system handle BACK etc. unless the app consumes it.
    return 0;
  }
  return 0;
}

#ifdef TYCHO_GAMEACTIVITY
// GameActivity delivers input through double-buffered event arrays rather than
// an AInputEvent callback. Swap the buffer, translate each motion/key event into
// the same plat event codes the NativeActivity path emits, then clear it.
static void tycho_ga_process_input(struct android_app *app) {
  struct android_input_buffer *buf = android_app_swap_input_buffers(app);
  if (!buf) return;
  for (uint64_t i = 0; i < buf->motionEventsCount; i++) {
    GameActivityMotionEvent *e = &buf->motionEvents[i];
    int32_t masked = e->action & AMOTION_EVENT_ACTION_MASK;
    int32_t idx = (e->action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                  AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    uint32_t count = e->pointerCount;
    switch (masked) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN: {
      int32_t id = e->pointers[idx].id;
      int32_t x = (int32_t)e->pointers[idx].axisValues[0];
      int32_t y = (int32_t)e->pointers[idx].axisValues[1];
      push_event(TYCHO_EV_TOUCH_DOWN, id, x, y);
      if (id == 0) {
        g_mouse_x = (double)x;
        g_mouse_y = (double)y;
        g_mouse_buttons |= (1u << 1);
        push_event(TYCHO_EV_MOUSE_DOWN, 1, x, y);
      }
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE:
      for (uint32_t p = 0; p < count; p++) {
        int32_t id = e->pointers[p].id;
        int32_t x = (int32_t)e->pointers[p].axisValues[0];
        int32_t y = (int32_t)e->pointers[p].axisValues[1];
        push_event(TYCHO_EV_TOUCH_MOVE, id, x, y);
        if (id == 0) {
          g_mouse_x = (double)x;
          g_mouse_y = (double)y;
          push_event(TYCHO_EV_MOUSE_MOVE, x, y, 0);
        }
      }
      break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
    case AMOTION_EVENT_ACTION_CANCEL: {
      int32_t id = e->pointers[idx].id;
      int32_t x = (int32_t)e->pointers[idx].axisValues[0];
      int32_t y = (int32_t)e->pointers[idx].axisValues[1];
      push_event(TYCHO_EV_TOUCH_UP, id, x, y);
      if (id == 0) {
        g_mouse_x = (double)x;
        g_mouse_y = (double)y;
        g_mouse_buttons &= ~(1u << 1);
        push_event(TYCHO_EV_MOUSE_UP, 1, x, y);
      }
      break;
    }
    default:
      break;
    }
  }
  android_app_clear_motion_events(buf);
  for (uint64_t i = 0; i < buf->keyEventsCount; i++) {
    GameActivityKeyEvent *e = &buf->keyEvents[i];
    int32_t sym = keysym_of(e->keyCode);
    int32_t mods = 0;
    if (e->modifiers & (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON | AMETA_SHIFT_RIGHT_ON))
      mods |= 1;
    if (e->modifiers & (AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON | AMETA_CTRL_RIGHT_ON))
      mods |= 4;
    if (e->modifiers & (AMETA_ALT_ON | AMETA_ALT_LEFT_ON | AMETA_ALT_RIGHT_ON))
      mods |= 8;
    if (e->modifiers & (AMETA_META_ON | AMETA_META_LEFT_ON | AMETA_META_RIGHT_ON))
      mods |= 64;
    if (e->action == AKEY_EVENT_ACTION_DOWN)
      push_event(TYCHO_EV_KEY_DOWN, sym, mods, 0);
    else if (e->action == AKEY_EVENT_ACTION_UP)
      push_event(TYCHO_EV_KEY_UP, sym, mods, 0);
  }
  android_app_clear_key_events(buf);
}
#endif

// ---------------------------------------------------------------- tycho_win_*

MOONBIT_FFI_EXPORT int32_t tycho_win_init(void) { return g_app != NULL ? 1 : 0; }

MOONBIT_FFI_EXPORT void tycho_win_terminate(void) {}

MOONBIT_FFI_EXPORT int32_t tycho_win_is_wayland(void) { return 0; }

MOONBIT_FFI_EXPORT uint64_t tycho_win_create(int32_t w, int32_t h,
                                             uint64_t title_ptr) {
  (void)w; (void)h; (void)title_ptr;
  if (!g_app) return 0;
  // The host may deliver INIT_WINDOW slightly after android_main starts;
  // pump the looper until the surface exists (or the activity goes away).
  for (int i = 0; i < 100 && !g_window && !g_should_close; i++) {
    pump_looper(50);
  }
  return g_window ? 1 : 0;
}

MOONBIT_FFI_EXPORT void tycho_win_destroy(uint64_t p) {
  (void)p; // host-owned: release happens on APP_CMD_TERM_WINDOW
}

MOONBIT_FFI_EXPORT int32_t tycho_win_should_close(uint64_t p) {
  (void)p;
  return g_should_close;
}

MOONBIT_FFI_EXPORT void tycho_win_set_should_close(uint64_t p, int32_t v) {
  (void)p;
  g_should_close = v ? 1 : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_width(uint64_t p) {
  (void)p;
  return g_window ? ANativeWindow_getWidth(g_window) : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_height(uint64_t p) {
  (void)p;
  return g_window ? ANativeWindow_getHeight(g_window) : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_take_resized(uint64_t p) {
  (void)p;
  {
    // Matches the desktop backends: report and clear. The Resized event still
    // arrives separately; this is the cheap poll used by the swapchain path.
    int32_t r = g_resized;
    g_resized = 0;
    return r;
  }
}

MOONBIT_FFI_EXPORT void tycho_win_set_title(uint64_t p, uint64_t t) {
  (void)p; (void)t;
}

MOONBIT_FFI_EXPORT double tycho_win_mouse_x(uint64_t p) {
  (void)p;
  return g_mouse_x;
}
MOONBIT_FFI_EXPORT double tycho_win_mouse_y(uint64_t p) {
  (void)p;
  return g_mouse_y;
}
MOONBIT_FFI_EXPORT int32_t tycho_win_mouse_button(uint64_t p, int32_t b) {
  (void)p;
  if (b < 1 || b >= 32) return 0;
  return (g_mouse_buttons & (1u << (uint32_t)b)) ? 1 : 0;
}

MOONBIT_FFI_EXPORT void tycho_win_poll(void) {
  if (!g_app) return;
  // Drain every pending looper event (lifecycle + input).
  while (pump_looper(0) >= 0) {
  }
}

MOONBIT_FFI_EXPORT int32_t tycho_win_next_event(uint64_t p, int32_t *out4) {
  (void)p;
  return tycho_ring_next(&g_ev, out4);
}

MOONBIT_FFI_EXPORT int32_t tycho_win_next_events(uint64_t p, int32_t *out,
                                                 int32_t max_events) {
  (void)p;
  return tycho_ring_next_batch(&g_ev, out, max_events);
}

MOONBIT_FFI_EXPORT moonbit_string_t tycho_win_event_text(uint64_t p, int32_t off,
                                                         int32_t len) {
  (void)p;
  return tycho_ring_text(&g_ev, off, len);
}

MOONBIT_FFI_EXPORT void tycho_win_wait_events(int32_t timeout_ms) {
  if (!g_app) return;
  pump_looper(timeout_ms < 0 ? -1 : timeout_ms);
}

MOONBIT_FFI_EXPORT double tycho_win_time(void) {
  return now_sec() - g_start_time;
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_display(uint64_t p) {
  (void)p;
  return 0; // VK_KHR_android_surface only needs the window
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_handle(uint64_t p) {
  (void)p;
  return (uint64_t)(uintptr_t)g_window;
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_monitor(uint64_t p) {
  (void)p;
  return 0;
}

MOONBIT_FFI_EXPORT void tycho_win_set_cursor_mode(uint64_t p, int32_t m) {
  (void)p; (void)m;
}
MOONBIT_FFI_EXPORT void tycho_win_set_cursor_shape(uint64_t p, int32_t s) {
  (void)p; (void)s;
}
MOONBIT_FFI_EXPORT void tycho_win_set_clipboard(uint64_t p, uint64_t t) {
  (void)p; (void)t;
}
MOONBIT_FFI_EXPORT uint64_t tycho_win_get_clipboard(uint64_t p) {
  (void)p;
  return (uint64_t)(uintptr_t)strdup("");
}
MOONBIT_FFI_EXPORT void tycho_win_set_fullscreen(uint64_t p, int32_t f) {
  (void)p; (void)f;
}
MOONBIT_FFI_EXPORT int32_t tycho_win_is_fullscreen(uint64_t p) {
  (void)p;
  return 1; // the activity owns the whole screen
}
MOONBIT_FFI_EXPORT double tycho_win_content_scale(uint64_t p) {
  (void)p;
  if (g_app && g_app->config) {
    int32_t density = AConfiguration_getDensity(g_app->config);
    if (density > 0) return (double)density / 160.0;
  }
  return 1.0;
}
MOONBIT_FFI_EXPORT void tycho_win_set_bg_color(uint64_t p, int32_t r, int32_t g,
                                               int32_t b) {
  (void)p; (void)r; (void)g; (void)b;
}
MOONBIT_FFI_EXPORT int32_t tycho_win_has_pending_sync(uint64_t p) {
  (void)p;
  return 0;
}
MOONBIT_FFI_EXPORT void tycho_win_finish_sync(uint64_t p) { (void)p; }

// ------------------------------------------------- AChoreographer vsync clock
//
// M3 frame pacing. AChoreographer dispatches its frame callback on the calling
// thread's looper, so blocking the render thread on it would deadlock. Instead a
// dedicated thread runs its own ALooper, reposts a frame callback every vsync,
// and publishes the latest vsync timestamp + refresh period. The render thread
// calls tycho_win_wait_frame() to sleep until the next vsync boundary. Opt-in
// via TYCHO_ANDROID_CHOREOGRAPHER=1 (FIFO present already vsync-locks by default).

static AChoreographer *g_choreo = NULL;
static ALooper *g_vsync_looper = NULL;
static atomic_long g_vsync_ns = 0;
static atomic_long g_period_ns = 16666667; // 60 Hz until measured
static atomic_int g_choreo_ready = 0;
static atomic_int g_choreo_paused = 1;
static atomic_int g_vsync_pending = 0;
static int g_choreo_enabled = 0;

static void tycho_vsync_cb(long frameTimeNanos, void *data) {
  (void)data;
  long prev = atomic_load(&g_vsync_ns);
  atomic_store(&g_vsync_pending, 0);
  if (prev > 0 && frameTimeNanos > prev) {
    long p = frameTimeNanos - prev;
    if (p > 1000000 && p < 100000000) atomic_store(&g_period_ns, p);
  }
  atomic_store(&g_vsync_ns, frameTimeNanos);
  atomic_store(&g_choreo_ready, 1);
  // Repost only while foregrounded; otherwise the thread blocks in its looper
  // and the process stops waking up once per vsync in the background.
  if (g_choreo && !atomic_load(&g_choreo_paused)) {
    AChoreographer_postFrameCallback(g_choreo, tycho_vsync_cb, NULL);
    atomic_store(&g_vsync_pending, 1);
  }
}

static void *tycho_vsync_thread(void *arg) {
  (void)arg;
  ALooper_prepare(0);
  g_vsync_looper = ALooper_forThread();
  g_choreo = AChoreographer_getInstance();
  if (g_choreo) {
    AChoreographer_postFrameCallback(g_choreo, tycho_vsync_cb, NULL);
    atomic_store(&g_vsync_pending, 1);
    for (;;) {
      ALooper_pollOnce(-1, NULL, NULL, NULL);
      // Resuming wakes the looper; restart the callback chain here (posting from
      // another thread would deliver it on that thread's looper instead).
      if (!atomic_load(&g_choreo_paused) && !atomic_load(&g_vsync_pending)) {
        AChoreographer_postFrameCallback(g_choreo, tycho_vsync_cb, NULL);
        atomic_store(&g_vsync_pending, 1);
      }
    }
  }
  return NULL;
}

static void tycho_choreo_start(void) {
  if (g_choreo_enabled) return;
  g_choreo_enabled = 1;
  atomic_store(&g_choreo_paused, 0);
  pthread_t tid;
  pthread_create(&tid, NULL, tycho_vsync_thread, NULL);
  pthread_detach(tid);
  TYCHO_LOGI("AChoreographer vsync clock started");
}

static void tycho_choreo_set_paused(int paused) {
  if (!g_choreo_enabled) return;
  if (atomic_load(&g_choreo_paused) == (paused ? 1 : 0)) return;
  atomic_store(&g_choreo_paused, paused ? 1 : 0);
  if (!paused && g_vsync_looper) ALooper_wake(g_vsync_looper);
}

// Sleep until the next vsync boundary tracked by the choreographer thread.
MOONBIT_FFI_EXPORT void tycho_win_wait_frame(void) {
  long period;
  long last;
  long now;
  long next;
  long delay;
  struct timespec ts;
  if (!g_choreo_enabled || atomic_load(&g_choreo_paused) ||
      !atomic_load(&g_choreo_ready)) {
    return;
  }
  period = atomic_load(&g_period_ns);
  last = atomic_load(&g_vsync_ns);
  clock_gettime(CLOCK_MONOTONIC, &ts);
  now = (long)ts.tv_sec * 1000000000L + ts.tv_nsec;
  next = last + period;
  while (next <= now) next += period;
  delay = next - now;
  if (delay > 0 && delay < period) {
    struct timespec req;
    req.tv_sec = delay / 1000000000L;
    req.tv_nsec = delay % 1000000000L;
    nanosleep(&req, NULL);
  }
}

MOONBIT_FFI_EXPORT double tycho_win_refresh_rate(void) {
  long p = atomic_load(&g_period_ns);
  return p > 0 ? 1e9 / (double)p : 60.0;
}

// ---------------------------------------------------------------- entry point

// ---------------------------------------------------------------------------
// Harness hook
//
// Redirecting stdout into internal storage, capping the frame budget and
// picking a screenshot path is *test harness* policy, not windowing. It sits
// behind a weak symbol so an application (or an example) can replace it by
// defining its own `tycho_android_harness_configure`, and `TYCHO_ANDROID_HARNESS=0`
// turns the default off entirely.
// ---------------------------------------------------------------------------
#if !defined(TYCHO_ANDROID_HARNESS)
#define TYCHO_ANDROID_HARNESS 1
#endif

#if TYCHO_ANDROID_HARNESS
__attribute__((weak)) void tycho_android_harness_configure(struct android_app *app) {
  // An APK's stdout is /dev/null; route MoonBit println to the app's internal
  // storage so `adb shell run-as <pkg> cat files/stdout.log` can verify the
  // example contract (OK/FAIL lines).
  if (app->activity && app->activity->internalDataPath) {
    char path[512];
    snprintf(path, sizeof(path), "%s/stdout.log", app->activity->internalDataPath);
    if (freopen(path, "w", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(path, sizeof(path), "%s/stderr.log", app->activity->internalDataPath);
    if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
  }
  // APK runs are interactive by default: open the host surface and stop after a
  // frame budget so automated runs self-terminate. adb-pushed executables never
  // reach android_main, so they stay headless (no TYCHO_WINDOW).
  setenv("TYCHO_WINDOW", "1", 1);
  setenv("TYCHO_ANDROID", "1", 1);
  if (!getenv("TYCHO_FRAMES")) setenv("TYCHO_FRAMES", "1800", 1);
  // Default screenshot target inside the app's internal storage so APK runs
  // produce a pullable PNG (adb shell run-as <pkg> cat files/screenshot.png).
  if (!getenv("TYCHO_SCREENSHOT") && app->activity &&
      app->activity->internalDataPath) {
    char shot[512];
    snprintf(shot, sizeof(shot), "%s/screenshot.png", app->activity->internalDataPath);
    setenv("TYCHO_SCREENSHOT", shot, 1);
  }
}
#else
__attribute__((weak)) void tycho_android_harness_configure(struct android_app *app) {
  (void)app;
}
#endif

// Provided by the moon-generated link core (T main / T moonbit_main).
extern int main(int argc, char **argv);

// android_native_app_glue calls this on the dedicated native thread it spawns
// from ANativeActivity_onCreate. Everything (MoonBit runtime, Vulkan, input)
// runs on this one thread; the looper is already prepared here.
void android_main(struct android_app *app) {
  g_app = app;
  g_start_time = now_sec();
  app->onAppCmd = tycho_android_cmd;
#ifndef TYCHO_GAMEACTIVITY
  app->onInputEvent = tycho_android_input;
#endif
  tycho_android_harness_configure(app);
  if (getenv("TYCHO_ANDROID_CHOREOGRAPHER")) tycho_choreo_start();
  TYCHO_LOGI("android_main: entering MoonBit main");
  {
    char *argv[] = {"tycho", NULL};
    main(1, argv);
  }
  TYCHO_LOGI("android_main: MoonBit main returned");
#ifdef TYCHO_GAMEACTIVITY
  if (app->activity) GameActivity_finish(app->activity);
#else
  if (app->activity) ANativeActivity_finish(app->activity);
#endif
}

#endif // __ANDROID__
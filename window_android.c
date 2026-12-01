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
#define TYCHO_EV_CAP 256
static int32_t g_events[TYCHO_EV_CAP][4];
static int g_ev_head = 0; // next write
static int g_ev_tail = 0; // next read

static void push_event(int32_t kind, int32_t a, int32_t b, int32_t c) {
  int next = (g_ev_head + 1) % TYCHO_EV_CAP;
  if (next == g_ev_tail) return; // full: drop (256 events/frame is ample)
  g_events[g_ev_head][0] = kind;
  g_events[g_ev_head][1] = a;
  g_events[g_ev_head][2] = b;
  g_events[g_ev_head][3] = c;
  g_ev_head = next;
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
      push_event(18, 0, 0, 0); // SurfaceCreated
      push_event(2, w, h, 0);  // Resized
    }
    break;
  case APP_CMD_TERM_WINDOW:
    TYCHO_LOGI("surface destroyed");
    push_event(19, 0, 0, 0); // SurfaceDestroyed
    if (g_window) {
      ANativeWindow_release(g_window);
      g_window = NULL;
    }
    break;
  case APP_CMD_WINDOW_RESIZED:
  case APP_CMD_CONTENT_RECT_CHANGED:
  case APP_CMD_CONFIG_CHANGED:
    window_size(&w, &h);
    push_event(2, w, h, 0); // Resized
    break;
  case APP_CMD_STOP:
  case APP_CMD_PAUSE:
  case APP_CMD_SAVE_STATE:
    push_event(20, 0, 0, 0); // AppSuspended
    break;
  case APP_CMD_START:
  case APP_CMD_RESUME:
    push_event(21, 0, 0, 0); // AppResumed
    break;
  case APP_CMD_DESTROY:
    push_event(1, 0, 0, 0); // CloseRequested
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
      push_event(15, id, x, y);
      // Primary-pointer mouse compatibility: camera/gesture scenes consume
      // mouse events, so a one-finger drag also reads as a left-button drag.
      if (id == 0) push_event(6, 1, x, y); // MouseDown(Left, x, y)
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE:
      for (size_t i = 0; i < count; i++) {
        int32_t id = AMotionEvent_getPointerId(event, i);
        int32_t x = (int32_t)AMotionEvent_getX(event, i);
        int32_t y = (int32_t)AMotionEvent_getY(event, i);
        push_event(16, id, x, y);
        if (id == 0) push_event(5, x, y, 0); // MouseMove(x, y)
      }
      break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
    case AMOTION_EVENT_ACTION_CANCEL: {
      int32_t id = AMotionEvent_getPointerId(event, idx);
      int32_t x = (int32_t)AMotionEvent_getX(event, idx);
      int32_t y = (int32_t)AMotionEvent_getY(event, idx);
      push_event(17, id, x, y);
      if (id == 0) push_event(7, 1, x, y); // MouseUp(Left, x, y)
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
      push_event(3, sym, mods, 0);
    else if (action == AKEY_EVENT_ACTION_UP)
      push_event(4, sym, mods, 0);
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
      push_event(15, id, x, y);
      if (id == 0) push_event(6, 1, x, y);
      break;
    }
    case AMOTION_EVENT_ACTION_MOVE:
      for (uint32_t p = 0; p < count; p++) {
        int32_t id = e->pointers[p].id;
        int32_t x = (int32_t)e->pointers[p].axisValues[0];
        int32_t y = (int32_t)e->pointers[p].axisValues[1];
        push_event(16, id, x, y);
        if (id == 0) push_event(5, x, y, 0);
      }
      break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
    case AMOTION_EVENT_ACTION_CANCEL: {
      int32_t id = e->pointers[idx].id;
      int32_t x = (int32_t)e->pointers[idx].axisValues[0];
      int32_t y = (int32_t)e->pointers[idx].axisValues[1];
      push_event(17, id, x, y);
      if (id == 0) push_event(7, 1, x, y);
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
      push_event(3, sym, mods, 0);
    else if (e->action == AKEY_EVENT_ACTION_UP)
      push_event(4, sym, mods, 0);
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
  return 0; // resize arrives as a Resized event; sync_size re-queries size
}

MOONBIT_FFI_EXPORT void tycho_win_set_title(uint64_t p, uint64_t t) {
  (void)p; (void)t;
}

MOONBIT_FFI_EXPORT double tycho_win_mouse_x(uint64_t p) { (void)p; return 0.0; }
MOONBIT_FFI_EXPORT double tycho_win_mouse_y(uint64_t p) { (void)p; return 0.0; }
MOONBIT_FFI_EXPORT int32_t tycho_win_mouse_button(uint64_t p, int32_t b) {
  (void)p; (void)b;
  return 0;
}

MOONBIT_FFI_EXPORT void tycho_win_poll(void) {
  if (!g_app) return;
  // Drain every pending looper event (lifecycle + input).
  while (pump_looper(0) >= 0) {
  }
}

MOONBIT_FFI_EXPORT int32_t tycho_win_next_event(uint64_t p, int32_t *out4) {
  (void)p;
  if (g_ev_tail == g_ev_head) return 0;
  out4[0] = g_events[g_ev_tail][0];
  out4[1] = g_events[g_ev_tail][1];
  out4[2] = g_events[g_ev_tail][2];
  out4[3] = g_events[g_ev_tail][3];
  g_ev_tail = (g_ev_tail + 1) % TYCHO_EV_CAP;
  return 1;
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
static atomic_long g_vsync_ns = 0;
static atomic_long g_period_ns = 16666667; // 60 Hz until measured
static atomic_int g_choreo_ready = 0;
static int g_choreo_enabled = 0;

static void tycho_vsync_cb(long frameTimeNanos, void *data) {
  (void)data;
  long prev = atomic_load(&g_vsync_ns);
  if (prev > 0 && frameTimeNanos > prev) {
    long p = frameTimeNanos - prev;
    if (p > 1000000 && p < 100000000) atomic_store(&g_period_ns, p);
  }
  atomic_store(&g_vsync_ns, frameTimeNanos);
  atomic_store(&g_choreo_ready, 1);
  if (g_choreo) AChoreographer_postFrameCallback(g_choreo, tycho_vsync_cb, NULL);
}

static void *tycho_vsync_thread(void *arg) {
  (void)arg;
  ALooper_prepare(0);
  g_choreo = AChoreographer_getInstance();
  if (g_choreo) {
    AChoreographer_postFrameCallback(g_choreo, tycho_vsync_cb, NULL);
    for (;;) {
      ALooper_pollOnce(-1, NULL, NULL, NULL);
    }
  }
  return NULL;
}

static void tycho_choreo_start(void) {
  if (g_choreo_enabled) return;
  g_choreo_enabled = 1;
  pthread_t tid;
  pthread_create(&tid, NULL, tycho_vsync_thread, NULL);
  pthread_detach(tid);
  TYCHO_LOGI("AChoreographer vsync clock started");
}

// Sleep until the next vsync boundary tracked by the choreographer thread.
MOONBIT_FFI_EXPORT void tycho_win_wait_frame(void) {
  if (!g_choreo_enabled || !atomic_load(&g_choreo_ready)) return;
  long period = atomic_load(&g_period_ns);
  long last = atomic_load(&g_vsync_ns);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  long now = (long)ts.tv_sec * 1000000000L + ts.tv_nsec;
  long next = last + period;
  while (next <= now) next += period;
  long delay = next - now;
  if (delay > 0 && delay < period) {
    struct timespec req = {delay / 1000000000L, delay % 1000000000L};
    nanosleep(&req, NULL);
  }
}

MOONBIT_FFI_EXPORT double tycho_win_refresh_rate(void) {
  long p = atomic_load(&g_period_ns);
  return p > 0 ? 1e9 / (double)p : 60.0;
}

// ---------------------------------------------------------------- entry point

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
  // An APK's stdout is /dev/null; route MoonBit println to the app's internal
  // storage so `adb shell run-as <pkg> cat files/stdout.log` can verify the
  // example contract (OK/FAIL lines).
  if (app->activity && app->activity->internalDataPath) {
    char path[512];
    snprintf(path, sizeof(path), "%s/stdout.log",
             app->activity->internalDataPath);
    if (freopen(path, "w", stdout)) setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(path, sizeof(path), "%s/stderr.log",
             app->activity->internalDataPath);
    if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
  }
  // APK runs are interactive by default: open the host surface and stop after
  // a frame budget so automated runs self-terminate. adb-pushed executables
  // never reach android_main, so they stay headless (no TYCHO_WINDOW).
  setenv("TYCHO_WINDOW", "1", 1);
  setenv("TYCHO_ANDROID", "1", 1);
  if (!getenv("TYCHO_FRAMES")) setenv("TYCHO_FRAMES", "1800", 1);
  // Default screenshot target inside the app's internal storage so APK runs
  // produce a pullable PNG (adb shell run-as <pkg> cat files/screenshot.png).
  if (!getenv("TYCHO_SCREENSHOT") && app->activity &&
      app->activity->internalDataPath) {
    char shot[512];
    snprintf(shot, sizeof(shot), "%s/screenshot.png",
             app->activity->internalDataPath);
    setenv("TYCHO_SCREENSHOT", shot, 1);
  }
  if (getenv("TYCHO_ANDROID_CHOREOGRAPHER")) tycho_choreo_start();
  TYCHO_LOGI("android_main: entering MoonBit main");
  char *argv[] = {"tycho", NULL};
  main(1, argv);
  TYCHO_LOGI("android_main: MoonBit main returned");
#ifdef TYCHO_GAMEACTIVITY
  if (app->activity) GameActivity_finish(app->activity);
#else
  if (app->activity) ANativeActivity_finish(app->activity);
#endif
}

#endif // __ANDROID__
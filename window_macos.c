// Native macOS Cocoa + CAMetalLayer window backend for laplaceliu/tycho_window.
// Pure C99 using dlopen + libobjc runtime — zero Objective-C compiler flags
// and zero `-framework Cocoa` / `-framework QuartzCore` link flags required.
#if defined(__APPLE__)
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "moonbit.h"
#include "window_common.h"

#define TYCHO_MAX_WINDOWS 16

typedef struct { double x, y; } TychoCGPoint;
typedef struct { double width, height; } TychoCGSize;
typedef struct { TychoCGPoint origin; TychoCGSize size; } TychoCGRect;

typedef struct TychoMacWindow {
  void *ns_win;
  void *ns_view;
  void *metal_layer;
  int should_close;
  int width;
  int height;
  int resized;
  int focused;
  int cursor_mode; // 0=Normal, 1=Hidden, 2=Locked
  int cursor_hidden;
  int cursor_shape;
  int cursor_disassociated;
  int fullscreen;
  double scale;
  double mouse_x;
  double mouse_y;
  uint32_t mouse_buttons;
  TychoEventRing ev;
} TychoMacWindow;

typedef void (*TychoIMP)(void);

static struct {
  void *objc;
  void *foundation;
  void *appkit;
  void *quartz;
  void *coregraphics;
  void *(*objc_getClass)(const char *);
  void *(*sel_registerName)(const char *);
  void *msgSend;
  void *msgSend_fpret;
  void *msgSend_stret;
  void *ns_app;
  void *default_run_loop_mode;
  // Runtime class construction for the NSWindowDelegate below.
  void *(*allocate_class_pair)(void *, const char *, size_t);
  void (*register_class_pair)(void *);
  signed char (*class_add_method)(void *, void *, TychoIMP, const char *);
  int (*CGAssociateMouseAndMouseCursorPosition)(int);
} O;

static TychoMacWindow *g_windows[TYCHO_MAX_WINDOWS] = {0};
static double g_start_time = 0.0;
static int g_init_done = 0;

static double now_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// `sel_registerName` and `objc_getClass` are called for every property access
// in the poll hot path. All call sites use string literals, so a pointer-keyed
// cache turns them into a hash lookup.
#define TYCHO_OBJC_CACHE 256
static const char *g_sel_keys[TYCHO_OBJC_CACHE];
static void *g_sel_vals[TYCHO_OBJC_CACHE];
static const char *g_cls_keys[TYCHO_OBJC_CACHE];
static void *g_cls_vals[TYCHO_OBJC_CACHE];

static unsigned objc_hash(const char *p) {
  uintptr_t v = (uintptr_t)p;
  return (unsigned)((v >> 3) ^ (v >> 11)) & (TYCHO_OBJC_CACHE - 1);
}

static void *sel(const char *name) {
  unsigned h = objc_hash(name);
  for (unsigned i = 0; i < TYCHO_OBJC_CACHE; i++) {
    unsigned slot = (h + i) & (TYCHO_OBJC_CACHE - 1);
    if (g_sel_keys[slot] == name) return g_sel_vals[slot];
    if (!g_sel_keys[slot]) {
      g_sel_vals[slot] = O.sel_registerName(name);
      g_sel_keys[slot] = name;
      return g_sel_vals[slot];
    }
  }
  return O.sel_registerName(name);
}

static void *cls(const char *name) {
  unsigned h = objc_hash(name);
  for (unsigned i = 0; i < TYCHO_OBJC_CACHE; i++) {
    unsigned slot = (h + i) & (TYCHO_OBJC_CACHE - 1);
    if (g_cls_keys[slot] == name) return g_cls_vals[slot];
    if (!g_cls_keys[slot]) {
      g_cls_vals[slot] = O.objc_getClass(name);
      g_cls_keys[slot] = name;
      return g_cls_vals[slot];
    }
  }
  return O.objc_getClass(name);
}

// Strict non-variadic objc_msgSend wrappers (critical for arm64 ABI!).
static void *call0(void *obj, const char *s) {
  typedef void *(*F)(void *, void *);
  return ((F)O.msgSend)(obj, sel(s));
}
static long call0_long(void *obj, const char *s) {
  typedef long (*F)(void *, void *);
  return ((F)O.msgSend)(obj, sel(s));
}
static unsigned long call0_ulong(void *obj, const char *s) {
  typedef unsigned long (*F)(void *, void *);
  return ((F)O.msgSend)(obj, sel(s));
}
static double call0_double(void *obj, const char *s) {
#if defined(__x86_64__)
  typedef double (*F)(void *, void *);
  return ((F)O.msgSend_fpret)(obj, sel(s));
#else
  typedef double (*F)(void *, void *);
  return ((F)O.msgSend)(obj, sel(s));
#endif
}
static void *call1_ptr(void *obj, const char *s, void *a) {
  typedef void *(*F)(void *, void *, void *);
  return ((F)O.msgSend)(obj, sel(s), a);
}
static void call1_bool(void *obj, const char *s, int a) {
  typedef void (*F)(void *, void *, signed char);
  ((F)O.msgSend)(obj, sel(s), (signed char)(a ? 1 : 0));
}
static void call1_long(void *obj, const char *s, long a) {
  typedef void (*F)(void *, void *, long);
  ((F)O.msgSend)(obj, sel(s), a);
}
static void call1_double(void *obj, const char *s, double a) {
  typedef void (*F)(void *, void *, double);
  ((F)O.msgSend)(obj, sel(s), a);
}
static TychoCGRect call0_rect(void *obj, const char *s) {
  TychoCGRect r;
  memset(&r, 0, sizeof(r));
#if defined(__x86_64__)
  typedef void (*F)(TychoCGRect *, void *, void *);
  ((F)O.msgSend_stret)(&r, obj, sel(s));
#else
  typedef TychoCGRect (*F)(void *, void *);
  r = ((F)O.msgSend)(obj, sel(s));
#endif
  return r;
}
static TychoCGPoint call0_point(void *obj, const char *s) {
  typedef TychoCGPoint (*F)(void *, void *);
  return ((F)O.msgSend)(obj, sel(s));
}

static void push_event(TychoMacWindow *tw, int32_t kind, int32_t a,
                       int32_t b, int32_t c) {
  if (!tw) return;
  tycho_ring_push(&tw->ev, kind, a, b, c);
}

static int register_window(TychoMacWindow *tw) {
  for (int i = 0; i < TYCHO_MAX_WINDOWS; i++) {
    if (!g_windows[i]) {
      g_windows[i] = tw;
      return 1;
    }
  }
  return 0; // caller must fail instead of handing out an event-less window
}

static void unregister_window(TychoMacWindow *tw) {
  for (int i = 0; i < TYCHO_MAX_WINDOWS; i++) {
    if (g_windows[i] == tw) { g_windows[i] = NULL; return; }
  }
}

static TychoMacWindow *find_window(void *ns_win) {
  for (int i = 0; i < TYCHO_MAX_WINDOWS; i++) {
    if (g_windows[i] && g_windows[i]->ns_win == ns_win) return g_windows[i];
  }
  if (!ns_win) {
    for (int i = 0; i < TYCHO_MAX_WINDOWS; i++) {
      if (g_windows[i]) return g_windows[i];
    }
  }
  return NULL;
}

static int32_t mac_keycode_to_tycho(unsigned short kc) {
  switch (kc) {
    case 0x00: return 'a'; case 0x0b: return 'b'; case 0x08: return 'c';
    case 0x02: return 'd'; case 0x0e: return 'e'; case 0x03: return 'f';
    case 0x05: return 'g'; case 0x04: return 'h'; case 0x22: return 'i';
    case 0x26: return 'j'; case 0x28: return 'k'; case 0x25: return 'l';
    case 0x2e: return 'm'; case 0x2d: return 'n'; case 0x1f: return 'o';
    case 0x23: return 'p'; case 0x0c: return 'q'; case 0x0f: return 'r';
    case 0x01: return 's'; case 0x11: return 't'; case 0x20: return 'u';
    case 0x09: return 'v'; case 0x0d: return 'w'; case 0x07: return 'x';
    case 0x10: return 'y'; case 0x06: return 'z';
    case 0x1d: return '0'; case 0x12: return '1'; case 0x13: return '2';
    case 0x14: return '3'; case 0x15: return '4'; case 0x17: return '5';
    case 0x16: return '6'; case 0x1a: return '7'; case 0x1c: return '8';
    case 0x19: return '9';
    case 0x35: return 0xff1b; // Escape
    case 0x24: return 0xff0d; // Return
    case 0x30: return 0xff09; // Tab
    case 0x33: return 0xff08; // Backspace
    case 0x31: return 0x0020; // Space
    case 0x7b: return 0xff51; // Left
    case 0x7e: return 0xff52; // Up
    case 0x7c: return 0xff53; // Right
    case 0x7d: return 0xff54; // Down
    // Navigation cluster + forward delete: named by KeyCode, so they must not
    // come back as Unknown(raw keycode).
    case 0x73: return 0xff50; // Home
    case 0x77: return 0xff57; // End
    case 0x74: return 0xff55; // PageUp
    case 0x79: return 0xff56; // PageDown
    case 0x72: return 0xff63; // Help/Insert
    case 0x75: return 0xffff; // Forward Delete
    // Command has no X11 equivalent; map it to Super_L/R like Win32 does for
    // the Windows keys.
    case 0x37: return 0xffeb; // Command
    case 0x36: return 0xffec; // Right Command
    case 0x7a: return 0xffbe; // F1
    case 0x78: return 0xffbf; // F2
    case 0x63: return 0xffc0; // F3
    case 0x76: return 0xffc1; // F4
    case 0x60: return 0xffc2; // F5
    case 0x61: return 0xffc3; // F6
    case 0x62: return 0xffc4; // F7
    case 0x64: return 0xffc5; // F8
    case 0x65: return 0xffc6; // F9
    case 0x6d: return 0xffc7; // F10
    case 0x67: return 0xffc8; // F11
    case 0x6f: return 0xffc9; // F12
    case 0x38: return 0xffe1; // LShift
    case 0x3c: return 0xffe2; // RShift
    case 0x3b: return 0xffe3; // LCtrl
    case 0x3e: return 0xffe4; // RCtrl
    case 0x3a: return 0xffe9; // LAlt
    case 0x3d: return 0xffea; // RAlt
    default: return (int32_t)kc;
  }
}

static int32_t mac_mods(unsigned long flags) {
  int32_t m = 0;
  if (flags & (1ul << 17)) m |= 1;  // Shift
  if (flags & (1ul << 18)) m |= 4;  // Control
  if (flags & (1ul << 19)) m |= 8;  // Option/Alt
  if (flags & (1ul << 20)) m |= 64; // Command -> Modifiers.super_key
  return m;
}

// ---------------------------------------------------------------------------
// NSWindowDelegate
//
// Deriving "the window closed" from `!isVisible` confuses closing with
// minimising (and with Cmd+H): both make the window invisible, so minimising
// used to tear the window down. AppKit already tells us what happened, so
// install a minimal delegate built at runtime (no Objective-C compiler needed).
// ---------------------------------------------------------------------------
static void *g_delegate = NULL;
static void *g_delegate_class = NULL;

static void mac_push_close(TychoMacWindow *tw) {
  if (!tw || tw->should_close) return;
  tw->should_close = 1;
  push_event(tw, TYCHO_EV_CLOSE, 0, 0, 0);
}

// -windowShouldClose: returning NO keeps the window alive; the host closes it
// through tycho_win_destroy() once it has seen the CloseRequested event.
static signed char mac_dlg_should_close(void *self, void *cmd, void *sender) {
  (void)self;
  (void)cmd;
  mac_push_close(find_window(sender));
  return 0;
}

static void mac_dlg_will_close(void *self, void *cmd, void *notification) {
  void *win;
  (void)self;
  (void)cmd;
  win = notification ? call0(notification, "object") : NULL;
  mac_push_close(find_window(win));
}

static void mac_dlg_became_key(void *self, void *cmd, void *notification) {
  void *win;
  TychoMacWindow *tw;
  (void)self;
  (void)cmd;
  win = notification ? call0(notification, "object") : NULL;
  tw = find_window(win);
  if (!tw) return;
  tw->focused = 1;
  push_event(tw, TYCHO_EV_FOCUS, 1, 0, 0);
}

static void mac_dlg_resigned_key(void *self, void *cmd, void *notification) {
  void *win;
  TychoMacWindow *tw;
  (void)self;
  (void)cmd;
  win = notification ? call0(notification, "object") : NULL;
  tw = find_window(win);
  if (!tw) return;
  tw->focused = 0;
  push_event(tw, TYCHO_EV_FOCUS, 0, 0, 0);
}

static void *mac_ensure_delegate(void) {
  void *nsobject;
  if (g_delegate) return g_delegate;
  if (!O.allocate_class_pair || !O.register_class_pair || !O.class_add_method) return NULL;
  nsobject = cls("NSObject");
  if (!nsobject) return NULL;
  g_delegate_class = O.allocate_class_pair(nsobject, "TychoWindowDelegate", 0);
  if (!g_delegate_class) return NULL;
  O.class_add_method(g_delegate_class, sel("windowShouldClose:"),
                     (TychoIMP)mac_dlg_should_close, "c@:@");
  O.class_add_method(g_delegate_class, sel("windowWillClose:"), (TychoIMP)mac_dlg_will_close,
                     "v@:@");
  O.class_add_method(g_delegate_class, sel("windowDidBecomeKey:"),
                     (TychoIMP)mac_dlg_became_key, "v@:@");
  O.class_add_method(g_delegate_class, sel("windowDidResignKey:"),
                     (TychoIMP)mac_dlg_resigned_key, "v@:@");
  O.register_class_pair(g_delegate_class);
  g_delegate = call0(g_delegate_class, "alloc");
  if (g_delegate) g_delegate = call0(g_delegate, "init");
  return g_delegate;
}

// Queues one code point: single BMP chars stay on the inline encoding, emoji go
// through the text pool because they do not fit a Char.
static void mac_push_text_cp(TychoMacWindow *tw, uint32_t cp) {
  char buf[4];
  int n = 0;
  if (cp < 0x80u) {
    buf[n++] = (char)cp;
  } else if (cp < 0x800u) {
    buf[n++] = (char)(0xC0u | (cp >> 6));
    buf[n++] = (char)(0x80u | (cp & 0x3Fu));
  } else if (cp < 0x10000u) {
    buf[n++] = (char)(0xE0u | (cp >> 12));
    buf[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    buf[n++] = (char)(0x80u | (cp & 0x3Fu));
  } else {
    buf[n++] = (char)(0xF0u | (cp >> 18));
    buf[n++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    buf[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    buf[n++] = (char)(0x80u | (cp & 0x3Fu));
  }
  tycho_ring_push_utf8(&tw->ev, TYCHO_EV_TEXT, buf, n);
}

// Updates mouse_x/mouse_y and emits MouseMove. In Locked mode the cursor is
// disassociated from the pointer, so `locationInWindow` freezes and only the
// per-event deltas carry movement.
static void mac_update_pointer(TychoMacWindow *tw, void *ev) {
  if (!tw || !ev) return;
  if (tw->cursor_mode == 2) {
    tw->mouse_x += call0_double(ev, "deltaX");
    tw->mouse_y += call0_double(ev, "deltaY");
  } else {
    TychoCGPoint pt = call0_point(ev, "locationInWindow");
    tw->mouse_x = pt.x;
    tw->mouse_y = (double)tw->height / (tw->scale > 0.0 ? tw->scale : 1.0) - pt.y;
  }
  push_event(tw, TYCHO_EV_MOUSE_MOVE, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y, 0);
}

MOONBIT_FFI_EXPORT int32_t tycho_win_init(void) {
  if (!g_init_done) {
    g_start_time = now_sec();
    g_init_done = 1;
    O.objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW | RTLD_LOCAL);
    O.foundation = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation",
                          RTLD_NOW | RTLD_LOCAL);
    O.appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit",
                      RTLD_NOW | RTLD_LOCAL);
    O.quartz = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
                      RTLD_NOW | RTLD_LOCAL);
    O.coregraphics =
        dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics",
               RTLD_NOW | RTLD_LOCAL);
    if (!O.objc || !O.foundation || !O.appkit || !O.quartz) return 0;
    *(void **)&O.objc_getClass = dlsym(O.objc, "objc_getClass");
    *(void **)&O.sel_registerName = dlsym(O.objc, "sel_registerName");
    O.msgSend = dlsym(O.objc, "objc_msgSend");
#if defined(__x86_64__)
    O.msgSend_fpret = dlsym(O.objc, "objc_msgSend_fpret");
    O.msgSend_stret = dlsym(O.objc, "objc_msgSend_stret");
#endif
    *(void **)&O.allocate_class_pair = dlsym(O.objc, "objc_allocateClassPair");
    *(void **)&O.register_class_pair = dlsym(O.objc, "objc_registerClassPair");
    *(void **)&O.class_add_method = dlsym(O.objc, "class_addMethod");
    if (O.coregraphics) {
      *(void **)&O.CGAssociateMouseAndMouseCursorPosition =
          dlsym(O.coregraphics, "CGAssociateMouseAndMouseCursorPosition");
    }
    void **mode_ptr = (void **)dlsym(O.foundation, "NSDefaultRunLoopMode");
    O.default_run_loop_mode = mode_ptr ? *mode_ptr : NULL;
    if (!O.objc_getClass || !O.sel_registerName || !O.msgSend) return 0;
    void *nsapp_cls = cls("NSApplication");
    if (!nsapp_cls) return 0;
    O.ns_app = call0(nsapp_cls, "sharedApplication");
    if (!O.ns_app) return 0;
    call1_long(O.ns_app, "setActivationPolicy:", 0);
    call0(O.ns_app, "finishLaunching");
  }
  return O.ns_app ? 1 : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_is_wayland(void) { return 0; }
MOONBIT_FFI_EXPORT void tycho_win_terminate(void) {}

MOONBIT_FFI_EXPORT uint64_t tycho_win_create(int32_t w, int32_t h, uint64_t title_ptr) {
  if (!tycho_win_init()) return 0;
  void *pool_cls = cls("NSAutoreleasePool");
  void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
  void *win_cls = cls("NSWindow");
  void *layer_cls = cls("CAMetalLayer");
  void *str_cls = cls("NSString");
  if (!win_cls || !layer_cls || !str_cls) {
    if (pool) call0(pool, "drain");
    return 0;
  }

  TychoCGRect frame = {{100.0, 100.0}, {(double)w, (double)h}};
  typedef void *(*InitWinFn)(void *, void *, TychoCGRect, unsigned long, unsigned long, signed char);
  void *win_alloc = call0(win_cls, "alloc");
  void *win = ((InitWinFn)O.msgSend)(
      win_alloc,
      sel("initWithContentRect:styleMask:backing:defer:"),
      frame, 15ul /* titled|closable|miniaturizable|resizable */,
      2ul /* NSBackingStoreBuffered */, (signed char)0);
  if (!win) {
    if (pool) call0(pool, "drain");
    return 0;
  }
  call1_bool(win, "setReleasedWhenClosed:", 0);
  const char *title = (const char *)(uintptr_t)title_ptr;
  if (title) {
    void *ns_title = call1_ptr(str_cls, "stringWithUTF8String:", (void *)title);
    if (ns_title) call1_ptr(win, "setTitle:", ns_title);
  }
  void *view = call0(win, "contentView");
  if (!view) {
    if (pool) call0(pool, "drain");
    return 0;
  }
  call1_bool(view, "setWantsLayer:", 1);
  void *layer = call0(layer_cls, "layer");
  if (!layer) {
    if (pool) call0(pool, "drain");
    return 0;
  }
  double scale = call0_double(win, "backingScaleFactor");
  if (scale <= 0.0) scale = 1.0;
  call1_double(layer, "setContentsScale:", scale);
  call1_ptr(view, "setLayer:", layer);
  call1_ptr(win, "makeKeyAndOrderFront:", NULL);
  call1_bool(O.ns_app, "activateIgnoringOtherApps:", 1);
  {
    // Close/minimise/key changes come from AppKit, not from `isVisible`.
    void *delegate = mac_ensure_delegate();
    if (delegate) call1_ptr(win, "setDelegate:", delegate);
  }

  TychoMacWindow *tw = (TychoMacWindow *)calloc(1, sizeof(TychoMacWindow));
  tw->ns_win = win;
  tw->ns_view = view;
  tw->metal_layer = layer;
  tw->scale = scale;
  tw->cursor_shape = -1;
  TychoCGRect vr = call0_rect(view, "bounds");
  tw->width = (int)(vr.size.width * scale + 0.5);
  tw->height = (int)(vr.size.height * scale + 0.5);
  if (tw->width <= 0) tw->width = w;
  if (tw->height <= 0) tw->height = h;
  tw->focused = 1;
  if (!register_window(tw)) {
    // Refuse instead of returning a window that never receives events.
    call1_ptr(win, "setDelegate:", NULL);
    call0(win, "close");
    call0(win, "release");
    free(tw);
    if (pool) call0(pool, "drain");
    return 0;
  }
  if (pool) call0(pool, "drain");
  return (uint64_t)(uintptr_t)tw;
}

MOONBIT_FFI_EXPORT void tycho_win_destroy(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw) return;
  if (tw->cursor_hidden) {
    void *c = cls("NSCursor");
    if (c) call0(c, "unhide");
    tw->cursor_hidden = 0;
  }
  if (tw->cursor_disassociated && O.CGAssociateMouseAndMouseCursorPosition) {
    O.CGAssociateMouseAndMouseCursorPosition(1);
    tw->cursor_disassociated = 0;
  }
  unregister_window(tw);
  if (tw->ns_win) {
    void *pool_cls = cls("NSAutoreleasePool");
    void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
    // The window was created with setReleasedWhenClosed:NO, so it is ours to
    // release -- the old code leaked one NSWindow + CAMetalLayer per window.
    call1_ptr(tw->ns_win, "setDelegate:", NULL);
    call0(tw->ns_win, "close");
    call0(tw->ns_win, "release");
    if (pool) call0(pool, "drain");
  }
  free(tw);
}

MOONBIT_FFI_EXPORT int32_t tycho_win_should_close(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->should_close : 1;
}

MOONBIT_FFI_EXPORT void tycho_win_set_should_close(uint64_t p, int32_t v) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (tw) tw->should_close = v ? 1 : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_width(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->width : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_height(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->height : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_take_resized(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw) return 0;
  int32_t r = tw->resized;
  tw->resized = 0;
  return r;
}

MOONBIT_FFI_EXPORT void tycho_win_set_title(uint64_t p, uint64_t title_ptr) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  const char *title = (const char *)(uintptr_t)title_ptr;
  if (!tw || !tw->ns_win || !title) return;
  void *pool_cls = cls("NSAutoreleasePool");
  void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
  void *ns_title = call1_ptr(cls("NSString"), "stringWithUTF8String:", (void *)title);
  if (ns_title) call1_ptr(tw->ns_win, "setTitle:", ns_title);
  if (pool) call0(pool, "drain");
}

MOONBIT_FFI_EXPORT double tycho_win_mouse_x(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->mouse_x : 0.0;
}

MOONBIT_FFI_EXPORT double tycho_win_mouse_y(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->mouse_y : 0.0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_mouse_button(uint64_t p, int32_t btn) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw || btn < 1 || btn >= 32) return 0;
  return (tw->mouse_buttons & (1u << (uint32_t)btn)) ? 1 : 0;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_next_event(uint64_t p, int32_t *out4) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw) return 0;
  return tycho_ring_next(&tw->ev, out4);
}

MOONBIT_FFI_EXPORT int32_t tycho_win_next_events(uint64_t p, int32_t *out,
                                                 int32_t max_events) {
  int32_t n = 0;
  while (n < max_events && tycho_win_next_event(p, out + n * 4)) n++;
  return n;
}

MOONBIT_FFI_EXPORT moonbit_string_t tycho_win_event_text(uint64_t p, int32_t off,
                                                         int32_t len) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw) return moonbit_make_string_raw(0);
  return tycho_ring_text(&tw->ev, off, len);
}

MOONBIT_FFI_EXPORT void tycho_win_poll(void) {
  if (!O.ns_app) return;
  typedef void *(*NextEvFn)(void *, void *, unsigned long long, void *, void *, signed char);
  NextEvFn next_ev = (NextEvFn)O.msgSend;
  void *s_next = sel("nextEventMatchingMask:untilDate:inMode:dequeue:");
  // Every -UTF8String / -characters on an event returns an autoreleased object;
  // draining once per poll keeps a render loop from growing the pool unbounded.
  void *pool_cls = cls("NSAutoreleasePool");
  void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
  for (;;) {
    void *ev = next_ev(O.ns_app, s_next, ~0ULL, NULL, O.default_run_loop_mode, (signed char)1);
    if (!ev) break;
    long etype = call0_long(ev, "type");
    void *ewin = call0(ev, "window");
    TychoMacWindow *tw = find_window(ewin);
    if (tw) {
      unsigned long flags = call0_ulong(ev, "modifierFlags");
      switch (etype) {
        case 10: { // NSKeyDown
          unsigned short kc = (unsigned short)call0_ulong(ev, "keyCode");
          push_event(tw, TYCHO_EV_KEY_DOWN, mac_keycode_to_tycho(kc), mac_mods(flags), 0);
          // Emit TextInput when Ctrl/Option/Cmd are not held
          if (!(flags & ((1ul << 18) | (1ul << 19) | (1ul << 20)))) {
            void *chars = call0(ev, "characters");
            const char *u8 = chars ? (const char *)call0(chars, "UTF8String") : NULL;
            if (u8) {
              const unsigned char *s = (const unsigned char *)u8;
              while (*s) {
                uint32_t cp = 0;
                if (*s < 0x80) { cp = *s++; }
                else if ((*s & 0xE0) == 0xC0 && s[1]) { cp = ((*s & 0x1F) << 6) | (s[1] & 0x3F); s += 2; }
                else if ((*s & 0xF0) == 0xE0 && s[1] && s[2]) { cp = ((*s & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); s += 3; }
                else if ((*s & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) { cp = ((*s & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); s += 4; }
                else { s++; continue; }
                if (cp >= 0x20 && cp != 0x7F && !(cp >= 0xF700 && cp <= 0xF8FF)) {
                  mac_push_text_cp(tw, cp);
                }
              }
            }
          }
          break;
        }
        case 11: { // NSKeyUp
          unsigned short kc = (unsigned short)call0_ulong(ev, "keyCode");
          push_event(tw, TYCHO_EV_KEY_UP, mac_keycode_to_tycho(kc), mac_mods(flags), 0);
          break;
        }
        case 12: { // NSFlagsChanged: a modifier went down or up
          // AppKit sends one event per modifier transition; the direction is
          // only visible in the modifier flags themselves.
          unsigned short kc = (unsigned short)call0_ulong(ev, "keyCode");
          int down = 0;
          switch (kc) {
            case 0x38: case 0x3c: down = (flags & (1ul << 17)) != 0; break; // Shift
            case 0x3b: case 0x3e: down = (flags & (1ul << 18)) != 0; break; // Control
            case 0x3a: case 0x3d: down = (flags & (1ul << 19)) != 0; break; // Option
            case 0x37: case 0x36: down = (flags & (1ul << 20)) != 0; break; // Command
            default: break;
          }
          if (kc == 0x38 || kc == 0x3c || kc == 0x3b || kc == 0x3e || kc == 0x3a ||
              kc == 0x3d || kc == 0x37 || kc == 0x36) {
            push_event(tw, down ? TYCHO_EV_KEY_DOWN : TYCHO_EV_KEY_UP,
                       mac_keycode_to_tycho(kc), mac_mods(flags), 0);
          }
          break;
        }
        case 5: case 6: case 7: case 27: { // MouseMoved / Dragged
          mac_update_pointer(tw, ev);
          break;
        }
        case 1: case 3: case 25: { // MouseDown (L=1, R=3, O=25)
          int btn = (etype == 1) ? 1 : (etype == 3) ? 3 : 2;
          mac_update_pointer(tw, ev);
          tw->mouse_buttons |= (1u << (uint32_t)btn);
          push_event(tw, TYCHO_EV_MOUSE_DOWN, btn, (int32_t)tw->mouse_x,
                     (int32_t)tw->mouse_y);
          break;
        }
        case 2: case 4: case 26: { // MouseUp
          int btn = (etype == 2) ? 1 : (etype == 4) ? 3 : 2;
          mac_update_pointer(tw, ev);
          tw->mouse_buttons &= ~(1u << (uint32_t)btn);
          push_event(tw, TYCHO_EV_MOUSE_UP, btn, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y);
          break;
        }
        case 22: { // ScrollWheel
          double dx = call0_double(ev, "scrollingDeltaX");
          double dy = call0_double(ev, "scrollingDeltaY");
          int ix = dx > 0.0 ? 1 : (dx < 0.0 ? -1 : 0);
          int iy = dy > 0.0 ? 1 : (dy < 0.0 ? -1 : 0);
          if (ix != 0 || iy != 0) push_event(tw, TYCHO_EV_MOUSE_SCROLL, ix, iy, 0);
          break;
        }
        default: break;
      }
    }
    call1_ptr(O.ns_app, "sendEvent:", ev);
  }
  for (int i = 0; i < TYCHO_MAX_WINDOWS; i++) {
    TychoMacWindow *tw = g_windows[i];
    if (!tw || !tw->ns_win) continue;
    // Closure is reported by the delegate (windowShouldClose:/windowWillClose:).
    // `!isVisible` is NOT a close signal: minimising and Cmd+H hide the window
    // too, and treating those as close tore the window down.
    double scale = call0_double(tw->ns_win, "backingScaleFactor");
    if (scale > 0.0 && scale != tw->scale) {
      tw->scale = scale;
      if (tw->metal_layer) call1_double(tw->metal_layer, "setContentsScale:", scale);
    }
    if (tw->ns_view) {
      TychoCGRect vr = call0_rect(tw->ns_view, "bounds");
      int pw = (int)(vr.size.width * tw->scale + 0.5);
      int ph = (int)(vr.size.height * tw->scale + 0.5);
      if (pw > 0 && ph > 0 && (pw != tw->width || ph != tw->height)) {
        tw->width = pw;
        tw->height = ph;
        tw->resized = 1;
        push_event(tw, TYCHO_EV_RESIZED, pw, ph, 0);
      }
    }
  }
  if (pool) call0(pool, "drain");
}

MOONBIT_FFI_EXPORT double tycho_win_time(void) {
  if (!g_init_done) tycho_win_init();
  return now_sec() - g_start_time;
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_display(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? (uint64_t)(uintptr_t)tw->ns_win : 0;
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_handle(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? (uint64_t)(uintptr_t)tw->metal_layer : 0;
}

MOONBIT_FFI_EXPORT void tycho_win_set_cursor_mode(uint64_t p, int32_t mode) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw) return;
  void *c = cls("NSCursor");
  int want_hidden = (mode != 0);
  if (tw->cursor_mode != mode) tw->cursor_shape = -1; // mode switch overrides it
  tw->cursor_mode = mode;
  // Locked means the app drives the pointer from relative motion; without
  // disassociating, the hardware cursor keeps moving and locationInWindow
  // freezes anyway (deltaX/deltaY are the only signal left).
  if (O.CGAssociateMouseAndMouseCursorPosition) {
    if (mode == 2 && !tw->cursor_disassociated) {
      O.CGAssociateMouseAndMouseCursorPosition(0);
      tw->cursor_disassociated = 1;
    } else if (mode != 2 && tw->cursor_disassociated) {
      O.CGAssociateMouseAndMouseCursorPosition(1);
      tw->cursor_disassociated = 0;
    }
  }
  if (!c) return;
  if (want_hidden && !tw->cursor_hidden) {
    call0(c, "hide");
    tw->cursor_hidden = 1;
  } else if (!want_hidden && tw->cursor_hidden) {
    call0(c, "unhide");
    tw->cursor_hidden = 0;
  }
}

static char *g_mac_clipboard = NULL;

MOONBIT_FFI_EXPORT void tycho_win_set_cursor_shape(uint64_t p, int32_t shape) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw || tw->cursor_mode != 0) return;
  if (tw->cursor_shape == shape) return; // UI re-requests this every frame
  tw->cursor_shape = shape;
  void *c = cls("NSCursor");
  if (!c) return;
  static const char *sels[6] = {
    "arrowCursor", "pointingHandCursor", "IBeamCursor",
    "crosshairCursor", "resizeLeftRightCursor", "resizeUpDownCursor"
  };
  int s = (shape >= 0 && shape < 6) ? shape : 0;
  void *cur = call0(c, sels[s]);
  if (cur) call0(cur, "set");
}

MOONBIT_FFI_EXPORT void tycho_win_set_clipboard(uint64_t p, uint64_t text_ptr) {
  (void)p;
  const char *text = (const char *)(uintptr_t)text_ptr;
  void *pool_cls;
  void *pool;
  void *pb_cls;
  void *ns_cls;
  free(g_mac_clipboard);
  g_mac_clipboard = text ? strdup(text) : NULL;
  pb_cls = cls("NSPasteboard");
  ns_cls = cls("NSString");
  if (!pb_cls || !ns_cls || !text) return;
  // stringWithUTF8String: / stringWithUTF8String: are autoreleased.
  pool_cls = cls("NSAutoreleasePool");
  pool = pool_cls ? call0(pool_cls, "new") : NULL;
  {
    void *pb = call0(pb_cls, "generalPasteboard");
    void *ns_str = call1_ptr(ns_cls, "stringWithUTF8String:", (void *)text);
    void *ns_type = call1_ptr(ns_cls, "stringWithUTF8String:", (void *)"public.utf8-plain-text");
    if (pb && ns_str && ns_type) {
      call0(pb, "clearContents");
      typedef signed char (*SetStrFn)(void *, void *, void *, void *);
      ((SetStrFn)O.msgSend)(pb, sel("setString:forType:"), ns_str, ns_type);
    }
  }
  if (pool) call0(pool, "drain");
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_get_clipboard(uint64_t p) {
  (void)p;
  {
    void *pb_cls = cls("NSPasteboard");
    void *ns_cls = cls("NSString");
    if (pb_cls && ns_cls) {
      void *pool_cls = cls("NSAutoreleasePool");
      void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
      char *out = NULL;
      void *pb = call0(pb_cls, "generalPasteboard");
      void *ns_type = call1_ptr(ns_cls, "stringWithUTF8String:", (void *)"public.utf8-plain-text");
      if (pb && ns_type) {
        void *str = call1_ptr(pb, "stringForType:", ns_type);
        const char *u8 = str ? (const char *)call0(str, "UTF8String") : NULL;
        // strdup before draining: `u8` points into an autoreleased NSString.
        if (u8) out = strdup(u8);
      }
      if (pool) call0(pool, "drain");
      if (out) return (uint64_t)(uintptr_t)out;
    }
  }
  return (uint64_t)(uintptr_t)strdup(g_mac_clipboard ? g_mac_clipboard : "");
}

MOONBIT_FFI_EXPORT void tycho_win_set_fullscreen(uint64_t p, int32_t fs) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  if (!tw || !tw->ns_win) return;
  int want = fs ? 1 : 0;
  if (tw->fullscreen == want) return;
  tw->fullscreen = want;
  call1_ptr(tw->ns_win, "toggleFullScreen:", NULL);
}

MOONBIT_FFI_EXPORT int32_t tycho_win_is_fullscreen(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return tw ? tw->fullscreen : 0;
}

MOONBIT_FFI_EXPORT double tycho_win_content_scale(uint64_t p) {
  TychoMacWindow *tw = (TychoMacWindow *)(uintptr_t)p;
  return (tw && tw->scale > 0.0) ? tw->scale : 1.0;
}

MOONBIT_FFI_EXPORT void tycho_win_set_bg_color(uint64_t p, int32_t r, int32_t g, int32_t b) {
  (void)p; (void)r; (void)g; (void)b;
}

MOONBIT_FFI_EXPORT int32_t tycho_win_has_pending_sync(uint64_t p) {
  (void)p; return 0;
}

MOONBIT_FFI_EXPORT void tycho_win_finish_sync(uint64_t p) {
  (void)p;
}

MOONBIT_FFI_EXPORT void tycho_win_wait_events(int32_t timeout_ms) {
  void *date_cls;
  void *date;
  if (timeout_ms <= 0 || !O.ns_app) return;
  // Block *inside* AppKit until an event is queued (or the deadline passes)
  // instead of sleeping and leaving the event in the queue: the old nanosleep
  // made a vsync-limited loop wake one frame late on every idle frame.
  date_cls = cls("NSDate");
  date = NULL;
  if (date_cls) {
    typedef void *(*DateFn)(void *, void *, double);
    date = ((DateFn)O.msgSend)(date_cls, sel("dateWithTimeIntervalSinceNow:"),
                               (double)timeout_ms / 1000.0);
  }
  if (date) {
    typedef void *(*NextEvFn)(void *, void *, unsigned long long, void *, void *, signed char);
    NextEvFn next_ev = (NextEvFn)O.msgSend;
    void *pool_cls = cls("NSAutoreleasePool");
    void *pool = pool_cls ? call0(pool_cls, "new") : NULL;
    // dequeue:NO peeks: the event stays queued for tycho_win_poll to translate.
    next_ev(O.ns_app, sel("nextEventMatchingMask:untilDate:inMode:dequeue:"), ~0ULL, date,
            O.default_run_loop_mode, (signed char)0);
    if (pool) call0(pool, "drain");
    tycho_win_poll();
    return;
  }
  {
    struct timespec ts;
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
  }
}

MOONBIT_FFI_EXPORT double tycho_win_refresh_rate(void) {
  void *screen_cls = cls("NSScreen");
  if (!screen_cls) return 60.0;
  {
    void *screen = call0(screen_cls, "mainScreen");
    // NSScreen.maximumFramesPerSecond exists on 10.15+.
    double fps = screen ? call0_double(screen, "maximumFramesPerSecond") : 0.0;
    return fps > 0.0 ? fps : 60.0;
  }
}

MOONBIT_FFI_EXPORT uint64_t tycho_win_monitor(uint64_t p) {
  (void)p;
  return 0;
}
#endif

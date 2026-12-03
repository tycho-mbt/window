// Native Wayland backend for laplaceliu/tycho_window.
//
// libwayland-client, libxkbcommon and libwayland-cursor are loaded at runtime
// with dlopen, so:
//   * consumers need no extra link flags (only -lX11 -lvulkan, as before);
//   * no Wayland development headers or wayland-scanner are needed to build;
//   * X11-only systems keep working: if the libraries or a compositor are
//     missing, window_stub.c falls back to the Xlib backend.
//
// The client ABI subset below (wl_message / wl_interface / wl_proxy_*) has been
// stable since libwayland 1.0. Protocol tables for xdg-shell, xdg-decoration,
// pointer-constraints and relative-pointer are written by hand from the
// upstream (MIT-licensed) XML so wayland-scanner is not required.
#include "moonbit.h"
#include "window_common.h"
#include <stdint.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define TYCHO_WL_MAX_WINDOWS 16
#define TYCHO_WL_MAX_OUTPUTS 8

// ---------------------------------------------------------------------------
// Minimal libwayland-client ABI
// ---------------------------------------------------------------------------
struct wl_proxy;
struct wl_display;
struct wl_message {
  const char *name;
  const char *signature;
  const struct wl_interface **types;
};
struct wl_interface {
  const char *name;
  int version;
  int method_count;
  const struct wl_message *methods;
  int event_count;
  const struct wl_message *events;
};
struct wl_array {
  size_t size;
  size_t alloc;
  void *data;
};
typedef int32_t wl_fixed_t;
typedef void (*wl_fn)(void);

static double wl_fixed_to_d(wl_fixed_t f) { return (double)f / 256.0; }

static struct {
  void *lib;
  struct wl_display *(*display_connect)(const char *);
  int (*display_get_fd)(struct wl_display *);
  int (*display_dispatch_pending)(struct wl_display *);
  int (*display_flush)(struct wl_display *);
  int (*display_roundtrip)(struct wl_display *);
  int (*display_prepare_read)(struct wl_display *);
  int (*display_read_events)(struct wl_display *);
  void (*display_cancel_read)(struct wl_display *);
  int (*display_get_error)(struct wl_display *);
  void (*proxy_marshal)(struct wl_proxy *, uint32_t, ...);
  struct wl_proxy *(*proxy_marshal_constructor)(struct wl_proxy *, uint32_t,
                                                const struct wl_interface *, ...);
  struct wl_proxy *(*proxy_marshal_constructor_versioned)(
      struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, ...);
  int (*proxy_add_listener)(struct wl_proxy *, wl_fn *, void *);
  void (*proxy_destroy)(struct wl_proxy *);
  const struct wl_interface *registry_iface;
  const struct wl_interface *compositor_iface;
  const struct wl_interface *surface_iface;
  const struct wl_interface *seat_iface;
  const struct wl_interface *pointer_iface;
  const struct wl_interface *keyboard_iface;
  const struct wl_interface *output_iface;
  const struct wl_interface *shm_iface;
  const struct wl_interface *data_device_manager_iface;
  const struct wl_interface *data_device_iface;
  const struct wl_interface *data_source_iface;
  const struct wl_interface *data_offer_iface;
} W;

// libxkbcommon (optional: keysym translation honours the user's layout).
static struct {
  void *lib;
  void *(*context_new)(int);
  void *(*keymap_new_from_string)(void *, const char *, int, int);
  void (*keymap_unref)(void *);
  void *(*state_new)(void *);
  void (*state_unref)(void *);
  int (*state_update_mask)(void *, uint32_t, uint32_t, uint32_t, uint32_t,
                           uint32_t, uint32_t);
  int (*keymap_key_get_syms_by_level)(void *, uint32_t, uint32_t, uint32_t,
                                      const uint32_t **);
  int (*state_mod_name_is_active)(void *, const char *, int);
  void *ctx;
  void *keymap;
  void *state;
} X;

// libwayland-cursor (optional: themed arrow cursor in Normal mode).
struct wl_cursor_image {
  uint32_t width, height, hotspot_x, hotspot_y, delay;
};
struct wl_cursor {
  unsigned int image_count;
  struct wl_cursor_image **images;
  char *name;
};
static struct {
  void *lib;
  void *(*theme_load)(const char *, int, struct wl_proxy *);
  struct wl_cursor *(*theme_get_cursor)(void *, const char *);
  struct wl_proxy *(*image_get_buffer)(struct wl_cursor_image *);
  void *theme;
  struct wl_cursor_image *image;
  struct wl_proxy *surface;
} C;

// ---------------------------------------------------------------------------
// Hand-written protocol tables
// ---------------------------------------------------------------------------
static const struct wl_interface *nulls[8] = {0};

static const struct wl_interface xdg_positioner_iface = {"xdg_positioner", 1, 0, 0, 0, 0};
static const struct wl_interface xdg_popup_iface = {"xdg_popup", 1, 0, 0, 0, 0};
static const struct wl_interface zwp_confined_pointer_v1_iface = {
    "zwp_confined_pointer_v1", 1, 0, 0, 0, 0};

// xdg_toplevel (v5)
static const struct wl_message xdg_toplevel_requests[] = {
    {"destroy", "", nulls},
    {"set_parent", "?o", nulls},
    {"set_title", "s", nulls},
    {"set_app_id", "s", nulls},
    {"show_window_menu", "ouii", nulls},
    {"move", "ou", nulls},
    {"resize", "ouu", nulls},
    {"set_max_size", "ii", nulls},
    {"set_min_size", "ii", nulls},
    {"set_maximized", "", nulls},
    {"unset_maximized", "", nulls},
    {"set_fullscreen", "?o", nulls},
    {"unset_fullscreen", "", nulls},
    {"set_minimized", "", nulls},
};
static const struct wl_message xdg_toplevel_events[] = {
    {"configure", "iia", nulls},
    {"close", "", nulls},
    {"configure_bounds", "4ii", nulls},
    {"wm_capabilities", "5a", nulls},
};
static const struct wl_interface xdg_toplevel_iface = {
    "xdg_toplevel", 5, 14, xdg_toplevel_requests, 4, xdg_toplevel_events};

// xdg_surface (v5)
static const struct wl_interface *xdg_surface_get_toplevel_types[] = {&xdg_toplevel_iface};
static const struct wl_interface *xdg_surface_get_popup_types[] = {
    &xdg_popup_iface, NULL, &xdg_positioner_iface};
static const struct wl_message xdg_surface_requests[] = {
    {"destroy", "", nulls},
    {"get_toplevel", "n", xdg_surface_get_toplevel_types},
    {"get_popup", "n?oo", xdg_surface_get_popup_types},
    {"set_window_geometry", "iiii", nulls},
    {"ack_configure", "u", nulls},
};
static const struct wl_message xdg_surface_events[] = {
    {"configure", "u", nulls},
};
static const struct wl_interface xdg_surface_iface = {
    "xdg_surface", 5, 5, xdg_surface_requests, 1, xdg_surface_events};

// xdg_wm_base (v5)
static const struct wl_interface *xdg_wm_base_positioner_types[] = {&xdg_positioner_iface};
static const struct wl_interface *xdg_wm_base_get_surface_types[] = {&xdg_surface_iface, NULL};
static const struct wl_message xdg_wm_base_requests[] = {
    {"destroy", "", nulls},
    {"create_positioner", "n", xdg_wm_base_positioner_types},
    {"get_xdg_surface", "no", xdg_wm_base_get_surface_types},
    {"pong", "u", nulls},
};
static const struct wl_message xdg_wm_base_events[] = {
    {"ping", "u", nulls},
};
static const struct wl_interface xdg_wm_base_iface = {
    "xdg_wm_base", 5, 4, xdg_wm_base_requests, 1, xdg_wm_base_events};

// zwp_text_input_v3 (hand-written from the upstream unstable-v3 XML)
static const struct wl_message ti_requests[] = {
    {"destroy", "", nulls},
    {"enable", "", nulls},
    {"disable", "", nulls},
    {"set_surrounding_text", "suu", nulls},
    {"set_text_change_cause", "u", nulls},
    {"set_content_type", "uu", nulls},
    {"set_cursor_rectangle", "iiii", nulls},
    {"commit", "", nulls},
};
static const struct wl_message ti_events[] = {
    {"enter", "o", nulls},
    {"leave", "o", nulls},
    {"preedit_string", "suu", nulls},
    {"commit_string", "s", nulls},
    {"delete_surrounding_text", "uu", nulls},
    {"done", "u", nulls},
};
static const struct wl_interface zwp_text_input_v3_iface = {
    "zwp_text_input_v3", 1, 8, ti_requests, 6, ti_events};
static const struct wl_interface *ti_get_types[] = {&zwp_text_input_v3_iface, NULL};
static const struct wl_message ti_mgr_requests[] = {
    {"destroy", "", nulls},
    {"get_text_input", "no", ti_get_types},
};
static const struct wl_interface zwp_text_input_manager_v3_iface = {
    "zwp_text_input_manager_v3", 1, 2, ti_mgr_requests, 0, 0};

// zxdg_decoration_manager_v1 / zxdg_toplevel_decoration_v1
static const struct wl_message zxdg_toplevel_decoration_requests[] = {
    {"destroy", "", nulls},
    {"set_mode", "u", nulls},
    {"unset_mode", "", nulls},
};
static const struct wl_message zxdg_toplevel_decoration_events[] = {
    {"configure", "u", nulls},
};
static const struct wl_interface zxdg_toplevel_decoration_iface = {
    "zxdg_toplevel_decoration_v1", 1, 3, zxdg_toplevel_decoration_requests, 1,
    zxdg_toplevel_decoration_events};
static const struct wl_interface *zxdg_get_decoration_types[] = {
    &zxdg_toplevel_decoration_iface, &xdg_toplevel_iface};
static const struct wl_message zxdg_decoration_manager_requests[] = {
    {"destroy", "", nulls},
    {"get_toplevel_decoration", "no", zxdg_get_decoration_types},
};
static const struct wl_interface zxdg_decoration_manager_iface = {
    "zxdg_decoration_manager_v1", 1, 2, zxdg_decoration_manager_requests, 0, 0};

// zwp_pointer_constraints_v1 / zwp_locked_pointer_v1
static const struct wl_message zwp_locked_pointer_requests[] = {
    {"destroy", "", nulls},
    {"set_cursor_position_hint", "ff", nulls},
    {"set_region", "?o", nulls},
};
static const struct wl_message zwp_locked_pointer_events[] = {
    {"locked", "", nulls},
    {"unlocked", "", nulls},
};
static const struct wl_interface zwp_locked_pointer_iface = {
    "zwp_locked_pointer_v1", 1, 3, zwp_locked_pointer_requests, 2,
    zwp_locked_pointer_events};
static const struct wl_interface *zwp_lock_types[] = {&zwp_locked_pointer_iface, NULL, NULL,
                                                      NULL, NULL};
static const struct wl_interface *zwp_confine_types[] = {&zwp_confined_pointer_v1_iface, NULL,
                                                         NULL, NULL, NULL};
static const struct wl_message zwp_pointer_constraints_requests[] = {
    {"destroy", "", nulls},
    {"lock_pointer", "noo?ou", zwp_lock_types},
    {"confine_pointer", "noo?ou", zwp_confine_types},
};
static const struct wl_interface zwp_pointer_constraints_iface = {
    "zwp_pointer_constraints_v1", 1, 3, zwp_pointer_constraints_requests, 0, 0};

// zwp_relative_pointer_manager_v1 / zwp_relative_pointer_v1
static const struct wl_message zwp_relative_pointer_requests[] = {
    {"destroy", "", nulls},
};
static const struct wl_message zwp_relative_pointer_events[] = {
    {"relative_motion", "uuffff", nulls},
};
static const struct wl_interface zwp_relative_pointer_iface = {
    "zwp_relative_pointer_v1", 1, 1, zwp_relative_pointer_requests, 1,
    zwp_relative_pointer_events};
static const struct wl_interface *zwp_get_relative_types[] = {&zwp_relative_pointer_iface, NULL};
static const struct wl_message zwp_relative_pointer_manager_requests[] = {
    {"destroy", "", nulls},
    {"get_relative_pointer", "no", zwp_get_relative_types},
};
static const struct wl_interface zwp_relative_pointer_manager_iface = {
    "zwp_relative_pointer_manager_v1", 1, 2, zwp_relative_pointer_manager_requests, 0, 0};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
typedef struct TychoWlWindow {
  struct wl_proxy *surface;
  struct wl_proxy *xdg_surface;
  struct wl_proxy *toplevel;
  struct wl_proxy *decoration;
  struct wl_proxy *locked;
  int should_close;
  // Logical (surface) size: this is what xdg_toplevel.configure speaks.
  int width, height;
  int pending_w, pending_h, pending_fs;
  int scale; // buffer scale; width()/height() report logical * scale
  int resized;
  int configured;
  int focused;
  int cursor_mode; // 0=Normal, 1=Hidden, 2=Locked
  int cursor_shape; // last requested CursorShape, -1 = unknown
  int fullscreen;
  struct wl_proxy *entered[TYCHO_WL_MAX_OUTPUTS];
  int n_entered;
  double mouse_x, mouse_y;
  uint32_t mouse_buttons;
  TychoEventRing ev;
} TychoWlWindow;

typedef struct TychoWlOutput {
  struct wl_proxy *proxy;
  uint32_t name;
  int scale;
  int refresh_mhz;
} TychoWlOutput;

static struct wl_display *g_wl = NULL;
static struct wl_proxy *g_registry, *g_compositor, *g_wm_base, *g_seat, *g_shm;
static struct wl_proxy *g_deco_mgr, *g_constraints, *g_rel_mgr;
static struct wl_proxy *g_ti_mgr, *g_ti;
static TychoWlWindow *g_ti_focus;
static struct wl_proxy *g_pointer, *g_keyboard, *g_relative;
static uint32_t g_seat_version = 1;
static uint32_t g_pointer_serial = 0;
// Last serial from any input event: wl_data_device.set_selection requires one.
static uint32_t g_input_serial = 0;
static TychoWlWindow *g_pointer_focus = NULL;
static TychoWlWindow *g_keyboard_focus = NULL;
// X11-compatible modifier mask (Shift=1, Lock=2, Ctrl=4, Mod1/Alt=8, Mod4/Super=64)
static uint32_t g_xmods = 0;
static TychoWlWindow *g_wl_windows[TYCHO_WL_MAX_WINDOWS] = {0};
// Fixed slots, never compacted: each output's listener gets `&g_outputs[i]` as
// user_data, so moving entries would make later events write into the wrong
// output (a live UAF-ish bug in the old `g_outputs[i] = g_outputs[--n]` compaction).
static TychoWlOutput g_outputs[TYCHO_WL_MAX_OUTPUTS];
static int g_n_outputs = 0; // live entries, for convenience only

static void wl_push_event(TychoWlWindow *tw, int32_t kind, int32_t a, int32_t b, int32_t c) {
  if (!tw) return;
  tycho_ring_push(&tw->ev, kind, a, b, c);
}

static TychoWlWindow *wl_find_window(struct wl_proxy *surface);

// One event per string: a multi-character IME preedit is a single queue entry
// instead of one per code point (which overflowed the ring on long input).
static void wl_push_utf8(TychoWlWindow *tw, int32_t kind, const char *s, int len) {
  if (!tw || !s || len <= 0) return;
  tycho_ring_push_utf8(&tw->ev, kind, s, len);
}

static void ti_enter(void *d, struct wl_proxy *ti, struct wl_proxy *surface) {
  (void)d; (void)ti;
  TychoWlWindow *tw = wl_find_window(surface);
  g_ti_focus = tw;
  if (!tw || !g_ti) return;
  W.proxy_marshal(g_ti, 1);                    // enable
  W.proxy_marshal(g_ti, 5, 0u, 0u);            // set_content_type
  W.proxy_marshal(g_ti, 6, 0, 0, tw->width, tw->height);
  W.proxy_marshal(g_ti, 7);                    // commit
}

static void ti_leave(void *d, struct wl_proxy *ti, struct wl_proxy *surface) {
  (void)d; (void)ti; (void)surface;
  g_ti_focus = NULL;
}

static void ti_preedit(void *d, struct wl_proxy *ti, const char *text,
                       uint32_t cursor_begin, uint32_t cursor_end) {
  (void)d; (void)ti; (void)cursor_begin; (void)cursor_end;
  TychoWlWindow *tw = g_ti_focus;
  if (!tw) return;
  wl_push_event(tw, 12, 0, 0, 0);
  if (text) wl_push_utf8(tw, 11, text, (int)strlen(text));
}

static void ti_commit(void *d, struct wl_proxy *ti, const char *text) {
  (void)d; (void)ti;
  TychoWlWindow *tw = g_ti_focus;
  if (tw && text) wl_push_utf8(tw, 13, text, (int)strlen(text));
}

static void ti_delete(void *d, struct wl_proxy *ti, uint32_t before, uint32_t after) {
  (void)d; (void)ti; (void)before; (void)after;
}

static void ti_done(void *d, struct wl_proxy *ti, uint32_t serial) {
  (void)d; (void)ti; (void)serial;
}

static const struct {
  void (*enter)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*leave)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*preedit_string)(void *, struct wl_proxy *, const char *, uint32_t, uint32_t);
  void (*commit_string)(void *, struct wl_proxy *, const char *);
  void (*delete_surrounding_text)(void *, struct wl_proxy *, uint32_t, uint32_t);
  void (*done)(void *, struct wl_proxy *, uint32_t);
} ti_listener = {ti_enter, ti_leave, ti_preedit, ti_commit, ti_delete, ti_done};

static TychoWlWindow *wl_find_window(struct wl_proxy *surface) {
  if (!surface) return NULL;
  for (int i = 0; i < TYCHO_WL_MAX_WINDOWS; i++) {
    if (g_wl_windows[i] && g_wl_windows[i]->surface == surface) return g_wl_windows[i];
  }
  return NULL;
}

static void add_listener(struct wl_proxy *p, const void *listener, void *data) {
  if (p) W.proxy_add_listener(p, (wl_fn *)listener, data);
}
 
static void wl_ensure_text_input(void) {
  if (g_ti || !g_ti_mgr || !g_seat) return;
  g_ti = W.proxy_marshal_constructor(g_ti_mgr, 1, &zwp_text_input_v3_iface,
                                     NULL, g_seat);
  if (g_ti) add_listener(g_ti, &ti_listener, NULL);
}

static void destroy_with_request(struct wl_proxy *p, uint32_t destroy_opcode) {
  if (!p) return;
  W.proxy_marshal(p, destroy_opcode);
  W.proxy_destroy(p);
}

// ---------------------------------------------------------------------------
// Clipboard (wl_data_device_manager)
//
// The old implementation forwarded everything to the X11 backend's static
// string, i.e. copy/paste only worked inside this process. This is the real
// thing: a wl_data_source for writes, wl_data_offer.receive() for reads.
// ---------------------------------------------------------------------------
static struct wl_proxy *g_data_mgr, *g_data_device, *g_data_source;
static struct wl_proxy *g_selection_offer, *g_pending_offer;
static char g_pending_mime[64];
static char g_offer_mime[64];
static char *g_wl_clipboard = NULL;

static void copy_str(char *dst, size_t cap, const char *src) {
  size_t n;
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = 0;
    return;
  }
  n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = 0;
}

static int mime_rank(const char *mime) {
  if (!mime) return 0;
  if (strcmp(mime, "text/plain;charset=utf-8") == 0) return 4;
  if (strcmp(mime, "UTF8_STRING") == 0) return 3;
  if (strcmp(mime, "text/plain") == 0) return 2;
  if (strcmp(mime, "STRING") == 0) return 1;
  return 0;
}

static void do_offer(void *d, struct wl_proxy *offer, const char *mime) {
  (void)d;
  (void)offer;
  if (mime_rank(mime) > mime_rank(g_pending_mime)) {
    copy_str(g_pending_mime, sizeof(g_pending_mime), mime);
  }
}
static void do_source_actions(void *d, struct wl_proxy *offer, uint32_t actions) {
  (void)d; (void)offer; (void)actions;
}
static void do_action(void *d, struct wl_proxy *offer, uint32_t action) {
  (void)d; (void)offer; (void)action;
}

static const struct {
  void (*offer)(void *, struct wl_proxy *, const char *);
  void (*source_actions)(void *, struct wl_proxy *, uint32_t);
  void (*action)(void *, struct wl_proxy *, uint32_t);
} data_offer_listener = {do_offer, do_source_actions, do_action};

static void dd_data_offer(void *d, struct wl_proxy *dev, struct wl_proxy *offer) {
  (void)d;
  (void)dev;
  // The mime list arrives on this proxy before `selection`, so listen now.
  g_pending_offer = offer;
  g_pending_mime[0] = 0;
  add_listener(offer, &data_offer_listener, NULL);
}
static void dd_enter(void *d, struct wl_proxy *dev, uint32_t serial, struct wl_proxy *surface,
                     wl_fixed_t x, wl_fixed_t y, struct wl_proxy *offer) {
  (void)d; (void)dev; (void)serial; (void)surface; (void)x; (void)y; (void)offer;
}
static void dd_leave(void *d, struct wl_proxy *dev) { (void)d; (void)dev; }
static void dd_motion(void *d, struct wl_proxy *dev, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
  (void)d; (void)dev; (void)time; (void)x; (void)y;
}
static void dd_drop(void *d, struct wl_proxy *dev) { (void)d; (void)dev; }

static void dd_selection(void *d, struct wl_proxy *dev, struct wl_proxy *offer) {
  (void)d;
  (void)dev;
  if (g_selection_offer && g_selection_offer != offer) {
    W.proxy_marshal(g_selection_offer, 2); // destroy
    W.proxy_destroy(g_selection_offer);
  }
  g_selection_offer = offer;
  if (offer && offer == g_pending_offer) {
    memcpy(g_offer_mime, g_pending_mime, sizeof(g_offer_mime));
  } else if (!offer) {
    g_offer_mime[0] = 0;
  }
}

static const struct {
  void (*data_offer)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*enter)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *, wl_fixed_t, wl_fixed_t,
                struct wl_proxy *);
  void (*leave)(void *, struct wl_proxy *);
  void (*motion)(void *, struct wl_proxy *, uint32_t, wl_fixed_t, wl_fixed_t);
  void (*drop)(void *, struct wl_proxy *);
  void (*selection)(void *, struct wl_proxy *, struct wl_proxy *);
} data_device_listener = {dd_data_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_selection};

static void ds_target(void *d, struct wl_proxy *src, const char *mime) {
  (void)d; (void)src; (void)mime;
}
// The compositor hands us a pipe end; write the clipboard text and close it.
static void ds_send(void *d, struct wl_proxy *src, const char *mime, int32_t fd) {
  (void)d;
  (void)src;
  (void)mime;
  if (fd >= 0) {
    if (g_wl_clipboard) {
      size_t len = strlen(g_wl_clipboard);
      size_t off = 0;
      while (off < len) {
        ssize_t n = write(fd, g_wl_clipboard + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
      }
    }
    close(fd);
  }
}
// Cancelled sources are retired on the next poll, never from inside their own
// dispatch: destroying a proxy while libwayland is still iterating its events
// is how clients get "invalid object" aborts.
#define TYCHO_WL_GC_MAX 8
static struct wl_proxy *g_gc_sources[TYCHO_WL_GC_MAX];
static int g_gc_count = 0;

static void ds_cancelled(void *d, struct wl_proxy *src) {
  (void)d;
  if (g_data_source == src) g_data_source = NULL;
  if (g_gc_count < TYCHO_WL_GC_MAX) g_gc_sources[g_gc_count++] = src;
}

static void wl_gc_sources(void) {
  while (g_gc_count > 0) {
    g_gc_count--;
    destroy_with_request(g_gc_sources[g_gc_count], 1); // data_source.destroy
    g_gc_sources[g_gc_count] = NULL;
  }
}
static void ds_drop_performed(void *d, struct wl_proxy *src) { (void)d; (void)src; }
static void ds_finished(void *d, struct wl_proxy *src) { (void)d; (void)src; }
static void ds_action(void *d, struct wl_proxy *src, uint32_t action) {
  (void)d; (void)src; (void)action;
}

static const struct {
  void (*target)(void *, struct wl_proxy *, const char *);
  void (*send)(void *, struct wl_proxy *, const char *, int32_t);
  void (*cancelled)(void *, struct wl_proxy *);
  void (*dnd_drop_performed)(void *, struct wl_proxy *);
  void (*dnd_finished)(void *, struct wl_proxy *);
  void (*action)(void *, struct wl_proxy *, uint32_t);
} data_source_listener = {ds_target,          ds_send,   ds_cancelled,
                          ds_drop_performed, ds_finished, ds_action};

static void wl_ensure_data_device(void) {
  if (g_data_device || !g_data_mgr || !g_seat || !W.data_device_iface) return;
  g_data_device =
      W.proxy_marshal_constructor(g_data_mgr, 1, W.data_device_iface, NULL, g_seat);
  if (g_data_device) add_listener(g_data_device, &data_device_listener, NULL);
}

// ---------------------------------------------------------------------------
// Library loading
// ---------------------------------------------------------------------------
#define LOAD_SYM(lib, dst, name)                         \
  do {                                                   \
    *(void **)(&(dst)) = dlsym((lib), (name));           \
    if (!(dst)) return 0;                                \
  } while (0)

static int load_wayland(void) {
  if (W.lib) return 1;
  void *lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return 0;
  LOAD_SYM(lib, W.display_connect, "wl_display_connect");
  LOAD_SYM(lib, W.display_get_fd, "wl_display_get_fd");
  LOAD_SYM(lib, W.display_dispatch_pending, "wl_display_dispatch_pending");
  LOAD_SYM(lib, W.display_flush, "wl_display_flush");
  LOAD_SYM(lib, W.display_roundtrip, "wl_display_roundtrip");
  LOAD_SYM(lib, W.display_prepare_read, "wl_display_prepare_read");
  LOAD_SYM(lib, W.display_read_events, "wl_display_read_events");
  LOAD_SYM(lib, W.display_cancel_read, "wl_display_cancel_read");
  LOAD_SYM(lib, W.display_get_error, "wl_display_get_error");
  LOAD_SYM(lib, W.proxy_marshal, "wl_proxy_marshal");
  LOAD_SYM(lib, W.proxy_marshal_constructor, "wl_proxy_marshal_constructor");
  LOAD_SYM(lib, W.proxy_marshal_constructor_versioned,
           "wl_proxy_marshal_constructor_versioned");
  LOAD_SYM(lib, W.proxy_add_listener, "wl_proxy_add_listener");
  LOAD_SYM(lib, W.proxy_destroy, "wl_proxy_destroy");
  LOAD_SYM(lib, W.registry_iface, "wl_registry_interface");
  LOAD_SYM(lib, W.compositor_iface, "wl_compositor_interface");
  LOAD_SYM(lib, W.surface_iface, "wl_surface_interface");
  LOAD_SYM(lib, W.seat_iface, "wl_seat_interface");
  LOAD_SYM(lib, W.pointer_iface, "wl_pointer_interface");
  LOAD_SYM(lib, W.keyboard_iface, "wl_keyboard_interface");
  LOAD_SYM(lib, W.output_iface, "wl_output_interface");
  LOAD_SYM(lib, W.shm_iface, "wl_shm_interface");
  LOAD_SYM(lib, W.data_device_manager_iface, "wl_data_device_manager_interface");
  LOAD_SYM(lib, W.data_device_iface, "wl_data_device_interface");
  LOAD_SYM(lib, W.data_source_iface, "wl_data_source_interface");
  LOAD_SYM(lib, W.data_offer_iface, "wl_data_offer_interface");
  W.lib = lib;
  return 1;
}

static int load_xkb(void) {
  if (X.lib) return 1;
  void *lib = dlopen("libxkbcommon.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return 0;
  LOAD_SYM(lib, X.context_new, "xkb_context_new");
  LOAD_SYM(lib, X.keymap_new_from_string, "xkb_keymap_new_from_string");
  LOAD_SYM(lib, X.keymap_unref, "xkb_keymap_unref");
  LOAD_SYM(lib, X.state_new, "xkb_state_new");
  LOAD_SYM(lib, X.state_unref, "xkb_state_unref");
  LOAD_SYM(lib, X.state_update_mask, "xkb_state_update_mask");
  LOAD_SYM(lib, X.keymap_key_get_syms_by_level, "xkb_keymap_key_get_syms_by_level");
  LOAD_SYM(lib, X.state_mod_name_is_active, "xkb_state_mod_name_is_active");
  X.ctx = X.context_new(0);
  if (!X.ctx) return 0;
  X.lib = lib;
  return 1;
}

static int load_cursor(void) {
  if (C.lib) return 1;
  void *lib = dlopen("libwayland-cursor.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return 0;
  LOAD_SYM(lib, C.theme_load, "wl_cursor_theme_load");
  LOAD_SYM(lib, C.theme_get_cursor, "wl_cursor_theme_get_cursor");
  LOAD_SYM(lib, C.image_get_buffer, "wl_cursor_image_get_buffer");
  C.lib = lib;
  return 1;
}

// ---------------------------------------------------------------------------
// Keyboard: evdev keycode -> X11 keysym (matches the KEY_* constants)
// ---------------------------------------------------------------------------
static uint32_t evdev_fallback_keysym(uint32_t key) {
  static const char row1[] = "1234567890";  // evdev 2..11
  static const char row2[] = "qwertyuiop";  // evdev 16..25
  static const char row3[] = "asdfghjkl";   // evdev 30..38
  static const char row4[] = "zxcvbnm";     // evdev 44..50
  if (key >= 2 && key <= 11) return (uint32_t)row1[key - 2];
  if (key >= 16 && key <= 25) return (uint32_t)row2[key - 16];
  if (key >= 30 && key <= 38) return (uint32_t)row3[key - 30];
  if (key >= 44 && key <= 50) return (uint32_t)row4[key - 44];
  if (key >= 59 && key <= 68) return 0xffbe + (key - 59); // F1..F10
  switch (key) {
    case 1: return 0xff1b;   // Escape
    case 14: return 0xff08;  // BackSpace
    case 15: return 0xff09;  // Tab
    case 28: return 0xff0d;  // Return
    case 29: return 0xffe3;  // Control_L
    case 42: return 0xffe1;  // Shift_L
    case 54: return 0xffe2;  // Shift_R
    case 56: return 0xffe9;  // Alt_L
    case 57: return 0x0020;  // space
    case 87: return 0xffc8;  // F11
    case 88: return 0xffc9;  // F12
    case 97: return 0xffe4;  // Control_R
    case 100: return 0xffea; // Alt_R
    case 103: return 0xff52; // Up
    case 105: return 0xff51; // Left
    case 106: return 0xff53; // Right
    case 108: return 0xff54; // Down
    // Navigation cluster: KeyCode names all of these, so the fallback table
    // must not leave them as Unknown(evdev).
    case 102: return 0xff50; // Home
    case 107: return 0xff57; // End
    case 104: return 0xff55; // PageUp
    case 109: return 0xff56; // PageDown
    case 110: return 0xff63; // Insert
    case 111: return 0xffff; // Delete
    // Super: X11 Mod4 keysyms (Super_L/R). xkb resolves these normally, the
    // fallback only needs the left one for `super_key` to register.
    case 125: return 0xffeb; // Super_L
    case 126: return 0xffec; // Super_R
    default: return 0;
  }
}

static uint32_t keysym_for(uint32_t key) {
  if (X.keymap) {
    const uint32_t *syms = NULL;
    // Level 0 of layout 0 == XLookupKeysym(ev, 0) on the X11 backend.
    int n = X.keymap_key_get_syms_by_level(X.keymap, key + 8, 0, 0, &syms);
    if (n > 0 && syms) return syms[0];
  }
  return evdev_fallback_keysym(key);
}

static void kb_keymap(void *d, struct wl_proxy *kb, uint32_t format, int32_t fd, uint32_t size) {
  (void)d; (void)kb;
  if (format != 1 /* WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 */ || !load_xkb()) {
    close(fd);
    return;
  }
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return;
  void *keymap = X.keymap_new_from_string(X.ctx, map, 1 /* TEXT_V1 */, 0);
  munmap(map, size);
  if (!keymap) return;
  void *state = X.state_new(keymap);
  if (!state) {
    X.keymap_unref(keymap);
    return;
  }
  if (X.state) X.state_unref(X.state);
  if (X.keymap) X.keymap_unref(X.keymap);
  X.keymap = keymap;
  X.state = state;
}

static void kb_enter(void *d, struct wl_proxy *kb, uint32_t serial, struct wl_proxy *surface,
                     struct wl_array *keys) {
  (void)d; (void)kb; (void)keys;
  g_input_serial = serial;
  TychoWlWindow *tw = wl_find_window(surface);
  g_keyboard_focus = tw;
  if (tw) {
    tw->focused = 1;
    wl_push_event(tw, 9, 1, 0, 0);
  }
}

static void kb_leave(void *d, struct wl_proxy *kb, uint32_t serial, struct wl_proxy *surface) {
  (void)d; (void)kb; (void)serial;
  TychoWlWindow *tw = wl_find_window(surface);
  if (tw) {
    tw->focused = 0;
    wl_push_event(tw, 9, 0, 0, 0);
  }
  if (g_keyboard_focus == tw) g_keyboard_focus = NULL;
}

static void kb_key(void *d, struct wl_proxy *kb, uint32_t serial, uint32_t time, uint32_t key,
                   uint32_t state) {
  (void)d; (void)kb; (void)time;
  if (!g_keyboard_focus) return;
  g_input_serial = serial; // clipboard set_selection needs a recent input serial
  uint32_t ks = keysym_for(key);
  if (ks == 0) return;
  // state: 0 = released, 1 = pressed (2 = repeated, wl_keyboard v10+).
  wl_push_event(g_keyboard_focus, state ? 3 : 4, (int32_t)ks, (int32_t)g_xmods, 0);
  if (state && !(g_xmods & 4u) && !(g_xmods & 8u)) {
    // Unicode keysyms (0x01000000 + codepoint) are already composed by the
    // compositor's keymap; expose them as IME commits. ASCII uses TextInput.
    if (ks >= 0x01000100 && ks <= 0x0110FFFF) {
      wl_push_event(g_keyboard_focus, 13, (int32_t)(ks - 0x01000000), 0, 0);
    } else if (ks >= 0x20 && ks <= 0x7e) {
      wl_push_event(g_keyboard_focus, 10, (int32_t)ks, 0, 0);
    }
  }
}

static void kb_modifiers(void *d, struct wl_proxy *kb, uint32_t serial, uint32_t depressed,
                         uint32_t latched, uint32_t locked, uint32_t group) {
  (void)d; (void)kb; (void)serial;
  if (!X.state) return;
  X.state_update_mask(X.state, depressed, latched, locked, 0, 0, group);
  const int effective = 1 << 3; // XKB_STATE_MODS_EFFECTIVE
  uint32_t m = 0;
  if (X.state_mod_name_is_active(X.state, "Shift", effective) > 0) m |= 1;
  if (X.state_mod_name_is_active(X.state, "Lock", effective) > 0) m |= 2;
  if (X.state_mod_name_is_active(X.state, "Control", effective) > 0) m |= 4;
  if (X.state_mod_name_is_active(X.state, "Mod1", effective) > 0) m |= 8;
  // Mod4 is Super/Windows/Command; Modifiers.super_key is bit 64.
  if (X.state_mod_name_is_active(X.state, "Mod4", effective) > 0) m |= 64;
  g_xmods = m;
}

static void kb_repeat_info(void *d, struct wl_proxy *kb, int32_t rate, int32_t delay) {
  (void)d; (void)kb; (void)rate; (void)delay;
}

static const struct {
  void (*keymap)(void *, struct wl_proxy *, uint32_t, int32_t, uint32_t);
  void (*enter)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *, struct wl_array *);
  void (*leave)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *);
  void (*key)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
  void (*modifiers)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
  void (*repeat_info)(void *, struct wl_proxy *, int32_t, int32_t);
} keyboard_listener = {kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat_info};

// ---------------------------------------------------------------------------
// Pointer
// ---------------------------------------------------------------------------
static void apply_cursor(TychoWlWindow *tw) {
  if (!g_pointer || !tw || g_pointer_focus != tw) return;
  if (tw->cursor_mode == 0 && C.image && C.surface) {
    // wl_pointer.set_cursor(serial, surface, hotspot_x, hotspot_y)
    W.proxy_marshal(g_pointer, 0, g_pointer_serial, C.surface, (int32_t)C.image->hotspot_x,
                    (int32_t)C.image->hotspot_y);
  } else {
    W.proxy_marshal(g_pointer, 0, g_pointer_serial, (struct wl_proxy *)NULL, 0, 0);
  }
}

static void ensure_cursor_theme(void) {
  if (C.theme || !g_shm || !g_compositor || !load_cursor()) return;
  const char *theme = getenv("XCURSOR_THEME");
  const char *size_s = getenv("XCURSOR_SIZE");
  int size = size_s ? atoi(size_s) : 24;
  if (size <= 0) size = 24;
  C.theme = C.theme_load(theme, size, g_shm);
  if (!C.theme) return;
  struct wl_cursor *cur = C.theme_get_cursor(C.theme, "left_ptr");
  if (!cur) cur = C.theme_get_cursor(C.theme, "default");
  if (!cur || cur->image_count == 0) return;
  C.image = cur->images[0];
  struct wl_proxy *buf = C.image_get_buffer(C.image);
  if (!buf) return;
  C.surface = W.proxy_marshal_constructor(g_compositor, 0, W.surface_iface, NULL);
  if (!C.surface) return;
  W.proxy_marshal(C.surface, 1, buf, 0, 0);                                         // attach
  W.proxy_marshal(C.surface, 2, 0, 0, (int32_t)C.image->width, (int32_t)C.image->height); // damage
  W.proxy_marshal(C.surface, 6);                                                    // commit
}

static void ptr_enter(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *surface,
                      wl_fixed_t x, wl_fixed_t y) {
  (void)d; (void)p;
  g_pointer_serial = serial;
  g_input_serial = serial;
  TychoWlWindow *tw = wl_find_window(surface);
  g_pointer_focus = tw;
  if (!tw) return;
  if (tw->cursor_mode != 2) {
    tw->mouse_x = wl_fixed_to_d(x);
    tw->mouse_y = wl_fixed_to_d(y);
  }
  ensure_cursor_theme();
  apply_cursor(tw);
}

static void ptr_leave(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *surface) {
  (void)d; (void)p; (void)serial;
  if (g_pointer_focus == wl_find_window(surface)) g_pointer_focus = NULL;
}

static void ptr_motion(void *d, struct wl_proxy *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
  (void)d; (void)p; (void)time;
  TychoWlWindow *tw = g_pointer_focus;
  if (!tw || (tw->cursor_mode == 2 && tw->locked)) return; // relative_motion drives Locked
  tw->mouse_x = wl_fixed_to_d(x);
  tw->mouse_y = wl_fixed_to_d(y);
  wl_push_event(tw, 5, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y, 0);
}

static void ptr_button(void *d, struct wl_proxy *p, uint32_t serial, uint32_t time,
                       uint32_t button, uint32_t state) {
  (void)d; (void)p; (void)time;
  g_pointer_serial = serial;
  g_input_serial = serial;
  TychoWlWindow *tw = g_pointer_focus;
  if (!tw) return;
  // Linux input codes -> X11 button numbers (1=left, 2=middle, 3=right, 8/9=side).
  int btn;
  switch (button) {
    case 0x110: btn = 1; break; // BTN_LEFT
    case 0x111: btn = 3; break; // BTN_RIGHT
    case 0x112: btn = 2; break; // BTN_MIDDLE
    case 0x113: btn = 8; break; // BTN_SIDE
    case 0x114: btn = 9; break; // BTN_EXTRA
    default: btn = 10 + (int)(button & 0xf); break;
  }
  if (state) {
    tw->mouse_buttons |= (1u << (uint32_t)btn);
    wl_push_event(tw, 6, btn, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y);
  } else {
    tw->mouse_buttons &= ~(1u << (uint32_t)btn);
    wl_push_event(tw, 7, btn, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y);
  }
}

static void ptr_axis(void *d, struct wl_proxy *p, uint32_t time, uint32_t axis, wl_fixed_t v) {
  (void)d; (void)p; (void)time;
  TychoWlWindow *tw = g_pointer_focus;
  if (!tw || v == 0) return;
  if (axis == 0 /* VERTICAL_SCROLL */) {
    wl_push_event(tw, 8, 0, v > 0 ? -1 : 1, 0);
  } else if (axis == 1 /* HORIZONTAL_SCROLL */) {
    wl_push_event(tw, 8, v > 0 ? 1 : -1, 0, 0);
  }
}

static void ptr_frame(void *d, struct wl_proxy *p) { (void)d; (void)p; }
static void ptr_axis_source(void *d, struct wl_proxy *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void *d, struct wl_proxy *p, uint32_t t, uint32_t a) {
  (void)d; (void)p; (void)t; (void)a;
}
static void ptr_axis_discrete(void *d, struct wl_proxy *p, uint32_t a, int32_t v) {
  (void)d; (void)p; (void)a; (void)v;
}

static const struct {
  void (*enter)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *, wl_fixed_t, wl_fixed_t);
  void (*leave)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *);
  void (*motion)(void *, struct wl_proxy *, uint32_t, wl_fixed_t, wl_fixed_t);
  void (*button)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
  void (*axis)(void *, struct wl_proxy *, uint32_t, uint32_t, wl_fixed_t);
  void (*frame)(void *, struct wl_proxy *);
  void (*axis_source)(void *, struct wl_proxy *, uint32_t);
  void (*axis_stop)(void *, struct wl_proxy *, uint32_t, uint32_t);
  void (*axis_discrete)(void *, struct wl_proxy *, uint32_t, int32_t);
} pointer_listener = {ptr_enter,  ptr_leave,       ptr_motion,    ptr_button,       ptr_axis,
                      ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete};

static void rel_motion(void *d, struct wl_proxy *p, uint32_t hi, uint32_t lo, wl_fixed_t dx,
                       wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy) {
  (void)d; (void)p; (void)hi; (void)lo; (void)udx; (void)udy;
  TychoWlWindow *tw = g_pointer_focus;
  if (!tw || tw->cursor_mode != 2) return;
  tw->mouse_x += wl_fixed_to_d(dx);
  tw->mouse_y += wl_fixed_to_d(dy);
  wl_push_event(tw, 5, (int32_t)tw->mouse_x, (int32_t)tw->mouse_y, 0);
}

static const struct {
  void (*relative_motion)(void *, struct wl_proxy *, uint32_t, uint32_t, wl_fixed_t, wl_fixed_t,
                          wl_fixed_t, wl_fixed_t);
} relative_listener = {rel_motion};

static void locked_noop(void *d, struct wl_proxy *p) { (void)d; (void)p; }
static const struct {
  void (*locked)(void *, struct wl_proxy *);
  void (*unlocked)(void *, struct wl_proxy *);
} locked_listener = {locked_noop, locked_noop};

// ---------------------------------------------------------------------------
// Seat / output / registry / shell
// ---------------------------------------------------------------------------
static void seat_capabilities(void *d, struct wl_proxy *seat, uint32_t caps) {
  (void)d;
  int has_pointer = (caps & 1) != 0;
  int has_keyboard = (caps & 2) != 0;
  wl_ensure_data_device();
  if (has_pointer && !g_pointer) {
    g_pointer = W.proxy_marshal_constructor(seat, 0, W.pointer_iface, NULL);
    add_listener(g_pointer, &pointer_listener, NULL);
    if (g_rel_mgr && g_pointer) {
      g_relative = W.proxy_marshal_constructor(g_rel_mgr, 1, &zwp_relative_pointer_iface, NULL,
                                               g_pointer);
      add_listener(g_relative, &relative_listener, NULL);
    }
  } else if (!has_pointer && g_pointer) {
    destroy_with_request(g_relative, 0);
    g_relative = NULL;
    if (g_seat_version >= 3) destroy_with_request(g_pointer, 1); // release
    else W.proxy_destroy(g_pointer);
    g_pointer = NULL;
    g_pointer_focus = NULL;
  }
  if (has_keyboard && !g_keyboard) {
    g_keyboard = W.proxy_marshal_constructor(seat, 1, W.keyboard_iface, NULL);
    add_listener(g_keyboard, &keyboard_listener, NULL);
  } else if (!has_keyboard && g_keyboard) {
    if (g_seat_version >= 3) destroy_with_request(g_keyboard, 0); // release
    else W.proxy_destroy(g_keyboard);
    g_keyboard = NULL;
    g_keyboard_focus = NULL;
  }
}

static void seat_name(void *d, struct wl_proxy *seat, const char *name) {
  (void)d; (void)seat; (void)name;
}

static const struct {
  void (*capabilities)(void *, struct wl_proxy *, uint32_t);
  void (*name)(void *, struct wl_proxy *, const char *);
} seat_listener = {seat_capabilities, seat_name};

static void out_geometry(void *d, struct wl_proxy *o, int32_t x, int32_t y, int32_t pw,
                         int32_t ph, int32_t sub, const char *make, const char *model,
                         int32_t transform) {
  (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)make; (void)model;
  (void)transform;
}
static void out_mode(void *d, struct wl_proxy *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
  (void)o; (void)w; (void)h;
  TychoWlOutput *out = (TychoWlOutput *)d;
  // r is the vertical refresh in mHz; flags bit 0 = WL_OUTPUT_MODE_CURRENT.
  if (out && (f & 1u) && r > 0) out->refresh_mhz = (int)r;
}
static void out_done(void *d, struct wl_proxy *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_proxy *o, int32_t factor) {
  (void)o;
  TychoWlOutput *out = (TychoWlOutput *)d;
  if (out && factor > 0) out->scale = factor;
}

static const struct {
  void (*geometry)(void *, struct wl_proxy *, int32_t, int32_t, int32_t, int32_t, int32_t,
                   const char *, const char *, int32_t);
  void (*mode)(void *, struct wl_proxy *, uint32_t, int32_t, int32_t, int32_t);
  void (*done)(void *, struct wl_proxy *);
  void (*scale)(void *, struct wl_proxy *, int32_t);
} output_listener = {out_geometry, out_mode, out_done, out_scale};

static void wm_base_ping(void *d, struct wl_proxy *wm, uint32_t serial) {
  (void)d;
  W.proxy_marshal(wm, 3, serial); // pong
}

static const struct {
  void (*ping)(void *, struct wl_proxy *, uint32_t);
} wm_base_listener = {wm_base_ping};

static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static struct wl_proxy *bind_global(uint32_t name, const struct wl_interface *iface,
                                    uint32_t version) {
  return W.proxy_marshal_constructor_versioned(g_registry, 0, iface, version, name, iface->name,
                                               version, NULL);
}

static void registry_global(void *d, struct wl_proxy *reg, uint32_t name, const char *iface,
                            uint32_t version) {
  (void)d; (void)reg;
  if (strcmp(iface, "wl_compositor") == 0 && !g_compositor) {
    g_compositor = bind_global(name, W.compositor_iface, min_u32(version, 4));
  } else if (strcmp(iface, "xdg_wm_base") == 0 && !g_wm_base) {
    g_wm_base = bind_global(name, &xdg_wm_base_iface, min_u32(version, 5));
    add_listener(g_wm_base, &wm_base_listener, NULL);
  } else if (strcmp(iface, "wl_seat") == 0 && !g_seat) {
    g_seat_version = min_u32(version, 5);
    g_seat = bind_global(name, W.seat_iface, g_seat_version);
    add_listener(g_seat, &seat_listener, NULL);
    wl_ensure_text_input();
  } else if (strcmp(iface, "wl_shm") == 0 && !g_shm) {
    g_shm = bind_global(name, W.shm_iface, 1);
  } else if (strcmp(iface, "wl_output") == 0) {
    for (int i = 0; i < TYCHO_WL_MAX_OUTPUTS; i++) {
      TychoWlOutput *out = &g_outputs[i];
      if (out->proxy) continue;
      out->proxy = bind_global(name, W.output_iface, min_u32(version, 2));
      out->name = name;
      out->scale = 1;
      out->refresh_mhz = 0;
      if (out->proxy) {
        add_listener(out->proxy, &output_listener, out);
        g_n_outputs++;
      }
      break;
    }
  } else if (strcmp(iface, "wl_data_device_manager") == 0 && !g_data_mgr) {
    g_data_mgr = bind_global(name, W.data_device_manager_iface, min_u32(version, 3));
    wl_ensure_data_device();
  } else if (strcmp(iface, "zxdg_decoration_manager_v1") == 0 && !g_deco_mgr) {
    g_deco_mgr = bind_global(name, &zxdg_decoration_manager_iface, 1);
  } else if (strcmp(iface, "zwp_pointer_constraints_v1") == 0 && !g_constraints) {
    g_constraints = bind_global(name, &zwp_pointer_constraints_iface, 1);
  } else if (strcmp(iface, "zwp_relative_pointer_manager_v1") == 0 && !g_rel_mgr) {
    g_rel_mgr = bind_global(name, &zwp_relative_pointer_manager_iface, 1);
  } else if (strcmp(iface, "zwp_text_input_manager_v3") == 0 && !g_ti_mgr) {
    g_ti_mgr = bind_global(name, &zwp_text_input_manager_v3_iface, 1);
    wl_ensure_text_input();
  }
}

static void registry_global_remove(void *d, struct wl_proxy *reg, uint32_t name) {
  (void)d; (void)reg;
  for (int i = 0; i < TYCHO_WL_MAX_OUTPUTS; i++) {
    struct wl_proxy *gone;
    if (!g_outputs[i].proxy || g_outputs[i].name != name) continue;
    gone = g_outputs[i].proxy;
    for (int w = 0; w < TYCHO_WL_MAX_WINDOWS; w++) {
      TychoWlWindow *tw = g_wl_windows[w];
      if (!tw) continue;
      for (int k = 0; k < tw->n_entered; k++) {
        if (tw->entered[k] == gone) tw->entered[k] = tw->entered[--tw->n_entered];
      }
    }
    W.proxy_destroy(gone);
    // Clear the slot in place. Compacting the array would invalidate the
    // `user_data` pointer registered with the *moved* output's listener, so its
    // next event would land in the wrong slot.
    memset(&g_outputs[i], 0, sizeof(g_outputs[i]));
    if (g_n_outputs > 0) g_n_outputs--;
    return;
  }
}

static const struct {
  void (*global)(void *, struct wl_proxy *, uint32_t, const char *, uint32_t);
  void (*global_remove)(void *, struct wl_proxy *, uint32_t);
} registry_listener = {registry_global, registry_global_remove};

static void surface_enter(void *d, struct wl_proxy *s, struct wl_proxy *output) {
  (void)s;
  TychoWlWindow *tw = (TychoWlWindow *)d;
  if (tw && tw->n_entered < TYCHO_WL_MAX_OUTPUTS) tw->entered[tw->n_entered++] = output;
}

static void surface_leave(void *d, struct wl_proxy *s, struct wl_proxy *output) {
  (void)s;
  TychoWlWindow *tw = (TychoWlWindow *)d;
  if (!tw) return;
  for (int k = 0; k < tw->n_entered; k++) {
    if (tw->entered[k] == output) {
      tw->entered[k] = tw->entered[--tw->n_entered];
      return;
    }
  }
}

static const struct {
  void (*enter)(void *, struct wl_proxy *, struct wl_proxy *);
  void (*leave)(void *, struct wl_proxy *, struct wl_proxy *);
} surface_listener = {surface_enter, surface_leave};

static void xdg_surface_configure(void *d, struct wl_proxy *xs, uint32_t serial) {
  TychoWlWindow *tw = (TychoWlWindow *)d;
  if (tw) {
    if (tw->pending_w > 0 && tw->pending_h > 0 &&
        (tw->pending_w != tw->width || tw->pending_h != tw->height)) {
      tw->width = tw->pending_w;
      tw->height = tw->pending_h;
      tw->resized = 1;
      // Configure sizes are logical; the rest of the stack (macOS/Win32) speaks
      // physical pixels and the surface carries set_buffer_scale(scale).
      wl_push_event(tw, 2, tw->width * tw->scale, tw->height * tw->scale, 0);
    }
    tw->fullscreen = tw->pending_fs;
    tw->configured = 1;
  }
  W.proxy_marshal(xs, 4, serial); // ack_configure
}

static const struct {
  void (*configure)(void *, struct wl_proxy *, uint32_t);
} xdg_surface_listener = {xdg_surface_configure};

static void toplevel_configure(void *d, struct wl_proxy *t, int32_t w, int32_t h,
                               struct wl_array *states) {
  (void)t;
  TychoWlWindow *tw = (TychoWlWindow *)d;
  if (!tw) return;
  // 0x0 means "client picks": keep the current size.
  tw->pending_w = w;
  tw->pending_h = h;
  tw->pending_fs = 0;
  if (states && states->data) {
    const uint32_t *s = (const uint32_t *)states->data;
    size_t n = states->size / sizeof(uint32_t);
    for (size_t i = 0; i < n; i++) {
      if (s[i] == 2 /* XDG_TOPLEVEL_STATE_FULLSCREEN */) tw->pending_fs = 1;
    }
  }
}

static void toplevel_close(void *d, struct wl_proxy *t) {
  (void)t;
  TychoWlWindow *tw = (TychoWlWindow *)d;
  if (!tw) return;
  tw->should_close = 1;
  wl_push_event(tw, 1, 0, 0, 0);
}

static void toplevel_bounds(void *d, struct wl_proxy *t, int32_t w, int32_t h) {
  (void)d; (void)t; (void)w; (void)h;
}

static void toplevel_caps(void *d, struct wl_proxy *t, struct wl_array *caps) {
  (void)d; (void)t; (void)caps;
}

static const struct {
  void (*configure)(void *, struct wl_proxy *, int32_t, int32_t, struct wl_array *);
  void (*close)(void *, struct wl_proxy *);
  void (*configure_bounds)(void *, struct wl_proxy *, int32_t, int32_t);
  void (*wm_capabilities)(void *, struct wl_proxy *, struct wl_array *);
} toplevel_listener = {toplevel_configure, toplevel_close, toplevel_bounds, toplevel_caps};

static void deco_configure(void *d, struct wl_proxy *p, uint32_t mode) {
  (void)d; (void)p; (void)mode;
}
static const struct {
  void (*configure)(void *, struct wl_proxy *, uint32_t);
} deco_listener = {deco_configure};

// ---------------------------------------------------------------------------
// Backend entry points (called from window_stub.c)
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// HiDPI: xdg_toplevel.configure speaks logical pixels while the rest of the
// stack (and the swapchain) speaks physical pixels. Publish the largest output
// scale through wl_surface.set_buffer_scale (opcode 8) and report physical
// sizes, otherwise a 2x screen renders a blurry half-resolution image.
// ---------------------------------------------------------------------------
static int wl_window_scale(TychoWlWindow *tw) {
  int best = 0;
  for (int k = 0; k < tw->n_entered; k++) {
    for (int i = 0; i < TYCHO_WL_MAX_OUTPUTS; i++) {
      if (g_outputs[i].proxy == tw->entered[k] && g_outputs[i].scale > best) {
        best = g_outputs[i].scale;
      }
    }
  }
  if (best == 0) {
    for (int i = 0; i < TYCHO_WL_MAX_OUTPUTS; i++) {
      if (g_outputs[i].proxy && g_outputs[i].scale > best) best = g_outputs[i].scale;
    }
  }
  return best > 0 ? best : 1;
}

static void wl_apply_scale(TychoWlWindow *tw, int scale) {
  if (scale <= 0) scale = 1;
  if (tw->scale == scale) return;
  tw->scale = scale;
  if (tw->surface) {
    W.proxy_marshal(tw->surface, 8, scale); // set_buffer_scale
    if (g_wl) W.display_flush(g_wl);
  }
  tw->resized = 1;
  wl_push_event(tw, TYCHO_EV_RESIZED, tw->width * tw->scale, tw->height * tw->scale, 0);
}

static void wl_sync_scales(void) {
  for (int i = 0; i < TYCHO_WL_MAX_WINDOWS; i++) {
    if (g_wl_windows[i]) wl_apply_scale(g_wl_windows[i], wl_window_scale(g_wl_windows[i]));
  }
}

static void mark_all_closed(void) {
  for (int i = 0; i < TYCHO_WL_MAX_WINDOWS; i++) {
    TychoWlWindow *tw = g_wl_windows[i];
    if (tw && !tw->should_close) {
      tw->should_close = 1;
      wl_push_event(tw, 1, 0, 0, 0);
    }
  }
}

int tycho_wl_connect(void) {
  if (g_wl) return 1;
  if (!load_wayland()) return 0;
  struct wl_display *dpy = W.display_connect(NULL);
  if (!dpy) return 0;
  g_wl = dpy;
  // wl_display.get_registry (opcode 1)
  g_registry = W.proxy_marshal_constructor((struct wl_proxy *)dpy, 1, W.registry_iface, NULL);
  add_listener(g_registry, &registry_listener, NULL);
  W.display_roundtrip(dpy); // globals
  W.display_roundtrip(dpy); // seat capabilities, output scale
  if (!g_compositor || !g_wm_base) {
    // Not a desktop compositor we can map toplevels on: let the caller fall
    // back to X11. Proxies are intentionally leaked with the connection.
    g_wl = NULL;
    return 0;
  }
  return 1;
}

uint64_t tycho_wl_display(void) { return (uint64_t)(uintptr_t)g_wl; }

uint64_t tycho_wl_create(int32_t w, int32_t h, const char *title) {
  if (!g_wl && !tycho_wl_connect()) return 0;
  int slot = -1;
  for (int i = 0; i < TYCHO_WL_MAX_WINDOWS; i++) {
    if (!g_wl_windows[i]) {
      slot = i;
      break;
    }
  }
  if (slot < 0) return 0;
  TychoWlWindow *tw = (TychoWlWindow *)calloc(1, sizeof(TychoWlWindow));
  if (!tw) return 0;
  tw->width = w > 0 ? w : 1;
  tw->height = h > 0 ? h : 1;
  tw->scale = 1;
  tw->cursor_shape = -1;
  tw->focused = 0;
  tw->surface = W.proxy_marshal_constructor(g_compositor, 0, W.surface_iface, NULL);
  if (!tw->surface) {
    free(tw);
    return 0;
  }
  add_listener(tw->surface, &surface_listener, tw);
  tw->xdg_surface =
      W.proxy_marshal_constructor(g_wm_base, 2, &xdg_surface_iface, NULL, tw->surface);
  add_listener(tw->xdg_surface, &xdg_surface_listener, tw);
  tw->toplevel = W.proxy_marshal_constructor(tw->xdg_surface, 1, &xdg_toplevel_iface, NULL);
  add_listener(tw->toplevel, &toplevel_listener, tw);
  if (title) W.proxy_marshal(tw->toplevel, 2, title); // set_title
  W.proxy_marshal(tw->toplevel, 3, "tycho");           // set_app_id
  if (g_deco_mgr) {
    tw->decoration = W.proxy_marshal_constructor(g_deco_mgr, 1, &zxdg_toplevel_decoration_iface,
                                                 NULL, tw->toplevel);
    add_listener(tw->decoration, &deco_listener, tw);
    if (tw->decoration) W.proxy_marshal(tw->decoration, 1, 2u); // SERVER_SIDE
  }
  g_wl_windows[slot] = tw;
  // Initial commit without a buffer, then wait for the first configure: the
  // swapchain may only attach buffers to an acknowledged xdg_surface.
  W.proxy_marshal(tw->surface, 6);
  for (int i = 0; i < 20 && !tw->configured; i++) {
    if (W.display_roundtrip(g_wl) < 0) break;
  }
  // Output scale is only known after the roundtrip above.
  wl_apply_scale(tw, wl_window_scale(tw));
  return (uint64_t)(uintptr_t)tw;
}

static void unlock_pointer(TychoWlWindow *tw) {
  if (tw->locked) {
    destroy_with_request(tw->locked, 0);
    tw->locked = NULL;
  }
}

void tycho_wl_destroy(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return;
  for (int i = 0; i < TYCHO_WL_MAX_WINDOWS; i++) {
    if (g_wl_windows[i] == tw) g_wl_windows[i] = NULL;
  }
  if (g_pointer_focus == tw) g_pointer_focus = NULL;
  if (g_keyboard_focus == tw) g_keyboard_focus = NULL;
  // IME callbacks (ti_preedit/ti_commit) dereference g_ti_focus without checking
  // whether the window still exists, so it must be cleared with the others.
  if (g_ti_focus == tw) g_ti_focus = NULL;
  unlock_pointer(tw);
  destroy_with_request(tw->decoration, 0);
  destroy_with_request(tw->toplevel, 0);
  destroy_with_request(tw->xdg_surface, 0);
  destroy_with_request(tw->surface, 0);
  if (g_wl) W.display_flush(g_wl);
  free(tw);
}

void tycho_wl_poll(void) {
  if (!g_wl) return;
  while (W.display_prepare_read(g_wl) != 0) {
    if (W.display_dispatch_pending(g_wl) < 0) break;
  }
  W.display_flush(g_wl);
  struct pollfd pfd = {W.display_get_fd(g_wl), POLLIN, 0};
  if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
    W.display_read_events(g_wl);
  } else {
    W.display_cancel_read(g_wl);
  }
  W.display_dispatch_pending(g_wl);
  if (W.display_get_error(g_wl) != 0) mark_all_closed(); // compositor went away
  // surface_enter / output scale changes only take effect here.
  wl_sync_scales();
  // Destroy cancelled clipboard sources outside of event dispatch.
  wl_gc_sources();
}

int32_t tycho_wl_should_close(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->should_close : 1;
}

void tycho_wl_set_should_close(uint64_t p, int32_t v) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (tw) tw->should_close = v ? 1 : 0;
}

// Physical pixels, like the macOS (bounds * scale) and Win32 (DPI aware)
// backends: the swapchain allocates this many pixels and set_buffer_scale
// maps them back onto the logical size.
int32_t tycho_wl_width(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->width * tw->scale : 0;
}

int32_t tycho_wl_height(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->height * tw->scale : 0;
}

int32_t tycho_wl_take_resized(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return 0;
  int32_t r = tw->resized;
  tw->resized = 0;
  return r;
}

void tycho_wl_set_title(uint64_t p, const char *title) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw || !tw->toplevel || !title) return;
  W.proxy_marshal(tw->toplevel, 2, title);
  W.display_flush(g_wl);
}

double tycho_wl_mouse_x(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->mouse_x : 0.0;
}

double tycho_wl_mouse_y(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->mouse_y : 0.0;
}

int32_t tycho_wl_mouse_button(uint64_t p, int32_t btn) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw || btn < 1 || btn >= 32) return 0;
  return (tw->mouse_buttons & (1u << (uint32_t)btn)) ? 1 : 0;
}

int32_t tycho_wl_next_event(uint64_t p, int32_t *out4) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return 0;
  return tycho_ring_next(&tw->ev, out4);
}

moonbit_string_t tycho_wl_event_text(uint64_t p, int32_t off, int32_t len) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return moonbit_make_string_raw(0);
  return tycho_ring_text(&tw->ev, off, len);
}

uint64_t tycho_wl_surface(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? (uint64_t)(uintptr_t)tw->surface : 0;
}

void tycho_wl_set_cursor_mode(uint64_t p, int32_t mode) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return;
  if (mode != 2) unlock_pointer(tw);
  if (tw->cursor_mode != mode) tw->cursor_shape = -1; // mode switch overrides it
  tw->cursor_mode = mode;
  if (mode == 2 && !tw->locked && g_constraints && g_pointer) {
    // lock_pointer(id, surface, pointer, region=NULL, lifetime=PERSISTENT(2))
    tw->locked = W.proxy_marshal_constructor(g_constraints, 1, &zwp_locked_pointer_iface, NULL,
                                             tw->surface, g_pointer, (struct wl_proxy *)NULL, 2u);
    add_listener(tw->locked, &locked_listener, tw);
  }
  ensure_cursor_theme();
  apply_cursor(tw);
  W.display_flush(g_wl);
}

void tycho_wl_set_cursor_shape(uint64_t p, int32_t shape) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw || !C.theme || !C.surface || tw->cursor_mode != 0) return;
  // A hovering UI re-requests the same shape every frame; each call used to be
  // a full theme_get_cursor + attach + damage + commit + set_cursor + flush.
  if (tw->cursor_shape == shape) return;
  tw->cursor_shape = shape;
  static const char *names[6] = {"left_ptr", "pointer", "xterm", "crosshair", "ew-resize", "ns-resize"};
  const char *name = (shape >= 0 && shape < 6) ? names[shape] : "left_ptr";
  struct wl_cursor *cur = C.theme_get_cursor(C.theme, name);
  if (!cur && shape == 1) cur = C.theme_get_cursor(C.theme, "hand2");
  if (!cur && shape == 2) cur = C.theme_get_cursor(C.theme, "text");
  if (!cur) cur = C.theme_get_cursor(C.theme, "left_ptr");
  if (!cur || cur->image_count == 0) return;
  C.image = cur->images[0];
  struct wl_proxy *buf = C.image_get_buffer(C.image);
  if (!buf) return;
  W.proxy_marshal(C.surface, 1, buf, 0, 0);
  W.proxy_marshal(C.surface, 2, 0, 0, (int32_t)C.image->width, (int32_t)C.image->height);
  W.proxy_marshal(C.surface, 6);
  apply_cursor(tw);
  W.display_flush(g_wl);
}

void tycho_wl_set_fullscreen(uint64_t p, int32_t fs) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw || !tw->toplevel) return;
  if (fs) {
    W.proxy_marshal(tw->toplevel, 11, (struct wl_proxy *)NULL); // set_fullscreen(output=NULL)
  } else {
    W.proxy_marshal(tw->toplevel, 12); // unset_fullscreen
  }
  // The compositor confirms through configure; wait for it so is_fullscreen()
  // reflects the request like the X11 backend does.
  W.display_roundtrip(g_wl);
  tycho_wl_poll();
}

int32_t tycho_wl_is_fullscreen(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  return tw ? tw->fullscreen : 0;
}

double tycho_wl_content_scale(uint64_t p) {
  TychoWlWindow *tw = (TychoWlWindow *)(uintptr_t)p;
  if (!tw) return 1.0;
  return (double)wl_window_scale(tw);
}

// ---------------------------------------------------------------------------
// Clipboard
// ---------------------------------------------------------------------------
void tycho_wl_set_clipboard(uint64_t p, const char *text) {
  (void)p;
  free(g_wl_clipboard);
  g_wl_clipboard = text ? strdup(text) : NULL;
  if (!g_wl || !text || !g_data_mgr || !W.data_source_iface) return;
  wl_ensure_data_device();
  if (!g_data_device) return;
  g_data_source =
      W.proxy_marshal_constructor(g_data_mgr, 0, W.data_source_iface, NULL);
  if (!g_data_source) return;
  add_listener(g_data_source, &data_source_listener, NULL);
  // offer(mime_type): advertise what we can serve.
  W.proxy_marshal(g_data_source, 0, "text/plain;charset=utf-8");
  W.proxy_marshal(g_data_source, 0, "text/plain");
  W.proxy_marshal(g_data_source, 0, "UTF8_STRING");
  W.proxy_marshal(g_data_source, 0, "STRING");
  // set_selection(data_source, serial): the serial must come from an input
  // event, so a window that has never been interacted with cannot claim it.
  W.proxy_marshal(g_data_device, 1, g_data_source, g_input_serial);
  W.display_flush(g_wl);
}

uint64_t tycho_wl_get_clipboard(uint64_t p) {
  int fds[2];
  char buf[4096];
  char *out = NULL;
  size_t used = 0;
  (void)p;
  if (!g_wl || !g_data_device || !g_selection_offer || g_offer_mime[0] == 0) {
    return (uint64_t)(uintptr_t)strdup(g_wl_clipboard ? g_wl_clipboard : "");
  }
  if (pipe(fds) != 0) return (uint64_t)(uintptr_t)strdup("");
  // receive(mime_type, fd): the compositor forwards the pipe to the owner,
  // whose send() handler writes the text and closes it.
  W.proxy_marshal(g_selection_offer, 1, g_offer_mime, fds[1]);
  W.display_flush(g_wl);
  close(fds[1]);
  for (;;) {
    struct pollfd pfd;
    ssize_t n;
    pfd.fd = fds[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 500) <= 0) break;
    n = read(fds[0], buf, sizeof(buf));
    if (n <= 0) break;
    {
      char *grown = (char *)realloc(out, used + (size_t)n + 1);
      if (!grown) break;
      out = grown;
    }
    memcpy(out + used, buf, (size_t)n);
    used += (size_t)n;
    if (used > (1u << 20)) break; // 1 MiB sanity cap
  }
  close(fds[0]);
  if (!out) return (uint64_t)(uintptr_t)strdup(g_wl_clipboard ? g_wl_clipboard : "");
  out[used] = 0;
  return (uint64_t)(uintptr_t)out;
}

double tycho_wl_refresh_rate(void) {
  int best = 0;
  for (int i = 0; i < TYCHO_WL_MAX_OUTPUTS; i++) {
    if (g_outputs[i].proxy && g_outputs[i].refresh_mhz > best) {
      best = g_outputs[i].refresh_mhz;
    }
  }
  return best > 0 ? (double)best / 1000.0 : 0.0;
}

void tycho_wl_wait_events(int32_t timeout_ms) {
  if (timeout_ms <= 0 || !g_wl) return;
  if (W.display_get_fd && W.display_prepare_read && W.display_read_events &&
      W.display_cancel_read) {
    while (W.display_prepare_read(g_wl) != 0) {
      if (W.display_dispatch_pending) W.display_dispatch_pending(g_wl);
    }
    if (W.display_flush) W.display_flush(g_wl);
    struct pollfd pfd;
    pfd.fd = W.display_get_fd(g_wl);
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, timeout_ms) > 0) {
      W.display_read_events(g_wl);
    } else {
      W.display_cancel_read(g_wl);
    }
    if (W.display_dispatch_pending) W.display_dispatch_pending(g_wl);
    return;
  }
  struct timespec ts;
  ts.tv_sec = timeout_ms / 1000;
  ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
}
#endif

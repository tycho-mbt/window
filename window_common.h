// Shared plumbing for the tycho_window platform backends.
//
// Each backend keeps its own window/state structs and OS glue, but the pieces
// that must agree byte-for-byte live here so five hand-written copies cannot
// drift apart:
//
//   * `TychoEventKind` — the `[kind, a, b, c]` wire encoding consumed by
//     `window.mbt` / `tycho_plat`. Used to be literal `1..21` in every file.
//   * `TychoEventRing` — the per-window ring buffer. It coalesces consecutive
//     MouseMove / Resized events (a 1000 Hz mouse or a resize drag cannot
//     overflow a 128-slot ring) and keeps lifecycle events when it does fill
//     up, instead of dropping whatever arrives next.
//   * The per-window UTF-8 text pool, so an IME preedit/commit string travels
//     as one event instead of one event per code point.
//   * UTF-8 decoding / UTF-8 -> UTF-16 conversion (`tycho_win_read_cstr` used
//     to widen bytes one-to-one, mangling every non-ASCII clipboard string).
//
// Everything here is `static` (header-only) so adding it to a package does not
// change the link surface: each translation unit gets its own copy.
#ifndef TYCHO_WINDOW_COMMON_H
#define TYCHO_WINDOW_COMMON_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"

// Slot count of the event ring. Android overrides this before including.
#ifndef TYCHO_EVENT_CAPACITY
#define TYCHO_EVENT_CAPACITY 128
#endif

// Bytes of UTF-8 text an event may reference. Reset whenever the ring drains,
// so a burst larger than this inside a single frame drops text events instead
// of handing out stale offsets.
#define TYCHO_EVENT_TEXT_CAPACITY 8192

// `c` marker on a text event: a/b are (offset, length) into the text pool.
#define TYCHO_EVENT_POOL_REF 1

#if defined(__GNUC__) || defined(__clang__)
#define TYCHO_MAYBE_UNUSED __attribute__((unused))
#else
#define TYCHO_MAYBE_UNUSED
#endif

#define TYCHO_SA_CAT_(a, b) a##b
#define TYCHO_SA_CAT(a, b) TYCHO_SA_CAT_(a, b)

// Compile-time check that works on C89 .. C23 (the runtime headers are built
// with whatever standard the host cc defaults to).
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define TYCHO_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
#define TYCHO_STATIC_ASSERT(cond, msg) \
  typedef char TYCHO_SA_CAT(tycho_static_assert_, __LINE__)[(cond) ? 1 : -1]
#endif

// ---------------------------------------------------------------------------
// Event codes
// ---------------------------------------------------------------------------
enum TychoEventKind {
  TYCHO_EV_NONE = 0,
  TYCHO_EV_CLOSE = 1,
  TYCHO_EV_RESIZED = 2,
  TYCHO_EV_KEY_DOWN = 3,
  TYCHO_EV_KEY_UP = 4,
  TYCHO_EV_MOUSE_MOVE = 5,
  TYCHO_EV_MOUSE_DOWN = 6,
  TYCHO_EV_MOUSE_UP = 7,
  TYCHO_EV_MOUSE_SCROLL = 8,
  TYCHO_EV_FOCUS = 9,
  TYCHO_EV_TEXT = 10,
  TYCHO_EV_IME_PREEDIT = 11,
  TYCHO_EV_IME_PREEDIT_CLEAR = 12,
  TYCHO_EV_IME_COMMIT = 13,
  TYCHO_EV_IME_CANCEL = 14,
  TYCHO_EV_TOUCH_DOWN = 15,
  TYCHO_EV_TOUCH_MOVE = 16,
  TYCHO_EV_TOUCH_UP = 17,
  TYCHO_EV_SURFACE_CREATED = 18,
  TYCHO_EV_SURFACE_DESTROYED = 19,
  TYCHO_EV_APP_SUSPENDED = 20,
  TYCHO_EV_APP_RESUMED = 21
};

// Lifecycle events a host must never miss: a dropped SurfaceDestroyed makes the
// renderer keep presenting to a dead surface.
static TYCHO_MAYBE_UNUSED int tycho_event_is_critical(int32_t kind) {
  switch (kind) {
    case TYCHO_EV_CLOSE:
    case TYCHO_EV_SURFACE_CREATED:
    case TYCHO_EV_SURFACE_DESTROYED:
    case TYCHO_EV_APP_SUSPENDED:
    case TYCHO_EV_APP_RESUMED:
      return 1;
    default:
      return 0;
  }
}

// ---------------------------------------------------------------------------
// UTF-8 helpers
// ---------------------------------------------------------------------------

// Decodes one code point at *i and advances *i. Malformed input yields U+FFFD
// and consumes a single byte, so callers always make progress.
static TYCHO_MAYBE_UNUSED uint32_t tycho_utf8_next(const char *src, int len, int *i) {
  const unsigned char *s = (const unsigned char *)src;
  int p = *i;
  unsigned char c;
  uint32_t cp;
  int n;
  if (!s || p < 0 || p >= len) return 0;
  c = s[p];
  if (c < 0x80u) {
    cp = (uint32_t)c;
    n = 1;
  } else if ((c & 0xE0u) == 0xC0u && p + 1 < len) {
    cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(s[p + 1] & 0x3Fu);
    n = 2;
  } else if ((c & 0xF0u) == 0xE0u && p + 2 < len) {
    cp = ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(s[p + 1] & 0x3Fu) << 6) |
         (uint32_t)(s[p + 2] & 0x3Fu);
    n = 3;
  } else if ((c & 0xF8u) == 0xF0u && p + 3 < len) {
    cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(s[p + 1] & 0x3Fu) << 12) |
         ((uint32_t)(s[p + 2] & 0x3Fu) << 6) | (uint32_t)(s[p + 3] & 0x3Fu);
    n = 4;
  } else {
    cp = 0xFFFDu;
    n = 1;
  }
  *i = p + n;
  return cp;
}

// Number of UTF-16 code units the UTF-8 slice needs (surrogate pairs included).
static TYCHO_MAYBE_UNUSED int tycho_utf8_utf16_len(const char *s, int len) {
  int i = 0;
  int units = 0;
  while (i < len) {
    uint32_t cp = tycho_utf8_next(s, len, &i);
    units += (cp > 0xFFFFu) ? 2 : 1;
  }
  return units;
}

// MoonBit strings are UTF-16, so decoding UTF-8 into them needs a real
// converter: widening bytes one-to-one turns every non-ASCII byte into U+00XX.
// `len` < 0 means "NUL terminated".
static TYCHO_MAYBE_UNUSED moonbit_string_t tycho_utf8_to_moonbit_string(const char *s,
                                                                       int len) {
  moonbit_string_t out;
  int units;
  int i = 0;
  int k = 0;
  if (!s) return moonbit_make_string_raw(0);
  if (len < 0) len = (int)strlen(s);
  units = tycho_utf8_utf16_len(s, len);
  out = moonbit_make_string_raw(units);
  while (i < len) {
    uint32_t cp = tycho_utf8_next(s, len, &i);
    if (cp > 0xFFFFu) {
      uint32_t v = cp - 0x10000u;
      out[k++] = (uint16_t)(0xD800u + (v >> 10));
      out[k++] = (uint16_t)(0xDC00u + (v & 0x3FFu));
    } else {
      out[k++] = (uint16_t)cp;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Event ring
// ---------------------------------------------------------------------------
typedef struct TychoEvent {
  int32_t kind;
  int32_t a;
  int32_t b;
  int32_t c;
} TychoEvent;

typedef struct TychoEventRing {
  TychoEvent events[TYCHO_EVENT_CAPACITY];
  int head;  // next read
  int tail;  // next write
  int count;
  char text[TYCHO_EVENT_TEXT_CAPACITY];
  int text_used;
} TychoEventRing;

static TYCHO_MAYBE_UNUSED void tycho_ring_init(TychoEventRing *q) {
  memset(q, 0, sizeof(*q));
}

static TYCHO_MAYBE_UNUSED void tycho_ring_clear(TychoEventRing *q) {
  q->head = 0;
  q->tail = 0;
  q->count = 0;
  q->text_used = 0;
}

// Rebuilds the ring as a linear array, leaving out the `skip`-th event in
// enqueue order. Only used when the ring overflows.
static TYCHO_MAYBE_UNUSED void tycho_ring_drop(TychoEventRing *q, int skip) {
  TychoEvent tmp[TYCHO_EVENT_CAPACITY];
  int n = 0;
  int i;
  for (i = 0; i < q->count; i++) {
    int pos = (q->head + i) % TYCHO_EVENT_CAPACITY;
    if (i == skip) continue;
    tmp[n++] = q->events[pos];
  }
  memcpy(q->events, tmp, sizeof(TychoEvent) * (size_t)n);
  q->head = 0;
  q->tail = n % TYCHO_EVENT_CAPACITY;
  q->count = n;
}

// Evicts the oldest non-lifecycle event so a SurfaceDestroyed / CloseRequested
// still finds room in a full ring.
static TYCHO_MAYBE_UNUSED void tycho_ring_make_room(TychoEventRing *q) {
  int i;
  for (i = 0; i < q->count; i++) {
    int pos = (q->head + i) % TYCHO_EVENT_CAPACITY;
    if (!tycho_event_is_critical(q->events[pos].kind)) {
      tycho_ring_drop(q, i);
      return;
    }
  }
  tycho_ring_drop(q, 0);
}

static TYCHO_MAYBE_UNUSED int tycho_ring_push(TychoEventRing *q, int32_t kind, int32_t a,
                                             int32_t b, int32_t c) {
  // Coalesce: consecutive moves/resizes describe the same thing, and the latest
  // one is the truth.
  if (q->count > 0 && (kind == TYCHO_EV_MOUSE_MOVE || kind == TYCHO_EV_RESIZED)) {
    int last = (q->tail + TYCHO_EVENT_CAPACITY - 1) % TYCHO_EVENT_CAPACITY;
    if (q->events[last].kind == kind) {
      q->events[last].a = a;
      q->events[last].b = b;
      q->events[last].c = c;
      return 1;
    }
  }
  if (q->count == TYCHO_EVENT_CAPACITY) {
    // Full. Keeping lifecycle events matters more than keeping latest input.
    if (!tycho_event_is_critical(kind) &&
        tycho_event_is_critical(q->events[q->head].kind)) {
      return 0;
    }
    tycho_ring_make_room(q);
  }
  q->events[q->tail].kind = kind;
  q->events[q->tail].a = a;
  q->events[q->tail].b = b;
  q->events[q->tail].c = c;
  q->tail = (q->tail + 1) % TYCHO_EVENT_CAPACITY;
  q->count++;
  return 1;
}

// Copies a UTF-8 run into the pool and pushes an event that references it.
static TYCHO_MAYBE_UNUSED int tycho_ring_push_text(TychoEventRing *q, int32_t kind,
                                                  const char *s, int len) {
  int off;
  if (!s || len <= 0) return 0;
  // Nothing queued => nothing references the pool => safe to reuse it.
  if (q->count == 0) q->text_used = 0;
  if (q->text_used + len > TYCHO_EVENT_TEXT_CAPACITY) return 0;
  memcpy(q->text + q->text_used, s, (size_t)len);
  off = q->text_used;
  q->text_used += len;
  return tycho_ring_push(q, kind, (int32_t)off, (int32_t)len, TYCHO_EVENT_POOL_REF);
}

// Push a UTF-8 string as one event. A lone BMP code point keeps the legacy
// single-int encoding (no pool reference, no extra FFI); anything longer -- or
// a supplementary code point, which does not fit a `Char` -- goes through the
// pool so a whole IME preedit travels as one event.
static TYCHO_MAYBE_UNUSED int tycho_ring_push_utf8(TychoEventRing *q, int32_t kind,
                                                  const char *s, int len) {
  int i = 0;
  uint32_t cp;
  if (!s || len <= 0) return 0;
  cp = tycho_utf8_next(s, len, &i);
  if (i >= len && cp != 0 && cp <= 0xFFFFu) {
    return tycho_ring_push(q, kind, (int32_t)cp, 0, 0);
  }
  return tycho_ring_push_text(q, kind, s, len);
}

static TYCHO_MAYBE_UNUSED int tycho_ring_next(TychoEventRing *q, int32_t *out4) {
  TychoEvent ev;
  if (!q || q->count <= 0) return 0;
  ev = q->events[q->head];
  q->head = (q->head + 1) % TYCHO_EVENT_CAPACITY;
  q->count--;
  out4[0] = ev.kind;
  out4[1] = ev.a;
  out4[2] = ev.b;
  out4[3] = ev.c;
  return 1;
}

// Drains up to `max_events` events into a flat `[kind, a, b, c]` array: one FFI
// crossing per batch instead of one per event.
static TYCHO_MAYBE_UNUSED int tycho_ring_next_batch(TychoEventRing *q, int32_t *out,
                                                    int max_events) {
  int n = 0;
  while (n < max_events && tycho_ring_next(q, out + n * 4)) n++;
  return n;
}

// Materialises a pool reference as a MoonBit string.
static TYCHO_MAYBE_UNUSED moonbit_string_t tycho_ring_text(TychoEventRing *q, int32_t off,
                                                          int32_t len) {
  if (!q || off < 0 || len <= 0) return moonbit_make_string_raw(0);
  if (off + len > TYCHO_EVENT_TEXT_CAPACITY) return moonbit_make_string_raw(0);
  return tycho_utf8_to_moonbit_string(q->text + off, (int)len);
}

#endif  // TYCHO_WINDOW_COMMON_H

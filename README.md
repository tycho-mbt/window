# laplaceliu/tycho_window

> Part of the [Tycho](https://github.com/tycho-mbt/tycho) graphics stack — mounted there as the `window/` submodule.

Thin pure-MoonBit native windowing, input event queue, and Vulkan WSI surface wrapper across **Linux** (Wayland + X11 via `dlopen`), **Windows** (Win32 via `LoadLibraryA`), **macOS** (Cocoa + `CAMetalLayer` via `dlopen`), and **Android** (`android_native_app_glue` / GameActivity) — zero GLFW, `libwayland-dev`, `libx11-dev`, or link-flag dependencies.

Vulkan surface creation (`create_surface` and friends) lives in the `wsi` subpackage, `laplaceliu/tycho_window/wsi`, so this package never has to link or reference a Vulkan type.

## Features

- **Cross-platform window backends** (zero native `cc-link-flags` required):
  - **Linux**: automatic `WAYLAND_DISPLAY` detection (`xdg-shell`, `zxdg_decoration_manager_v1`, `zwp_pointer_constraints_v1`, `zwp_relative_pointer_manager_v1`, `wl_data_device_manager`, `libxkbcommon`, `libwayland-cursor` via `dlopen`) with `dlopen("libX11.so.6")` Xlib fallback; override with `TYCHO_WINDOW_BACKEND=wayland|x11`
  - **Windows**: pure-C Win32 (`user32.dll` via `LoadLibraryA`), UTF-16 (`*W`) window/message APIs end to end, HiDPI `GetDpiForWindow` scaling, borderless fullscreen, cursor lock/hide, `VK_KHR_win32_surface`
  - **macOS**: pure-C Cocoa (`NSWindow`) + `CAMetalLayer` via `libobjc.A.dylib` runtime dispatch, an `NSWindowDelegate` built at runtime for close/minimise/key handling, Retina `backingScaleFactor`, cursor lock via `CGAssociateMouseAndMouseCursorPosition`, `VK_EXT_metal_surface`
  - **Android**: NativeActivity or GameActivity host, `AChoreographer` frame pacing (paused while backgrounded), touch + lifecycle events, no window creation (the host owns the surface)
- **Typed API first**: `Window::new(WindowDesc(size, title))` / `Window::init()` raise `WindowError` (`InitFailed` / `CreateFailed`), and every window, input, cursor, fullscreen, and clipboard operation is a `Window` method — the raw `UInt64` handle never appears in the public surface unless asked for with `Window::handle()`.
- Window lifecycle: `Window::new`, `Window::destroy`, `Window::should_close`, `Window::set_should_close`, `Window::set_title`, `Window::init`, `terminate`, `is_wayland`, `platform`
- Resize & geometry: `Window::width`, `Window::height`, `Window::framebuffer_size`, `Window::take_resized`, `Window::content_scale`, `Window::set_fullscreen`, `Window::is_fullscreen`. Sizes are **physical pixels** on every backend (Wayland publishes `wl_surface.set_buffer_scale`); `content_scale` is the factor between logical and physical.
- Event & input queries: `Window::poll_events` returning typed events — `KeyDown(KeyCode, Modifiers)` / `KeyUp(KeyCode, Modifiers)` / `MouseDown(MouseButton, x, y)` / `MouseUp(MouseButton, x, y)` / `MouseMove` / `MouseScroll` / `Resized` / `FocusChanged` / `TextInput` / IME — plus `wait_events`, `Window::mouse_pos`, `Window::is_mouse_down(MouseButton)`, `Window::set_cursor_mode`, `Window::set_cursor_shape`, `time`.
  - `Window::poll_events_into(array)` is the allocation-free variant for render loops: it appends to a caller-owned array and pulls up to 32 events per FFI crossing.
  - Event codes this layer does not model are **dropped**, not reported as `CloseRequested` (`tycho_plat` is the typed layer that also decodes touch and lifecycle events).
- `KeyCode` (letters, digits, arrows, Home/End/PageUp/PageDown/Insert/Delete, F1–F12, modifiers, `Unknown(keysym)`) converts losslessly with `KeyCode::from_keysym` / `to_keysym`; `Modifiers` exposes `shift` / `ctrl` / `alt` / `super_key` with `bits()` for the legacy X11 mask. Every backend reports all of them: Win32 adds the navigation cluster and `VK_LWIN`/`VK_RWIN`, macOS adds Home/End/PageUp/PageDown/Insert/Forward-Delete and `Command`, Wayland adds the navigation cluster, `Mod4`, and `Super_L`/`Super_R`.
- IME:
  - X11 uses XIM (`XFilterEvent` + preedit draw callback + `Xutf8LookupString`) and emits `Event::ImePreedit` / `ImePreeditClear` / `ImeCommit` / `ImeCancel`.
  - Wayland binds `zwp_text_input_manager_v3` / `zwp_text_input_v3` (hand-written protocol tables) for native preedit/commit; Unicode keymap commits still work as a fallback.
  - Hosts feed these into `ui.TextController::set_preedit` / `commit_preedit` / `clear_preedit`.
  - A whole preedit/commit string travels as **one** event (per-window UTF-8 text pool), not one event per code point.
- Clipboard & appearance: `set_clipboard_text` / `clipboard_text` implement the real desktop protocols — X11 `CLIPBOARD` selection ownership plus `XConvertSelection`, Wayland `wl_data_device_manager` (`wl_data_source` / `wl_data_offer`), `CF_UNICODETEXT` on Windows, `NSPasteboard` on macOS. Text is UTF-8 across the FFI and decoded to MoonBit's UTF-16 strings, so Chinese/emoji survive the round trip. `set_bg_color` is X11-only.
- Vulkan WSI surface creation (`wsi` subpackage): `create_surface`, `create_surface_from_handles`, and `*_result` variants that report the `VkResult` instead of discarding it (`VK_KHR_wayland_surface`, `VK_KHR_xlib_surface`, `VK_KHR_win32_surface`, `VK_EXT_metal_surface`, `VK_KHR_android_surface`), `surface_extensions`, `platform`
- Refresh rate: `refresh_rate()` reports the real display rate — `wl_output.mode` on Wayland, XRandR on X11, `EnumDisplaySettingsW` on Windows, `NSScreen.maximumFramesPerSecond` on macOS, `AChoreographer` on Android — falling back to 60 Hz.

## Event queue

Each window owns a fixed ring (`window_common.h`, shared by all backends):

- consecutive `MouseMove` / `Resized` events coalesce (a 1000 Hz mouse cannot overflow the ring);
- when the ring is full, lifecycle events (`CloseRequested`, `SurfaceCreated`, `SurfaceDestroyed`, `AppSuspended`, `AppResumed`) are preserved and the oldest input is evicted instead.

## Link flags

None required! Downstream `moon.pkg` files only need to import `laplaceliu/tycho_window`.

## Previewing Wayland on X11

From the meta-repo root, `python tools/run-wayland.py <example> --window` automatically launches a nested `weston --backend=x11-backend.so` window (if no Wayland compositor is running) and sets `WAYLAND_DISPLAY`, `XDG_RUNTIME_DIR`, `TYCHO_WINDOW_BACKEND=wayland`, and `VK_DRIVER_FILES` (defaulting to `lavapipe` inside nested Weston). See [window/wayland](https://github.com/tycho-mbt/examples/tree/main/window/wayland) for manual `weston` steps.

## Android harness

`android_main` redirects stdout/stderr into the app's internal storage, caps the frame budget (`TYCHO_FRAMES`) and picks a screenshot path. That is test-harness policy, so it sits behind the weak hook `tycho_android_harness_configure(struct android_app *)`: define your own to replace it, or build with `-DTYCHO_ANDROID_HARNESS=0` to drop it.

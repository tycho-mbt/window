// Creates the Vulkan surface for a tycho window.
//
// The per-platform create-info structs stay in `window_stub.c`
// (`tycho_*_surface_ci_*`) because they only marshal raw handles: no Vulkan type
// ever crosses that boundary. Everything Vulkan-specific -- instance dispatch,
// the `Vk*SurfaceCreateInfoKHR` view, the allocation callbacks -- is here.

///|
extern "c" fn display_ffi(win : UInt64) -> UInt64 = "tycho_win_display"

///|
extern "c" fn handle_ffi(win : UInt64) -> UInt64 = "tycho_win_handle"

///|
extern "c" fn xlib_ci_new_ffi(dpy : UInt64, win : UInt64) -> UInt64 = "tycho_xlib_surface_ci_new"

///|
extern "c" fn xlib_ci_free_ffi(p : UInt64) = "tycho_xlib_surface_ci_free"

///|
extern "c" fn wl_ci_new_ffi(dpy : UInt64, surf : UInt64) -> UInt64 = "tycho_wl_surface_ci_new"

///|
extern "c" fn wl_ci_free_ffi(p : UInt64) = "tycho_wl_surface_ci_free"

///|
extern "c" fn win32_ci_new_ffi(hinst : UInt64, hwnd : UInt64) -> UInt64 = "tycho_win32_surface_ci_new"

///|
extern "c" fn win32_ci_free_ffi(p : UInt64) = "tycho_win32_surface_ci_free"

///|
extern "c" fn metal_ci_new_ffi(layer : UInt64) -> UInt64 = "tycho_metal_surface_ci_new"

///|
extern "c" fn metal_ci_free_ffi(p : UInt64) = "tycho_metal_surface_ci_free"

///|
extern "c" fn android_ci_new_ffi(window : UInt64) -> UInt64 = "tycho_android_surface_ci_new"

///|
extern "c" fn android_ci_free_ffi(p : UInt64) = "tycho_android_surface_ci_free"

///|
/// `VK_SUCCESS`. Kept local so this package does not need the result enum.
const VK_SUCCESS : Int32 = 0

///|
/// Create a `VkSurfaceKHR` for `win` on `inst`.
///
/// Returns a null surface when the platform's `vkCreate*SurfaceKHR` entry point
/// is unavailable or fails; callers check with `VkSurfaceKHR::null()`. Use
/// `create_surface_result` when the failure code matters.
pub fn create_surface(inst : @vk.VkInstance, win : UInt64) -> @vk.VkSurfaceKHR {
  match create_surface_result(inst, win) {
    Ok(surface) => surface
    Err(_) => @vk.VkSurfaceKHR::null()
  }
}

///|
/// Like `create_surface`, but reports the `VkResult`.
///
/// The old code discarded the `VkResult` of `vkCreate*SurfaceKHR` entirely,
/// which turned "this instance is missing VK_KHR_xlib_surface" into an
/// unexplained null surface several frames later.
pub fn create_surface_result(
  inst : @vk.VkInstance,
  win : UInt64,
) -> Result[@vk.VkSurfaceKHR, Int32] {
  let kind = match @win.platform() {
    @win.Platform::Windows => 2
    @win.Platform::MacOS => 3
    @win.Platform::Android => 4
    @win.Platform::Linux => if @win.is_wayland() { 1 } else { 0 }
  }
  create_surface_from_handles_result(
    inst,
    kind,
    display_ffi(win),
    handle_ffi(win),
  )
}

///|
/// Create a `VkSurfaceKHR` from host-owned native handles, for externally
/// injected surfaces (`SwapchainDesc.external_surface`: Android
/// `ANativeWindow`, embedded desktop windows, `CAMetalLayer`).
///
/// `kind` uses the `tycho/plat` `SurfaceKind` codes (0 Xlib, 1 Wayland,
/// 2 Win32, 3 Metal, 4 Android) so this package stays independent of the RHI
/// type layer; `display`/`handle` meanings are fixed per kind.
pub fn create_surface_from_handles(
  inst : @vk.VkInstance,
  kind : Int32,
  display : UInt64,
  handle : UInt64,
) -> @vk.VkSurfaceKHR {
  match create_surface_from_handles_result(inst, kind, display, handle) {
    Ok(surface) => surface
    Err(_) => @vk.VkSurfaceKHR::null()
  }
}

///|
/// Like `create_surface_from_handles`, but reports the `VkResult`.
pub fn create_surface_from_handles_result(
  inst : @vk.VkInstance,
  kind : Int32,
  display : UInt64,
  handle : UInt64,
) -> Result[@vk.VkSurfaceKHR, Int32] {
  let ifn = @vk.InstanceFn::load(inst)
  let out = FixedArray::make(1, @vk.VkSurfaceKHR::null())
  let na = @vk.VkAllocationCallbacks::null()
  let res : Int32 = match kind {
    2 => {
      let ci_ptr = win32_ci_new_ffi(display, handle)
      let ci = @vk.VkWin32SurfaceCreateInfoKHR::from_ptr(ci_ptr)
      let r = (ifn.vkCreateWin32SurfaceKHR)(inst, ci, na, out)
      win32_ci_free_ffi(ci_ptr)
      r
    }
    3 => {
      let ci_ptr = metal_ci_new_ffi(handle)
      let ci = @vk.VkMetalSurfaceCreateInfoEXT::from_ptr(ci_ptr)
      let r = (ifn.vkCreateMetalSurfaceEXT)(inst, ci, na, out)
      metal_ci_free_ffi(ci_ptr)
      r
    }
    4 => {
      let ci_ptr = android_ci_new_ffi(handle)
      let ci = @vk.VkAndroidSurfaceCreateInfoKHR::from_ptr(ci_ptr)
      let r = (ifn.vkCreateAndroidSurfaceKHR)(inst, ci, na, out)
      android_ci_free_ffi(ci_ptr)
      r
    }
    1 => {
      let ci_ptr = wl_ci_new_ffi(display, handle)
      let ci = @vk.VkWaylandSurfaceCreateInfoKHR::from_ptr(ci_ptr)
      let r = (ifn.vkCreateWaylandSurfaceKHR)(inst, ci, na, out)
      wl_ci_free_ffi(ci_ptr)
      r
    }
    _ => {
      let ci_ptr = xlib_ci_new_ffi(display, handle)
      let ci = @vk.VkXlibSurfaceCreateInfoKHR::from_ptr(ci_ptr)
      let r = (ifn.vkCreateXlibSurfaceKHR)(inst, ci, na, out)
      xlib_ci_free_ffi(ci_ptr)
      r
    }
  }
  if res == VK_SUCCESS {
    Ok(out[0])
  } else {
    Err(res)
  }
}

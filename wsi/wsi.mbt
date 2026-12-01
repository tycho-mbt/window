// Creates the Vulkan surface for a tycho window.
//
// The per-platform create-info structs stay in `window_stub.c`
// (`tycho_*_surface_ci_*`) because they only marshal raw handles: no Vulkan type
// ever crosses that boundary. Everything Vulkan-specific -- instance dispatch,
// the `Vk*SurfaceCreateInfoKHR` view, the allocation callbacks -- is here.

extern "c" fn display_ffi(win : UInt64) -> UInt64 = "tycho_win_display"

extern "c" fn handle_ffi(win : UInt64) -> UInt64 = "tycho_win_handle"

extern "c" fn xlib_ci_new_ffi(dpy : UInt64, win : UInt64) -> UInt64 = "tycho_xlib_surface_ci_new"

extern "c" fn xlib_ci_free_ffi(p : UInt64) = "tycho_xlib_surface_ci_free"

extern "c" fn wl_ci_new_ffi(dpy : UInt64, surf : UInt64) -> UInt64 = "tycho_wl_surface_ci_new"

extern "c" fn wl_ci_free_ffi(p : UInt64) = "tycho_wl_surface_ci_free"

extern "c" fn win32_ci_new_ffi(hinst : UInt64, hwnd : UInt64) -> UInt64 = "tycho_win32_surface_ci_new"

extern "c" fn win32_ci_free_ffi(p : UInt64) = "tycho_win32_surface_ci_free"

extern "c" fn metal_ci_new_ffi(layer : UInt64) -> UInt64 = "tycho_metal_surface_ci_new"

extern "c" fn metal_ci_free_ffi(p : UInt64) = "tycho_metal_surface_ci_free"

///|
/// Create a `VkSurfaceKHR` for `win` on `inst`.
///
/// Returns a null surface when the platform's `vkCreate*SurfaceKHR` entry point
/// is unavailable or fails; callers check with `VkSurfaceKHR::null()`.
pub fn create_surface(inst : @vk.VkInstance, win : UInt64) -> @vk.VkSurfaceKHR {
  let ifn = @vk.InstanceFn::load(inst)
  let out = FixedArray::make(1, @vk.VkSurfaceKHR::null())
  match @win.platform() {
    @win.Platform::Windows => {
      let ci_ptr = win32_ci_new_ffi(display_ffi(win), handle_ffi(win))
      let ci = @vk.VkWin32SurfaceCreateInfoKHR::from_ptr(ci_ptr)
      let _ = (ifn.vkCreateWin32SurfaceKHR)(
        inst,
        ci,
        @vk.VkAllocationCallbacks::null(),
        out,
      )
      win32_ci_free_ffi(ci_ptr)
    }
    @win.Platform::MacOS => {
      let ci_ptr = metal_ci_new_ffi(handle_ffi(win))
      let ci = @vk.VkMetalSurfaceCreateInfoEXT::from_ptr(ci_ptr)
      let _ = (ifn.vkCreateMetalSurfaceEXT)(
        inst,
        ci,
        @vk.VkAllocationCallbacks::null(),
        out,
      )
      metal_ci_free_ffi(ci_ptr)
    }
    @win.Platform::Linux =>
      if @win.is_wayland() {
        let ci_ptr = wl_ci_new_ffi(display_ffi(win), handle_ffi(win))
        let ci = @vk.VkWaylandSurfaceCreateInfoKHR::from_ptr(ci_ptr)
        let _ = (ifn.vkCreateWaylandSurfaceKHR)(
          inst,
          ci,
          @vk.VkAllocationCallbacks::null(),
          out,
        )
        wl_ci_free_ffi(ci_ptr)
      } else {
        let ci_ptr = xlib_ci_new_ffi(display_ffi(win), handle_ffi(win))
        let ci = @vk.VkXlibSurfaceCreateInfoKHR::from_ptr(ci_ptr)
        let _ = (ifn.vkCreateXlibSurfaceKHR)(
          inst,
          ci,
          @vk.VkAllocationCallbacks::null(),
          out,
        )
        xlib_ci_free_ffi(ci_ptr)
      }
  }
  out[0]
}

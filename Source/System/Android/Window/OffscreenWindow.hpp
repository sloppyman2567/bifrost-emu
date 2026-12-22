#pragma once
// Native windows that are never shown. An app may render with EGL into an ANativeWindow that has no window of ours
// behind it: the Surface another process sent (a browser's GPU process), or an ImageReader's. Host EGL still needs a
// native window to give the surface its default framebuffer; the frames themselves leave through the Android
// BufferQueue (Guest/Android/Adapters/egl_queue.c). The window is a Wayland surface without a role or an X11 window that
// is never mapped, and nothing is ever swapped to it.
#include "System/Android/Window/WindowBackend.hpp"
#include <cstdint>
#include <memory>
namespace frost {
struct NativeDisplay {
  enum class Kind { None, Wayland, X11 };
  Kind kind = Kind::None;
  void *handle = nullptr;  // wl_display or Display
};
// This process's own connection to the display server, for a process that opens no window (an app's helper process):
// Wayland, else X11. Opened on the first call and kept; a forked child opens its own. Kind::None without a server.
NativeDisplay offscreen_display();
// An unseen window on `display`; null when it cannot be made. Its binding() is what host EGL takes.
std::unique_ptr<AndroidWindowBackend> make_offscreen_window(NativeDisplay display, int32_t width, int32_t height);
}

// Surface.cpp — Android NativeActivity layer
//
// v1 (see Surface.hpp): ANativeWindow shims backed by the
// backend-owned host window; EGL window-surface interception in
// GraphicThunk substitutes the host native window for the shim handle.
//
// v2 (2026-08): NativeActivity lifecycle driver state, ALooper registry,
// and the AInputQueue event store. This class plays the Android
// framework role for `bifrost-emu --android libapp.so` runs:
//   - create_activity() synthesizes an ANativeActivity struct + callback
//     table in guest memory (mmap_alloc, read inline by the guest JIT);
//   - lifecycle callbacks are GUEST function pointers read live from the
//     callback table and invoked through the borrow-CPU runner wired by
//     the Emulator (same mechanism as GLFW callback delivery);
//   - ALooper_pollAll/pollOnce report readiness of registered fds via a
//     real ::poll() on the resolved HOST fd (guest pipes are real host
//     pipes under HostNode) plus input-queue attachments;
//   - SDL mouse/touch/keyboard events become queued AInputEvent objects;
//     AInputQueue_getEvent hands out stable guest handles into a fixed
//     slot table and the AMotionEvent_*/AKeyEvent_* getters read back.
#include "System/Android/Surface/Surface.hpp"
#include "System/Android/Window/DisplayRefresh.hpp"
#include "System/Android/Window/OffscreenWindow.hpp"
#include "System/Android/Window/StartPicture.hpp"
#include "System/Android/Window/VulkanWindow.hpp"

#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <climits>
#include <ctime>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <cerrno>
#include <stdexcept>
#include <poll.h>
#include <unistd.h>

namespace frost {

using arm64emu::CPU;
using arm64emu::Memory;

AndroidSurfaceManager& AndroidSurfaceManager::instance() {
    static AndroidSurfaceManager mgr;
    return mgr;
}

void AndroidSurfaceManager::set_runner(GuestRunner r) { runner_ = std::move(r); }
int AndroidSurfaceManager::host_fd(int guest_fd) {
    FdResolver resolver;
    {
        std::lock_guard<std::mutex> lk(mu_);
        resolver = fd_resolver_;
    }
    return resolver ? resolver(guest_fd) : -1;
}

void AndroidSurfaceManager::set_fd_resolver(FdResolver r) {
    fd_resolver_ = std::move(r);
}

void AndroidSurfaceManager::set_fd_publisher(FdPublisher publisher, FdCloser closer) {
    std::lock_guard<std::mutex> lk(mu_);
    fd_publisher_ = std::move(publisher);
    fd_closer_ = std::move(closer);
}

int AndroidSurfaceManager::publish_fd(int host_fd) {
    FdPublisher publisher;
    {
        std::lock_guard<std::mutex> lk(mu_);
        publisher = fd_publisher_;
    }
    if (publisher) return publisher(host_fd);
    ::close(host_fd);
    return -1;
}

void AndroidSurfaceManager::close_fd(int guest_fd) {
    FdCloser closer;
    {
        std::lock_guard<std::mutex> lk(mu_);
        closer = fd_closer_;
    }
    if (closer) closer(guest_fd);
}

bool AndroidSurfaceManager::open_host_window() {
    if (ready()) return true;
    int error = window_backend_->open("Bifrost Android", width_, height_);
    if (error) {
        std::fprintf(stderr, "[android] window backend %s open failed (%d)\n",
                     window_backend_->name(), error);
        return false;
    }
    // open() sized the window in desktop coordinates. The Android display is
    // its native pixel buffer, which differs on a scaled host display.
    int32_t pixel_w = 0, pixel_h = 0;
    if (window_backend_->pixel_size(pixel_w, pixel_h) &&
            (pixel_w != width_ || pixel_h != height_)) {
        if (int error = window_backend_->resize(pixel_w, pixel_h, false)) {
            std::fprintf(stderr, "[android] window backend %s pixel size failed (%d)\n",
                         window_backend_->name(), error);
            window_backend_->close();
            return false;
        }
        width_ = pixel_w;
        height_ = pixel_h;
    }
    natural_width_ = width_;
    natural_height_ = height_;
    // The display clock runs at the rate of the display the window opened on (or the Frame rate setting), before
    // the app's first frame and before the managed framework reads the period (op 30).
    vsync_period_ns_.store(display_refresh::period_ns(window_backend_->display_refresh_hz(),
                                                      display_refresh::parse(std::getenv("BIFROST_ANDROID_REFRESH"))),
                           std::memory_order_relaxed);
    const char* clipboard = std::getenv("BIFROST_ANDROID_CLIPBOARD");
    clipboard_shared_.store(!clipboard || std::strcmp(clipboard, "0") != 0);
    window_open_ = true;
    return true;
}

int32_t AndroidSurfaceManager::density_dpi() const {
    // Android's baseline is 160 dpi at one pixel per desktop unit.
    const double ratio = window_backend_->pixel_density();
    return ratio > 0 ? static_cast<int32_t>(std::lround(160.0 * ratio)) : 160;
}

bool AndroidSurfaceManager::open_native_app_window() {
    if (ready()) return true;
    if (!open_host_window()) return false;
    window_backend_->set_awake(BIFROST_WINDOW_AWAKE_GAME);
    return true;
}

void AndroidSurfaceManager::display_size(int32_t& width, int32_t& height) const {
    int32_t display_w = 0, display_h = 0;
    const bool known = window_backend_->display_pixel_size(display_w, display_h);
    std::lock_guard<std::mutex> lock(surface_mu_);
    width = known ? std::max(display_w, width_) : width_;
    height = known ? std::max(display_h, height_) : height_;
}

int AndroidSurfaceManager::system_theme() const {
    return window_backend_ ? window_backend_->system_theme() : 0;
}

int AndroidSurfaceManager::set_task_visible(bool visible, const std::string& activation) {
    return window_backend_->set_task_visible(visible, activation);
}

int AndroidSurfaceManager::set_cursor(int cursor) {
    return window_backend_->set_cursor(cursor);
}

void AndroidSurfaceManager::set_wheel_scrolls(bool scrolls) { window_backend_->set_wheel_scrolls(scrolls); }
int AndroidSurfaceManager::set_awake(int reason) {
    return window_backend_->set_awake(reason);
}

int AndroidSurfaceManager::set_window_identity(const std::string& title, const uint8_t* rgba,
                                               int32_t width, int32_t height) {
    if (!window_open_) return -ENODEV;
    if (!title.empty()) window_backend_->set_title(title.c_str());
    if (rgba && !window_backend_->set_icon(rgba, width, height)) return -ENOTSUP;
    return 0;
}

static int64_t monotonic_ns();

void AndroidSurfaceManager::close_host_window() {
    {
        std::lock_guard<std::mutex> lock(surface_mu_);
        arm64emu::window_stats::forget(window_backend_.get());
        for (auto& [handle, surface] : surfaces_) {
            close_vulkan_locked(surface);
            if (surface.backend) surface.backend->close();
        }
        window_backend_->close();
        window_open_ = false;
    }
    // The closed window's gamepads are gone for the app; a reopened window adds them again.
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t now = monotonic_ns();
    for (const Gamepad& pad : gamepads_) {
        InputEvent ev{};
        ev.type = EVENT_TYPE_DEVICE;
        ev.device_id = pad.device_id;
        ev.down_time_ns = ev.event_time_ns = now;
        if (pending_.size() >= 256) pending_.pop_front();
        pending_.push_back(ev);
    }
    gamepads_.clear();
}

int AndroidSurfaceManager::handle_host_resize(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0) return -EINVAL;
    int error = window_backend_->resize(width, height, false);
    if (error) return error;
    width_ = natural_width_ = width;
    height_ = natural_height_ = height;
    return 0;
}

uint64_t AndroidSurfaceManager::from_surface(uint64_t identity) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!ready()) return 0;
    for (auto& [handle, surface] : surfaces_) {
        if (surface.identity == identity) { ++surface.refs; return handle; }
    }
    if (next_surface_ >= 0xFFFF) return 0;
    Surface surface;
    surface.identity = identity;
    // A new surface has no requested format (Surface's mReqFormat is 0), so it is the queue's default, whatever
    // another window was given.
    surface.width = width_; surface.height = height_; surface.format = kFormatRGBA8888;
    if (identity || surface_handle_) {
        surface.backend = window_backend_->create_surface(width_, height_);
        if (!surface.backend) return 0;
        // A layer starts at the window's corner at its size (create_surface); SurfaceView geometry moves it later.
        surface.frame_w = surface.holder_w = width_; surface.frame_h = surface.holder_h = height_;
    }
    uint64_t handle = kHandleBase + ++next_surface_;
    surfaces_.emplace(handle, std::move(surface));
    if (!identity && !surface_handle_) surface_handle_ = handle;
    return handle;
}

int AndroidSurfaceManager::bind_native_window(uint64_t guest_window, uint64_t handle,
                                              int32_t width, int32_t height) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto found = surfaces_.find(handle);
    if (!guest_window || is_shim(guest_window) || found == surfaces_.end()) return -EINVAL;
    if (width < 0 || height < 0 || width > 16384 || height > 16384 || (width == 0) != (height == 0))
        return -EINVAL;
    if (width) {
        found->second.width = found->second.holder_w = width;
        found->second.height = found->second.holder_h = height;
    }
    native_windows_[guest_window] = handle;
    return 0;
}
uint64_t AndroidSurfaceManager::surface_handle(uint64_t guest_window) const {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (is_shim(guest_window)) return surfaces_.count(guest_window) ? guest_window : 0;
    auto found = native_windows_.find(guest_window);
    return found == native_windows_.end() ? 0 : found->second;
}
int AndroidSurfaceManager::present_pixels(uint64_t handle, int32_t x, int32_t y,
        int32_t w, int32_t h, const uint32_t* pixels) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto found = surfaces_.find(handle);
    if (!window_open_ || found == surfaces_.end()) return -ENODEV;
    if (!found->second.backend) return -ENOTSUP;
    close_vulkan_locked(found->second);  // the layer takes buffers from one source at a time
    int result = found->second.backend->present_pixels(x, y, w, h, pixels);
    if (!result) { note_app_drew(); arm64emu::window_stats::note_present(window_backend_.get(), "Android Surface"); }
    return result;
}
int AndroidSurfaceManager::present_rgba(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h,
        const uint8_t* rows, int64_t row_stride) {
    // A gralloc buffer's rows are whole pixels apart (its stride is in pixels).
    if (w <= 0 || h <= 0 || row_stride < int64_t(w) * 4 || row_stride % 4 || row_stride / 4 > INT32_MAX) return -EINVAL;
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto found = surfaces_.find(handle);
    if (!window_open_ || found == surfaces_.end()) return -ENODEV;
    if (!found->second.backend) return -ENOTSUP;
    close_vulkan_locked(found->second);  // as present_pixels
    int result = found->second.backend->present_rgba(x, y, w, h, reinterpret_cast<const uint32_t*>(rows),
                                                     static_cast<int32_t>(row_stride / 4), found->second.opaque);
    if (!result) { note_app_drew(); arm64emu::window_stats::note_present(window_backend_.get(), "Android Surface"); }
    return result;
}
int AndroidSurfaceManager::surface_geometry(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h,
                                            int32_t buffer_w, int32_t buffer_h) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto found = surfaces_.find(handle);
    if (found == surfaces_.end() || !found->second.backend) return -ENODEV;
    Surface& surface = found->second;
    surface.frame_x = x; surface.frame_y = y; surface.frame_w = w; surface.frame_h = h;
    surface.holder_w = buffer_w; surface.holder_h = buffer_h;
    return apply_frame_locked(surface);
}
// The surface's frame with the buffer in use: the size the app requested or set on its native window, else the
// holder's (Surface::dequeueBuffer: mReqWidth, else mUserWidth, else the queue's default).
int AndroidSurfaceManager::apply_frame_locked(Surface& surface) {
    frost::AndroidLayerGeometry layer;
    layer.x = surface.frame_x; layer.y = surface.frame_y; layer.w = surface.frame_w; layer.h = surface.frame_h;
    layer.buffer_w = surface.request_w ? surface.request_w : surface.user_w ? surface.user_w : surface.holder_w;
    layer.buffer_h = surface.request_h ? surface.request_h : surface.user_h ? surface.user_h : surface.holder_h;
    layer.transform = surface.transform;
    int result = surface.backend->surface_geometry(layer);
    // ANativeWindow_getWidth/getHeight report the queue's default size, the holder's (NATIVE_WINDOW_WIDTH falls through
    // Surface::query to BufferQueueProducer: mDefaultWidth); the app's own size reaches only the buffers EGL draws into,
    // and an engine that divides by the window's size to map touches must still get the view's.
    if (!result) { surface.width = surface.holder_w; surface.height = surface.holder_h; }
    return result;
}

int AndroidSurfaceManager::place_below(uint64_t layer, uint64_t sibling) {
    if (layer == sibling) return -EINVAL;
    const uint64_t handle = layer & kPopupLayer ? 0 : surface_handle(layer);
    const uint64_t above_handle = sibling & kPopupLayer ? 0 : surface_handle(sibling);
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!window_open_) return -ENODEV;
    const auto backend = [&](uint64_t surface) -> AndroidWindowBackend* {
        const auto found = surfaces_.find(surface);
        return found == surfaces_.end() ? nullptr : found->second.backend.get();
    };
    uintptr_t above = 0;
    if (sibling & kPopupLayer) {
        above = window_backend_->popup_layer(static_cast<uint32_t>(sibling));
    } else {
        const auto* surface = backend(above_handle);
        if (!surface) return -ENODEV;
        above = surface->layer();
    }
    if (!above) return -ENOTSUP;
    if (layer & kPopupLayer) return window_backend_->place_popup_below(static_cast<uint32_t>(layer), above);
    auto* surface = backend(handle);
    return surface ? surface->place_below(above) : -ENODEV;
}

void AndroidSurfaceManager::acquire(uint64_t handle) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    if (it != surfaces_.end()) ++it->second.refs;
}

void AndroidSurfaceManager::release(uint64_t handle) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    if (it == surfaces_.end() || !it->second.refs) return;
    if (--it->second.refs == 0) {
        close_vulkan_locked(it->second);
        if (it->second.backend) it->second.backend->set_visible(false);
        if (handle == surface_handle_) surface_handle_ = 0;
        for (auto alias = native_windows_.begin(); alias != native_windows_.end(); ) {
            if (alias->second == handle) alias = native_windows_.erase(alias);
            else ++alias;
        }
        surfaces_.erase(it);
    }
}

void AndroidSurfaceManager::register_egl_surface(uint64_t egl_surface, uint64_t handle) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    if (it != surfaces_.end() && egl_surfaces_.emplace(egl_surface, handle).second)
        ++it->second.refs;
}
bool AndroidSurfaceManager::present_egl_surface(uint64_t egl_surface, uint64_t egl_display) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!window_open_ || !egl_surfaces_.count(egl_surface)) return false;
    note_app_drew();
    arm64emu::window_stats::note_present(window_backend_.get(), "Android EGL", reinterpret_cast<void *>(egl_display));
    return true;
}
int64_t AndroidSurfaceManager::present_deadline(uint64_t egl_surface, int swap_interval) {
    if (swap_interval <= 0) return 0;
    const int64_t now = monotonic_ns();
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto egl = egl_surfaces_.find(egl_surface);
    if (egl == egl_surfaces_.end()) return 0;
    auto found = surfaces_.find(egl->second);
    if (!window_open_ && (found == surfaces_.end() || !found->second.offscreen)) return 0;
    const int64_t slot = egl_pacers_[egl_surface].slot(now, vsync_period_ns(), swap_interval);
    return slot > now ? slot : 0;
}
bool AndroidSurfaceManager::paces_without_host(uint64_t egl_surface) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto egl = egl_surfaces_.find(egl_surface);
    if (!window_open_ || egl == egl_surfaces_.end()) return false;
    auto found = surfaces_.find(egl->second);
    if (found == surfaces_.end() || found->second.offscreen) return false;
    return (found->second.backend ? found->second.backend : window_backend_)->swap_waits_for_desktop();
}
int64_t AndroidSurfaceManager::vulkan_deadline(uint64_t handle) {
    const int64_t now = monotonic_ns();
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto found = surfaces_.find(handle);
    if (!window_open_ || found == surfaces_.end() || found->second.swap_interval <= 0) return 0;
    Surface& surface = found->second;
    const int64_t slot = surface.pacer.slot(now, vsync_period_ns(), surface.swap_interval);
    return slot > now ? slot : 0;
}
int AndroidSurfaceManager::present_vulkan(uint64_t handle, const VulkanFrameDevice& device, const VulkanFrame& frame) {
    std::shared_ptr<VulkanWindow> window;
    AndroidVulkanTarget target;
    VulkanFrame shown = frame;
    {
        std::lock_guard<std::mutex> lock(surface_mu_);
        auto found = surfaces_.find(handle);
        if (!window_open_ || found == surfaces_.end() || !found->second.backend || found->second.offscreen) return -ENODEV;
        for (const auto& [egl, surface] : egl_surfaces_)
            if (surface == handle) return -EBUSY;
        Surface& surface = found->second;
        target = surface.backend->vulkan_target();
        if (target.system == AndroidVulkanTarget::System::None) return -ENOTSUP;
        shown.opaque = surface.opaque;
        if (!surface.vulkan) surface.vulkan = std::make_shared<VulkanWindow>();
        window = surface.vulkan;
    }
    // Not under the lock: a present can wait for the graphics card. release() closes the window under us if it has to.
    const int result = window->present(device, target, shown);
    if (!result) note_app_drew();
    if (!result) arm64emu::window_stats::note_present(window_backend_.get(), "Android Vulkan", nullptr,
        {reinterpret_cast<void*>(device.instance_proc), device.instance, device.physical});
    return result;
}
void AndroidSurfaceManager::drain_vulkan(uint64_t handle) {
    std::shared_ptr<VulkanWindow> window;
    {
        std::lock_guard<std::mutex> lock(surface_mu_);
        auto found = surfaces_.find(handle);
        if (found != surfaces_.end()) window = found->second.vulkan;
    }
    if (window) window->drain();
}
void AndroidSurfaceManager::release_vulkan_device(VkDevice_T* device) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    for (auto& [handle, surface] : surfaces_)
        if (surface.vulkan && surface.vulkan->device() == device) close_vulkan_locked(surface);
}
void AndroidSurfaceManager::close_vulkan_locked(Surface& surface) {
    if (surface.vulkan) surface.vulkan->close();
    surface.vulkan.reset();
}
void AndroidSurfaceManager::destroy_egl_surface(uint64_t egl_surface) {
    uint64_t handle;
    {
        std::lock_guard<std::mutex> lock(surface_mu_);
        auto it = egl_surfaces_.find(egl_surface);
        if (it == egl_surfaces_.end()) return;
        handle = it->second;
        egl_surfaces_.erase(it);
        egl_pacers_.erase(egl_surface);
    }
    release(handle);
}

int AndroidSurfaceManager::set_surface_opaque(uint64_t handle, bool opaque) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    if (it == surfaces_.end()) return -EINVAL;
    // Opacity is an EGL creation attribute. Changing the SurfaceView format
    // requires recreating its surface, as SurfaceView.updateSurface does.
    if (it->second.opaque != opaque)
        for (const auto& [egl, window] : egl_surfaces_)
            if (window == handle) return -EBUSY;
    it->second.opaque = opaque;
    if (it->second.backend) it->second.backend->set_opaque(opaque);
    return 0;
}

int AndroidSurfaceManager::show_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                                      const uint32_t* argb) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!window_open_) return -ENODEV;
    return window_backend_->show_popup(id, x, y, w, h, argb);
}

int AndroidSurfaceManager::update_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                                        const uint32_t* argb, int32_t cx, int32_t cy, int32_t cw, int32_t ch, int32_t rgba_stride) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!window_open_) return -ENODEV;
    return window_backend_->update_popup(id, x, y, w, h, argb, cx, cy, cw, ch, rgba_stride);
}

void AndroidSurfaceManager::remove_popup(uint32_t id) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (window_open_) window_backend_->remove_popup(id);
}

bool AndroidSurfaceManager::surface_opaque(uint64_t handle) const {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    return it != surfaces_.end() && it->second.opaque;
}

int32_t AndroidSurfaceManager::width(uint64_t handle) const {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!handle || handle == surface_handle_) return width_;
    auto it = surfaces_.find(handle);
    return it == surfaces_.end() ? -EINVAL : it->second.width;
}
int32_t AndroidSurfaceManager::height(uint64_t handle) const {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!handle || handle == surface_handle_) return height_;
    auto it = surfaces_.find(handle);
    return it == surfaces_.end() ? -EINVAL : it->second.height;
}
int32_t AndroidSurfaceManager::format(uint64_t handle) const {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!handle || handle == surface_handle_) return format_;
    auto it = surfaces_.find(handle);
    return it == surfaces_.end() ? -EINVAL : it->second.format;
}

int32_t AndroidSurfaceManager::set_buffers_geometry(int32_t w, int32_t h,
                                                    int32_t fmt, uint64_t handle) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (w < 0 || h < 0 || fmt < 0 || (w == 0) != (h == 0)) return -EINVAL;
    if (fmt && fmt != kFormatRGBA8888) return -ENOTSUP;
    int32_t width = w ? w : natural_width_, height = h ? h : natural_height_;
    if (handle && handle != surface_handle_) {
        auto it = surfaces_.find(handle);
        if (it == surfaces_.end() || !it->second.backend) return -EINVAL;
        int error = it->second.backend->resize(width, height, false);
        if (error) return error;
        it->second.width = width; it->second.height = height;
        it->second.format = fmt ? fmt : kFormatRGBA8888;
        return 0;
    }
    int error = window_backend_->resize(width, height, true);
    if (error) return error;
    width_ = width;
    height_ = height;
    format_ = fmt ? fmt : kFormatRGBA8888;
    return 0;
}

int32_t AndroidSurfaceManager::native_window_geometry(uint64_t handle, int32_t w, int32_t h, int32_t fmt) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (w < 0 || h < 0 || w > 16384 || h > 16384 || fmt < 0 || (w == 0) != (h == 0)) return -EINVAL;
    if (!handle || handle == surface_handle_) {
        // The window itself: Android never resizes a window for its buffers. The host EGL buffer stays the window's
        // size (stretching it would need a viewport on SDL's own surface); only the bootstrap launcher draws here.
        // Format 0 unsets the app's format, so ANativeWindow_getFormat is the queue's default again (Surface::query
        // answers NATIVE_WINDOW_FORMAT with mReqFormat only when it is set).
        format_ = fmt ? fmt : kFormatRGBA8888;
        return 0;
    }
    auto it = surfaces_.find(handle);
    if (it == surfaces_.end() || !it->second.backend) return -EINVAL;
    // The buffer only, shown scaled to the surface's frame (an engine that renders below the view's resolution);
    // zero goes back to the holder's size.
    const int32_t old_w = it->second.user_w, old_h = it->second.user_h;
    it->second.user_w = w; it->second.user_h = h;
    int error = apply_frame_locked(it->second);
    if (error) { it->second.user_w = old_w; it->second.user_h = old_h; return error; }
    it->second.format = fmt ? fmt : kFormatRGBA8888;
    return 0;
}

int32_t AndroidSurfaceManager::native_window_perform(uint64_t handle, int32_t operation, int32_t a, int32_t b) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    auto it = surfaces_.find(handle);
    if (it == surfaces_.end() || !it->second.backend) return -EINVAL;
    Surface& surface = it->second;
    const int32_t old_user_w = surface.user_w, old_user_h = surface.user_h;
    const int32_t old_request_w = surface.request_w, old_request_h = surface.request_h;
    const uint32_t old_transform = surface.transform;
    switch (operation) {
    case 15:  // NATIVE_WINDOW_SET_BUFFERS_USER_DIMENSIONS
    case 8:   // NATIVE_WINDOW_SET_BUFFERS_DIMENSIONS
        if (a < 0 || b < 0 || a > 16384 || b > 16384 || (a == 0) != (b == 0)) return -EINVAL;
        if (operation == 15) { surface.user_w = a; surface.user_h = b; }
        else { surface.request_w = a; surface.request_h = b; }
        break;
    case 6:   // NATIVE_WINDOW_SET_BUFFERS_TRANSFORM: rotation and flips; INVERSE_DISPLAY is moot with no display turn
        surface.transform = static_cast<uint32_t>(a) & 7;
        break;
    case kSwapInterval:
        surface.swap_interval = std::max(a, 0);
        return 0;
    case 14:  // NATIVE_WINDOW_API_DISCONNECT (Surface::disconnect keeps the user size)
        surface.request_w = surface.request_h = 0;
        surface.transform = 0;
        break;
    default:
        return -EINVAL;
    }
    int error = apply_frame_locked(surface);
    if (error) {
        surface.user_w = old_user_w; surface.user_h = old_user_h;
        surface.request_w = old_request_w; surface.request_h = old_request_h;
        surface.transform = old_transform;
    }
    return error;
}

int32_t AndroidSurfaceManager::set_frame_rate(uint64_t handle, float rate,
                                             int8_t compatibility, int8_t strategy) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    // ValidateFrameRate (libgui FrameRateUtils.cpp) for an unprivileged caller: DEFAULT, FIXED_SOURCE or GTE.
    if (!surfaces_.count(handle) || !std::isfinite(rate) || rate < 0 ||
            (compatibility < 0 || compatibility > 2) || (strategy != 0 && strategy != 1))
        return -EINVAL;
    // Like Surface::setFrameRate when its destination is not SurfaceFlinger,
    // accept the hint without changing the host display's refresh rate.
    return 0;
}

uint64_t AndroidSurfaceManager::host_native_window(uint64_t handle) {
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (!handle) return window_backend_->binding().window;
    auto it = surfaces_.find(handle);
    if (it == surfaces_.end()) return 0;
    close_vulkan_locked(it->second);  // EGL is about to draw on the layer
    return it->second.backend ? it->second.backend->binding().window : window_backend_->binding().window;
}
void* AndroidSurfaceManager::native_display() const {
    if (!window_open_) return android_runtime_ ? offscreen_display().handle : nullptr;
    return window_backend_->display();
}
uint64_t AndroidSurfaceManager::create_offscreen_surface(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return 0;
    std::lock_guard<std::mutex> lock(surface_mu_);
    if (next_surface_ >= 0xFFFF) return 0;
    Surface surface;
    surface.backend = window_open_ ? window_backend_->create_offscreen(width, height)
                                   : make_offscreen_window(offscreen_display(), width, height);
    if (!surface.backend) return 0;
    surface.width = surface.holder_w = surface.frame_w = width;
    surface.height = surface.holder_h = surface.frame_h = height;
    surface.identity = ~next_surface_;  // no Java Surface's identity (those count up from 1)
    surface.offscreen = true;
    const uint64_t handle = kHandleBase + ++next_surface_;
    surfaces_.emplace(handle, std::move(surface));
    return handle;
}
AndroidSurfaceManager::AndroidSurfaceManager()
    : AndroidSurfaceManager(make_sdl_android_window_backend()) {}

AndroidSurfaceManager::AndroidSurfaceManager(std::unique_ptr<AndroidWindowBackend> backend)
    : window_backend_(std::move(backend)) {
    if (!window_backend_ || window_backend_->resize(width_, height_, false))
        throw std::runtime_error("Android window backend cannot initialize geometry");
}

AndroidSurfaceManager::~AndroidSurfaceManager() {
    // The process's own manager goes at exit, after the Vulkan driver's exit handlers.
    for (auto& [handle, surface] : surfaces_)
        if (surface.vulkan) surface.vulkan->abandon();
    close_host_window();
}

bool AndroidSurfaceManager::install_window_backend(std::unique_ptr<AndroidWindowBackend> backend) {
    if (!backend || ready() || next_surface_) return false;
    if (backend->resize(width_, height_, false)) return false;
    window_backend_ = std::move(backend);
    return true;
}

// ═══════════════════════════════════════════════════════════════════
// v2: NativeActivity lifecycle
// ═══════════════════════════════════════════════════════════════════

// ANativeActivity field offsets (AArch64, NDK native_activity.h):
//   callbacks@0 vm@8 env@16 clazz@24 internalDataPath@32
//   externalDataPath@40 sdkVersion@48(+pad) instance@56 assetManager@64
//   obbPath@72 — sizeof == 80.
static constexpr uint64_t kActCallbacks = 0;
static constexpr uint64_t kActVm        = 8;
static constexpr uint64_t kActEnv       = 16;
static constexpr uint64_t kActClazz     = 24;
static constexpr uint64_t kActInternal  = 32;
static constexpr uint64_t kActExternal  = 40;
static constexpr uint64_t kActSdkVer    = 48;
static constexpr uint64_t kActInstance  = 56;
static constexpr uint64_t kActAssets    = 64;
static constexpr uint64_t kActObbPath   = 72;

// Opaque-but-stable fake JNI handles. Guests treat these as opaque; any
// attempt to call through them lands in unmapped-ish shim space and fails
// loudly instead of corrupting real guest objects.
static constexpr uint64_t kFakeVm      = 0xA90004000001ULL;
static constexpr uint64_t kFakeEnv     = 0xA90004000002ULL;
static constexpr uint64_t kFakeClazz   = 0xA90004000003ULL;
static constexpr uint64_t kFakeAssets  = 0xA90004000004ULL;

static uint64_t write_guest_cstr(Memory& mem, const std::string& s,
                                 uint64_t& cursor) {
    uint64_t addr = cursor;
    mem.write(addr, s.c_str(), s.size() + 1);
    cursor += (s.size() + 1 + 15) & ~15ULL;
    return addr;
}

uint64_t AndroidSurfaceManager::create_activity() {
    if (!mem_) return 0;
    activity_addr_ = mem_->mmap_alloc(80);
    callbacks_addr_ = mem_->mmap_alloc(16 * 8);  // zeroed (all callbacks NULL)
    rect_addr_ = mem_->mmap_alloc(16);           // ARect scratch
    strings_addr_ = mem_->mmap_alloc(256);
    uint64_t cur = strings_addr_;
    uint64_t internal = write_guest_cstr(
        *mem_, "/data/data/com.bifrost.emulator/files", cur);
    uint64_t external = write_guest_cstr(
        *mem_, "/storage/emulated/0/Android/data/com.bifrost.emulator/files",
        cur);
    uint64_t obb = write_guest_cstr(*mem_, "", cur);

    auto put = [&](uint64_t off, uint64_t v) {
        mem_->write(activity_addr_ + off, &v, sizeof(v));
    };
    put(kActCallbacks, callbacks_addr_);
    put(kActVm, kFakeVm);
    put(kActEnv, kFakeEnv);
    put(kActClazz, kFakeClazz);
    put(kActInternal, internal);
    put(kActExternal, external);
    uint32_t sdk = 34;  // Android 14 — modern enough for every game
    mem_->write(activity_addr_ + kActSdkVer, &sdk, sizeof(sdk));
    put(kActInstance, 0);
    put(kActAssets, kFakeAssets);
    put(kActObbPath, obb);
    return activity_addr_;
}

uint64_t AndroidSurfaceManager::fire_activity_cb(CPU& cpu, ActivityCb cb,
                                                 const int64_t* extra,
                                                 size_t n_extra) {
    GuestRunner r;
    uint64_t cbs = callbacks_addr_;
    {
        std::lock_guard<std::mutex> lk(mu_);
        r = runner_;  // copy under lock; invoke outside
    }
    if (!mem_ || !cbs || !r) return 0;
    // Slot number per the guest's compile-time layout.
    const bool legacy = legacy_callbacks();
    int slot = legacy ? legacy_cb_slot(cb)
                      : static_cast<int>(cb);
    if (slot < 0 || slot >= CB_COUNT) return 0;  // not present pre-API-26
    uint64_t fn = 0;
    mem_->read(cbs + static_cast<uint64_t>(slot) * 8, &fn, sizeof(fn));
    if (!fn) return 0;
    int64_t args[4];
    args[0] = static_cast<int64_t>(activity_addr_);
    size_t n_args = 1;
    for (size_t i = 0; i < n_extra && n_args < 4; i++)
        args[n_args++] = extra[i];
    return r(cpu, fn, args, n_args);
}

// ═══════════════════════════════════════════════════════════════════
// ALooper registry: one looper per guest thread
// ═══════════════════════════════════════════════════════════════════
// Semantics follow AOSP android15-release: libutils Looper.cpp
// (prepare/addFd/pollOnce/pollAll) behind frameworks/base
// native/android/looper.cpp, which always polls the CALLING thread's
// looper (Looper::getForThread).
// ALooper ident/poll codes (android/looper.h).
static constexpr int LOOPER_POLL_WAKE    = -1;
static constexpr int LOOPER_POLL_CALLBACK = -2;
static constexpr int LOOPER_POLL_TIMEOUT = -3;
static constexpr int LOOPER_POLL_ERROR   = -4;
static constexpr int LOOPER_EVENT_INPUT  = 1 << 0;
static constexpr int LOOPER_PREPARE_ALLOW_NON_CALLBACKS = 1 << 0;

static int64_t monotonic_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

AndroidSurfaceManager::Looper*
AndroidSurfaceManager::find_looper_(uint64_t handle) {
    auto it = loopers_.find(handle);
    return it == loopers_.end() ? nullptr : &it->second;
}

uint64_t AndroidSurfaceManager::looper_prepare(int tid, int opts) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = thread_loopers_.find(tid);
    if (it != thread_loopers_.end()) return it->second;
    // Looper::prepare keeps the first looper's ALLOW_NON_CALLBACKS value.
    uint64_t handle = kLooperBase | (next_looper_id_++ & 0xFFFFFF);
    Looper& looper = loopers_[handle];
    looper.tid = tid;
    looper.allow_non_callbacks =
        (opts & LOOPER_PREPARE_ALLOW_NON_CALLBACKS) != 0;
    thread_loopers_[tid] = handle;
    return handle;
}

uint64_t AndroidSurfaceManager::looper_for_thread(int tid) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = thread_loopers_.find(tid);
    return it == thread_loopers_.end() ? 0 : it->second;
}

int AndroidSurfaceManager::looper_add_fd(uint64_t looper, int fd, int ident,
                                         int events, uint64_t callback,
                                         void* data) {
    if (fd < 0) return -1;
    std::lock_guard<std::mutex> lk(mu_);
    Looper* l = find_looper_(looper);
    if (!l) return -1;
    if (!callback) {
        if (!l->allow_non_callbacks || ident < 0) return -1;
    } else {
        ident = LOOPER_POLL_CALLBACK;
    }
    for (auto& e : l->fds) {
        if (e.fd == fd) {
            // Looper::addFd replaces an existing registration for the fd.
            e = FdEntry{fd, ident, events, callback, data};
            return 1;
        }
    }
    l->fds.push_back(FdEntry{fd, ident, events, callback, data});
    return 1;
}

int AndroidSurfaceManager::looper_remove_fd(uint64_t looper, int fd) {
    std::lock_guard<std::mutex> lk(mu_);
    Looper* l = find_looper_(looper);
    if (!l) return 0;
    for (size_t i = 0; i < l->fds.size(); i++) {
        if (l->fds[i].fd == fd) {
            l->fds.erase(l->fds.begin() + i);
            return 1;
        }
    }
    return 0;
}

void AndroidSurfaceManager::looper_wake(uint64_t looper) {
    std::lock_guard<std::mutex> lk(mu_);
    if (Looper* l = find_looper_(looper)) l->wake = true;
}

int AndroidSurfaceManager::looper_poll(CPU& cpu, int timeout_ms, int* out_fd,
                                       int* out_events, void** out_data,
                                       bool poll_all) {
    const int64_t start = monotonic_ns();
    const int64_t deadline =
        timeout_ms < 0 ? INT64_MAX
                       : start + static_cast<int64_t>(timeout_ms) * 1000000LL;

    GuestRunner runner_copy;
    FdResolver resolver;
    uint64_t handle = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = thread_loopers_.find(cpu.tid);
        if (it == thread_loopers_.end()) return LOOPER_POLL_ERROR;
        handle = it->second;
        runner_copy = runner_;
        resolver = fd_resolver_;
    }

    for (;;) {
        // Group exit stops this CPU; leave instead of sleeping forever.
        if (!cpu.running) return LOOPER_POLL_ERROR;
        bool callback_ran = false;
        bool wake = false;
        bool input_ready = false;
        QueueAttachment att;
        std::vector<FdEntry> regs;
        std::vector<FrameCallback> due;
        int64_t vsync_ns = 0;
        int64_t next_frame_due = INT64_MAX;
        {
            std::lock_guard<std::mutex> lk(mu_);
            Looper* l = find_looper_(handle);
            if (!l) return LOOPER_POLL_ERROR;
            if (l->wake) {
                l->wake = false;
                wake = true;
            }
            // Choreographer::dispatchVsync runs every callback whose due
            // time precedes the vsync, passing the vsync timestamp.
            // Callbacks posted from inside a callback wait for the next one.
            if (!l->frames.empty()) {
                const int64_t now = monotonic_ns();
                vsync_ns = now - now % vsync_period_ns();
                for (size_t i = 0; i < l->frames.size();) {
                    if (l->frames[i].due_ns < vsync_ns) {
                        due.push_back(l->frames[i]);
                        l->frames.erase(l->frames.begin() + i);
                    } else {
                        next_frame_due =
                            std::min(next_frame_due, l->frames[i].due_ns);
                        i++;
                    }
                }
            }
            if (!pending_.empty() && queue_attach_.ident != 0 &&
                queue_attach_.looper == handle) {
                input_ready = true;
                att = queue_attach_;
            }
            regs = l->fds;
        }
        if (wake) return LOOPER_POLL_WAKE;

        for (const auto& f : due) {
            if (!runner_copy) break;
            int64_t iargs[2] = {vsync_ns, static_cast<int64_t>(f.data)};
            runner_copy(cpu, f.fn, iargs, 2);
            callback_ran = true;
        }

        // ── Input queue readiness: games want input promptly ──────────
        if (input_ready) {
            if (att.callback) {
                int64_t iargs[3] = {-1, LOOPER_EVENT_INPUT,
                                    static_cast<int64_t>(
                                        reinterpret_cast<uintptr_t>(
                                            att.data))};
                if (runner_copy) {
                    runner_copy(cpu, att.callback, iargs, 3);
                    callback_ran = true;
                }
            } else if (!callback_ran) {
                if (out_fd) *out_fd = -1;
                if (out_events) *out_events = LOOPER_EVENT_INPUT;
                if (out_data) *out_data = att.data;
                return att.ident;
            }
        }

        // ── Registered fds: real ::poll on resolved host fds ──────────
        // Callbacks run outside mu_ (they may re-enter the looper thunks).
        for (const auto& e : regs) {
            int hfd = resolver ? resolver(e.fd) : -1;
            if (hfd < 0) continue;
            struct pollfd pfd{hfd, static_cast<short>(e.events), 0};
            if (::poll(&pfd, 1, 0) <= 0) continue;
            short got = pfd.revents &
                        (e.events | POLLERR | POLLHUP | POLLNVAL);
            if (!got) continue;
            if (e.callback) {
                if (!runner_copy) continue;
                int64_t iargs[3] = {e.fd, got,
                                    static_cast<int64_t>(
                                        reinterpret_cast<uintptr_t>(
                                            e.data))};
                uint64_t keep = runner_copy(cpu, e.callback, iargs, 3);
                callback_ran = true;
                if (static_cast<int32_t>(keep) == 0) {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (Looper* l = find_looper_(handle)) {
                        for (size_t i = 0; i < l->fds.size(); i++) {
                            if (l->fds[i].fd == e.fd &&
                                l->fds[i].callback == e.callback) {
                                l->fds.erase(l->fds.begin() + i);
                                break;
                            }
                        }
                    }
                }
                continue;
            }
            if (callback_ran) continue;  // report the ident on the next poll
            // Non-callback mode: report ident + source pointer (the glue
            // reads the command byte from the pipe itself).
            if (out_fd) *out_fd = e.fd;
            if (out_events) *out_events = got;
            if (out_data) *out_data = e.data;
            return e.ident;
        }

        if (callback_ran && !poll_all) {
            if (out_fd) *out_fd = -1;
            if (out_events) *out_events = 0;
            if (out_data) *out_data = nullptr;
            return LOOPER_POLL_CALLBACK;
        }
        const int64_t now = monotonic_ns();
        if (now >= deadline) return LOOPER_POLL_TIMEOUT;
        // Sleep a 2 ms slice for fd readiness, waking early for the next
        // vsync that has a due callback or for the deadline.
        int64_t wake_at = std::min<int64_t>(deadline, now + 2000000LL);
        if (next_frame_due != INT64_MAX) {
            const int64_t period = vsync_period_ns();
            int64_t tick = next_frame_due - next_frame_due % period + period;
            wake_at = std::min(wake_at, tick);
        }
        if (wake_at > now)
            std::this_thread::sleep_for(std::chrono::nanoseconds(wake_at - now));
    }
}

// ═══════════════════════════════════════════════════════════════════
// AChoreographer: frame callbacks on the owning thread's looper
// ═══════════════════════════════════════════════════════════════════
// AOSP Choreographer::getForThread (frameworks/native libs/gui) returns
// NULL on a thread without a looper and otherwise one instance per thread.
// Frame callbacks are one-shot and run inside that thread's looper poll.
uint64_t AndroidSurfaceManager::choreographer_for_thread(int tid) {
    uint64_t looper = looper_for_thread(tid);
    return looper ? kChoreographerBase | (looper & 0xFFFFFF) : 0;
}

bool AndroidSurfaceManager::choreographer_post(uint64_t choreographer,
                                               uint64_t fn, uint64_t data,
                                               int64_t delay_ns) {
    if ((choreographer & ~0xFFFFFFULL) != kChoreographerBase || !fn)
        return false;
    std::lock_guard<std::mutex> lk(mu_);
    Looper* l = find_looper_(kLooperBase | (choreographer & 0xFFFFFF));
    if (!l) return false;
    l->frames.push_back(
        FrameCallback{fn, data, monotonic_ns() + std::max<int64_t>(delay_ns, 0)});
    return true;
}

// ═══════════════════════════════════════════════════════════════════
// ASensorManager: a device with no sensors
// ═══════════════════════════════════════════════════════════════════
uint64_t AndroidSurfaceManager::sensor_empty_list() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!sensor_list_addr_ && mem_) {
        // A non-NULL list with zero entries (plus a NULL terminator), so a
        // caller that dereferences the list pointer never faults.
        sensor_list_addr_ = mem_->mmap_alloc(4096);
    }
    return sensor_list_addr_;
}

uint64_t AndroidSurfaceManager::sensor_create_queue(uint64_t looper) {
    if (!looper) return 0;
    std::lock_guard<std::mutex> lk(mu_);
    uint64_t queue = kSensorQueueBase | (next_sensor_queue_++ & 0xFFFFFF);
    sensor_queues_[queue] = looper;
    return queue;
}

bool AndroidSurfaceManager::sensor_destroy_queue(uint64_t queue) {
    std::lock_guard<std::mutex> lk(mu_);
    return sensor_queues_.erase(queue) != 0;
}

bool AndroidSurfaceManager::sensor_is_queue(uint64_t queue) {
    std::lock_guard<std::mutex> lk(mu_);
    return sensor_queues_.count(queue) != 0;
}

// ═══════════════════════════════════════════════════════════════════
// v2: Input queue + event store
// ═══════════════════════════════════════════════════════════════════
// AINPUT_EVENT_TYPE_* / action / source constants (android/input.h).
static constexpr int32_t IE_TYPE_KEY    = 1;
static constexpr int32_t IE_TYPE_MOTION = 2;
static constexpr int32_t ACT_DOWN       = 0;
static constexpr int32_t ACT_UP         = 1;
static constexpr int32_t ACT_MOVE       = 2;
static constexpr int32_t ACT_CANCEL     = 3;
static constexpr int32_t ACT_POINTER_DOWN = 5;
static constexpr int32_t ACT_POINTER_UP   = 6;
static constexpr int32_t ACT_HOVER_MOVE = 7;
static constexpr int32_t ACT_SCROLL     = 8;
static constexpr int32_t ACT_POINTER_INDEX_SHIFT = 8;
static constexpr int32_t SRC_KEYBOARD    = 0x00000301;
static constexpr int32_t SRC_TOUCHSCREEN = 0x00001002;
static constexpr int32_t SRC_GAMEPAD     = 0x00000401;
static constexpr int32_t SRC_MOUSE       = 0x00002002;
static constexpr int32_t SRC_JOYSTICK    = 0x01000010;
static constexpr int32_t SRC_CLASS_JOYSTICK = 0x00000010;
// A gamepad's buttons: InputReader's keyboard mapper source for a device with
// gamepad buttons, KEYBOARD|GAMEPAD (EventHub classes it KEYBOARD too).
static constexpr int32_t SRC_GAMEPAD_KEYS = 0x00000501;

void AndroidSurfaceManager::queue_attach_looper(uint64_t queue,
                                                uint64_t looper, int ident,
                                                uint64_t callback,
                                                void* data) {
    if (!is_queue(queue)) return;
    std::lock_guard<std::mutex> lk(mu_);
    queue_attach_ = QueueAttachment{looper, ident, callback, data};
}

void AndroidSurfaceManager::queue_detach_looper(uint64_t queue) {
    if (!is_queue(queue)) return;
    std::lock_guard<std::mutex> lk(mu_);
    queue_attach_ = QueueAttachment{};
}

int AndroidSurfaceManager::queue_get_event(uint64_t queue,
                                           uint64_t* out_event, bool managed) {
    if (!is_queue(queue)) return -9;   // -EBADF
    std::lock_guard<std::mutex> lk(mu_);
    while (!managed && !pending_.empty() &&
           (pending_.front().type == EVENT_TYPE_DEVICE || pending_.front().type == EVENT_TYPE_VISIBILITY ||
            pending_.front().type == EVENT_TYPE_THEME || pending_.front().type == EVENT_TYPE_CLIPBOARD))
        pending_.pop_front();
    if (pending_.empty()) return -11;  // -EWOULDBLOCK
    InputEvent ev = pending_.front();
    pending_.pop_front();
    uint64_t h = alloc_event_slot_(ev);
    if (h == 0) {
        // slots full: drop newest, keep live handles intact.
        // requeue at front so a later finishEvent can make room.
        pending_.push_front(ev);
        return -12;  // -ENOMEM
    }
    *out_event = h;
    return 0;
}

bool AndroidSurfaceManager::take_gamepad_connection(uint64_t* out_event) {
    pump_host_events(nullptr);
    std::lock_guard<std::mutex> lk(mu_);
    auto found = std::find_if(pending_.begin(), pending_.end(), [](const InputEvent& ev) {
        return ev.type == EVENT_TYPE_DEVICE && ev.action == 1;
    });
    if (found == pending_.end()) return false;
    const uint64_t handle = alloc_event_slot_(*found);
    if (!handle) return false;
    pending_.erase(found);
    *out_event = handle;
    return true;
}

int AndroidSurfaceManager::queue_pre_dispatch(uint64_t /*queue*/,
                                              uint64_t /*event*/) {
    return 0;  // no IME interception — everything goes to the app
}

void AndroidSurfaceManager::queue_finish_event(uint64_t queue,
                                               uint64_t event) {
    if (!is_queue(queue) || !is_event(event)) return;
    std::lock_guard<std::mutex> lk(mu_);
    size_t idx = static_cast<size_t>(event - kEventBase);
    if (idx < 32) slots_[idx].used = false;
}

uint64_t AndroidSurfaceManager::alloc_event_slot_(const InputEvent& ev) {
    for (size_t i = 0; i < 32; i++) {
        if (!slots_[i].used) {
            slots_[i].used = true;
            slots_[i].ev = ev;
            return kEventBase | i;
        }
    }
    // all slots busy (app never calls finishEvent): drop the new event
    // instead of overwriting a live handle. caller requeues + ENOMEM.
    return 0;
}

const AndroidSurfaceManager::InputEvent*
AndroidSurfaceManager::find_event(uint64_t handle) const {
    if (!is_event(handle)) return nullptr;
    size_t idx = static_cast<size_t>(handle - kEventBase);
    if (idx >= 32) return nullptr;
    return &slots_[idx].ev;
}

// Getter thunks: snapshot the event under the lock, then read fields.
#define ANDROID_EVENT_GETTER(name, expr, ret)                              \
    ret AndroidSurfaceManager::name(uint64_t h) {                          \
        std::lock_guard<std::mutex> lk(mu_);                               \
        const InputEvent* ev = find_event(h);                              \
        return ev ? static_cast<ret>(expr) : static_cast<ret>(0);          \
    }

ANDROID_EVENT_GETTER(event_type, ev->type, int32_t)
ANDROID_EVENT_GETTER(event_device_id, ev->device_id, int32_t)
ANDROID_EVENT_GETTER(event_source, ev->source, int32_t)
ANDROID_EVENT_GETTER(motion_action, ev->action, int32_t)
ANDROID_EVENT_GETTER(motion_pointer_count, ev->pointer_count, int32_t)
ANDROID_EVENT_GETTER(motion_down_time, ev->down_time_ns, int64_t)
ANDROID_EVENT_GETTER(motion_event_time, ev->event_time_ns, int64_t)
ANDROID_EVENT_GETTER(key_action, ev->type == IE_TYPE_KEY ? ev->action : -1,
                     int32_t)
ANDROID_EVENT_GETTER(key_code, ev->key_code, int32_t)
ANDROID_EVENT_GETTER(key_meta_state, ev->meta_state, int32_t)
ANDROID_EVENT_GETTER(key_repeat_count, ev->repeat_count, int32_t)
ANDROID_EVENT_GETTER(key_scan_code, ev->scan_code, int32_t)
ANDROID_EVENT_GETTER(key_flags, ev->flags, int32_t)
ANDROID_EVENT_GETTER(key_down_time, ev->down_time_ns, int64_t)
ANDROID_EVENT_GETTER(key_event_time, ev->event_time_ns, int64_t)
#undef ANDROID_EVENT_GETTER

uint32_t AndroidSurfaceManager::event_text(uint64_t h, uint32_t& kind, char* out) {
    std::lock_guard<std::mutex> lk(mu_);
    const InputEvent* ev = find_event(h);
    kind = 0;
    out[0] = '\0';
    if (!ev || ev->type != EVENT_TYPE_TEXT) return 0;
    kind = ev->text_kind;
    std::memcpy(out, ev->text, ev->text_length + 1);
    return ev->text_length;
}

bool AndroidSurfaceManager::event_axes(uint64_t h, float* out) {
    std::lock_guard<std::mutex> lk(mu_);
    const InputEvent* ev = find_event(h);
    if (!ev || ev->type != IE_TYPE_MOTION || !(ev->source & SRC_CLASS_JOYSTICK)) return false;
    std::memcpy(out, ev->axes, sizeof(ev->axes));
    return true;
}

int32_t AndroidSurfaceManager::event_device(uint64_t h, GamepadInfo& info, char* name) {
    std::lock_guard<std::mutex> lk(mu_);
    const InputEvent* ev = find_event(h);
    name[0] = '\0';
    if (!ev || ev->type != EVENT_TYPE_DEVICE) return -1;
    info = ev->gamepad;
    std::memcpy(name, ev->text, ev->text_length + 1);
    return static_cast<int32_t>(ev->text_length);
}

int AndroidSurfaceManager::set_fixed_window(int32_t width, int32_t height) {
    if (!window_open_) return -ENODEV;
    std::lock_guard<std::mutex> lock(surface_mu_);
    int error = window_backend_->set_fixed_size(width, height);
    if (error) return error;
    // The panel's pixel size is the app's display: its own size, or the Resolution setting's scaling of it.
    int32_t pixel_w = 0, pixel_h = 0;
    if (window_backend_->pixel_size(pixel_w, pixel_h) && pixel_w > 0 && pixel_h > 0) {
        width_ = natural_width_ = pixel_w;
        height_ = natural_height_ = pixel_h;
    }
    return 0;
}

int AndroidSurfaceManager::set_window_orientation(int32_t axis) {
    if (axis < 0 || axis > 2) return -EINVAL;
    if (!window_open_) return -ENODEV;
    std::lock_guard<std::mutex> lock(surface_mu_);
    int error = window_backend_->set_orientation(axis);
    if (error) return error;
    // The rotated window is not the old one swapped: a fixed-size app turns into its panel's other shape, fitted to
    // the desktop, so the backend reports the size it ended up with.
    int32_t pixel_w = 0, pixel_h = 0;
    if (axis && window_backend_->pixel_size(pixel_w, pixel_h) && pixel_w > 0 && pixel_h > 0) {
        width_ = natural_width_ = pixel_w;
        height_ = natural_height_ = pixel_h;
    } else if (axis && ((axis == 2) != (width_ > height_))) {
        std::swap(width_, height_);
        std::swap(natural_width_, natural_height_);
    }
    return 0;
}

int AndroidSurfaceManager::set_text_input(bool active, int32_t x, int32_t y, int32_t width,
                                          int32_t height) {
    if (!window_open_) return -ENODEV;
    text_input_active_.store(active, std::memory_order_relaxed);
    return window_backend_->set_text_input(active, x, y, width, height);
}

#define ANDROID_EVENT_GETTER_IDX(name, expr, ret)                          \
    ret AndroidSurfaceManager::name(uint64_t h, size_t idx) {              \
        std::lock_guard<std::mutex> lk(mu_);                               \
        const InputEvent* ev = find_event(h);                              \
        if (!ev || ev->pointer_count == 0) return static_cast<ret>(0);     \
        /* Bounds-check BEFORE the signed compare: a guest-passed huge    */\
        /* size_t truncates to a negative int32 and would read OOB.       */\
        if (idx >= 8 || static_cast<int32_t>(idx) >= ev->pointer_count)    \
            idx = 0;                                                       \
        const TouchPointer& p = ev->pointers[idx];                         \
        return static_cast<ret>(expr);                                     \
    }

ANDROID_EVENT_GETTER_IDX(motion_pointer_id, p.id, int32_t)
ANDROID_EVENT_GETTER_IDX(motion_x, p.x, float)
ANDROID_EVENT_GETTER_IDX(motion_y, p.y, float)
ANDROID_EVENT_GETTER_IDX(motion_pressure, p.pressure, float)
ANDROID_EVENT_GETTER_IDX(motion_size, p.size, float)
ANDROID_EVENT_GETTER_IDX(motion_touch_major, p.size * 48.0f, float)
ANDROID_EVENT_GETTER_IDX(motion_touch_minor, p.size * 36.0f, float)
#undef ANDROID_EVENT_GETTER_IDX

float AndroidSurfaceManager::motion_axis_value(uint64_t h, int axis,
                                               size_t idx) {
    float axes[BIFROST_GAMEPAD_AXIS_COUNT];
    if (event_axes(h, axes)) {
        // AMOTION_EVENT_AXIS_* ids of a gamepad's axes (android/input.h).
        switch (axis) {
        case 0: return axes[BIFROST_GAMEPAD_AXIS_X];
        case 1: return axes[BIFROST_GAMEPAD_AXIS_Y];
        case 11: return axes[BIFROST_GAMEPAD_AXIS_Z];
        case 14: return axes[BIFROST_GAMEPAD_AXIS_RZ];
        case 15: return axes[BIFROST_GAMEPAD_AXIS_HAT_X];
        case 16: return axes[BIFROST_GAMEPAD_AXIS_HAT_Y];
        // JoystickInputMapper::getCompatAxis: BRAKE and GAS mirror the triggers, and Unity reads only those.
        case 17: case 23: return axes[BIFROST_GAMEPAD_AXIS_LTRIGGER];
        case 18: case 22: return axes[BIFROST_GAMEPAD_AXIS_RTRIGGER];
        default: return 0;
        }
    }
    switch (axis) {
    case 0: return motion_x(h, idx);
    case 1: return motion_y(h, idx);
    case 2: return motion_pressure(h, idx);
    case 3: return motion_size(h, idx);
    case 4: return motion_touch_major(h, idx);
    case 5: return motion_touch_minor(h, idx);
    case 9: case 10: {  // AMOTION_EVENT_AXIS_VSCROLL, AXIS_HSCROLL
        std::lock_guard<std::mutex> lk(mu_);
        const InputEvent* ev = find_event(h);
        return !ev || ev->type != IE_TYPE_MOTION ? 0 : axis == 9 ? ev->scroll_y : ev->scroll_x;
    }
    default: return 0;
    }
}

// ═══════════════════════════════════════════════════════════════════
// v2: SDL event pump → Android input/lifecycle translation
// ═══════════════════════════════════════════════════════════════════

void AndroidSurfaceManager::inject_test_tap() {
    std::lock_guard<std::mutex> lk(mu_);
    if (tap_injected_) return;
    tap_injected_ = true;
    float cx = width_ * 0.5f, cy = height_ * 0.5f;
    const int64_t t_down = monotonic_ns();
    const int64_t t_up = t_down + 40000000;  // a 40 ms tap
    InputEvent down{}, up{};
    down.type = up.type = IE_TYPE_MOTION;
    down.source = up.source = SRC_TOUCHSCREEN;
    down.action = ACT_DOWN;
    up.action = ACT_UP;
    down.down_time_ns = down.event_time_ns = t_down;
    up.down_time_ns = t_down;
    up.event_time_ns = t_up;
    down.pointer_count = up.pointer_count = 1;
    down.pointers[0] = TouchPointer{cx, cy, 1.0f, 1.0f, 0};
    up.pointers[0] = down.pointers[0];
    pending_.push_back(down);
    pending_.push_back(up);
}

namespace {
std::atomic<int> g_back_key{0};
std::atomic<int> g_enter_key{0};
}

void set_android_back_key(int android_keycode) { g_back_key.store(android_keycode); }
void set_android_enter_key(int android_keycode) { g_enter_key.store(android_keycode); }

int android_enter_key_for_name(const std::string& name) {
    if (name == "enter") return 0;
    if (name == "dpad_center") return 23;  // AKEYCODE_DPAD_CENTER
    if (name == "button_a") return 96;     // AKEYCODE_BUTTON_A
    return -1;
}

int android_keycode_for_name(const std::string& name) {
    std::string key;
    for (char c : name) key += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (key == "none") return 0;
    // Android KeyEvent codes of the keys the window backends report.
    if (key.size() == 1 && key[0] >= 'a' && key[0] <= 'z') return 29 + (key[0] - 'a');
    if (key.size() == 1 && key[0] >= '0' && key[0] <= '9') return 7 + (key[0] - '0');
    if (key.size() >= 2 && key.size() <= 3 && key[0] == 'f') {
        int n = std::atoi(key.c_str() + 1);
        if (n >= 1 && n <= 12 && key == "f" + std::to_string(n)) return 131 + n - 1;
    }
    static const struct { const char* name; int code; } kKeys[] = {
        {"space", 62}, {"enter", 66}, {"backspace", 67}, {"escape", 111}, {"tab", 61},
        {"delete", 112}, {"left", 21}, {"right", 22}, {"up", 19}, {"down", 20},
        {"home", 122}, {"end", 123}, {"pageup", 92}, {"pagedown", 93}, {"insert", 124},
        {"lshift", 59}, {"rshift", 60}, {"lctrl", 129}, {"rctrl", 130}, {"lalt", 57},
        {"ralt", 58}, {"minus", 69}, {"equals", 70}, {"leftbracket", 71},
        {"rightbracket", 72}, {"backslash", 73}, {"semicolon", 74}, {"apostrophe", 75},
        {"comma", 55}, {"period", 56}, {"slash", 76}, {"grave", 68},
    };
    for (const auto& k : kKeys) if (key == k.name) return k.code;
    return -1;
}

void AndroidSurfaceManager::translate_window_event_(const AndroidWindowEvent& e) {
    if (e.type == BIFROST_WINDOW_CLOSE) {
        // Now: some games end their own process while they close.
        arm64emu::window_stats::end_benchmark(window_backend_.get());
        request_quit();
        return;
    }
    if (e.type == BIFROST_WINDOW_RESIZE) {
        if (int error = handle_host_resize(e.width, e.height))
            std::fprintf(stderr, "[android] window backend %s resize failed (%d)\n",
                         window_backend_->name(), error);
        return;
    }
    if (e.type == BIFROST_WINDOW_SCROLL) {
        InputEvent scroll{};
        scroll.type = IE_TYPE_MOTION;
        scroll.source = SRC_MOUSE;
        scroll.action = ACT_SCROLL;
        scroll.down_time_ns = scroll.event_time_ns = e.time_ms * 1000000;
        scroll.pointer_count = 1;
        scroll.pointers[0] = TouchPointer{e.x, e.y, 0.0f, 1.0f, 0};
        scroll.scroll_x = e.scroll_x;
        scroll.scroll_y = e.scroll_y;
        std::lock_guard<std::mutex> lk(mu_);
        if (pending_.size() >= 256) pending_.pop_front();
        pending_.push_back(scroll);
        return;
    }
    InputEvent ev{};
    if (e.type == BIFROST_WINDOW_VISIBILITY || e.type == BIFROST_WINDOW_THEME) {
        ev.type = e.type == BIFROST_WINDOW_THEME ? EVENT_TYPE_THEME : EVENT_TYPE_VISIBILITY;
        ev.action = e.action;
        ev.down_time_ns = ev.event_time_ns = e.time_ms * 1000000;
        std::lock_guard<std::mutex> lk(mu_);
        if (pending_.size() >= 256) pending_.pop_front();
        pending_.push_back(ev);
        return;
    }
    if (e.type == BIFROST_WINDOW_KEY) {
        ev.type = IE_TYPE_KEY;
        ev.source = SRC_KEYBOARD;
        ev.action = e.action;
        // The configured back key is delivered as KEYCODE_BACK instead.
        const int back = g_back_key.load(std::memory_order_relaxed);
        ev.key_code = back != 0 && e.key_code == back ? 4 : e.key_code;
        // Enter drives a game's own cursor when configured. A text field keeps it, and the
        // release follows the press even if the field gained or lost focus in between.
        if (e.key_code == 66 && ev.key_code == 66) {
            const int enter = g_enter_key.load(std::memory_order_relaxed);
            if (e.action == 0 && !e.repeat_count)
                enter_sent_ = text_input_active_.load(std::memory_order_relaxed) ? 66 : enter ? enter : 66;
            ev.key_code = enter_sent_ ? enter_sent_ : 66;
            if (ev.key_code == 96) ev.source = SRC_GAMEPAD;
            if (e.action == 1) enter_sent_ = 0;
        }
        ev.scan_code = e.scan_code;
        ev.meta_state = e.meta_state;
        ev.repeat_count = e.repeat_count;
    } else if (e.type == BIFROST_WINDOW_POINTER) {
        ev.type = IE_TYPE_MOTION;
        ev.source = SRC_TOUCHSCREEN;
    } else if (e.type == BIFROST_WINDOW_GAMEPAD) {
        AndroidWindowGamepad pad{};
        if (window_backend_->poll_gamepad(pad) != 1) return;
        std::lock_guard<std::mutex> lk(mu_);
        ev.down_time_ns = ev.event_time_ns = e.time_ms * 1000000;
        if (!translate_gamepad_(pad, ev)) return;
        // Axis changes batch like Android's moves: a still undelivered motion of the same pad takes the new state,
        // so a stick never crowds buttons out of the queue.
        if (ev.type == IE_TYPE_MOTION && !pending_.empty() && pending_.back().type == IE_TYPE_MOTION &&
            pending_.back().source == SRC_JOYSTICK && pending_.back().device_id == ev.device_id) {
            pending_.back() = ev;
            return;
        }
        if (pending_.size() >= 256) pending_.pop_front();
        pending_.push_back(ev);
        return;
    } else if (e.type == BIFROST_WINDOW_TEXT) {
        AndroidWindowText text{};
        if (window_backend_->poll_text(text) != 1) return;
        ev.type = EVENT_TYPE_TEXT;
        ev.source = SRC_KEYBOARD;
        ev.text_kind = text.kind;
        ev.text_length = text.length;
        std::memcpy(ev.text, text.utf8, text.length);
    } else { return; }
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t time_ns = e.time_ms * 1000000;
    if (e.type == BIFROST_WINDOW_POINTER) {
        if (!translate_touch_(e, time_ns, ev)) return;
    } else {
        ev.down_time_ns = time_ns;
    }
    ev.event_time_ns = time_ns;
    // Pointer moves batch as InputConsumer batches them (findBatch, canAddSample): a still undelivered MOVE or
    // HOVER_MOVE of the same device, source and pointers takes the next one's state. A fast mouse then adds one event
    // per poll rather than one per sample, so it neither crowds a down or up out of the queue nor backs up a window's
    // input channel (InputEventSender's WOULD_BLOCK) while the app draws slowly.
    if (e.type == BIFROST_WINDOW_POINTER && (ev.action == ACT_MOVE || ev.action == ACT_HOVER_MOVE) && !pending_.empty()) {
        const InputEvent& queued = pending_.back();
        bool same = queued.type == IE_TYPE_MOTION && queued.action == ev.action && queued.source == ev.source &&
                    queued.device_id == ev.device_id && queued.pointer_count == ev.pointer_count;
        for (int32_t i = 0; same && i < ev.pointer_count; ++i) same = queued.pointers[i].id == ev.pointers[i].id;
        if (same) {
            pending_.back() = ev;
            return;
        }
    }
    if (pending_.size() >= 256) pending_.pop_front();
    pending_.push_back(ev);
}

// Android 15's key layouts (data/keyboards/*.kl, android-15.0.0_r1) give Sony's, Nintendo's, Valve's and unknown pads the keys
// BUTTON_L2 and BUTTON_R2, which the pad presses as its triggers move; every Microsoft pad's triggers are axes only.
static bool has_trigger_keys(uint32_t vendor) { return (vendor & 0xffff) != 0x045e; }

// The key goes ahead of the motion that carries the axis, as InputReader handles a key before the sync that ends the report.
void AndroidSurfaceManager::queue_trigger_keys_(Gamepad& pad, const float* axes, int64_t time_ns) {
    if (!pad.trigger_keys) return;
    constexpr float kDown = 0.25f, kUp = 0.125f;  // apart, so a trigger held near one of them does not chatter
    static constexpr struct { int axis, key; } kTriggers[] = {{BIFROST_GAMEPAD_AXIS_LTRIGGER, 104},   // KEYCODE_BUTTON_L2
                                                              {BIFROST_GAMEPAD_AXIS_RTRIGGER, 105}};  // KEYCODE_BUTTON_R2
    for (int i = 0; i < 2; ++i) {
        const float value = axes[kTriggers[i].axis];
        const bool down = value >= (pad.trigger_down[i] ? kUp : kDown);
        if (down == pad.trigger_down[i]) continue;
        pad.trigger_down[i] = down;
        InputEvent key{};
        key.type = IE_TYPE_KEY;
        key.source = SRC_GAMEPAD_KEYS;
        key.device_id = pad.device_id;
        key.action = down ? ACT_DOWN : ACT_UP;
        key.key_code = kTriggers[i].key;
        key.down_time_ns = key.event_time_ns = time_ns;
        if (pending_.size() >= 256) pending_.pop_front();
        pending_.push_back(key);
    }
}

int AndroidSurfaceManager::rumble_gamepad(int32_t device_id, uint8_t strong, uint8_t weak, uint32_t duration_ms) {
    if ((strong || weak) && !duration_ms) return -EINVAL;
    uint32_t key = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const Gamepad& pad : gamepads_)
            if (pad.device_id == device_id) key = pad.key;
    }
    return key ? window_backend_->rumble_gamepad(key, strong, weak, duration_ms) : -ENODEV;
}

bool AndroidSurfaceManager::translate_gamepad_(const AndroidWindowGamepad& pad, InputEvent& ev) {
    auto it = std::find_if(gamepads_.begin(), gamepads_.end(),
                           [&](const Gamepad& g) { return g.key == pad.device; });
    if (pad.kind == BIFROST_GAMEPAD_ADDED) {
        if (it != gamepads_.end()) return false;
        Gamepad added;
        added.key = pad.device;
        added.device_id = next_gamepad_id_++;
        added.controller = 1;
        while (std::any_of(gamepads_.begin(), gamepads_.end(),
                           [&](const Gamepad& g) { return g.controller == added.controller; }))
            ++added.controller;
        added.trigger_keys = has_trigger_keys(pad.vendor);
        gamepads_.push_back(added);
        ev.type = EVENT_TYPE_DEVICE;
        ev.action = 1;
        ev.device_id = added.device_id;
        ev.gamepad = {static_cast<int32_t>(pad.vendor & 0xffff), static_cast<int32_t>(pad.product & 0xffff), added.controller,
                      added.trigger_keys, window_backend_->rumble_gamepad(pad.device, 0, 0, 0) == 0};
        ev.text_length = static_cast<uint32_t>(strnlen(pad.name, sizeof(pad.name) - 1));
        std::memcpy(ev.text, pad.name, ev.text_length);
        return true;
    }
    if (it == gamepads_.end()) return false;
    ev.device_id = it->device_id;
    if (pad.kind == BIFROST_GAMEPAD_REMOVED) {
        gamepads_.erase(it);
        ev.type = EVENT_TYPE_DEVICE;
        ev.action = 0;
        return true;
    }
    if (pad.kind == BIFROST_GAMEPAD_BUTTON) {
        ev.type = IE_TYPE_KEY;
        ev.source = SRC_GAMEPAD_KEYS;
        ev.action = pad.action;
        ev.key_code = pad.key_code;
        return true;
    }
    if (pad.kind != BIFROST_GAMEPAD_AXES) return false;
    queue_trigger_keys_(*it, pad.axes, ev.event_time_ns);
    std::copy(std::begin(pad.axes), std::end(pad.axes), it->axes);
    // JoystickInputMapper: one pointer whose coordinates are the axes, X and Y at its position.
    ev.type = IE_TYPE_MOTION;
    ev.source = SRC_JOYSTICK;
    ev.action = ACT_MOVE;
    ev.pointer_count = 1;
    ev.pointers[0] = TouchPointer{pad.axes[BIFROST_GAMEPAD_AXIS_X], pad.axes[BIFROST_GAMEPAD_AXIS_Y], 0.0f, 0.0f, 0};
    std::copy(std::begin(pad.axes), std::end(pad.axes), ev.axes);
    return true;
}

bool AndroidSurfaceManager::translate_touch_(const AndroidWindowEvent& e, int64_t time_ns,
                                             InputEvent& ev) {
    const TouchPointer moved{e.x, e.y, e.pressure, 1.0f, 0};
    if (e.action == ACT_HOVER_MOVE) {
        // A touchscreen does not hover while a finger is on it.
        if (!touches_.empty()) return false;
        ev.action = e.action;
        ev.pointer_count = 1;
        ev.pointers[0] = moved;
        ev.down_time_ns = time_ns;
        return true;
    }
    auto it = std::find_if(touches_.begin(), touches_.end(),
                           [&](const ActiveTouch& t) { return t.key == e.pointer_id; });
    int32_t action = ACT_MOVE;
    if (it == touches_.end()) {
        // A move or up for a pointer that never went down here is dropped.
        if (e.action != ACT_DOWN || touches_.size() == std::size(ev.pointers)) return false;
        // InputReader gives a new pointer the lowest free id; pointers stay
        // in ascending id order, which defines their action index.
        int32_t id = 0;
        while (std::any_of(touches_.begin(), touches_.end(),
                           [&](const ActiveTouch& t) { return t.pointer.id == id; }))
            ++id;
        if (touches_.empty()) pointer_down_time_ns_ = time_ns;
        it = std::find_if(touches_.begin(), touches_.end(),
                          [&](const ActiveTouch& t) { return t.pointer.id > id; });
        it = touches_.insert(it, ActiveTouch{e.pointer_id, moved});
        it->pointer.id = id;
        action = touches_.size() == 1 ? ACT_DOWN : ACT_POINTER_DOWN;
    } else {
        it->pointer = TouchPointer{e.x, e.y, e.pressure, 1.0f, it->pointer.id};
        if (e.action == ACT_UP) action = touches_.size() == 1 ? ACT_UP : ACT_POINTER_UP;
    }
    const int32_t index = static_cast<int32_t>(it - touches_.begin());
    if (action == ACT_POINTER_DOWN || action == ACT_POINTER_UP)
        action |= index << ACT_POINTER_INDEX_SHIFT;
    ev.action = action;
    ev.pointer_count = static_cast<int32_t>(touches_.size());
    for (size_t i = 0; i < touches_.size(); ++i) ev.pointers[i] = touches_[i].pointer;
    ev.down_time_ns = pointer_down_time_ns_;
    // The up event still carries the pointer that leaves.
    if (e.action == ACT_UP) touches_.erase(it);
    return true;
}

int AndroidSurfaceManager::take_clipboard(std::string& text) {
    if (!clipboard_shared_.load()) return -EPERM;
    std::lock_guard<std::mutex> lk(mu_);
    if (!clipboard_has_incoming_) return 0;
    clipboard_has_incoming_ = false;
    text = std::move(clipboard_incoming_);
    return 1;
}

int AndroidSurfaceManager::share_clipboard(std::string text) {
    if (!clipboard_shared_.load()) return -EPERM;
    if (text.size() > BIFROST_WINDOW_CLIPBOARD_MAX || text.find('\0') != std::string::npos) return -EINVAL;
    std::lock_guard<std::mutex> lk(mu_);
    // The app's copy is newer than desktop text it has not taken yet.
    if (!text.empty()) clipboard_has_incoming_ = false;
    clipboard_outgoing_ = std::move(text);
    clipboard_outgoing_image_ = false;
    clipboard_has_outgoing_ = true;
    return 0;
}

// A PNG that is all there: its signature and its last chunk. SDL ends a transfer that its owner is slow to write without
// an error, and half a picture must not pass for one.
static bool whole_png(const std::string& data) {
    static constexpr char kSignature[] = "\x89PNG\r\n\x1a\n", kEnd[] = "\0\0\0\0IEND\xae\x42\x60\x82";
    const std::string end(kEnd, sizeof(kEnd) - 1);
    return data.size() <= BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX && data.compare(0, sizeof(kSignature) - 1, kSignature) == 0 &&
           data.find(end, data.size() - std::min<size_t>(data.size(), 256)) != std::string::npos;
}

int AndroidSurfaceManager::share_clipboard_image(std::string png) {
    if (!clipboard_shared_.load()) return -EPERM;
    if (!whole_png(png)) return -EINVAL;
    std::lock_guard<std::mutex> lk(mu_);
    clipboard_has_incoming_ = false;
    clipboard_outgoing_ = std::move(png);
    clipboard_outgoing_image_ = clipboard_has_outgoing_ = true;
    return 0;
}

int AndroidSurfaceManager::read_clipboard_image_now_(std::string& png) {
    if (!window_open_) return -ENODEV;
    const int result = window_backend_->read_clipboard_image(png);
    if (result) return result;
    if (whole_png(png)) return 0;
    std::fprintf(stderr, "[android] the desktop clipboard's picture is incomplete or over 64 MiB (%zu bytes)\n", png.size());
    png.clear();
    return -EIO;
}

int AndroidSurfaceManager::read_clipboard_image(std::string& png) {
    if (!clipboard_shared_.load()) return -EPERM;
    if (window_thread_.load() == std::this_thread::get_id()) return read_clipboard_image_now_(png);
    auto read = std::make_shared<ClipboardRead>();
    std::unique_lock<std::mutex> lk(mu_);
    clipboard_reads_.push_back(read);
    if (!clipboard_read_done_.wait_for(lk, std::chrono::seconds(10), [&] { return read->done; })) {
        clipboard_reads_.erase(std::remove(clipboard_reads_.begin(), clipboard_reads_.end(), read), clipboard_reads_.end());
        return -ETIMEDOUT;
    }
    png = std::move(read->png);
    return read->result;
}

void AndroidSurfaceManager::pump_clipboard_() {
    if (!window_open_ || !clipboard_shared_.load()) return;
    std::string desktop;
    const int changed = window_backend_->poll_clipboard(desktop);
    if (changed == -ENOTSUP) { clipboard_shared_.store(false); return; }
    const bool image = changed == 0 && window_backend_->clipboard_image_offered();
    std::string outgoing;
    bool write = false, outgoing_image = false;
    std::vector<std::shared_ptr<ClipboardRead>> reads;
    {
        std::lock_guard<std::mutex> lk(mu_);
        // A window offered the same text again (every time it gains focus) keeps the app's newer clip.
        if (image || (changed == 1 && desktop != clipboard_desktop_)) {
            clipboard_desktop_ = desktop;  // none beside a picture
            clipboard_from_app_ = false;
            if (!clipboard_has_outgoing_ || clipboard_outgoing_.empty()) {
                clipboard_incoming_ = std::move(desktop);
                clipboard_has_incoming_ = !image;
                InputEvent ev{};
                ev.type = EVENT_TYPE_CLIPBOARD;
                ev.action = image ? 1 : 0;
                ev.down_time_ns = ev.event_time_ns = monotonic_ns();
                if (pending_.size() >= 256) pending_.pop_front();
                pending_.push_back(ev);
            }
        }
        if (clipboard_has_outgoing_) {
            clipboard_has_outgoing_ = false;
            write = !clipboard_outgoing_.empty() || clipboard_from_app_;
            outgoing = std::move(clipboard_outgoing_);
            outgoing_image = clipboard_outgoing_image_;
        }
        reads.swap(clipboard_reads_);
    }
    // A copy the window cannot place (no focus) is dropped, so it never replaces something copied later.
    if (write && outgoing_image) {
        if (window_backend_->set_clipboard_image(std::move(outgoing)) == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            clipboard_from_app_ = true;
            clipboard_desktop_.clear();
        }
    } else if (write && window_backend_->set_clipboard(outgoing) == 0) {
        std::lock_guard<std::mutex> lk(mu_);
        clipboard_from_app_ = !outgoing.empty();
        clipboard_desktop_ = std::move(outgoing);
    }
    for (const auto& read : reads) {
        std::string png;
        const int result = read_clipboard_image_now_(png);
        {
            std::lock_guard<std::mutex> lk(mu_);
            read->png = std::move(png);
            read->result = result;
            read->done = true;
        }
        clipboard_read_done_.notify_all();
    }
}

void AndroidSurfaceManager::pump_host_events(CPU* cpu) {
    window_thread_.store(std::this_thread::get_id());
    arm64emu::window_stats::WindowInfo info;
    if (window_open_ && window_backend_->window_info(info)) {
        if (const auto key = window_backend_->take_benchmark_key())
            arm64emu::window_stats::toggle_benchmark(window_backend_.get(), key == AndroidWindowBackend::kProfileKey);
        if (window_backend_->take_overlay_key()) arm64emu::window_stats::toggle_overlay(window_backend_.get());
        auto title = arm64emu::window_stats::update_native(window_backend_.get(), info);
        if (!title.empty()) window_backend_->set_title(title.c_str());
        // The in-window stats panel is a reserved popup layer (guest popup ids count up from 1): translucent,
        // above every surface, and never a host input target.
        arm64emu::window_stats::OverlayImage overlay;
        if (!stats_overlay_unsupported_ && arm64emu::window_stats::overlay_native(window_backend_.get(), overlay)) {
            constexpr uint32_t kStatsOverlayPopup = 0xFFFF0001u;
            const int32_t margin = std::max(4, overlay.h / 24);
            int result = 0;
            if (overlay.w) result = show_popup(kStatsOverlayPopup, margin, margin, overlay.w, overlay.h, overlay.argb.data());
            else remove_popup(kStatsOverlayPopup);
            if (result == -ENOTSUP) {
                stats_overlay_unsupported_ = true;
                std::fprintf(stderr, "[window-stats] this window backend cannot draw the in-window overlay\n");
            }
        }
    }
    // Bound plugin work per pump, including a plugin that never reports empty.
    for (unsigned i = 0; i < 256; ++i) {
        AndroidWindowEvent event{};
        int result = window_backend_->poll(event);
        if (result <= 0) {
            if (result < 0) std::fprintf(stderr, "[android] window event poll failed (%d)\n", result);
            break;
        }
        translate_window_event_(event);
    }
    pump_clipboard_();
    if (!cpu || !mem_ || !activity_addr_ || surface_handle_ == 0) return;
    if (last_pump_w_ < 0) { last_pump_w_ = width_; last_pump_h_ = height_; return; }
    if (width_ != last_pump_w_ || height_ != last_pump_h_) {
        last_pump_w_ = width_;
        last_pump_h_ = height_;
        int32_t rect[4] = {0, 0, width_, height_};
        mem_->write(rect_addr_, rect, sizeof(rect));
        int64_t win = static_cast<int64_t>(surface_handle_);
        int64_t rct = static_cast<int64_t>(rect_addr_);
        const int64_t wa[] = {win};
        const int64_t ra[] = {win, rct};
        fire_activity_cb(*cpu, CB_ON_NATIVE_WINDOW_RESIZED, wa, 1);
        fire_activity_cb(*cpu, CB_ON_CONTENT_RECT_CHANGED, ra, 2);
    }
}

}  // namespace frost

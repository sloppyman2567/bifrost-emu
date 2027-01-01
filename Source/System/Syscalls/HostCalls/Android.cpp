// Android.cpp — Bifrost-private host call 0x100E used by the Android
// native/managed launchers (Guest/Android/Launchers/ and Managed/): host
// event pumping, the owned window, input events, audio output state,
// SurfaceView composition and window identity. Operation in x0.
//
// Only available when the emulator runs the Android runtime.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Audio/Audio.hpp"
#include "System/Android/Surface/Surface.hpp"
#include "System/Android/Surface/Yuv420.hpp"
#include "System/Android/Window/BufferTransform.hpp"
#include "System/Android/Window/PixelBox.hpp"
#include "Bifrost/AndroidVulkanFrame.h"
#include "System/Graphics/Thunks/DisplayThunk.hpp"
#include "System/Graphics/Thunks/GraphicThunk/SurfaceReadback.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
namespace arm64emu {
using frost::TurnedRegion;
// The largest picture one present takes (FrameworkSurfaces.presentable): an 8K window, or a wall of screens as wide as 16384.
static bool presentable(int64_t width, int64_t height) {
    return width > 0 && height > 0 && width <= 16384 && height <= 16384 && width * height <= 64 * 1024 * 1024;
}
// Return a one-based visible pixel index, or zero if transparent. Count all
// visible pixels in the high word only for the first-show diagnostic. After
// a blank frame only the damaged rectangle can have become visible.
static int64_t popup_visibility(const uint32_t *rows, int w, int h, int stride, frost::PixelBox dirty,
                                int64_t previous, bool count) {
    if (!count && previous > 0 && previous <= w * h) {
        const int at = previous - 1;
        if (rows[(at / w) * stride + at % w] >> 24) return previous;
    }
    if (previous) dirty = frost::PixelBox::of(0, 0, w, h);
    int64_t first = 0, total = 0;
    for (int y = dirty.y0; y < dirty.y1; ++y) {
        for (int x = dirty.x0; x < dirty.x1; ++x) {
            if (!(rows[y * stride + x] >> 24)) continue;
            if (!first) first = y * w + x + 1;
            if (!count) return first;
            ++total;
        }
    }
    return (total << 32) | first;
}

// Until a frame's display-clock boundary (CLOCK_MONOTONIC ns); 0 is now.
static void sleep_until(int64_t due) {
    if (!due) return;
    const timespec at{static_cast<time_t>(due / 1000000000LL), static_cast<long>(due % 1000000000LL)};
    while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr) == EINTR) {}
}

int64_t syscall_android_launcher(Emulator& emu, CPU& cpu, uint64_t num) {
    switch (num) {
        case 0x100E: { // Native APK launcher event/input-queue adapter.
            if (!emu.android_runtime()) { ret_host(-EPERM); return 0; }
            auto& manager = frost::AndroidSurfaceManager::instance();
            if (cpu.regs[0] == 0) {
                manager.pump_host_events(&cpu);
                cpu.regs[0] = manager.quit_requested();
            } else if (cpu.regs[0] == 1) cpu.regs[0] = manager.input_queue_handle();
            else if (cpu.regs[0] == 2) { // Managed Activity: open the owned window.
                int32_t width = static_cast<int32_t>(cpu.regs[1]);
                int32_t height = static_cast<int32_t>(cpu.regs[2]);
                int result = manager.set_buffers_geometry(width, height, 1);
                if (!result && !manager.open_host_window()) result = -ENODEV;
                if (!result) manager.looper_prepare(cpu.tid, 1);
                ret_host(result);
            } else if (cpu.regs[0] == 3 || cpu.regs[0] == 33) {
                // Private managed-window ABI: 55 64-bit words, up to eight
                // touch pointers. Floats occupy the low 32 bits; no host
                // pointers cross this boundary. 33, before app code runs, takes
                // only the gamepads already connected, one record per call.
                const bool startup = cpu.regs[0] == 33;
                uint64_t data[55]{};
                const uint64_t address = cpu.regs[1];
                try { emu.mem().check_access(address, sizeof(data), Memory::GUEST_PROT_WRITE); }
                catch (const EmuError&) { ret_host(-EFAULT); return 0; }
                if (!startup) {
                    manager.pump_host_events(nullptr);
                    // Java's MessageQueue owns a different platform Looper.
                    // Dispatch callbacks registered through the app's adapter on
                    // this same UI thread, without blocking its Handler.
                    manager.looper_poll(cpu, 0, nullptr, nullptr, nullptr, false);
                }
                data[1] = manager.quit_requested();
                data[2] = manager.width(); data[3] = manager.height();
                uint64_t event = 0;
                if (startup ? manager.take_gamepad_connection(&event)
                            : !manager.queue_get_event(manager.input_queue_handle(), &event, true)) {
                    data[0] = manager.event_type(event);
                    data[5] = manager.event_source(event);
                    data[6] = manager.event_device_id(event);
                    if (data[0] == static_cast<uint64_t>(frost::AndroidSurfaceManager::EVENT_TYPE_TEXT)) {
                        // Text input: kind in word 4, the time in 11 and 12, the
                        // UTF-8 length in 13 and the bytes packed from word 14
                        // (at most 255 bytes, so up to word 45).
                        char text[BIFROST_WINDOW_TEXT_MAX + 1];
                        uint32_t kind;
                        const uint32_t length = manager.event_text(event, kind, text);
                        data[4] = kind;
                        data[11] = manager.key_down_time(event);
                        data[12] = manager.key_event_time(event);
                        data[13] = length;
                        std::memcpy(&data[14], text, length);
                    } else if (data[0] == static_cast<uint64_t>(frost::AndroidSurfaceManager::EVENT_TYPE_VISIBILITY) ||
                               data[0] == static_cast<uint64_t>(frost::AndroidSurfaceManager::EVENT_TYPE_THEME) ||
                               data[0] == static_cast<uint64_t>(frost::AndroidSurfaceManager::EVENT_TYPE_CLIPBOARD)) {
                        // The window's visibility (word 4 = 1 visible, 0 not), the desktop's colour scheme (1 dark,
                        // 0 light) or the desktop clipboard's new text (0, op 31 takes it) or picture (1, op 37 reads it); word 12 the host's time
                        // (CLOCK_MONOTONIC ns).
                        data[4] = manager.motion_action(event);
                        data[12] = manager.motion_event_time(event);
                    } else if (data[0] == static_cast<uint64_t>(frost::AndroidSurfaceManager::EVENT_TYPE_DEVICE)) {
                        // A gamepad connected (word 4 = 1) or removed (0), its device id in
                        // word 6: USB vendor and product in 7 and 8, controller number in 9, in 10 whether its
                        // triggers are keys too (bit 0) and whether it can vibrate (bit 1), the time in 11 and 12, the
                        // name's length in 13 and bytes from 14.
                        char name[BIFROST_WINDOW_TEXT_MAX + 1];
                        frost::AndroidSurfaceManager::GamepadInfo pad;
                        const int32_t length = manager.event_device(event, pad, name);
                        data[4] = manager.motion_action(event);
                        data[7] = pad.vendor; data[8] = pad.product; data[9] = pad.controller;
                        data[10] = (pad.trigger_keys ? 1 : 0) | (pad.rumbles ? 2 : 0);
                        data[11] = manager.motion_down_time(event);
                        data[12] = manager.motion_event_time(event);
                        data[13] = std::max(length, 0);
                        if (length > 0) std::memcpy(&data[14], name, length);
                    } else if (data[0] == 1) {
                        data[4] = manager.key_action(event);
                        data[7] = manager.key_meta_state(event);
                        data[8] = manager.key_code(event);
                        data[9] = manager.key_scan_code(event);
                        data[10] = manager.key_repeat_count(event);
                        data[11] = manager.key_down_time(event);
                        data[12] = manager.key_event_time(event);
                        data[19] = manager.key_flags(event);
                    } else {
                        data[4] = manager.motion_action(event);
                        data[11] = manager.motion_down_time(event);
                        data[12] = manager.motion_event_time(event);
                        const size_t count = std::min<size_t>(manager.motion_pointer_count(event), 8);
                        data[13] = count;
                        // Pointer 0 uses words 14..18 and pointer i > 0 words
                        // 15 + 5i..19 + 5i: x, y, pressure, size, id.
                        for (size_t p = 0; p < count; ++p) {
                            const size_t base = p == 0 ? 14 : 15 + 5 * p;
                            const float values[] = {manager.motion_x(event, p), manager.motion_y(event, p),
                                manager.motion_pressure(event, p), manager.motion_size(event, p)};
                            for (unsigned i = 0; i < 4; ++i) {
                                uint32_t bits; std::memcpy(&bits, &values[i], sizeof(bits));
                                data[base + i] = bits;
                            }
                            data[base + 4] = manager.motion_pointer_id(event, p);
                        }
                        // A joystick motion has one pointer; its axes follow in words
                        // 20..27 (BIFROST_GAMEPAD_AXIS_* order).
                        float axes[BIFROST_GAMEPAD_AXIS_COUNT];
                        if (manager.event_axes(event, axes))
                            for (unsigned i = 0; i < BIFROST_GAMEPAD_AXIS_COUNT; ++i) {
                                uint32_t bits; std::memcpy(&bits, &axes[i], sizeof(bits));
                                data[20 + i] = bits;
                            }
                        // A mouse wheel's step: across in word 28, along in 29 (AXIS_HSCROLL, AXIS_VSCROLL).
                        const float scroll[] = {manager.motion_axis_value(event, 10, 0), manager.motion_axis_value(event, 9, 0)};
                        if (data[4] == 8 && count == 1)
                            for (unsigned i = 0; i < 2; ++i) {
                                uint32_t bits; std::memcpy(&bits, &scroll[i], sizeof(bits));
                                data[28 + i] = bits;
                            }
                    }
                    manager.queue_finish_event(manager.input_queue_handle(), event);
                }
                emu.mem().write(address, data, sizeof(data));
                ret_host(0);
            }
            else if (cpu.regs[0] == 4) { // Managed audio: primary output and PCM count.
                uint32_t rate, frames;
                emu.audio().output_config(rate, frames);
                uint64_t data[] = {rate, frames, emu.audio().bytes_pushed()};
                try { emu.mem().write(cpu.regs[1], data, sizeof(data)); ret_host(0); }
                catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 5) { // Managed SurfaceView composition policy.
                if (cpu.regs[2] > 1) ret_host(-EINVAL);
                else ret_host(manager.set_surface_opaque(manager.surface_handle(cpu.regs[1]), cpu.regs[2] != 0));
            }
            else if (cpu.regs[0] == 6) { // UI thread: UTF-8 title and RGBA icon.
                try {
                    uint64_t record[4]; // title, pixels, width, height
                    emu.mem().read(cpu.regs[1], record, sizeof(record));
                    if (record[2] > 256 || record[3] > 256 ||
                        (record[1] && (!record[2] || !record[3]))) {
                        ret_host(-EINVAL); return 0;
                    }
                    std::string title;
                    if (record[0]) {
                        for (size_t i = 0; i < 1024; ++i) {
                            char c = emu.mem().load<uint8_t>(record[0] + i);
                            if (!c) break;
                            title.push_back(c);
                        }
                        if (title.size() == 1024) { ret_host(-EINVAL); return 0; }
                    }
                    std::vector<uint8_t> pixels(record[1] ? record[2] * record[3] * 4 : 0);
                    if (!pixels.empty()) emu.mem().read(record[1], pixels.data(), pixels.size());
                    ret_host(manager.set_window_identity(title, pixels.empty() ? nullptr : pixels.data(),
                                                         record[2], record[3]));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 7) { // Native-only launcher: acquire its owned window.
                ret_host(manager.open_native_app_window() ? manager.from_surface() : 0);
            }
            else if (cpu.regs[0] == 8) { // Managed audio: started host output streams.
                ret_host(static_cast<int64_t>(emu.audio().active_streams()));
            }
            else if (cpu.regs[0] == 9 || cpu.regs[0] == 34) {
                // 9: packed straight ARGB (dim layers and old launchers). 34: a locked
                // premultiplied RGBA Image plane, with a row stride in pixels.
                const bool image = cpu.regs[0] == 34;
                try {
                    int64_t record[7]{}, changed[6]{};
                    emu.mem().read(cpu.regs[1], record, (image ? 7 : 6) * sizeof(int64_t));
                    const int64_t w = record[3], h = record[4], stride = image ? record[6] : w;
                    if (record[0] < 0 || record[0] > UINT32_MAX || w <= 0 || h <= 0 || w > 8192 || h > 8192 ||
                        record[1] < -65536 || record[1] > 65536 || record[2] < -65536 || record[2] > 65536 ||
                        stride < w || stride > 16384 || (image && (!cpu.regs[2] || (record[5] & 3)))) {
                        ret_host(-EINVAL); return 0;
                    }
                    if (cpu.regs[2]) emu.mem().read(cpu.regs[2], changed, (image ? 6 : 4) * sizeof(int64_t));
                    // Image.Plane need not include padding after its last row.
                    const size_t bytes = ((h - 1) * stride + w) * 4;
                    const auto *rows = reinterpret_cast<const uint32_t *>(emu.mem().guest_to_host_ptr(
                            static_cast<uint64_t>(record[5]), Memory::GUEST_PROT_READ, bytes));
                    if (!rows) { ret_host(-EFAULT); return 0; }
                    const uint32_t id = record[0];
                    const int32_t x = record[1], y = record[2];
                    if (!cpu.regs[2]) { ret_host(manager.show_popup(id, x, y, w, h, rows)); return 0; }
                    const auto box = frost::PixelBox::of(changed[0], changed[1], changed[2], changed[3]).clipped(w, h);
                    int64_t visible = 0;
                    if (image) {
                        visible = popup_visibility(rows, w, h, stride, box, changed[4], changed[5] != 0);
                        if (!visible) { ret_host(0); return 0; }
                    }
                    const int result = manager.update_popup(id, x, y, w, h, rows, box.x0, box.y0,
                                                            box.width(), box.height(), image ? stride : 0);
                    ret_host(result ? result : visible);
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 10) { // Framework popup window removed.
                if (cpu.regs[1] > UINT32_MAX) ret_host(-EINVAL);
                else { manager.remove_popup(static_cast<uint32_t>(cpu.regs[1])); ret_host(0); }
            }
            else if (cpu.regs[0] == 11) { // Managed display: pixel width, height, density dpi.
                if (!manager.ready()) { ret_host(-ENODEV); return 0; }
                const uint64_t data[3] = {static_cast<uint64_t>(manager.width()),
                                          static_cast<uint64_t>(manager.height()),
                                          static_cast<uint64_t>(manager.density_dpi())};
                try { emu.mem().check_access(cpu.regs[1], sizeof(data), Memory::GUEST_PROT_WRITE); }
                catch (const EmuError&) { ret_host(-EFAULT); return 0; }
                emu.mem().write(cpu.regs[1], data, sizeof(data));
                ret_host(0);
            }
            else if (cpu.regs[0] == 12) { // Managed display: max bounds (pixel width, height).
                if (!manager.ready()) { ret_host(-ENODEV); return 0; }
                int32_t width = 0, height = 0;
                manager.display_size(width, height);
                const uint64_t data[2] = {static_cast<uint64_t>(width), static_cast<uint64_t>(height)};
                try { emu.mem().check_access(cpu.regs[1], sizeof(data), Memory::GUEST_PROT_WRITE); }
                catch (const EmuError&) { ret_host(-EFAULT); return 0; }
                emu.mem().write(cpu.regs[1], data, sizeof(data));
                ret_host(0);
            }
            else if (cpu.regs[0] == 30) { // Managed display: the display clock's period in nanoseconds.
                if (!manager.ready()) { ret_host(-ENODEV); return 0; }
                ret_host(static_cast<uint64_t>(manager.vsync_period_ns()));
            }
            else if (cpu.regs[0] == 31) { // Managed clipboard: new desktop text into x1 (x2 bytes); its length, 0 none.
                if (cpu.regs[2] < BIFROST_WINDOW_CLIPBOARD_MAX) { ret_host(-EINVAL); return 0; }
                try { emu.mem().check_access(cpu.regs[1], BIFROST_WINDOW_CLIPBOARD_MAX, Memory::GUEST_PROT_WRITE); }
                catch (const EmuError&) { ret_host(-EFAULT); return 0; }
                std::string text;
                const int result = manager.take_clipboard(text);
                if (result != 1) { ret_host(result); return 0; }
                emu.mem().write(cpu.regs[1], text.data(), text.size());
                ret_host(text.size());
            }
            else if (cpu.regs[0] == 32) { // Managed clipboard: the app's copy, x2 bytes of UTF-8 at x1 (0 clears it).
                if (cpu.regs[2] > BIFROST_WINDOW_CLIPBOARD_MAX) { ret_host(-EINVAL); return 0; }
                try {
                    std::string text(cpu.regs[2], '\0');
                    if (!text.empty()) emu.mem().read(cpu.regs[1], &text[0], text.size());
                    ret_host(manager.share_clipboard(std::move(text)));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 37 || cpu.regs[0] == 38) {
                // Managed clipboard's picture, a PNG in the guest's own file x1. 37 writes the desktop's there and returns
                // its size, waiting for the window thread; 38 shares the app's.
                const auto file = emu.fds().get(static_cast<int>(cpu.regs[1]));
                if (!file || file->host_fd() < 0) { ret_host(-EBADF); return 0; }
                std::string png;
                size_t done = 0;
                ssize_t moved = 0;
                if (cpu.regs[0] == 37) {
                    const int result = manager.read_clipboard_image(png);
                    if (result) { ret_host(result); return 0; }
                    while (done < png.size() && (moved = ::pwrite(file->host_fd(), &png[done], png.size() - done, done)) > 0) done += moved;
                    ret_host(done == png.size() ? static_cast<int64_t>(done) : moved < 0 ? -errno : -EIO);
                    return 0;
                }
                struct stat info{};
                if (::fstat(file->host_fd(), &info)) { ret_host(-errno); return 0; }
                if (info.st_size <= 0 || info.st_size > BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX) {
                    ret_host(-EINVAL); return 0;
                }
                png.resize(static_cast<size_t>(info.st_size));
                while (done < png.size() && (moved = ::pread(file->host_fd(), &png[done], png.size() - done, done)) > 0) done += moved;
                if (done != png.size()) { ret_host(moved < 0 ? -errno : -EIO); return 0; }
                ret_host(manager.share_clipboard_image(std::move(png)));
            }
            else if (cpu.regs[0] == 27) { // Managed display: the desktop's colour scheme, 2 dark, 1 light, 0 unknown.
                if (!manager.ready()) { ret_host(-ENODEV); return 0; }
                ret_host(manager.system_theme());
            }
            else if (cpu.regs[0] == 14) { // Managed process lifecycle, owned by the Binder realm.
                ret_host(emu.vfs().report_android_process_state(static_cast<int32_t>(cpu.regs[1])));
            }
            else if (cpu.regs[0] == 15) { // Explicit real guest ANativeWindow -> host backing association.
                // x3: optional BufferQueue size (width << 32 | height).
                ret_host(manager.bind_native_window(cpu.regs[1], cpu.regs[2],
                         static_cast<int32_t>(cpu.regs[3] >> 32), static_cast<int32_t>(cpu.regs[3])));
            }
            else if (cpu.regs[0] == 16) { // Acquired Android image, converted to straight ARGB rows.
                try {
                    int64_t record[6];
                    emu.mem().read(cpu.regs[1], record, sizeof(record));
                    const int64_t w = record[3], h = record[4];
                    if (!presentable(w, h) ||
                            record[1] < -65536 || record[1] > 65536 || record[2] < -65536 || record[2] > 65536) {
                        ret_host(-EINVAL); return 0;
                    }
                    uint64_t handle = manager.surface_handle(record[0]);
                    if (!handle) { ret_host(-ENODEV); return 0; }
                    // The rows are the guest's own memory: hand the present path the
                    // host address of that range instead of copying it out first.
                    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
                    const uint8_t *rows = emu.mem().guest_to_host_ptr(
                            static_cast<uint64_t>(record[5]), Memory::GUEST_PROT_READ, bytes);
                    if (!rows) { ret_host(-EFAULT); return 0; }
                    ret_host(manager.present_pixels(handle, record[1], record[2], w, h,
                                                    reinterpret_cast<const uint32_t *>(rows)));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 17) { // Real window's corresponding host reference, when attached.
                uint64_t handle = manager.surface_handle(cpu.regs[1]);
                if (cpu.regs[2] == 1 && handle) manager.acquire(handle);
                else if (cpu.regs[2] == 2 && handle) manager.release(handle);
                else if (cpu.regs[2] > 2) { ret_host(-EINVAL); return 0; }
                ret_host(handle);
            }
            else if (cpu.regs[0] == 18 || cpu.regs[0] == 28) {
                // Managed SurfaceView's position and pixel size (18), plus the buffer's own size when the app fixed it
                // with SurfaceHolder.setFixedSize (28): the buffer is scaled to the frame.
                try {
                    int64_t record[7]; const bool scaled = cpu.regs[0] == 28;
                    emu.mem().read(cpu.regs[1], record, (scaled ? 7 : 5) * sizeof(int64_t));
                    if (!scaled) { record[5] = record[3]; record[6] = record[4]; }
                    if (record[1] < -65536 || record[1] > 65536 || record[2] < -65536 || record[2] > 65536 ||
                            record[3] <= 0 || record[3] > 16384 || record[4] <= 0 || record[4] > 16384 ||
                            record[5] <= 0 || record[5] > 16384 || record[6] <= 0 || record[6] > 16384) {
                        ret_host(-EINVAL); return 0;
                    }
                    ret_host(manager.surface_geometry(manager.surface_handle(record[0]),
                             record[1], record[2], record[3], record[4], record[5], record[6]));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 29) {
                // A framework Surface's perform call (window_perform.c): x1 the host surface, x2 the operation,
                // x3 its two integer arguments (first << 32 | second).
                ret_host(manager.native_window_perform(cpu.regs[1], static_cast<int32_t>(cpu.regs[2]),
                         static_cast<int32_t>(cpu.regs[3] >> 32), static_cast<int32_t>(cpu.regs[3])));
            }
            else if (cpu.regs[0] == 35) {
                // EGL on a window with no host surface (egl_queue.c): a window that is never shown, x1 width << 32 | height.
                // x2 0 makes one and returns its handle (released with op 17), else resizes that handle.
                const int32_t width = static_cast<int32_t>(cpu.regs[1] >> 32), height = static_cast<int32_t>(cpu.regs[1]);
                if (width <= 0 || width > 16384 || height <= 0 || height > 16384) { ret_host(-EINVAL); return 0; }
                if (cpu.regs[2]) { ret_host(manager.set_buffers_geometry(width, height, 0, cpu.regs[2])); return 0; }
                const uint64_t handle = manager.create_offscreen_surface(width, height);
                ret_host(handle ? static_cast<int64_t>(handle) : -ENODEV);
            }
            else if (cpu.regs[0] == 36) {
                // Its frame, from the calling thread's current EGL surface to a locked RGBA_8888 buffer: the buffer's
                // address, row stride in bytes, width and height, the frame's width and height, the EGL surface and the
                // swap interval. Returns when the frame is due, as eglSwapBuffers does for a surface in the window.
                try {
                    int64_t r[8]; emu.mem().read(cpu.regs[1], r, sizeof(r));
                    if (r[2] <= 0 || r[2] > 16384 || r[3] <= 0 || r[3] > 16384 || r[4] <= 0 || r[4] > 16384 ||
                            r[5] <= 0 || r[5] > 16384 || r[1] < r[2] * 4 || r[1] > 16384 * 16) {
                        ret_host(-EINVAL); return 0;
                    }
                    const size_t bytes = static_cast<size_t>(r[1] * (r[3] - 1) + r[2] * 4);
                    uint8_t* out = emu.mem().guest_to_host_ptr(static_cast<uint64_t>(r[0]), Memory::GUEST_PROT_WRITE, bytes);
                    if (!out) { ret_host(-EFAULT); return 0; }
                    const int columns = static_cast<int>(std::min(r[2], r[4])), rows = static_cast<int>(std::min(r[3], r[5]));
                    const int result = read_surface_frame(out, r[1], columns, rows, static_cast<int>(r[5]));
                    if (result) { ret_host(result); return 0; }
                    // A buffer larger than the frame (the queue's size changed since): nothing was drawn there.
                    for (int64_t row = 0; row < r[3]; ++row) {
                        const int64_t from = row < rows ? columns : 0;
                        if (from < r[2]) std::memset(out + row * r[1] + from * 4, 0, static_cast<size_t>(r[2] - from) * 4);
                    }
                    sleep_until(manager.present_deadline(static_cast<uint64_t>(r[6]), static_cast<int>(r[7])));
                    ret_host(0);
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 39) {
                // A Vulkan app presents on surface x1 (vulkan_native_buffer.c): returns when the frame is due, as
                // eglSwapBuffers does.
                sleep_until(manager.vulkan_deadline(cpu.regs[1]));
                ret_host(0);
            }
            else if (cpu.regs[0] == 40) { // Its frame, the bf_vulkan_frame at x1, drawn on the window by the graphics card.
                try {
                    bf_vulkan_frame frame;
                    emu.mem().read(cpu.regs[1], &frame, sizeof(frame));
                    DisplayThunk* display = emu.graphics().display_thunk();
                    ret_host(display ? display->present_android_frame(frame) : -ENOTSUP);
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 41) { // Waits until no frame drawn on surface x1 still reads an image of the app.
                manager.drain_vulkan(cpu.regs[1]);
                ret_host(0);
            }
            else if (cpu.regs[0] == 42) { // Gamepad x1's motors: strong in bits 8..15 of x2, weak in 0..7, milliseconds from 16.
                const uint64_t packed = cpu.regs[2];
                if (packed >> 48) ret_host(-EINVAL);
                else ret_host(manager.rumble_gamepad(static_cast<int32_t>(cpu.regs[1]), static_cast<uint8_t>(packed >> 8),
                                                     static_cast<uint8_t>(packed), static_cast<uint32_t>(packed >> 16)));
            }
            else if (cpu.regs[0] == 19) { // Managed window order: layer x1 directly below layer x2 (AndroidSurfaceManager::kPopupLayer).
                ret_host(manager.place_below(cpu.regs[1], cpu.regs[2]));
            }
            else if (cpu.regs[0] == 20) { // Managed text input: active, x, y, width, height.
                try {
                    int64_t record[5];
                    emu.mem().read(cpu.regs[1], record, sizeof(record));
                    if (record[0] < 0 || record[0] > 1 || record[3] < 0 || record[4] < 0 ||
                        std::abs(record[1]) > INT32_MAX || std::abs(record[2]) > INT32_MAX ||
                        record[3] > INT32_MAX || record[4] > INT32_MAX) {
                        ret_host(-EINVAL); return 0;
                    }
                    ret_host(manager.set_text_input(record[0] != 0, static_cast<int32_t>(record[1]),
                             static_cast<int32_t>(record[2]), static_cast<int32_t>(record[3]),
                             static_cast<int32_t>(record[4])));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 21) { // Managed non-resizable app: fixed pixel width, height.
                if (cpu.regs[1] == 0 || cpu.regs[1] > 16384 || cpu.regs[2] == 0 || cpu.regs[2] > 16384) {
                    ret_host(-EINVAL); return 0;
                }
                ret_host(manager.set_fixed_window(static_cast<int32_t>(cpu.regs[1]),
                                                  static_cast<int32_t>(cpu.regs[2])));
            }
            else if (cpu.regs[0] == 22) { // HOME/task return: retain the host window and surfaces. x2: activation token, or 0.
                try {
                    std::string activation;
                    for (uint64_t at = cpu.regs[2]; at && activation.size() < 1024; ++at) {
                        const char c = emu.mem().load<uint8_t>(at);
                        if (!c) break;
                        activation.push_back(c);
                    }
                    if (cpu.regs[1] > 1 || activation.size() == 1024) ret_host(-EINVAL);
                    else ret_host(manager.set_task_visible(cpu.regs[1] != 0, activation));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 23) { // Managed orientation: release, portrait, landscape.
                if (cpu.regs[1] > 2) ret_host(-EINVAL);
                else ret_host(manager.set_window_orientation(static_cast<int32_t>(cpu.regs[1])));
            }
            else if (cpu.regs[0] == 24) { // Managed pointer shape: a BIFROST_WINDOW_CURSOR_* value.
                if (cpu.regs[1] > INT32_MAX) ret_host(-EINVAL);
                else ret_host(manager.set_cursor(static_cast<int>(cpu.regs[1])));
            }
            else if (cpu.regs[0] == 43) { // Managed display: keep the desktop's screen on, a BIFROST_WINDOW_AWAKE_* reason.
                if (cpu.regs[1] > INT32_MAX) ret_host(-EINVAL);
                else ret_host(manager.set_awake(static_cast<int>(cpu.regs[1])));
            }
            else if (cpu.regs[0] == 44) { // Managed window: whether the app takes the mouse wheel as a scroll (x1).
                manager.set_wheel_scrolls(cpu.regs[1] != 0);
                ret_host(0);
            }
            else if (cpu.regs[0] == 25) { // Acquired YUV_420_888 image: convert the visible region to ARGB and present it.
                try {
                    int64_t r[28]; emu.mem().read(cpu.regs[1], r, sizeof(r));
                    // window, x, y, region w/h, layer w/h, region left/top, crop l/t/w/h, plane addresses, sizes,
                    // row strides, pixel strides, matrix, full range, buffer transform.
                    const int64_t w = r[3], h = r[4];
                    if (!presentable(w, h) || r[5] <= 0 || r[5] > 16384 || r[6] <= 0 || r[6] > 16384 ||
                            r[1] < -65536 || r[1] > 65536 || r[2] < -65536 || r[2] > 65536 || r[25] < 0 || r[25] > 2 || r[27] < 0 || r[27] > 7) {
                        ret_host(-EINVAL); return 0;
                    }
                    uint64_t handle = manager.surface_handle(r[0]);
                    if (!handle) { ret_host(-ENODEV); return 0; }
                    arm64emu::android::Yuv420Source source;
                    arm64emu::android::Yuv420Plane* planes[3] = {&source.y, &source.u, &source.v};
                    for (int i = 0; i < 3; ++i) {
                        const int64_t size = r[16 + i];
                        if (size <= 0 || size > (1LL << 30)) { ret_host(-EINVAL); return 0; }
                        const uint8_t* host = emu.mem().guest_to_host_ptr(static_cast<uint64_t>(r[13 + i]), Memory::GUEST_PROT_READ,
                                                                          static_cast<size_t>(size));
                        if (!host) { ret_host(-EFAULT); return 0; }
                        planes[i]->data = host; planes[i]->size = static_cast<size_t>(size);
                        planes[i]->row_stride = r[19 + i]; planes[i]->pixel_stride = r[22 + i];
                    }
                    source.crop_left = r[9]; source.crop_top = r[10]; source.crop_width = r[11]; source.crop_height = r[12];
                    static thread_local std::vector<uint32_t> argb, turned;
                    argb.resize(static_cast<size_t>(w * h));
                    const TurnedRegion region{static_cast<uint32_t>(r[27]), r[5], r[6], r[7], r[8], w, h};
                    const TurnedRegion::Point origin = region.source_origin();
                    const int converted = arm64emu::android::yuv420_to_argb(
                            source, {region.source_layer_width(), region.source_layer_height(), origin.x, origin.y,
                                     region.source_width(), region.source_height()},
                            static_cast<arm64emu::android::YuvMatrix>(r[25]), r[26] != 0, argb.data());
                    if (converted) { ret_host(converted); return 0; }
                    if (region.transform) {
                        turned.resize(argb.size());
                        region.turn(argb.data(), region.source_width(), turned.data());
                    }
                    ret_host(manager.present_pixels(handle, r[1], r[2], w, h, region.transform ? turned.data() : argb.data()));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else if (cpu.regs[0] == 26) { // Acquired RGBA_8888 image (a GPU producer's buffer): swizzle and present.
                // A Vulkan/GL producer hands the loader RGBA_8888 gralloc buffers. Doing
                // the swizzle here keeps a 1600x900 frame off the guest UI thread, where
                // the per-pixel loop cost about 150 ms.
                try {
                    int64_t r[18]; emu.mem().read(cpu.regs[1], r, sizeof(r));
                    // window, x, y, region w/h, layer w/h, region left/top, crop l/t/w/h,
                    // plane address, plane size, row stride, pixel stride, buffer transform.
                    const int64_t w = r[3], h = r[4];
                    if (!presentable(w, h) || r[5] <= 0 || r[5] > 16384 ||
                            r[6] <= 0 || r[6] > 16384 || r[1] < -65536 || r[1] > 65536 ||
                            r[2] < -65536 || r[2] > 65536 || r[15] <= 0 || (r[15] & 3) || r[16] != 4 ||
                            r[17] < 0 || r[17] > 7) {
                        ret_host(-EINVAL); return 0;
                    }
                    const TurnedRegion region{static_cast<uint32_t>(r[17]), r[5], r[6], r[7], r[8], w, h};
                    const TurnedRegion::Point origin = region.source_origin();
                    const int64_t left = origin.x, top = origin.y, crop_left = r[9], crop_top = r[10];
                    const int64_t from_w = region.source_width(), from_h = region.source_height();
                    const int64_t crop_w = r[11], crop_h = r[12], size = r[14];
                    if (left < crop_left || top < crop_top || left + from_w > crop_left + crop_w ||
                            top + from_h > crop_top + crop_h || size <= 0 || size > (1LL << 30)) {
                        ret_host(-EINVAL); return 0;
                    }
                    // The last byte this conversion samples must be inside the plane.
                    const int64_t last = (top + from_h - crop_top - 1) * r[15] +
                                         (left + from_w - crop_left - 1) * r[16] + 4;
                    if (last > size) { ret_host(-EINVAL); return 0; }
                    uint64_t handle = manager.surface_handle(r[0]);
                    if (!handle) { ret_host(-ENODEV); return 0; }
                    const uint8_t* source = emu.mem().guest_to_host_ptr(
                            static_cast<uint64_t>(r[13]), Memory::GUEST_PROT_READ, static_cast<size_t>(size));
                    if (!source) { ret_host(-EFAULT); return 0; }
                    source += (top - crop_top) * r[15] + (left - crop_left) * r[16];
                    if (!region.transform) { ret_host(manager.present_rgba(handle, r[1], r[2], w, h, source, r[15])); return 0; }
                    static thread_local std::vector<uint32_t> turned;
                    turned.resize(static_cast<size_t>(w * h));
                    region.turn(reinterpret_cast<const uint32_t*>(source), r[15] / 4, turned.data());
                    ret_host(manager.present_rgba(handle, r[1], r[2], w, h,
                            reinterpret_cast<const uint8_t*>(turned.data()), w * 4));
                } catch (const EmuError&) { ret_host(-EFAULT); }
            }
            else ret_host(-EINVAL);
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
    return 0;
}
} // namespace arm64emu

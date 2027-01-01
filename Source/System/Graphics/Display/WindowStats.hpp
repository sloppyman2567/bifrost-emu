#pragma once
#include "System/Graphics/Display/StatsOverlay.hpp"
#include <cstdint>
#include <istream>
#include <string>
#include <sys/types.h>
#include <vector>

namespace arm64emu::window_stats {
// A host vkGetInstanceProcAddr, VkInstance and VkPhysicalDevice, alive during the call they are passed to.
struct VulkanGpu {
  void *instance_proc = nullptr, *instance = nullptr, *physical = nullptr;
};
namespace detail {
// Host DRM accounting helpers, shared with the focused regression.
struct DrmClient {
  std::string device, id;
  uint64_t resident = 0;
  bool known = false;
};
DrmClient read_drm_client(std::istream &input);
bool sum_drm_clients(const std::vector<DrmClient> &clients,
                     const std::string &device, uint64_t &bytes);
// VRAM on one GPU (its sysfs device) that the DRM clients in these fdinfo texts hold, in bytes; -1 when the driver does
// not say.
int64_t vram_on_gpu(const std::vector<std::string> &fdinfo, const std::string &device);
std::string vram_text(uint64_t used, uint64_t total, bool known);
// What follows the emulator's RAM figure: " + 2700 MB swap", or nothing while next to none is swapped out.
std::string swap_text(uint64_t swap);
// The GPU this process renders with, from the DRM clients it holds open: the sysfs device with the most
// resident memory (the only one when there is a single). Empty when it holds none.
std::string pick_gpu_device(const std::vector<DrmClient> &clients);
// Exact renderer identity, separately from the approximate generic sensor choice.
struct NvidiaTarget {
  bool nvidia = false;
  std::string pci, name;
};
using DrmDevicePath = std::string (*)(dev_t);
NvidiaTarget nvidia_egl_target(void *egl, void *gl, void *display, DrmDevicePath sysfs_device);
// The same for the physical device a Vulkan window draws with.
NvidiaTarget nvidia_vulkan_target(const VulkanGpu &gpu);
std::string nvidia_drm_pci(const std::string &sysfs_device);
}
// Monotonic presentation clock, independent of guest time and instruction rate.
struct Clock {
  uint64_t frames = 0, last_ns = 0;
  float history[kFrameHistory] = {};  // milliseconds between recent presentations, a ring
  size_t history_next = 0, history_count = 0;
  void present(uint64_t now);
  // The frame rate of the newest frames that fill kRateNs (or the whole ring, if they are shorter), from their own times, so no frame is
  // cut in two. A frame that takes longer than they did counts while it lasts: the rate falls during a freeze, not after it. 0 until
  // there are two frames, and after two seconds without one.
  static constexpr uint64_t kRateNs = 500000000;
  double active_fps(uint64_t now) const;
  // Up to `capacity` of the latest frame times in milliseconds, oldest first; returns how many. A frame after
  // an idle gap has no time of its own, so the history starts again there.
  size_t recent_frames(float *out, size_t capacity) const;
};
void sdl_present(void *window, const char *backend);
// Backend-neutral path: rendering threads only record completed presents.
// The window owner supplies a snapshot and applies a returned title while
// pumping events, so SDL3 windows never pass through the SDL2 ABI.
struct WindowInfo {
  std::string title;
  int x = 0, y = 0, w = 0, h = 0;
  bool visible = false;
  bool hidden = false;  // out of sight (minimized, covered): the game may stop drawing. A window without focus is neither
  uint64_t xwindow = 0;
};
void note_present(void *key, const char *backend, void *egl_display = nullptr, const VulkanGpu &vulkan = {});
std::string update_native(void *key, const WindowInfo &info);
// The stats panel for a native window when the overlay is enabled, and a benchmark's figures without it: true when `image`
// is newer than the last one handed out (it changes at most four times a second). The window owner draws it in the window,
// or takes the panel away when `image` is empty.
bool overlay_native(void *key, OverlayImage &image);
// Shows or hides the stats panel of a native window while it runs. It starts as BIFROST_WINDOW_STATS_OVERLAY says.
void toggle_overlay(void *key);
// Starts recording a native window's frame times, or ends the recording, shows what it says and saves it (Benchmark.hpp).
// `profile` starts one that also says what held its frames up; either way it ends the recording that runs.
void toggle_benchmark(void *key, bool profile = false);
// Ends and saves the recording of a window that is about to close, if there is one.
void end_benchmark(void *key);
void forget(void *window);
void api(const std::string &name, const uint64_t *args, uint64_t result);
void vk_present(uint64_t swapchain);
// Private re-exec entry point; owns its SDL event queue, never the guest's.
int ui_main(int fd);
} // namespace arm64emu::window_stats

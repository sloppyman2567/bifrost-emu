#include "System/Graphics/Display/WindowStats.hpp"
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>
using arm64emu::window_stats::Clock;
// Live child processes of this one: a native window draws its own overlay and must not start the desktop
// HUD helper (the helper is this program run again, which a test binary would take for its own main).
static int children() {
  int count = 0;
  std::error_code error;
  for (const auto &entry : std::filesystem::directory_iterator("/proc", error)) {
    const auto name = entry.path().filename().string();
    if (name.find_first_not_of("0123456789") != std::string::npos) continue;
    std::ifstream stat(entry.path() / "stat");
    std::string line;
    std::getline(stat, line);
    const auto close = line.rfind(')');
    if (close == std::string::npos) continue;
    std::istringstream rest(line.substr(close + 2));
    char state;
    long parent;
    if ((rest >> state >> parent) && parent == getpid()) ++count;
  }
  return count;
}
int main() {
  setenv("BIFROST_WINDOW_STATS_TITLE", "1", 1);
  setenv("BIFROST_WINDOW_STATS_WINDOW", "0", 1);
  setenv("BIFROST_WINDOW_STATS_OVERLAY", "1", 1);
  Clock c;
  assert(c.active_fps(0) == 0);
  c.present(1000000000);
  assert(c.active_fps(1000000000) == 0 && c.frames == 1);
  for (int i = 1; i <= 60; i++)
    c.present(1000000000ULL + i * 1000000000ULL / 60);
  assert(c.frames == 61 && std::abs(c.active_fps(2000000000ULL) - 60) < 0.001);
  assert(c.active_fps(5000000000ULL) == 0);
  c.present(6000000000ULL);
  assert(c.active_fps(6000000000ULL) == 0);
  c.present(7000000000ULL);
  assert(c.active_fps(7000000000ULL) == 1);
  {
    // The rate is the newest half second's: a game that drops from 100 to 20 FPS shows 20 half a second later. It falls while a freeze
    // lasts, and a wait that is no longer than a usual frame changes nothing.
    Clock r;
    const uint64_t ms = 1000000, at = 1000 * ms;
    for (int i = 0; i <= 100; ++i) r.present(at + i * 10 * ms);
    assert(std::abs(r.active_fps(at + 1000 * ms) - 100) < 0.001 && std::abs(r.active_fps(at + 1009 * ms) - 100) < 0.001);
    for (int i = 1; i <= 10; ++i) r.present(at + (1000 + i * 50) * ms);
    assert(std::abs(r.active_fps(at + 1500 * ms) - 20) < 0.001);
    assert(std::abs(r.active_fps(at + 2500 * ms) - 11 / 1.5) < 0.001);  // one second without a frame
    assert(r.active_fps(at + 3501 * ms) == 0);
  }
  {
    // The frame times the overlay's graph shows: each frame's gap, oldest first, kept to the history's size, and
    // restarted by a frame after an idle gap (which has no gap of its own).
    Clock g;
    float times[arm64emu::window_stats::kFrameHistory];
    g.present(1000000000ULL);
    assert(g.recent_frames(times, 8) == 0);
    g.present(1016000000ULL);
    g.present(1036000000ULL);
    g.present(1048500000ULL);
    assert(g.recent_frames(times, 8) == 3 && std::abs(times[0] - 16) < 0.001 && std::abs(times[1] - 20) < 0.001 &&
           std::abs(times[2] - 12.5) < 0.001);
    assert(g.recent_frames(times, 2) == 2 && std::abs(times[0] - 20) < 0.001 && std::abs(times[1] - 12.5) < 0.001);
    for (int i = 0; i < 500; ++i) g.present(2000000000ULL + i * 10000000ULL);
    assert(g.recent_frames(times, arm64emu::window_stats::kFrameHistory) == arm64emu::window_stats::kFrameHistory);
    assert(std::abs(times[0] - 10) < 0.001 && std::abs(times[arm64emu::window_stats::kFrameHistory - 1] - 10) < 0.001);
    g.present(20000000000ULL);  // resumes after more than two seconds
    assert(g.recent_frames(times, 8) == 0);
  }
  // Native backends record on a renderer thread, then update on the window
  // thread. A forgotten/recreated window must start a fresh frame count.
  using namespace arm64emu::window_stats;
  int key;
  WindowInfo info;
  info.title = "Android app";
  info.w = 1280; info.h = 720;
  assert(update_native(&key, info).empty());
  note_present(&key, "Android EGL");
  auto title = update_native(&key, info);
  assert(title.find("Android app | bifrost-emu") == 0);
  assert(title.find("OpenGL ES 0.0 FPS | 1280x720 | frame 1") != std::string::npos);
  assert(title.find(" | RAM ") != std::string::npos);
  assert(title.find(" | CPU ") == std::string::npos);
  assert(title.find(" | GPU ") == std::string::npos);
  std::ifstream cpuinfo("/proc/cpuinfo");
  std::string line;
  while (std::getline(cpuinfo, line)) {
    if (line.find("model name") != 0) continue;
    const auto start = line.find_first_not_of(" \t", line.find(':') + 1);
    // The title names the CPU the way the panel does: "AMD Ryzen 7 5800X3D 8-Core Processor" reads as
    // "AMD Ryzen 7 5800X3D", and Intel's generation and clock are dropped too.
    assert(title.find(" | " + detail::short_cpu_name(line.substr(start)) + " | ") != std::string::npos);
    break;
  }
  assert(title.find(" | VRAM ") != std::string::npos);
  // The overlay panel for a native window is handed out once per update, only after a frame.
  OverlayImage panel;
  assert(overlay_native(&key, panel) && panel.w > 100 && panel.h > 60);
  assert(panel.argb.size() == size_t(panel.w) * panel.h && !overlay_native(&key, panel));
  assert(children() == 0);
  forget(&key);
  assert(!overlay_native(&key, panel));
  assert(update_native(&key, info).empty());
  note_present(&key, "Android EGL");
  assert(update_native(&key, info).find("frame 1") != std::string::npos);
  forget(&key);

  // An Android window names the API the guest draws with: an EGL swap is OpenGL ES, and a pixel frame is Vulkan
  // while a device lives, even after a context is made current beside it. A guest that did neither keeps the plain
  // backend name. Each case gets its own window, since the title refreshes at most four times a second.
  {
    const uint64_t none[4] = {0, 0, 0, 0};
    WindowInfo android;
    android.title = "Android app";
    android.w = 1280; android.h = 720;
    int plain;
    note_present(&plain, "Android Surface");
    assert(update_native(&plain, android).find("Android Surface 0.0 FPS") != std::string::npos);
    forget(&plain);
    api("eglMakeCurrent", none, 1);
    int gles;
    note_present(&gles, "Android EGL");
    assert(update_native(&gles, android).find("| OpenGL ES 0.0 FPS") != std::string::npos);
    forget(&gles);
    int direct;
    note_present(&direct, "Android Vulkan");
    assert(update_native(&direct, android).find("| Vulkan 0.0 FPS") != std::string::npos);
    forget(&direct);
    api("vkCreateDevice", none, 0);
    api("eglMakeCurrent", none, 1);
    int vulkan;
    note_present(&vulkan, "Android Surface");
    assert(update_native(&vulkan, android).find("| Vulkan 0.0 FPS") != std::string::npos);
    forget(&vulkan);
    int views;
    note_present(&views, "Android EGL");
    assert(update_native(&views, android).find("| OpenGL ES 0.0 FPS") != std::string::npos);
    forget(&views);
    const uint64_t device[4] = {1, 0, 0, 0};
    api("vkDestroyDevice", device, 0);
    int fallback;
    note_present(&fallback, "Android Surface");
    assert(update_native(&fallback, android).find("| OpenGL ES 0.0 FPS") != std::string::npos);
    forget(&fallback);
  }

  using namespace arm64emu::window_stats::detail;
  std::istringstream fdinfo("drm-client-id: 7\ndrm-pdev: 0000:01:00.0\n"
      "drm-memory-vram: 9 MiB\ndrm-resident-vram: 2 MiB\n"
      "drm-resident-vram0: 1024 KiB\ndrm-resident-vram1: 512\n"
      "drm-resident-memory: 80 MiB\ndrm-resident-gtt: 10 MiB\n");
  auto client = read_drm_client(fdinfo);
  assert(client.known && client.resident == 3 * 1048576 + 512);
  uint64_t bytes = 0;
  assert(sum_drm_clients({client, client}, "", bytes));
  assert(bytes == client.resident); // Duplicate descriptors, not double usage.
  auto second = client;
  second.id = "8";
  assert(sum_drm_clients({client, second}, "", bytes) && bytes == 2 * client.resident);
  second.device = "0000:02:00.0";
  assert(!sum_drm_clients({client, second}, "", bytes));
  assert(sum_drm_clients({client, second}, client.device, bytes) && bytes == client.resident);
  second.device = client.device; second.known = false;
  assert(!sum_drm_clients({client, second}, client.device, bytes));
  std::istringstream zero("drm-resident-vram: 0 KiB\n");
  assert(read_drm_client(zero).known);
  std::istringstream invalid("drm-resident-vram: -1 KiB\n"
      "drm-memory-vram0: 18446744073709551615 MiB\n"
      "drm-resident-vram1: 32 bananas\n");
  assert(!read_drm_client(invalid).known);
  assert(vram_text(400000000, 8000000000, true) == "400/8000 MB");
  assert(vram_text(0, 8000000000, true) == "0/8000 MB");
  assert(vram_text(0, 8000000000, false) == "unavailable/8000 MB");
  assert(vram_text(0, 0, false) == "unavailable/shared");
}

// Fake EGL and NVML: no proprietary driver, display or game required.
#include <cstring>
#include <cstdint>
#include <atomic>
#include <unistd.h>

#ifdef BIFROST_NVML_FIXTURE
namespace {
constexpr uint64_t two_gb = 2000000000, four_gb = 4000000000;
std::atomic<int> init_calls{0}, pci_calls{0}, memory_calls{0}, temp_calls{0}, shutdown_calls{0};
std::atomic<bool> temp_blocked{false};
int egl_mode = 0;
int temp_error = 0, memory_error = 0;
bool zero_values = false;
struct Memory { unsigned long long total, free, used; };
struct Process { unsigned pid; unsigned long long used; unsigned gpu_instance, compute_instance; };
struct Load { unsigned pid; unsigned long long at; unsigned gpu, memory, encoder, decoder; };
constexpr unsigned kHelper = 4000001;  // a second process of the session; pid 1 is somebody else's
std::atomic<bool> memory_hidden{false};
}
extern "C" {
int nvmlInit_v2() { ++init_calls; return 0; }
int nvmlShutdown() { ++shutdown_calls; return 0; }
int nvmlDeviceGetHandleByPciBusId_v2(const char *pci, void **device) {
  ++pci_calls;
  if (!strcmp(pci, "00000000:03:00.0")) *device = reinterpret_cast<void *>(1);
  else if (!strcmp(pci, "00000001:a1:00.1")) *device = reinterpret_cast<void *>(2);
  else { *device = reinterpret_cast<void *>(3); return 6; }  // NVML_ERROR_NOT_FOUND; don't trust partial output
  return 0;
}
#ifndef BIFROST_NVML_ONLY_MEMORY
int nvmlDeviceGetTemperature(void *device, int sensor, unsigned *out) {
  ++temp_calls;
  temp_blocked.wait(true);
  if (sensor != 0) return 2;
  *out = zero_values ? 0 : device == reinterpret_cast<void *>(1) ? 45 : 72;
  return temp_error;
}
#endif
#ifndef BIFROST_NVML_ONLY_MEMORY
int nvmlDeviceGetUtilizationRates(void *, unsigned *out) { out[0] = 63; out[1] = 9; return 0; }
int nvmlDeviceGetGraphicsRunningProcesses_v3(void *device, unsigned *count, Process *out) {
  const Process all[] = {{1, 90000000, ~0u, ~0u}, {unsigned(getpid()), memory_hidden ? ~0ULL : 700000000ULL, ~0u, ~0u},
                         {kHelper, 20000000, ~0u, ~0u}};
  const unsigned have = device == reinterpret_cast<void *>(1) ? 3 : 1;  // the session draws on the first GPU only
  const unsigned room = *count;
  *count = have;
  if (room < have || !out) return 7;  // NVML_ERROR_INSUFFICIENT_SIZE
  memcpy(out, all, have * sizeof(Process));
  return 0;
}
int nvmlDeviceGetProcessUtilization(void *, Load *out, unsigned *count, unsigned long long since) {
  // Two samples of this process, a helper's, an impossible value and another program's.
  const Load all[] = {{unsigned(getpid()), 10, 80, 0, 0, 0}, {unsigned(getpid()), 20, 30, 0, 0, 0}, {kHelper, 20, 12, 0, 0, 0},
                      {kHelper, 21, 4000, 0, 0, 0}, {1, 22, 50, 0, 0, 0}};
  if (since >= 20) return 6;  // NVML_ERROR_NOT_FOUND: nothing was busy since
  const unsigned room = *count;
  *count = 5;
  if (room < 5 || !out) return 7;
  memcpy(out, all, sizeof(all));
  return 0;
}
void fixture_hide_memory(bool hide) { memory_hidden = hide; }
#endif
int nvmlDeviceGetMemoryInfo(void *device, Memory *out) {
  ++memory_calls;
  const auto total = device == reinterpret_cast<void *>(1) ? two_gb : four_gb;
  const auto used = zero_values ? 0 : device == reinterpret_cast<void *>(1) ? 500000000ULL : 1750000000ULL;
  *out = {total, total - used, used};
  return memory_error;
}
void fixture_errors(int temp, int memory, bool zero) { temp_error = temp; memory_error = memory; zero_values = zero; }
int fixture_calls(int item) {
  switch (item) {
  case 0: return init_calls;
  case 1: return pci_calls;
  case 2: return temp_calls;
  case 3: return memory_calls;
  default: return shutdown_calls;
  }
}
void fixture_block(bool block) { temp_blocked = block; temp_blocked.notify_all(); }

void fixture_egl_mode(int mode) { egl_mode = mode; }
void *eglGetCurrentContext() { return egl_mode == 1 ? nullptr : reinterpret_cast<void *>(1); }
void *eglGetCurrentDisplay() { return reinterpret_cast<void *>(2); }
const unsigned char *glGetString(unsigned key) {
  return reinterpret_cast<const unsigned char *>(key == 0x1f00
    ? (egl_mode == 2 ? "Mesa" : "NVIDIA Corporation") : "NVIDIA fixture GPU");
}
const char *eglQueryString(void *display, int name) {
  if (display || name != 0x3055) return nullptr;
  return egl_mode == 5 ? "EGL_EXT_device_query_bad" : "EGL_EXT_device_query";
}
unsigned fixture_attrib(void *display, int key, intptr_t *out) {
  if (display != eglGetCurrentDisplay() || key != 0x322c) return 0;
  *out = 3; return 1;
}
const char *fixture_device_string(void *device, int key) {
  if (device != reinterpret_cast<void *>(3)) return nullptr;
  if (key == 0x3055) {
    if (egl_mode == 3) return "EGL_EXT_device_drm EGL_EXT_device_drm_render_node_bad";
    if (egl_mode == 4) return "EGL_EXT_device_drm_bad";
    return "EGL_EXT_device_drm EGL_EXT_device_drm_render_node";
  }
  if (key == 0x3377 && egl_mode != 3 && egl_mode != 4) return "/dev/null";
  if (key == 0x3233 && egl_mode != 4) return "/dev/zero";
  return nullptr;
}
void *eglGetProcAddress(const char *name) {
  if (!strcmp(name, "eglQueryDisplayAttribEXT")) return reinterpret_cast<void *>(fixture_attrib);
  if (!strcmp(name, "eglQueryDeviceStringEXT")) return reinterpret_cast<void *>(fixture_device_string);
  return nullptr;
}
}
#else
#include "System/Graphics/Display/WindowStats.hpp"
#include <cassert>
#include <vulkan/vulkan_core.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace arm64emu::window_stats;
constexpr uint64_t sec = 1000000000ULL;
using namespace std::chrono_literals;

template<class Predicate> void wait_for(Predicate done) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!done()) {
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
}
std::string first_device, second_device;
dev_t render_id{}, primary_id{};
std::string fixture_sysfs(dev_t id) {
  return id == render_id ? first_device : id == primary_id ? second_device : "";
}

// A Vulkan loader with one card at 0000:03:00.0, by the driver and the extensions asked for.
VkDriverId vulkan_driver = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
bool vulkan_names_pci = true;
VkResult fake_extensions(VkPhysicalDevice, const char *, uint32_t *count, VkExtensionProperties *out) {
  const uint32_t have = vulkan_names_pci ? 2 : 1;
  if (!out) { *count = have; return VK_SUCCESS; }
  strcpy(out[0].extensionName, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
  if (have == 2) strcpy(out[1].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
  return VK_SUCCESS;
}
void fake_properties(VkPhysicalDevice, VkPhysicalDeviceProperties2 *out) {
  strcpy(out->properties.deviceName, "NVIDIA fixture GPU");
  for (auto *next = static_cast<VkBaseOutStructure *>(out->pNext); next; next = next->pNext) {
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES)
      reinterpret_cast<VkPhysicalDeviceDriverProperties *>(next)->driverID = vulkan_driver;
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT)
      reinterpret_cast<VkPhysicalDevicePCIBusInfoPropertiesEXT *>(next)->pciBus = 3;
  }
}
PFN_vkVoidFunction fake_instance_proc(VkInstance, const char *name) {
  if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) return reinterpret_cast<PFN_vkVoidFunction>(fake_extensions);
  if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) return reinterpret_cast<PFN_vkVoidFunction>(fake_properties);
  return nullptr;
}

int main(int argc, char **argv) {
  assert(argc == 3);
  assert(detail::canonical_pci_bus_id("0000:03:00.0") == "00000000:03:00.0");
  assert(detail::canonical_pci_bus_id("00000001:A1:00.1") == "00000001:a1:00.1");
  for (const char *bad : {"0000:03:20.0", "0000:03:00.8", "0000:03:00.0x", "200%:01:00.0", "03:00.0"})
    assert(detail::canonical_pci_bus_id(bad).empty());
  const detail::NvidiaTarget first{true, "00000000:03:00.0", "one"}, second{true, "00000001:a1:00.1", "two"};
  NvmlSensors missing("bifrost-nvml-test-library-does-not-exist.so");
  assert(!missing.sample(sec, first.pci).vram_known);
  assert(missing.sample(2 * sec, first.pci).temperature == SensorReading::unavailable);
  {
    NvmlSensors sensors(argv[1]);
    assert(!sensors.sample(0, {}).vram_known);
    assert(!sensors.sample(0, "not PCI").vram_known);
    assert(!dlopen(argv[1], RTLD_LAZY | RTLD_NOLOAD));  // ambiguous renderer never loads libnvml
    const auto initial = sensors.sample(0, first.pci);
    assert(initial.temperature == 45 && initial.vram_known && initial.vram_used == 500000000);
    void *fake = dlopen(argv[1], RTLD_LAZY | RTLD_NOLOAD);
    assert(fake);
    const auto calls = reinterpret_cast<int (*)(int)>(dlsym(fake, "fixture_calls"));
    const auto errors = reinterpret_cast<void (*)(int, int, bool)>(dlsym(fake, "fixture_errors"));
    assert(calls && errors && calls(0) == 1 && calls(1) == 1 && calls(2) == 1 && calls(3) == 1);
    assert(sensors.sample(sec / 2 - 1, "0000:03:00.0").temperature == 45 && calls(2) == 1);
    const auto other = sensors.sample(sec / 2, second.pci);
    assert(other.vram_total == 4000000000 && other.vram_used == 1750000000 && other.temperature == 72);
    assert(calls(0) == 1 && calls(1) == 2 && calls(2) == 2 && calls(3) == 2);
    assert(!sensors.sample(sec, "0000:04:00.0").vram_known && calls(1) == 3 && calls(3) == 2);
    errors(3, 0, false);
    assert(sensors.sample(sec, first.pci).temperature == SensorReading::unavailable);
    assert(sensors.sample(sec + 1, first.pci).vram_known);
    errors(0, 3, false);
    assert(sensors.sample(2 * sec, first.pci).temperature == 45);
    assert(!sensors.sample(2 * sec, first.pci).vram_known);  // don't keep a previous sample after failure
    errors(0, 0, true);
    const auto zero = sensors.sample(3 * sec, first.pci);
    assert(zero.vram_known && zero.vram_used == 0 && zero.temperature == SensorReading::unavailable);
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(sensors.sample(4 * sec, first.pci).vram_known ? 1 : 0);
    int result = 0;
    assert(waitpid(child, &result, 0) == child && WIFEXITED(result) && WEXITSTATUS(result) == 0);
    errors(0, 0, false);  // restore normal readings even if dlclose keeps the DSO resident
    dlclose(fake);
  }

  {
    // The session's own share: its processes only, their newest valid load, and idle when the driver has nothing new.
    const std::set<long> members{getpid(), 4000001};
    NvmlSensors sensors(argv[1]);
    const auto busy = sensors.sample(sec, first.pci, members);
    assert(busy.gpu_percent == 63 && busy.own_vram == 720000000 && busy.own_percent == 42);
    const auto idle = sensors.sample(2 * sec, first.pci, members);
    assert(idle.own_vram == 720000000 && idle.own_percent == 0);
    const auto elsewhere = sensors.sample(2 * sec, second.pci, members);
    assert(elsewhere.vram_known && elsewhere.own_vram == -1 && elsewhere.own_percent < 0);
    assert(sensors.sample(3 * sec, first.pci).own_vram == -1);  // nobody asked about
    void *fake = dlopen(argv[1], RTLD_LAZY | RTLD_NOLOAD);
    const auto hide = reinterpret_cast<void (*)(bool)>(dlsym(fake, "fixture_hide_memory"));
    hide(true);
    assert(sensors.sample(4 * sec, first.pci, members).own_vram == -1);  // NVML_VALUE_NOT_AVAILABLE
    hide(false);
    dlclose(fake);
    NvmlSensors memory_only(argv[2]);
    assert(memory_only.sample(sec, first.pci, members).own_vram == -1);  // a driver without these calls
  }
  {
    NvmlSensors memory_only(argv[2]);
    const auto reading = memory_only.sample(sec, second.pci);
    assert(reading.temperature == SensorReading::unavailable && reading.vram_known);
  }
  OverlayStats overlay;
  overlay.nvidia_vram = true;
  const auto rows = overlay_rows(overlay);
  assert(rows[3].cells[0].text == "VRAM (GPU)" && rows[3].cells[1].text == "--");
  overlay.nvidia_vram = false;
  assert(overlay_rows(overlay)[3].cells[0].text == "VRAM");
  void *fake = dlopen(argv[1], RTLD_LAZY | RTLD_LOCAL);
  assert(fake);
  const auto calls = reinterpret_cast<int (*)(int)>(dlsym(fake, "fixture_calls"));
  const auto block = reinterpret_cast<void (*)(bool)>(dlsym(fake, "fixture_block"));
  const auto mode = reinterpret_cast<void (*)(int)>(dlsym(fake, "fixture_egl_mode"));
  assert(calls && block && mode);
  // Some C++ runtimes keep the fake library resident after dlclose.
  // Count sampler calls relative to the fixture state it starts with.
  const int init_calls = calls(0), pci_calls = calls(1), temp_calls = calls(2);
  const int memory_calls = calls(3), shutdown_calls = calls(4);
  {
    NvmlSampler sampler(argv[1]);
    assert(!sampler.snapshot(sec, "").vram_known);
    assert(calls(0) == init_calls);  // empty PCI must not initialise the driver
    wait_for([&] { return sampler.snapshot(sec, first.pci).vram_used == 500000000; });
    assert(calls(0) == init_calls + 1 && calls(1) == pci_calls + 1);
    assert(calls(2) == temp_calls + 1 && calls(3) == memory_calls + 1);
    block(true);
    assert(sampler.snapshot(2 * sec, first.pci).vram_known);
    wait_for([&] { return calls(2) == temp_calls + 2; });
    const auto before = std::chrono::steady_clock::now();
    // While NVIDIA's call is blocked, new requests replace each other and old readings expire.
    assert(!sampler.snapshot(4 * sec, first.pci).vram_known);
    assert(!sampler.snapshot(4 * sec, second.pci).vram_known);
    assert(!sampler.snapshot(5 * sec, first.pci).vram_known);
    assert(!sampler.snapshot(5 * sec, second.pci).vram_known);
    assert(std::chrono::steady_clock::now() - before < 250ms && calls(2) == temp_calls + 2);
    block(false);
    wait_for([&] { return sampler.snapshot(5 * sec, second.pci).vram_used == 1750000000; });
    assert(calls(2) == temp_calls + 3 && calls(1) == pci_calls + 2);  // only the latest request ran
  }
  wait_for([&] { return calls(4) == shutdown_calls + 1; });
  {
    const int last = calls(2);
    auto sampler = std::make_unique<NvmlSampler>(argv[1]);
    block(true);
    sampler->snapshot(sec, first.pci);
    wait_for([&] { return calls(2) > last; });
    const auto before = std::chrono::steady_clock::now();
    sampler.reset();
    assert(std::chrono::steady_clock::now() - before < 250ms && calls(4) == shutdown_calls + 1);
    block(false);
  }
  wait_for([&] { return calls(4) == shutdown_calls + 2; });

  char path[] = "/tmp/bifrost-pci-XXXXXX";
  assert(mkdtemp(path));
  first_device = std::string(path) + "/0000:03:00.0";
  second_device = std::string(path) + "/0001:a1:00.1";
  for (const auto &dir : {first_device, second_device}) {
    assert(std::filesystem::create_directory(dir));
    assert(detail::nvidia_drm_pci(dir).empty());
    std::ofstream(dir + "/vendor") << "0x10de\n";
  }
  struct stat node{};
  assert(stat("/dev/null", &node) == 0); render_id = node.st_rdev;
  assert(stat("/dev/zero", &node) == 0); primary_id = node.st_rdev;
  assert(render_id != primary_id);
  const auto egl_display = reinterpret_cast<void *>(2);
  auto target = [&] { return detail::nvidia_egl_target(fake, fake, egl_display, fixture_sysfs); };
  assert(!detail::nvidia_egl_target(fake, fake, reinterpret_cast<void *>(4), fixture_sysfs).nvidia);
  assert(target().nvidia && target().pci == first.pci && target().name == "NVIDIA fixture GPU");
  mode(1); assert(!target().nvidia);  // no current context
  mode(2); assert(!target().nvidia);  // Mesa/non-proprietary renderer
  mode(3); assert(target().pci == second.pci);  // exact primary-node extension fallback
  mode(4); assert(target().nvidia && target().pci.empty());  // extension names need exact tokens
  mode(5); assert(target().nvidia && target().pci.empty());  // no EGL client device-query extension
  mode(0);
  std::ofstream(first_device + "/vendor") << "0x1002\n";
  assert(target().nvidia && target().pci.empty());  // don't accept a non-NVIDIA sysfs device
  std::filesystem::remove_all(path);

  // A Vulkan window names its card itself, and only NVIDIA's own driver has NVML.
  VulkanGpu card{reinterpret_cast<void *>(fake_instance_proc), reinterpret_cast<void *>(5), reinterpret_cast<void *>(6)};
  assert(detail::nvidia_vulkan_target(card).pci == first.pci && detail::nvidia_vulkan_target(card).name == "NVIDIA fixture GPU");
  vulkan_driver = VK_DRIVER_ID_MESA_NVK; assert(!detail::nvidia_vulkan_target(card).nvidia);
  vulkan_driver = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
  vulkan_names_pci = false; assert(!detail::nvidia_vulkan_target(card).nvidia);
  vulkan_names_pci = true;
  assert(!detail::nvidia_vulkan_target({}).nvidia);

  // Through the real native title path: an unverified PCI ID is unavailable, not GPU 0.
  // A CPU Canvas/pixel upload on that same window must not reuse the last EGL identity.
  setenv("BIFROST_WINDOW_STATS_TITLE", "1", 1);
  setenv("BIFROST_WINDOW_STATS_WINDOW", "0", 1);
  setenv("BIFROST_WINDOW_STATS_OVERLAY", "0", 1);
  const auto key = reinterpret_cast<void *>(14);
  const WindowInfo info{"Example",0,0,800,600,true,0};
  const int inits = calls(0);
  note_present(key, "Android EGL", egl_display);
  assert(update_native(key, info).find("NVIDIA fixture GPU | VRAM (whole GPU) unavailable") != std::string::npos);
  std::this_thread::sleep_for(280ms);
  note_present(key, "Android EGL", reinterpret_cast<void *>(4));
  assert(update_native(key, info).find("whole GPU") == std::string::npos);
  std::this_thread::sleep_for(280ms);
  api("vkCreateDevice", nullptr, 0);  // a live Vulkan device alone does not attribute the pixels
  note_present(key, "Android Surface");
  assert(update_native(key, info).find("whole GPU") == std::string::npos);
  assert(calls(0) == inits);
  forget(key);
  // A Vulkan game's title shows its own memory over the card's total, once the worker has read them.
  std::string title;
  wait_for([&] {
    note_present(key, "Android Vulkan", nullptr, card);
    const auto next = update_native(key, info);
    if (!next.empty()) title = next;
    return title.find("NVIDIA fixture GPU | VRAM 700/2000 MB") != std::string::npos;
  });
  forget(key);
  dlclose(fake);
  puts("window_stats_nvml: ALL PASS");
}
#endif

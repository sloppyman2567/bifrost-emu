#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace arm64emu::window_stats {
constexpr uint64_t kSensorPeriodNs = 500000000;  // between two readings
// Host load and temperature readings for the stats overlay. Everything comes
// from generic Linux interfaces (/proc, hwmon, thermal zones, DRM sysfs), with
// no vendor tools or libraries; a missing source stays unavailable.
struct SensorReading {
  static constexpr double unavailable = -1;
  double cpu_percent = unavailable;      // all CPUs, from /proc/stat
  double process_percent = unavailable;  // this process, as a share of all CPUs
  double cpu_temp = unavailable;         // degrees Celsius
  double gpu_percent = unavailable;
  double gpu_temp = unavailable;
  uint64_t ram_used = 0, ram_total = 0;  // bytes; used = MemTotal - MemAvailable
  bool ram_known = false;
  // The GPU's own memory counters (amdgpu: mem_info_vram_*), for the whole GPU rather than this process.
  uint64_t vram_used = 0, vram_total = 0;
  bool vram_known = false;
  std::string gpu_driver;  // kernel driver of the GPU device ("amdgpu", "i915", ...), empty when unknown
};
// Optional driver counters. A PCI ID must come from the renderer, never from an NVML ordinal.
struct NvidiaReading {
  double temperature = SensorReading::unavailable;
  double gpu_percent = SensorReading::unavailable;  // the whole GPU, as its memory below
  uint64_t vram_used = 0, vram_total = 0;
  bool vram_known = false;
  // The share of the processes asked about; -1 when the driver lists none of them or does not say.
  int64_t own_vram = -1;
  double own_percent = SensorReading::unavailable;
};
class NvmlSensors {
public:
  explicit NvmlSensors(const char *library = "libnvidia-ml.so.1") : library_(library) {}
  ~NvmlSensors();
  NvmlSensors(const NvmlSensors &) = delete;
  NvmlSensors &operator=(const NvmlSensors &) = delete;
  NvidiaReading sample(uint64_t now_ns, const std::string &pci, const std::set<long> &members = {});
private:
  void initialise();
  // Types defined by NVIDIA's public NVML C ABI. Deliberately link no CUDA/NVIDIA library or headers.
  struct Device;
  struct Memory { unsigned long long total, free, used; };
  struct Utilization { unsigned gpu, memory; };
  struct Process { unsigned pid; unsigned long long used; unsigned gpu_instance, compute_instance; };  // nvmlProcessInfo_v2_t
  struct ProcessLoad { unsigned pid; unsigned long long at; unsigned gpu, memory, encoder, decoder; };
  struct Cached {
    Device *device = nullptr;
    uint64_t at = 0;
    bool sampled = false;
    unsigned long long load_seen = 0;  // the driver's time of the newest per-process load read
    NvidiaReading reading;
  };
  void sample_members(Cached &device, const std::set<long> &members);
  std::string library_;
  bool tried_ = false, initialised_ = false;
  int owner_pid_ = -1;
  void *handle_ = nullptr;
  int (*shutdown_)() = nullptr;
  int (*device_by_pci_)(const char *, Device **) = nullptr;
  int (*temperature_)(Device *, int, unsigned *) = nullptr;
  int (*memory_)(Device *, Memory *) = nullptr;
  int (*utilization_)(Device *, Utilization *) = nullptr;
  int (*processes_)(Device *, unsigned *, Process *) = nullptr;
  int (*process_loads_)(Device *, ProcessLoad *, unsigned *, unsigned long long) = nullptr;
  std::map<std::string, Cached> devices_;
};
// Owns one host-only driver worker, which also looks up this process's session (session_members). A frame only tries to hand
// over the latest PCI ID or read a snapshot.
class NvmlSampler {
public:
  explicit NvmlSampler(const char *library = "libnvidia-ml.so.1");
  ~NvmlSampler();
  NvmlSampler(const NvmlSampler &) = delete;
  NvmlSampler &operator=(const NvmlSampler &) = delete;
  NvidiaReading snapshot(uint64_t now_ns, const std::string &pci);
private:
  struct State;
  std::shared_ptr<State> state_;
  int owner_pid_;
};
namespace detail {
// NVML accepts the canonical PCI domain:bus:device.function, including a full eight-digit domain.
std::string pci_bus_id(uint32_t domain, uint32_t bus, uint32_t slot, uint32_t function);
std::string canonical_pci_bus_id(const std::string &id);
struct CpuTimes {
  uint64_t busy = 0, total = 0;
};
// First "cpu " line of /proc/stat: busy excludes idle and iowait.
bool parse_cpu_stat(const std::string &text, CpuTimes &times);
// utime + stime in clock ticks from /proc/PID/stat (the command name may contain spaces and parentheses).
bool parse_process_ticks(const std::string &text, uint64_t &ticks);
// One DRM client's engine counters from /proc/PID/fdinfo (Linux "DRM client usage stats"): cumulative busy
// nanoseconds per engine (`drm-engine-<name>`) and how many engines share a name (`drm-engine-capacity-<name>`).
struct DrmEngines {
  std::string client, pdev;
  std::map<std::string, uint64_t> busy_ns, capacity;
};
// False when the text is not a DRM client (it has no drm-client-id).
bool parse_drm_engines(const std::string &fdinfo, DrmEngines &engines);
// Whether a client's drm-pdev is this sysfs device: a PCI address ends the device's path. Platform GPUs report none
// and are accepted as they are.
bool on_gpu(const std::string &pdev, const std::string &gpu_device);
// GPU busy share of a set of DRM clients (their fdinfo texts): for each engine, the busy time of every distinct client
// on the GPU since the last call, over the elapsed time and the number of engines of that name; the busiest engine
// counts (engines run concurrently). Unavailable until a second call, or when the driver exposes no counters.
class EngineLoad {
public:
  double sample(uint64_t now_ns, const std::string &gpu_device, const std::vector<std::string> &clients);
private:
  std::map<std::string, uint64_t> last_ns_;
  uint64_t last_time_ = 0;
};
// Whole degrees plausible for a die sensor, from a hwmon/thermal value in millidegrees.
bool plausible_temperature(long long millidegrees, double &celsius);
// Parent pid from /proc/PID/stat.
bool parse_parent_pid(const std::string &stat, long &parent);
// A "Name: N kB" field of /proc/PID/smaps_rollup or /proc/PID/status, in bytes. `field` includes the colon.
bool parse_kb_field(const std::string &text, const char *field, uint64_t &bytes);
// The Binder realm socket named by a /proc/PID/cmdline (NUL-separated arguments); empty outside a realm.
std::string realm_socket(const std::string &cmdline);
// The `--rootfs` in a cmdline. The launcher makes one for each app it starts, and the app's helpers run in the same one.
std::string app_rootfs(const std::string &cmdline);
}  // namespace detail
// The processes of the app `self` belongs to: those of its Binder realm in the same root filesystem (its helpers), and each
// member's descendants. Every app Asgard runs shares one realm, so the realm alone would count the other open apps too; its
// broker belongs to none of them.
std::set<long> session_members(const std::string &proc_root, long self);
// Their memory in bytes: what is in RAM, and what the kernel moved out to swap. Each process counts its proportional
// share (PSS, SwapPss), so pages they share are counted once; VmRSS and VmSwap stand in where smaps_rollup cannot be
// read. The kernel leaves swapped-out shared memory (memfds, tmpfs) out of both swap figures. Zero when nothing can be
// read. Walks every member's page tables (tens of ms for a large game), so never call it on a render path.
struct SessionMemory {
  uint64_t ram = 0, swap = 0;
};
// For each process of a full reading, how far its share was from its VmRSS and VmSwap (usually below: shared pages).
struct MemoryOffset {
  int64_t ram = 0, swap = 0;
};
using MemoryOffsets = std::map<long, MemoryOffset>;
SessionMemory session_memory(const std::string &proc_root, const std::set<long> &members, MemoryOffsets *offsets = nullptr);
// The same figures between two full readings: VmRSS and VmSwap now, moved by those offsets. The kernel keeps both as counters, so
// this walks no page tables and takes no lock the guest's mmap waits for. A process without an offset counts its shared pages in full.
SessionMemory session_memory_estimate(const std::string &proc_root, const std::set<long> &members, const MemoryOffsets &offsets);
// The fdinfo text of every DRM descriptor these processes hold; a client open twice appears twice.
std::vector<std::string> session_drm_clients(const std::string &proc_root, const std::set<long> &members);
class HostSensors {
public:
  // Roots exist so tests can read a fixture tree.
  explicit HostSensors(std::string proc_root = "/proc", std::string sys_root = "/sys");
  // Reads only the GPU's load, for the average that the next sample() gives: the driver's figure jumps about.
  void watch_gpu(const std::string &gpu_device);
  // Readings at most once per kSensorPeriodNs. `gpu_device` is the rendering GPU's sysfs
  // device directory (empty when unknown, which leaves the GPU readings unavailable).
  const SensorReading &sample(uint64_t now_ns, const std::string &gpu_device);

private:
  std::string read(const std::string &path) const;
  std::string cpu_sensor_path();
  std::string gpu_sensor_path(const std::string &device);
  double temperature(const std::string &path);
  std::string proc_, sys_;
  SensorReading reading_;
  uint64_t sample_ns_ = 0;
  detail::CpuTimes last_cpu_;
  uint64_t last_ticks_ = 0, last_ticks_ns_ = 0;
  bool have_cpu_ = false, have_ticks_ = false;
  std::string cpu_path_, gpu_path_, gpu_for_;
  bool cpu_scanned_ = false;
  detail::EngineLoad engines_;
  std::string watched_;
  double watched_sum_ = 0;
  unsigned watched_count_ = 0;
};
}  // namespace arm64emu::window_stats

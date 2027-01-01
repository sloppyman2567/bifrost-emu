#include "System/Graphics/Display/HostSensors.hpp"
#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <functional>
#include <set>
#include <vector>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace arm64emu::window_stats {
namespace detail {
std::string pci_bus_id(uint32_t domain, uint32_t bus, uint32_t slot, uint32_t function) {
  if (bus > 255 || slot > 31 || function > 7) return {};
  char id[20];
  snprintf(id, sizeof(id), "%08x:%02x:%02x.%x", domain, bus, slot, function);
  return id;
}
std::string canonical_pci_bus_id(const std::string &id) {
  if (id.size() != 12 && id.size() != 16) return {};
  const size_t domain_size = id.size() - 8;
  if (id[domain_size] != ':' || id[domain_size + 3] != ':' || id[domain_size + 6] != '.') return {};
  const char *p = id.data();
  const auto number = [p](size_t offset, size_t count, uint32_t &out) {
    const char *end = p + offset + count;
    const auto result = std::from_chars(p + offset, end, out, 16);
    return result.ec == std::errc() && result.ptr == end;
  };
  uint32_t domain, bus, slot, function;
  return number(0, domain_size, domain) && number(domain_size + 1, 2, bus) &&
         number(domain_size + 4, 2, slot) && number(domain_size + 7, 1, function)
         ? pci_bus_id(domain, bus, slot, function) : std::string{};
}
bool parse_cpu_stat(const std::string &text, CpuTimes &times) {
  std::istringstream input(text);
  std::string label;
  if (!(input >> label) || label != "cpu") return false;
  uint64_t value[8] = {};
  int count = 0;
  while (count < 8 && input >> value[count]) ++count;
  if (count < 4) return false;  // user nice system idle are the minimum
  uint64_t total = 0;
  for (int i = 0; i < count; ++i) total += value[i];
  const uint64_t idle = value[3] + (count > 4 ? value[4] : 0);  // idle + iowait
  times.total = total;
  times.busy = total - std::min(total, idle);
  return true;
}
bool parse_process_ticks(const std::string &text, uint64_t &ticks) {
  // "pid (comm) state ppid ... utime stime": comm may hold anything, so count from the last ')'.
  const auto close = text.rfind(')');
  if (close == std::string::npos) return false;
  std::istringstream input(text.substr(close + 1));
  std::string field;
  uint64_t utime = 0, stime = 0;
  for (int index = 3; input >> field; ++index) {  // the first field after ')' is field 3, state
    if (index == 14 || index == 15) {
      char *end = nullptr;
      const auto value = strtoull(field.c_str(), &end, 10);
      if (end == field.c_str() || *end) return false;
      (index == 14 ? utime : stime) = value;
      if (index == 15) { ticks = utime + stime; return true; }
    }
  }
  return false;
}
bool parse_drm_engines(const std::string &fdinfo, DrmEngines &engines) {
  engines = DrmEngines{};
  std::istringstream input(fdinfo);
  std::string line;
  bool client = false;
  while (std::getline(input, line)) {
    const auto colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string key = line.substr(0, colon);
    std::istringstream value(line.substr(colon + 1));
    if (key == "drm-client-id") { client = static_cast<bool>(value >> engines.client); continue; }
    if (key == "drm-pdev") { value >> engines.pdev; continue; }
    const bool capacity = key.rfind("drm-engine-capacity-", 0) == 0;
    if (!capacity && key.rfind("drm-engine-", 0) != 0) continue;
    uint64_t number = 0;
    std::string unit;
    if (!(value >> number)) continue;
    value >> unit;
    if (capacity ? !unit.empty() : unit != "ns") continue;  // engine times are always nanoseconds
    (capacity ? engines.capacity : engines.busy_ns)[key.substr(capacity ? 20 : 11)] = number;
  }
  return client;
}
bool on_gpu(const std::string &pdev, const std::string &gpu_device) {
  return pdev.empty() || (gpu_device.size() >= pdev.size() &&
                          !gpu_device.compare(gpu_device.size() - pdev.size(), pdev.size(), pdev));
}
double EngineLoad::sample(uint64_t now_ns, const std::string &gpu_device, const std::vector<std::string> &clients) {
  std::map<std::string, uint64_t> busy, capacity;
  std::set<std::string> seen;
  bool any = false;
  for (const auto &text : clients) {
    DrmEngines client;
    if (!parse_drm_engines(text, client) || !on_gpu(client.pdev, gpu_device)) continue;
    if (!seen.insert(client.pdev + "/" + client.client).second) continue;
    for (const auto &[engine, ns] : client.busy_ns) { busy[engine] += ns; any = true; }
    for (const auto &[engine, count] : client.capacity) capacity[engine] = std::max<uint64_t>(1, count);
  }
  double percent = SensorReading::unavailable;
  if (any && !last_ns_.empty() && now_ns > last_time_) {
    percent = 0;
    for (const auto &[engine, ns] : busy) {
      const auto before = last_ns_.find(engine);
      if (before == last_ns_.end() || ns < before->second) continue;
      const double share = 100.0 * double(ns - before->second) /
                           (double(now_ns - last_time_) * double(capacity.count(engine) ? capacity[engine] : 1));
      percent = std::max(percent, std::min(100.0, share));
    }
  }
  last_ns_ = any ? busy : std::map<std::string, uint64_t>{};
  last_time_ = now_ns;
  return percent;
}
bool plausible_temperature(long long millidegrees, double &celsius) {
  if (millidegrees < 1000 || millidegrees > 150000) return false;  // 0 means not powered or unsupported
  celsius = millidegrees / 1000.0;
  return true;
}
}  // namespace detail

static std::vector<std::string> list(const std::string &directory) {
  std::vector<std::string> names;
  if (DIR *dir = opendir(directory.c_str())) {
    while (const auto *entry = readdir(dir))
      if (entry->d_name[0] != '.') names.push_back(entry->d_name);
    closedir(dir);
  }
  std::sort(names.begin(), names.end());
  return names;
}
static std::string trimmed(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\r')) text.pop_back();
  return text;
}
static bool has_prefix(const std::string &text, const char *prefix) { return text.rfind(prefix, 0) == 0; }

void NvmlSensors::initialise() {
  tried_ = true;
  owner_pid_ = getpid();
  handle_ = dlopen(library_.c_str(), RTLD_LAZY | RTLD_LOCAL);
  if (!handle_) return;
  const auto init = reinterpret_cast<int (*)()>(dlsym(handle_, "nvmlInit_v2"));
  shutdown_ = reinterpret_cast<decltype(shutdown_)>(dlsym(handle_, "nvmlShutdown"));
  device_by_pci_ = reinterpret_cast<decltype(device_by_pci_)>(dlsym(handle_, "nvmlDeviceGetHandleByPciBusId_v2"));
  temperature_ = reinterpret_cast<decltype(temperature_)>(dlsym(handle_, "nvmlDeviceGetTemperature"));
  memory_ = reinterpret_cast<decltype(memory_)>(dlsym(handle_, "nvmlDeviceGetMemoryInfo"));
  utilization_ = reinterpret_cast<decltype(utilization_)>(dlsym(handle_, "nvmlDeviceGetUtilizationRates"));
  // Both versions fill the same record; the unversioned call of older drivers has another.
  for (const char *name : {"nvmlDeviceGetGraphicsRunningProcesses_v3", "nvmlDeviceGetGraphicsRunningProcesses_v2"})
    if (!processes_) processes_ = reinterpret_cast<decltype(processes_)>(dlsym(handle_, name));
  process_loads_ = reinterpret_cast<decltype(process_loads_)>(dlsym(handle_, "nvmlDeviceGetProcessUtilization"));
  initialised_ = init && shutdown_ && device_by_pci_ && (temperature_ || memory_) && init() == 0;
}
NvmlSensors::~NvmlSensors() {
  if (owner_pid_ != getpid()) return;
  if (initialised_) shutdown_();
  if (handle_) dlclose(handle_);
}
// The GPU memory and load of `members`. NVML lists every process with a graphics context, by its pid on the host.
void NvmlSensors::sample_members(Cached &device, const std::set<long> &members) {
  constexpr int kNotFound = 6, kTooSmall = 7;  // NVML_ERROR_NOT_FOUND, NVML_ERROR_INSUFFICIENT_SIZE
  constexpr unsigned kMost = 65536;
  if (!processes_ || members.empty()) return;
  std::vector<Process> processes;
  unsigned count = 0;
  int result = processes_(device.device, &count, nullptr);
  for (int attempt = 0; attempt < 3 && result == kTooSmall && count < kMost; ++attempt) {
    processes.assign(count + 8, {});  // more can start between the two calls
    count = static_cast<unsigned>(processes.size());
    result = processes_(device.device, &count, processes.data());
  }
  if (result) return;
  bool found = false;
  uint64_t bytes = 0;
  for (size_t i = 0; i < std::min<size_t>(count, processes.size()); ++i) {
    if (!members.count(processes[i].pid)) continue;
    if (processes[i].used > (1ULL << 50)) return;  // NVML_VALUE_NOT_AVAILABLE
    found = true;
    bytes += processes[i].used;
  }
  if (!found) return;
  device.reading.own_vram = static_cast<int64_t>(bytes);
  if (!process_loads_) return;
  std::vector<ProcessLoad> loads;
  count = 0;
  result = process_loads_(device.device, nullptr, &count, device.load_seen);
  if (result == kTooSmall && count && count < kMost) {
    loads.resize(count);
    result = process_loads_(device.device, loads.data(), &count, device.load_seen);
  }
  if (result && result != kNotFound) return;
  if (result) count = 0;  // no process was busy since the last sample
  std::map<long, ProcessLoad> newest;
  auto seen = device.load_seen;
  for (size_t i = 0; i < std::min<size_t>(count, loads.size()); ++i) {
    const auto &load = loads[i];
    // Drivers also return old and impossible records (nvtop skips the same ones).
    if (load.at <= device.load_seen || load.gpu > 100 || !members.count(load.pid)) continue;
    seen = std::max(seen, load.at);
    auto &latest = newest[load.pid];
    if (load.at > latest.at) latest = load;
  }
  device.load_seen = seen;
  double percent = 0;
  for (const auto &[pid, load] : newest) percent += load.gpu;
  device.reading.own_percent = std::min(100.0, percent);
}
NvidiaReading NvmlSensors::sample(uint64_t now_ns, const std::string &pci, const std::set<long> &members) {
  // An unavailable/ambiguous renderer must not even load the library.
  if (pci.empty()) return {};
  const auto id = detail::canonical_pci_bus_id(pci);
  if (id.empty()) return {};
  if (!tried_) initialise();
  // Do not call back into an inherited driver library from a guest fork.
  if (!initialised_ || owner_pid_ != getpid()) return {};
  auto &device = devices_[id];
  if (device.sampled && now_ns - device.at < kSensorPeriodNs) return device.reading;
  device.at = now_ns;
  device.sampled = true;
  device.reading = {};
  if (!device.device) {
    Device *matched = nullptr;
    if (device_by_pci_(id.c_str(), &matched) != 0 || !matched) return {};
    device.device = matched;
  }
  unsigned temp = 0;
  Memory memory{};
  const bool got_temp = temperature_ && temperature_(device.device, 0 /* NVML_TEMPERATURE_GPU */, &temp) == 0;
  const bool got_memory = memory_ && memory_(device.device, &memory) == 0;
  if (got_temp) detail::plausible_temperature(static_cast<long long>(temp) * 1000, device.reading.temperature);
  if (got_memory && memory.total && memory.used <= memory.total && memory.free == memory.total - memory.used) {
    device.reading.vram_used = memory.used;
    device.reading.vram_total = memory.total;
    device.reading.vram_known = true;
  }
  Utilization load{};
  if (utilization_ && utilization_(device.device, &load) == 0 && load.gpu <= 100) device.reading.gpu_percent = load.gpu;
  sample_members(device, members);
  // Handle loss or removal: retry this GPU by the same PCI ID at the next sample, never use another one.
  if (!got_temp && !got_memory) device.device = nullptr;
  return device.reading;
}

struct NvmlSampler::State {
  struct Request {
    uint64_t serial = 0, at = 0;
    std::string pci;
  };
  std::mutex mutex;
  std::condition_variable wake;
  Request latest;
  bool pending = false, stopping = false;
  Request completed;
  NvidiaReading reading;
};

NvmlSampler::NvmlSampler(const char *library) : state_(std::make_shared<State>()), owner_pid_(getpid()) {
  // Like the session-RAM sampler: host workers and driver threads inherit a blocked guest signal mask.
  sigset_t all, previous;
  sigfillset(&all);
  if (pthread_sigmask(SIG_SETMASK, &all, &previous) != 0) { state_.reset(); return; }
  try {
    std::thread([state = state_, name = std::string(library)] {
      NvmlSensors driver(name.c_str());
      std::set<long> members;
      uint64_t members_at = 0;
      for (;;) {
        State::Request work;
        {
          std::unique_lock lock(state->mutex);
          state->wake.wait(lock, [&] { return state->pending || state->stopping; });
          if (state->stopping) break;
          work = state->latest;
          state->pending = false;
        }
        // Loading/initialising NVML and all driver calls stay outside the snapshot lock.
        if (members.empty() || work.at - members_at >= 5000000000ULL) {
          members = session_members("/proc", getpid());
          members_at = work.at;
        }
        const auto reading = driver.sample(work.at, work.pci, members);
        {
          std::lock_guard lock(state->mutex);
          if (state->latest.serial == work.serial) {
            state->completed = std::move(work);
            state->reading = reading;
          }
        }
      }
    }).detach();
  } catch (const std::system_error &) {
    state_.reset();  // Stats are optional even if the host cannot start a worker.
  }
  pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}

NvmlSampler::~NvmlSampler() {
  if (!state_ || owner_pid_ != getpid()) return;
  {
    std::lock_guard lock(state_->mutex);
    state_->stopping = true;
  }
  state_->wake.notify_one();
  // The worker owns its state and driver. Never join it: an ioctl in NVIDIA's library could be stuck.
}

NvidiaReading NvmlSampler::snapshot(uint64_t now_ns, const std::string &pci) {
  if (!state_ || owner_pid_ != getpid() || pci.empty()) return {};
  std::unique_lock lock(state_->mutex, std::try_to_lock);
  if (!lock.owns_lock()) return {};
  const auto &last = state_->latest;
  const bool changed = last.pci != pci;
  if (changed || !last.serial || now_ns - last.at >= kSensorPeriodNs) {
    state_->latest = {last.serial + 1, now_ns, pci};
    state_->pending = true;  // supersedes, rather than enqueueing behind, any unclaimed request
  }
  const auto &done = state_->completed;
  const auto reading = done.serial && done.pci == pci && now_ns - done.at <= 2000000000ULL
                       ? state_->reading : NvidiaReading{};
  const bool wake = state_->pending;
  lock.unlock();
  if (wake) state_->wake.notify_one();
  return reading;
}

HostSensors::HostSensors(std::string proc_root, std::string sys_root)
    : proc_(std::move(proc_root)), sys_(std::move(sys_root)) {}

namespace detail {
bool parse_parent_pid(const std::string &stat, long &parent) {
  // "pid (comm) state ppid ...": comm may hold anything, so count from the last ')'.
  const auto close = stat.rfind(')');
  if (close == std::string::npos) return false;
  char state = 0;
  return sscanf(stat.c_str() + close + 1, " %c %ld", &state, &parent) == 2;
}
bool parse_kb_field(const std::string &text, const char *field, uint64_t &bytes) {
  const std::string name = field;
  for (size_t at = 0; at < text.size();) {
    if (!text.compare(at, name.size(), name)) {
      char *end = nullptr;
      const char *value = text.c_str() + at + name.size();
      const auto kb = strtoull(value, &end, 10);
      if (end == value) return false;
      bytes = kb * 1024;
      return true;
    }
    const auto next = text.find('\n', at);
    if (next == std::string::npos) break;
    at = next + 1;
  }
  return false;
}
// The value of the first of these options in a /proc/PID/cmdline; empty without one.
static std::string option_value(const std::string &cmdline, std::initializer_list<const char *> options) {
  bool next_is_value = false;
  for (size_t at = 0; at < cmdline.size();) {
    auto end = cmdline.find('\0', at);
    if (end == std::string::npos) end = cmdline.size();
    const std::string argument = cmdline.substr(at, end - at);
    if (next_is_value) return argument;
    next_is_value = std::find(options.begin(), options.end(), argument) != options.end();
    at = end + 1;
  }
  return {};
}
std::string realm_socket(const std::string &cmdline) {
  return option_value(cmdline, {"--android-binder-broker", "--asgard-broker"});
}
std::string app_rootfs(const std::string &cmdline) { return option_value(cmdline, {"--rootfs"}); }
}  // namespace detail

// Plain read(2): the sampler thread may still be running while the process's static objects are destroyed, and a
// /proc entry that vanishes mid-read makes an ifstream throw ios_base::failure where a short read is correct.
static std::string read_proc_file(const std::string &path, size_t limit = 1048576) {
  std::string text;
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return text;
  char buffer[4096];
  for (ssize_t got; text.size() < limit && (got = ::read(fd, buffer, sizeof(buffer))) > 0;)
    text.append(buffer, size_t(got));
  close(fd);
  return text;
}

static std::string read_member_file(const std::string &proc_root, long pid, const char *name) {
  return read_proc_file(proc_root + "/" + std::to_string(pid) + "/" + name);
}

std::set<long> session_members(const std::string &proc_root, long self) {
  const auto file = [&](long pid, const char *name) { return read_member_file(proc_root, pid, name); };
  DIR *dir = opendir(proc_root.c_str());
  if (!dir) return {};
  const std::string own = file(self, "cmdline"), realm = detail::realm_socket(own), rootfs = detail::app_rootfs(own);
  std::set<long> members{self};
  std::map<long, long> parents;
  while (const dirent *entry = readdir(dir)) {
    const std::string name = entry->d_name;
    if (name.empty() || !std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
    const long pid = strtol(name.c_str(), nullptr, 10);
    long parent = 0;
    if (detail::parse_parent_pid(file(pid, "stat"), parent)) parents[pid] = parent;
    if (realm.empty()) continue;
    const std::string cmdline = file(pid, "cmdline");
    if (detail::realm_socket(cmdline) == realm && detail::app_rootfs(cmdline) == rootfs) members.insert(pid);
  }
  closedir(dir);
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto &[pid, parent] : parents)
      if (members.count(parent) && members.insert(pid).second) grew = true;
  }
  return members;
}

static bool parse_memory(const std::string &text, const char *ram, const char *swap, SessionMemory &memory) {
  if (!detail::parse_kb_field(text, ram, memory.ram)) return false;
  if (!detail::parse_kb_field(text, swap, memory.swap)) memory.swap = 0;
  return true;
}

SessionMemory session_memory(const std::string &proc_root, const std::set<long> &members, MemoryOffsets *offsets) {
  SessionMemory total;
  if (offsets) offsets->clear();
  for (const long pid : members) {
    SessionMemory share, counters;
    const bool shared = parse_memory(read_member_file(proc_root, pid, "smaps_rollup"), "Pss:", "SwapPss:", share);
    const bool counted = (!shared || offsets) &&
                         parse_memory(read_member_file(proc_root, pid, "status"), "VmRSS:", "VmSwap:", counters);
    if (!shared) share = counters;
    total.ram += share.ram;
    total.swap += share.swap;
    if (offsets && counted)
      (*offsets)[pid] = {int64_t(share.ram) - int64_t(counters.ram), int64_t(share.swap) - int64_t(counters.swap)};
  }
  return total;
}

SessionMemory session_memory_estimate(const std::string &proc_root, const std::set<long> &members, const MemoryOffsets &offsets) {
  SessionMemory total;
  for (const long pid : members) {
    SessionMemory counters;
    if (!parse_memory(read_member_file(proc_root, pid, "status"), "VmRSS:", "VmSwap:", counters)) continue;
    const auto found = offsets.find(pid);
    const MemoryOffset offset = found == offsets.end() ? MemoryOffset{} : found->second;
    total.ram += uint64_t(std::max<int64_t>(0, int64_t(counters.ram) + offset.ram));
    total.swap += uint64_t(std::max<int64_t>(0, int64_t(counters.swap) + offset.swap));
  }
  return total;
}

// The DRM descriptors among one process's open files. Only character devices are read: a game holds hundreds of others.
static void add_drm_clients(const std::string &process, std::vector<std::string> &clients) {
  for (const auto &name : list(process + "/fdinfo")) {
    struct stat st{};
    if (!stat((process + "/fd/" + name).c_str(), &st) && !S_ISCHR(st.st_mode)) continue;
    auto text = read_proc_file(process + "/fdinfo/" + name, 65536);
    if (text.find("drm-client-id") != std::string::npos) clients.push_back(std::move(text));
  }
}

std::vector<std::string> session_drm_clients(const std::string &proc_root, const std::set<long> &members) {
  std::vector<std::string> clients;
  for (const long pid : members) add_drm_clients(proc_root + "/" + std::to_string(pid), clients);
  return clients;
}

std::string HostSensors::read(const std::string &path) const {
  return read_proc_file(path, 65536);
}

// The temperature file of a hwmon directory: the first label in `labels` that exists, else the first input.
static std::string pick_hwmon_input(const std::string &hwmon, const std::vector<const char *> &labels,
                                    const std::function<std::string(const std::string &)> &read) {
  const auto files = list(hwmon);
  for (const char *wanted : labels)
    for (const auto &name : files) {
      if (!has_prefix(name, "temp") || name.size() < 11 || name.compare(name.size() - 6, 6, "_label")) continue;
      if (trimmed(read(hwmon + "/" + name)) == wanted)
        return hwmon + "/" + name.substr(0, name.size() - 6) + "_input";
    }
  for (const auto &name : files)
    if (has_prefix(name, "temp") && name.size() > 6 && !name.compare(name.size() - 6, 6, "_input"))
      return hwmon + "/" + name;
  return {};
}

std::string HostSensors::cpu_sensor_path() {
  const auto reader = [this](const std::string &path) { return read(path); };
  // Package-level sensors by driver: AMD (k10temp, zenpower), Intel (coretemp), common ARM boards.
  static const char *drivers[] = {"k10temp", "zenpower", "coretemp", "cpu_thermal", "soc_thermal",
                                  "cpu-thermal", "acpitz"};
  static const std::vector<const char *> labels = {"Tdie", "Package id 0", "Tctl", "CPU", "SoC"};
  const auto hwmons = list(sys_ + "/class/hwmon");
  for (const char *driver : drivers)
    for (const auto &hwmon : hwmons) {
      const std::string base = sys_ + "/class/hwmon/" + hwmon;
      if (trimmed(read(base + "/name")) != driver) continue;
      auto path = pick_hwmon_input(base, labels, reader);
      if (!path.empty()) return path;
    }
  for (const auto &zone : list(sys_ + "/class/thermal")) {
    if (!has_prefix(zone, "thermal_zone")) continue;
    const std::string type = trimmed(read(sys_ + "/class/thermal/" + zone + "/type"));
    if (type == "x86_pkg_temp" || type == "cpu-thermal" || type == "soc-thermal")
      return sys_ + "/class/thermal/" + zone + "/temp";
  }
  return {};
}

std::string HostSensors::gpu_sensor_path(const std::string &device) {
  const auto reader = [this](const std::string &path) { return read(path); };
  static const std::vector<const char *> labels = {"edge"};
  for (const auto &hwmon : list(device + "/hwmon")) {
    auto path = pick_hwmon_input(device + "/hwmon/" + hwmon, labels, reader);
    if (!path.empty()) return path;
  }
  return {};
}

double HostSensors::temperature(const std::string &path) {
  if (path.empty()) return SensorReading::unavailable;
  double celsius = 0;
  const auto text = trimmed(read(path));
  char *end = nullptr;
  const long long value = strtoll(text.c_str(), &end, 10);
  if (!text.empty() && !*end && detail::plausible_temperature(value, celsius)) return celsius;
  return SensorReading::unavailable;
}

void HostSensors::watch_gpu(const std::string &gpu_device) {
  if (gpu_device != watched_) { watched_ = gpu_device; watched_sum_ = 0; watched_count_ = 0; }
  if (gpu_device.empty()) return;
  const auto busy = trimmed(read(gpu_device + "/gpu_busy_percent"));  // amdgpu
  char *end = nullptr;
  const long value = strtol(busy.c_str(), &end, 10);
  if (!busy.empty() && !*end && value >= 0 && value <= 100) { watched_sum_ += double(value); ++watched_count_; }
}
const SensorReading &HostSensors::sample(uint64_t now_ns, const std::string &gpu_device) {
  if (sample_ns_ && now_ns - sample_ns_ < kSensorPeriodNs) return reading_;
  SensorReading next;
  detail::CpuTimes cpu;
  if (detail::parse_cpu_stat(read(proc_ + "/stat"), cpu)) {
    if (have_cpu_ && cpu.total > last_cpu_.total)
      next.cpu_percent = 100.0 * double(cpu.busy - std::min(cpu.busy, last_cpu_.busy)) / double(cpu.total - last_cpu_.total);
    last_cpu_ = cpu;
    have_cpu_ = true;
  }
  uint64_t ticks = 0;
  if (detail::parse_process_ticks(read(proc_ + "/self/stat"), ticks)) {
    const long rate = sysconf(_SC_CLK_TCK), cpus = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    if (have_ticks_ && now_ns > last_ticks_ns_ && rate > 0 && ticks >= last_ticks_)
      next.process_percent = 100.0 * (double(ticks - last_ticks_) / double(rate)) /
                             ((now_ns - last_ticks_ns_) / 1e9) / double(cpus);
    last_ticks_ = ticks; last_ticks_ns_ = now_ns; have_ticks_ = true;
  }
  uint64_t total = 0, available = 0;
  std::istringstream meminfo(read(proc_ + "/meminfo"));
  for (std::string key, unit; meminfo >> key;) {
    uint64_t kb = 0;
    if (!(meminfo >> kb)) { meminfo.clear(); }
    std::getline(meminfo, unit);
    if (key == "MemTotal:") total = kb * 1024;
    else if (key == "MemAvailable:") available = kb * 1024;
  }
  if (total && available <= total) { next.ram_total = total; next.ram_used = total - available; next.ram_known = true; }
  if (!cpu_scanned_) { cpu_path_ = cpu_sensor_path(); cpu_scanned_ = true; }
  next.cpu_temp = temperature(cpu_path_);
  if (gpu_device != gpu_for_) { gpu_path_ = gpu_device.empty() ? std::string() : gpu_sensor_path(gpu_device); gpu_for_ = gpu_device; }
  if (!gpu_device.empty()) {
    char driver[256];
    const ssize_t length = readlink((gpu_device + "/driver").c_str(), driver, sizeof(driver) - 1);
    if (length > 0) {
      const std::string link(driver, static_cast<size_t>(length));
      next.gpu_driver = link.substr(link.rfind('/') == std::string::npos ? 0 : link.rfind('/') + 1);
    }
    const auto counter = [&](const char *name, uint64_t &value) {
      const auto text = trimmed(read(gpu_device + "/" + name));
      char *end = nullptr;
      const auto number = strtoull(text.c_str(), &end, 10);
      if (text.empty() || *end) return false;
      value = number;
      return true;
    };
    uint64_t used = 0, total = 0;
    if (counter("mem_info_vram_total", total) && counter("mem_info_vram_used", used) && total && used <= total) {
      next.vram_total = total; next.vram_used = used; next.vram_known = true;
    }
    next.gpu_temp = temperature(gpu_path_);
    if (gpu_device != watched_ || !watched_count_) watch_gpu(gpu_device);
    if (watched_count_) next.gpu_percent = watched_sum_ / watched_count_;
    watched_sum_ = 0; watched_count_ = 0;
    // No usage file (not amdgpu): the kernel's per-process engine times, as Intel and other drivers report.
    if (next.gpu_percent < 0) {
      std::vector<std::string> clients;
      add_drm_clients(proc_ + "/self", clients);
      next.gpu_percent = engines_.sample(now_ns, gpu_device, clients);
    }
  }
  reading_ = next;
  sample_ns_ = now_ns;
  return reading_;
}
}  // namespace arm64emu::window_stats

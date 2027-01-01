// Benchmark.cpp — a recording of a game's frame times, started and stopped in its window (WindowStats.cpp).
#include "System/Graphics/Display/Benchmark.hpp"
#include "Bifrost/Version.hpp"
#include "System/Core/FrameTrace.hpp"
#include "System/Graphics/Display/StatsOverlay.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>

namespace arm64emu::window_stats {
namespace {
uint64_t cpu_time(clockid_t clock) {
  timespec t{};
  return clock_gettime(clock, &t) ? 0 : uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}
// Each thread of this process with its CPU time in nanoseconds. The clock's number is the one pthread_getcpuclockid makes from a
// thread id (Linux's CPUCLOCK_PERTHREAD_MASK | CPUCLOCK_SCHED).
std::map<int, uint64_t> thread_times() {
  std::map<int, uint64_t> times;
  std::error_code error;
  for (std::filesystem::directory_iterator it("/proc/self/task", error), end; !error && it != end; it.increment(error)) {
    const int tid = std::atoi(it->path().filename().c_str());
    if (tid > 0) times[tid] = cpu_time(static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6));
  }
  return times;
}
std::string thread_name(int tid) {
  std::ifstream file("/proc/self/task/" + std::to_string(tid) + "/comm");
  std::string name;
  std::getline(file, name);
  return name;
}
std::string json_quoted(const std::string &text) {
  std::string out = "\"";
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if (byte < 0x20) { char code[8]; snprintf(code, sizeof(code), "\\u%04x", byte); out += code; }
    else out += c;
  }
  return out + '"';
}
std::string number(double value, int digits = 2) {
  char text[48];
  snprintf(text, sizeof(text), "%.*f", digits, std::isfinite(value) ? value : 0);
  return text;
}
// The frame rate that one in `one_in` frames falls to or below, as MangoHud has it (fps_metrics.h). `slowest` is sorted, the longest
// first; with fewer frames than that it is the longest one's.
double low_rate(const std::vector<float> &slowest, size_t one_in) {
  const double ms = slowest[std::max<size_t>(1, slowest.size() / one_in) - 1];
  return ms > 0 ? 1000 / ms : 0;
}
}  // namespace

void summarize(BenchmarkResult &r) {
  if (r.frame_ms.empty()) return;
  std::vector<float> slowest = r.frame_ms;
  std::sort(slowest.begin(), slowest.end(), std::greater<>());
  double sum = 0;
  for (const float ms : slowest) sum += ms;
  const auto over = [&](float limit) {
    return static_cast<unsigned>(std::count_if(slowest.begin(), slowest.end(), [&](float ms) { return ms > limit; }));
  };
  r.seconds = sum / 1000;
  r.fps = sum > 0 ? 1000 * slowest.size() / sum : 0;
  r.low_1 = low_rate(slowest, 100);
  r.low_01 = low_rate(slowest, 1000);
  r.longest_ms = slowest.front();
  r.over_25 = over(25); r.over_50 = over(50); r.over_100 = over(100);
}

void Benchmark::begin(uint64_t now, const std::string &folder) {
  const std::time_t time = std::time(nullptr);
  std::tm local{};
  char text[32] = {};
  if (localtime_r(&time, &local)) std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
  result_.started = text;
  result_.file = benchmark_path(folder, result_.started);
  threads_ = thread_times();
  process_ns_ = cpu_time(CLOCK_PROCESS_CPUTIME_ID);
  begin_ns_ = std::max<uint64_t>(now, 1);
}
void Benchmark::frame(uint64_t now) {
  if (!recording()) return;
  // The first frame, and one after the window was hidden, only starts the clock. A long gap in a visible window is a freeze and counts.
  if (last_ns_ && !hidden_) {
    result_.frame_ms.push_back(static_cast<float>((now - last_ns_) / 1e6));
    frame_trace::frame(last_ns_, now);
  }
  last_ns_ = now;
  hidden_ = false;
}
void Benchmark::hidden() {
  if (recording() && last_ns_ && !hidden_) { hidden_ = true; ++result_.pauses; }
}
void Benchmark::sample(const OverlayStats &s) {
  auto &r = result_;
  r.app = s.app; r.backend = s.backend; r.cpu_name = s.cpu_name; r.gpu_name = s.gpu_name; r.spoofed_gpu = s.spoofed_gpu;
  r.width = s.width; r.height = s.height;
  r.ram = std::max(r.ram, s.emulator_ram);
  r.vram = std::max(r.vram, s.emulator_vram);
  if (!recording()) return;
  if (s.sensors.cpu_percent >= 0) { cpu_sum_ += s.sensors.cpu_percent; ++cpu_samples_; }
  if (s.sensors.gpu_percent >= 0) { gpu_sum_ += s.sensors.gpu_percent; ++gpu_samples_; }
}
BenchmarkResult Benchmark::finish() {
  BenchmarkResult r = std::move(result_);
  summarize(r);
  if (!recording() || r.frame_ms.empty()) return r;
  const double frames = static_cast<double>(r.frame_ms.size()), ms = 1e6 * frames;
  r.process_ms = (cpu_time(CLOCK_PROCESS_CPUTIME_ID) - process_ns_) / ms;
  uint64_t most = 0;
  int busiest = 0;
  for (const auto &[tid, time] : thread_times()) {
    const auto before = threads_.find(tid);  // a thread that is new since then counts in full
    const uint64_t start = before == threads_.end() ? 0 : before->second, used = time > start ? time - start : 0;
    if (used > most) { most = used; busiest = tid; }
  }
  if (busiest) { r.busiest_thread = thread_name(busiest); r.busiest_ms = most / ms; }
  if (cpu_samples_) r.cpu_percent = cpu_sum_ / cpu_samples_;
  if (gpu_samples_) r.gpu_percent = gpu_sum_ / gpu_samples_;
  return r;
}

std::string benchmark_json(const BenchmarkResult &r, const std::string &launch) {
  std::string out = "{\n  \"format\": 2,\n  \"bifrost\": " + json_quoted(VERSION);
  const auto text = [&](const char *key, const std::string &value) { out += std::string(",\n  \"") + key + "\": " + json_quoted(value); };
  const auto figure = [&](const char *key, const std::string &value) { out += std::string(",\n  \"") + key + "\": " + value; };
  const auto known = [&](const char *key, double value, int digits) { figure(key, value < 0 ? "null" : number(value, digits)); };
  text("started", r.started); text("app", r.app); text("backend", r.backend);
  text("cpu", r.cpu_name); text("gpu", r.gpu_name); text("spoofed_gpu", r.spoofed_gpu);
  figure("window", "[" + std::to_string(r.width) + ", " + std::to_string(r.height) + "]");
  figure("seconds", number(r.seconds)); figure("frames", std::to_string(r.frame_ms.size()));
  figure("fps", number(r.fps)); figure("low_1", number(r.low_1)); figure("low_01", number(r.low_01));
  figure("longest_ms", number(r.longest_ms));
  figure("over_25", std::to_string(r.over_25)); figure("over_50", std::to_string(r.over_50)); figure("over_100", std::to_string(r.over_100));
  figure("pauses", std::to_string(r.pauses));
  text("busiest_thread", r.busiest_thread);
  known("busiest_ms", r.busiest_ms, 3); known("process_ms", r.process_ms, 3);
  known("cpu_percent", r.cpu_percent, 1); known("gpu_percent", r.gpu_percent, 1);
  figure("ram", std::to_string(r.ram)); figure("vram", r.vram < 0 ? "null" : std::to_string(r.vram));
  text("launch", launch);
  figure("profile", r.profile ? "true" : "false");
  if (r.first_picture_ms >= 0) figure("first_picture_ms", number(r.first_picture_ms, 1));
  if (!r.held_up.empty()) figure("held_up", r.held_up);
  out += ",\n  \"frame_ms\": [";
  for (size_t i = 0; i < r.frame_ms.size(); ++i) out += (i ? "," : "") + number(r.frame_ms[i]);
  return out + "]\n}\n";
}
std::string benchmark_path(const std::string &folder, const std::string &started) {
  if (folder.empty()) return {};
  std::error_code error;
  std::string name = started;
  std::replace(name.begin(), name.end(), ' ', '_');
  std::replace(name.begin(), name.end(), ':', '-');
  std::string path = folder + "/" + name + ".json";
  for (int n = 2; std::filesystem::exists(path, error); ++n) path = folder + "/" + name + "_" + std::to_string(n) + ".json";
  return path;
}
bool save_benchmark(BenchmarkResult &r, const std::string &folder, const std::string &launch) {
  const std::string path = r.file.empty() ? benchmark_path(folder, r.started) : r.file;
  if (path.empty()) return false;
  std::error_code error;
  std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
  // Under another name until it is complete, so a listing never sees half a file.
  const std::string partial = path + ".part";
  std::ofstream file(partial, std::ios::trunc);
  file << benchmark_json(r, launch);
  file.close();
  if (file) std::filesystem::rename(partial, path, error);
  if (!file || error) {
    std::error_code ignored;
    std::filesystem::remove(partial, ignored);
    return false;
  }
  r.file = path;
  return true;
}
}  // namespace arm64emu::window_stats

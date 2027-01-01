#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace arm64emu::window_stats {
struct OverlayStats;
// What a recording of a game's frames says, and the frames themselves. CPU times are per frame; -1 when unknown.
struct BenchmarkResult {
  std::string started;  // local time, "2026-12-24 07:12:33"
  std::string file;     // where it was saved; empty: nowhere
  std::string app, backend, cpu_name, gpu_name, spoofed_gpu;
  int width = 0, height = 0;
  double seconds = 0;  // the frames' times added up
  double fps = 0;
  double low_1 = 0, low_01 = 0;  // the frame rate that 1% and 0.1% of the frames fall to or below
  double longest_ms = 0;
  // 25 ms: a frame that missed its turn on a 60 Hz screen, where frames take 16.7 or 33.3 ms.
  unsigned over_25 = 0, over_50 = 0, over_100 = 0;
  unsigned pauses = 0;  // times the window was hidden; the frame after each has no time
  std::string busiest_thread;
  double busiest_ms = -1, process_ms = -1;
  double cpu_percent = -1, gpu_percent = -1;  // the whole computer's, averaged
  uint64_t ram = 0;
  int64_t vram = -1;  // the emulator's, the most seen
  std::vector<float> frame_ms;
  // A profile (Shift and F9) also says what held the frames up and which code ran, a JSON object (Core/FrameTrace.hpp). That takes
  // work while it records, so its figures are not for comparing with a benchmark's.
  bool profile = false;
  std::string held_up;  // may be empty
  double first_picture_ms = -1;  // from the program's start, in a profile that began with it; not among the frames
};
// Fills in the figures that follow from `frame_ms`.
void summarize(BenchmarkResult &result);
// The file's text. `launch` is what the launcher said about the run (BIFROST_BENCHMARK_LAUNCH), kept as one string.
std::string benchmark_json(const BenchmarkResult &result, const std::string &launch);
// A name in `folder` that no recording has yet, for one that started at `started`; empty without a folder.
std::string benchmark_path(const std::string &folder, const std::string &started);
// Writes it to `result.file`, or to a new file in `folder` when that is empty, and sets `result.file`; false when that failed. The
// file is replaced in one step, so it is always a whole recording.
bool save_benchmark(BenchmarkResult &result, const std::string &folder, const std::string &launch);

// A recording. It is armed first and begins once the figures around it have been read, so that work is not in it.
class Benchmark {
 public:
  // After this long it ends by itself: a forgotten recording must not grow without end.
  static constexpr uint64_t kLongestNs = 30ull * 60 * 1000000000;
  explicit Benchmark(bool profile = false) { result_.profile = profile; }
  bool profile() const { return result_.profile; }
  bool recording() const { return begin_ns_ != 0; }
  bool has_frames() const { return !result_.frame_ms.empty(); }
  uint64_t elapsed(uint64_t now) const { return begin_ns_ ? now - begin_ns_ : 0; }
  void begin(uint64_t now, const std::string &folder = {});  // chooses the file in `folder`
  void frame(uint64_t now);
  void first_picture(double ms) { result_.first_picture_ms = ms; }
  void hidden();  // the window is out of sight: the game may stop drawing
  void sample(const OverlayStats &stats);
  BenchmarkResult finish();

 private:
  uint64_t begin_ns_ = 0, last_ns_ = 0, process_ns_ = 0;
  bool hidden_ = false;
  std::map<int, uint64_t> threads_;  // CPU time of each thread when it began
  double cpu_sum_ = 0, gpu_sum_ = 0;
  unsigned cpu_samples_ = 0, gpu_samples_ = 0;
  BenchmarkResult result_;
};
}  // namespace arm64emu::window_stats

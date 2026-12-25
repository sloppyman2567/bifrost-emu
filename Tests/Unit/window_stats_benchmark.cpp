// The benchmark recorder: the figures it takes from known frame times, what counts as a frame, its file, and a recording started and
// ended in a native window, with the panel it shows while the statistics are off.
#include "System/Graphics/Display/Benchmark.hpp"
#include "System/Graphics/Display/WindowStats.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <pthread.h>
#include <thread>
#include <vector>
using namespace arm64emu::window_stats;
static bool near(double a, double b, double by = 0.01) { return std::abs(a - b) <= by; }
static double figure(const std::string &json, const char *key) {
  const auto at = json.find(std::string("\"") + key + "\": ");
  assert(at != std::string::npos);
  return std::atof(json.c_str() + at + std::string(key).size() + 4);
}
static void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
int main(int argc, char **argv) {
  assert(argc == 2);
  const std::string folder = std::string(argv[1]) + "/runs";
  for (const char *name : {"BIFROST_WINDOW_STATS", "BIFROST_WINDOW_STATS_TITLE", "BIFROST_WINDOW_STATS_WINDOW", "BIFROST_WINDOW_STATS_OVERLAY"})
    setenv(name, "0", 1);
  setenv("BIFROST_BENCHMARK_DIR", folder.c_str(), 1);
  setenv("BIFROST_BENCHMARK_LAUNCH", "{\"package\": \"a.b\"}", 1);
  {
    // 990 frames of 10 ms, nine of 40 and one of 110: the tenth slowest is the 1% low, the slowest the 0.1% low.
    BenchmarkResult r;
    r.frame_ms.assign(990, 10);
    r.frame_ms.insert(r.frame_ms.begin() + 500, 9, 40);
    r.frame_ms.insert(r.frame_ms.begin() + 100, 110);
    summarize(r);
    assert(near(r.seconds, 10.37) && near(r.fps, 1000 / 10.37) && near(r.low_1, 25) && near(r.low_01, 1000.0 / 110));
    assert(r.longest_ms == 110 && r.over_25 == 10 && r.over_50 == 1 && r.over_100 == 1);
    BenchmarkResult few;
    few.frame_ms = {20, 25};
    summarize(few);
    assert(near(few.low_1, 40) && near(few.low_01, 40) && few.over_25 == 0);
    BenchmarkResult none;
    summarize(none);
    assert(none.fps == 0 && benchmark_json(none, "").find("\"frame_ms\": []") != std::string::npos);
  }
  {
    // Nothing counts before it begins. The first frame starts the clock, a freeze in sight counts, time out of sight does not.
    constexpr uint64_t ms = 1000000;
    Benchmark b;
    b.frame(5 * ms);
    assert(!b.recording() && b.elapsed(9 * ms) == 0);
    b.begin(100 * ms);
    b.frame(110 * ms);
    b.frame(120 * ms);
    b.frame(3120 * ms);
    b.hidden();
    b.hidden();
    b.frame(60000 * ms);
    b.frame(60020 * ms);
    const BenchmarkResult r = b.finish();
    assert(r.frame_ms.size() == 3 && r.frame_ms[0] == 10 && r.frame_ms[1] == 3000 && r.frame_ms[2] == 20 && r.pauses == 1);
  }
  int key = 0;
  WindowInfo info;
  info.title = "A \"game\"\n"; info.w = 1920; info.h = 1080; info.visible = true;
  OverlayImage image;
  toggle_benchmark(&key);  // before the first frame: nothing to record
  note_present(&key, "Test");
  update_native(&key, info);
  assert(!overlay_native(&key, image));  // the statistics are off
  toggle_benchmark(&key);
  update_native(&key, info);
  assert(overlay_native(&key, image) && image.w > 0);  // "REC"
  // It begins once the session's memory has been read, after two seconds at the latest.
  for (int i = 0; i < 9; ++i) { sleep_ms(260); update_native(&key, info); }
  std::thread busy([] {
    pthread_setname_np(pthread_self(), "busy one");
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300); std::chrono::steady_clock::now() < until;) {}
    sleep_ms(400);  // alive when the recording ends
  });
  for (int i = 0; i < 31; ++i) { sleep_ms(10); note_present(&key, "Test"); }
  toggle_benchmark(&key);
  update_native(&key, info);
  assert(overlay_native(&key, image) && image.w > 0);  // the result
  busy.join();
  std::string text;
  int files = 0;
  for (const auto &entry : std::filesystem::directory_iterator(folder)) {
    std::ifstream file(entry.path());
    text.assign(std::istreambuf_iterator<char>(file), {});
    assert(entry.path().extension() == ".json");
    ++files;
  }
  assert(files == 1);
  for (const char *part : {"\"frames\": 30", "\"backend\": \"Test\"", "\"app\": \"A \\\"game\\\"\\u000a\"", "\"window\": [1920, 1080]",
                           "\"busiest_thread\": \"busy one\"", "\"launch\": \"{\\\"package\\\": \\\"a.b\\\"}\""})
    assert(text.find(part) != std::string::npos || (fprintf(stderr, "missing %s in %s\n", part, text.c_str()), false));
  // Closing the window ends a recording and saves it; one that never saw a second frame leaves no file.
  // Memory taken while it records is in its figure.
  const double before = figure(text, "ram");
  toggle_benchmark(&key);
  update_native(&key, info);
  constexpr size_t taken = 200000000;
  const std::vector<char> memory(taken, 1);
  for (int i = 0; i < 9; ++i) { sleep_ms(260); note_present(&key, "Test"); update_native(&key, info); }
  forget(&key);
  double most = 0;
  for (const auto &entry : std::filesystem::directory_iterator(folder)) {
    std::ifstream file(entry.path());
    most = std::max(most, figure({std::istreambuf_iterator<char>(file), {}}, "ram"));
  }
  assert(before > 0 && most > before + 0.9 * taken && memory.back() == 1);
  note_present(&key, "Test");
  toggle_benchmark(&key);
  forget(&key);
  files = 0;
  for (const auto &entry : std::filesystem::directory_iterator(folder)) { (void)entry; ++files; }
  assert(files == 2);
  puts("window_stats benchmark: PASS");
}

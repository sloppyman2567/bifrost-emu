// A profile's CPU time: samples land in the function and the thread that ran, in proportion, a thread that started later is seen
// (CpuSampler), and they get the function's name and count as slow in a slow frame only (CpuProfile, FunctionNames).
#include "System/Core/CpuProfile.hpp"
#include "System/Core/FunctionNames.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <unistd.h>
using namespace arm64emu;
using Clock = std::chrono::steady_clock;
static volatile double sink;
// Aligned and without clones, so that an address within 512 bytes of the start is this function's.
__attribute__((noinline, noclone, aligned(512))) static void physics(int n) { for (int i = 0; i < n; ++i) sink = sink * 1.0001 + 0.5; }
__attribute__((noinline, noclone, aligned(512))) static void logic(int n) { for (int i = 0; i < n; ++i) sink = sink + i; }
static bool in(uint64_t address, void (*function)(int)) { return address - reinterpret_cast<uint64_t>(function) < 512; }
static void run(void (*function)(int), int ms) {
  for (const auto until = Clock::now() + std::chrono::milliseconds(ms); Clock::now() < until;) function(20000);
}
static uint64_t now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}
static bool names() {
  CpuProfile profile;
  profile.begin();
  run(physics, 150);
  const uint64_t from = now();
  run(logic, 150);
  const uint64_t to = now();
  profile.collect();
  profile.settle(to, {{from, to}});
  bool physics_seen = false, logic_seen = false;
  for (const auto &row : profile.end()) {
    if (row.where != "Bifrost" || row.guest) continue;  // this program
    if (row.function == "physics(int)") physics_seen = row.samples > 75 && row.slow <= 2;
    if (row.function == "logic(int)") logic_seen = row.samples > 75 && row.slow + 2 >= row.samples;
  }
  // What ran in that one frame: logic, and next to nothing of what ran before it.
  uint64_t logic_then = 0, others = 0;
  for (const auto &row : profile.in_frame(from)) (row.function == "logic(int)" ? logic_then : others) += row.samples;
  if (logic_then < 75 || others > logic_then / 5 || !profile.in_frame(to).empty()) {
    printf("in the slow frame: logic %d, others %d\n", int(logic_then), int(others));
    return false;
  }
  return physics_seen && logic_seen && FunctionNames("/dev/null").at(0).empty() && FunctionNames("/nowhere").at(64).empty();
}
int main() {
  CpuSampler sampler;
  if (const std::string reason = sampler.begin(); !reason.empty()) {
    printf("SKIP: %s\n", reason.c_str());
    return 77;
  }
  std::atomic<int> other{0};
  std::atomic<bool> leave{false};
  std::thread late([&] {
    other = static_cast<int>(gettid());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    run(logic, 400);
    while (!leave) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  });
  while (!other) std::this_thread::yield();
  std::vector<CpuSample> samples;
  sampler.collect(samples);  // takes in the new thread
  const int self = static_cast<int>(gettid());
  for (int i = 0; i < 4; ++i) { run(physics, 90); run(logic, 30); sampler.collect(samples); }
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  sampler.collect(samples);
  leave = true;
  late.join();
  int mine = 0, physics_here = 0, logic_here = 0, theirs = 0, logic_there = 0, physics_there = 0;
  for (const CpuSample &s : samples) {
    if (s.tid == self) { ++mine; physics_here += in(s.address, physics); logic_here += in(s.address, logic); }
    if (s.tid == other) { ++theirs; logic_there += in(s.address, logic); physics_there += in(s.address, physics); }
  }
  printf("this thread: %d samples, physics %d, logic %d; the other: %d, logic %d, physics %d; lost %llu\n", mine, physics_here, logic_here,
         theirs, logic_there, physics_there, static_cast<unsigned long long>(sampler.lost()));
  // Three to one by the clock, and about a sample a millisecond; wide limits for a busy computer.
  const double ratio = logic_here ? double(physics_here) / logic_here : 0;
  const bool right = mine > 200 && mine < 700 && ratio > 2 && ratio < 4.5 && theirs > 150 && logic_there > theirs * 9 / 10 && !physics_there;
  sampler.end();
  const size_t before = samples.size();
  sampler.collect(samples);
  if (!right || samples.size() != before || sampler.lost()) return 1;
  if (!names()) { puts("window_stats cpu: wrong names"); return 1; }
  puts("window_stats cpu: PASS");
}

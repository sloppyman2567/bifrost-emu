// What a recording says its frames were held up by (Core/FrameTrace.hpp): a made-up history with a known answer, then real
// threads that hand a frame on with futexes, one of them late every tenth time.
#include "System/Core/FrameTrace.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <linux/futex.h>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
using namespace arm64emu;
using namespace arm64emu::frame_trace;
namespace {
constexpr uint64_t ms = 1000000;
uint64_t now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec);
}
std::string text(const std::vector<detail::Part> &parts) {
  std::string out;
  for (const auto &part : parts) out += std::to_string(part.tid) + " " + part.what + " " + std::to_string(part.ns / ms) + "; ";
  return out;
}
void expect(const std::vector<detail::Part> &parts, const std::string &wanted) {
  if (text(parts) == wanted) return;
  fprintf(stderr, "wanted %s\ngot    %s\n", wanted.c_str(), text(parts).c_str());
  exit(1);
}
// The kernel's id of a thread that runs.
long thread_id(std::thread &thread) {
  clockid_t clock;  // the number holds it (CPUCLOCK_PERTHREAD_MASK | CPUCLOCK_SCHED, as in Benchmark.cpp)
  assert(pthread_getcpuclockid(thread.native_handle(), &clock) == 0);
  return ~(clock >> 3);
}
// A futex call as the emulator makes it for a guest.
long futex(std::atomic<uint32_t> &word, int operation, uint32_t value) {
  uint64_t regs[31] = {reinterpret_cast<uint64_t>(&word), uint64_t(operation), value};
  Call call(98, regs);
  const long result = syscall(SYS_futex, &word, operation, value, nullptr, nullptr, 0);
  regs[0] = uint64_t(result);
  return result;
}
void raise(std::atomic<uint32_t> &word) { ++word; futex(word, FUTEX_WAKE_PRIVATE, 1); }
void await(std::atomic<uint32_t> &word, uint32_t value) {
  for (uint32_t seen; (seen = word) < value;) futex(word, FUTEX_WAIT_PRIVATE, seen);
}
void work(uint64_t ns) { for (const uint64_t until = now() + ns; now() < until;) {} }
double figure(const std::string &json, const std::string &thread, const std::string &what, const char *key) {
  const auto row = json.find("{\"thread\": \"" + thread + "\", \"what\": \"" + what + "\"");
  if (row == std::string::npos) return 0;
  const auto at = json.find(std::string("\"") + key + "\": ", row);
  return atof(json.c_str() + at + std::string(key).size() + 4);
}
// A lock that another thread holds counts once, for the outermost wait, and only while a translation is timed.
void waits() {
  std::mutex held;
  const auto locked_late = [&] {
    std::atomic<bool> has{false};
    std::thread other([&] { std::lock_guard<std::mutex> lock(held); has = true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); });
    while (!has) std::this_thread::yield();
    { const auto lock = lock_for_translation<std::unique_lock<std::mutex>>(held, TranslationPart::SavedCode); assert(lock.owns_lock()); }
    other.join();
  };
  const auto at = [](const TranslationTimes &times, TranslationPart part) { return times[size_t(part)]; };
  locked_late();  // nobody asks
  TranslationTimes times{};
  translation_times = &times;
  locked_late();
  assert(at(times, TranslationPart::SavedCode) > 10 * ms && translation_times == &times);
  const uint64_t before = at(times, TranslationPart::SavedCode);
  { const TranslationWait turn(TranslationPart::Turn); locked_late(); }
  assert(at(times, TranslationPart::SavedCode) == before && at(times, TranslationPart::Turn) > 10 * ms);
  translation_times = nullptr;
}
void made_up() {
  // Thread 1 presents at 100. It waited from 20 to 90 for thread 2, which worked from 40 to 88 and woke it. Thread 2 slept before.
  detail::History h;
  h.threads[1].waits = {{20 * ms, 90 * ms, 98, 0x1000}, {95 * ms, 101 * ms, 0x1000, 0, "eglSwapBuffers"}};
  h.threads[2].waits = {{10 * ms, 40 * ms, 101}};
  h.threads[2].translations = {{50 * ms, TranslationPart::Work, 8 * ms}, {50 * ms, TranslationPart::Turn, 2 * ms}};
  h.wakes[0x1000] = {{30 * ms, 31 * ms, 0x1000, 0, 3}, {88 * ms, 89 * ms, 0x1000, 0, 2}, {97 * ms, 98 * ms, 0x1000, 0, 3}};
  expect(detail::explain(h, 1, 0, 100 * ms), "1 in eglSwapBuffers 5; 1 running 5; 1 waking up 2; 2 running 38; 2 translating code 8; "
                                              "2 waiting to translate code 2; 2 sleeping 20; 1 running 20; ");
  // What held a translation up in the middle has a name of its own.
  auto stopped = h;
  stopped.threads[2].translations = {{50 * ms, TranslationPart::Work, 1 * ms}, {50 * ms, TranslationPart::Table, 2 * ms},
    {60 * ms, TranslationPart::GuestMemory, 3 * ms}, {60 * ms, TranslationPart::SavedCode, 4 * ms}, {60 * ms, TranslationPart::SavedFile, 5 * ms},
    {60 * ms, TranslationPart::Kernel, 6 * ms}, {60 * ms, TranslationPart::Unknown, 7 * ms}};
  expect(detail::explain(stopped, 1, 0, 100 * ms), "1 in eglSwapBuffers 5; 1 running 5; 1 waking up 2; 2 running 20; 2 translating code 1; "
    "2 translating: waiting for the code table 2; 2 translating: waiting for the memory map 3; 2 translating: waiting for the saved code 4; "
    "2 translating: reading the saved code 5; 2 translating: in the kernel 6; 2 translating: stopped, not seen why 7; 2 sleeping 20; 1 running 20; ");
  // No part reaches before the frame, and a thread nobody knows was running.
  expect(detail::explain(h, 1, 60 * ms, 100 * ms), "1 in eglSwapBuffers 5; 1 running 5; 1 waking up 2; 2 running 28; ");
  expect(detail::explain(h, 9, 60 * ms, 100 * ms), "9 running 40; ");
  // A wait that ran out was nobody's fault, whoever woke others on that address.
  h.threads[1].waits[0].timed_out = true;
  expect(detail::explain(h, 1, 60 * ms, 100 * ms), "1 in eglSwapBuffers 5; 1 running 5; 1 waiting until a set time 30; ");
  // Moved to another address (FUTEX_REQUEUE), and woken there.
  h.threads[1].waits[0].timed_out = false;
  h.wakes = {{0x1000, {{30 * ms, 31 * ms, 0x1000, 0x2000, 3}}}, {0x2000, {{70 * ms, 71 * ms, 0x2000, 0, 4}}}};
  expect(detail::explain(h, 1, 50 * ms, 90 * ms), "1 waking up 20; 4 running 20; ");
  // A thread that idled long before it was asked: the time before that is the asking thread's own, also when the job came first.
  detail::History pool;
  pool.threads[1].waits = {{60 * ms, 90 * ms, 98, 0x1000}};
  pool.threads[5].waits = {{5 * ms, 80 * ms, detail::kBinderCall}};
  pool.wakes[0x1000] = {{88 * ms, 89 * ms, 0x1000, 0, 5}};
  expect(detail::explain(pool, 1, 0, 90 * ms), "1 waking up 2; 5 running 8; 5 waiting for a Binder message 20; 1 running 60; ");
  pool.threads[5].waits = {{5 * ms, 40 * ms, detail::kBinderCall}};
  expect(detail::explain(pool, 1, 0, 90 * ms), "1 waking up 2; 5 running 48; 1 running 40; ");
  // Two threads deep: the trail goes back one at a time. Work in a call is no idle time.
  pool.threads[5].waits = {{5 * ms, 10 * ms, 63}, {20 * ms, 80 * ms, 98, 0x2000}};
  pool.threads[6].waits = {{1 * ms, 70 * ms, 22}};
  pool.wakes[0x2000] = {{76 * ms, 77 * ms, 0x2000, 0, 6}};
  expect(detail::explain(pool, 1, 0, 90 * ms), "1 waking up 2; 5 running 8; 5 waking up 4; 6 running 6; 6 waiting in epoll_pwait 50; "
                                               "5 running 15; 5 in read 5; ");
  // Before a thread was made, the time goes to the one that made it, inside the call it did that with.
  detail::History made;
  made.threads[1].waits = {{5 * ms, 15 * ms, 101}, {30 * ms, 41 * ms, 220}};
  made.threads[2].waits = {{50 * ms, 60 * ms, 101}};
  made.starts[2] = {40 * ms, 1};
  expect(detail::explain(made, 2, 0, 100 * ms), "2 running 50; 2 sleeping 10; 1 in clone 10; 1 running 20; 1 sleeping 10; ");
  expect(detail::explain(made, 2, 45 * ms, 100 * ms), "2 running 45; 2 sleeping 10; ");
  // Between two readings of the CPU clock 10 of 40 ms were used: 30 went by off the processor.
  detail::History idle;
  idle.threads[1].waits = {{0, 10 * ms, 101, 0, nullptr, 5 * ms}, {50 * ms, 60 * ms, 101, 0, nullptr, 15 * ms}};
  expect(detail::explain(idle, 1, 10 * ms, 60 * ms), "1 sleeping 10; 1 off the processor 30; 1 running 10; ");
}
void real_threads() {
  constexpr uint32_t frames = 60;
  std::atomic<uint32_t> start{0}, done{0};
  begin();
  std::thread game([&] {
    pthread_setname_np(pthread_self(), "game");
    for (uint32_t i = 1; i <= frames; ++i) {
      await(start, i);
      work(i % 10 ? 4 * ms : 24 * ms);
      raise(done);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));  // its name is still there when the frames are explained
  });
  pthread_setname_np(pthread_self(), "draw");
  uint64_t last = now();
  for (uint32_t i = 1; i <= frames; ++i) {
    raise(start);
    await(done, i);
    work(1 * ms);
    const uint64_t shown = now();
    frame(last, shown);
    last = shown;
  }
  end();
  const std::string json = report();
  game.join();
  const double normal = figure(json, "game", "running", "normal_ms"), slow = figure(json, "game", "running", "slow_ms"),
               drawing = figure(json, "draw", "running", "slow_ms");
  // Another program may take the processor for a while, so the limits are wide.
  if (!(normal > 3 && normal < 12 && slow > 20 && slow < 40 && drawing < 5) || json.find("\"slowest\": []") != std::string::npos) {
    fprintf(stderr, "%s\n", json.c_str());
    exit(1);
  }
  // Nothing is noted without a recording, and the next one starts empty.
  raise(start);
  begin();
  end();
  assert(report().empty());
}
// A profile that began with the program: what came before the first picture is no frame, and stands apart.
void from_the_start() {
  begin_with_program();
  pthread_setname_np(pthread_self(), "main");
  work(30 * ms);
  std::atomic<bool> go{false};
  uint64_t took = 0;
  std::thread draw([&] {
    while (!go) std::this_thread::yield();
    pthread_setname_np(pthread_self(), "draw");
    uint64_t regs[31] = {};
    { Call call(101, regs); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    uint64_t last = now();
    took = first_picture(last);
    assert(first_picture(now()) == 0);
    for (int i = 0; i < 3; ++i) { work(2 * ms); const uint64_t shown = now(); frame(last, shown); last = shown; }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
  });
  // spawn_thread says so before the new thread runs.
  started(static_cast<int>(thread_id(draw)));
  go = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  end();
  const std::string json = report();
  draw.join();
  const auto at = json.find("\"start\": {\"ms\": ");
  const double whole = at == std::string::npos ? 0 : atof(json.c_str() + at + 16);
  const auto part = [&](const char *name) { const auto p = json.find(name, at); return p == std::string::npos ? 0 : atof(json.c_str() + p + std::string(name).size()); };
  if (!(whole > 90 && whole < 400 && took / 1e6 > whole - 1 && took / 1e6 < whole + 1 && part("[\"main\", \"running\", ") > 25 &&
        part("[\"draw\", \"sleeping\", ") > 55 && json.find("{\"normal_frames\": 3, \"slow_frames\": 0,") == 0)) {
    fprintf(stderr, "%s\n", json.c_str());
    exit(1);
  }
  // An ordinary profile has no such part.
  begin();
  assert(first_picture(now()) == 0);
  end();
}
// A child forked while a recording runs has no recorder and can start its own.
void forked() {
  begin();
  const pid_t child = fork();
  if (!child) {
    fork_child();
    if (active()) _exit(1);
    begin();
    const uint64_t to = now();
    frame(to - 5 * ms, to);
    end();
    _exit(report().empty() ? 2 : 0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && active());
  end();
}
}  // namespace
int main() {
  made_up();
  waits();
  real_threads();
  from_the_start();
  forked();
  puts("window_stats frames: PASS");
}

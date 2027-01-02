// DebugFlags.hpp — Bifrost's diagnostic switches (syscalls, threads, X11, graphics, audio, input and Android).
//
// The CPU core's switches (FrostJIT, the interpreter and guest memory) are in CoreDebugFlags.hpp, read through dbg();
// this header includes it. Bifrost's own switches are read through sys_dbg(). A switch both sides read belongs to the core.
//
// Both sets are parsed ONCE at first use and cached, so the hot syscall paths never call getenv() repeatedly. Setting
// BIFROST_TRACE=1 OR-enables the whole diagnostic trace suite; the fine-grained BIFROST_* switches only add (they cannot
// disable a flag under blanket mode). Path-typed switches (capture sinks) are cached as strings.
#pragma once

#include "System/Core/CoreDebugFlags.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <cstdint>
#include <vector>

namespace bifrost {

struct DebugFlags {
    int media_backend = 0; // BIFROST_MEDIA_BACKEND=auto/cpu/gpu; gpu forbids silent CPU fallback
    bool media_trace = false; // BIFROST_MEDIA_TRACE — decoded frame transport
    // ── X protocol wire / fd-lifecycle traces ─────────────────────────
    bool xtrace   = false;  // BIFROST_XTRACE     — X wire + fd lifecycle
    bool xfull    = false;  // BIFROST_XFULL      — full X request payload dumps
    bool xbt      = false;  // BIFROST_XBT        — X opcode backtraces
    bool xprobe   = false;  // BIFROST_XPROBE     — X request probes
    bool xwrcheck = false;  // BIFROST_XWRCHECK   — X write-corruption checks
    bool xrecv    = false;  // BIFROST_XRECV_TRACE— X receive traces
    bool xdelay   = false;  // BIFROST_XDELAY     — X delayed-delivery sim
    // ── poll / futex / thread diagnostics ────────────────────────────
    bool ppoll      = false;  // BIFROST_PPOLL_TRACE — ppoll entry/revents
    bool ppoll_peek = false;  // BIFROST_PPOLL_PEEK  — msgs peek before/after
    bool futex_trace= false;  // BIFROST_FUTEX_TRACE — futex WAIT/WAKE lines
    bool futex_bt   = false;  // BIFROST_FUTEX_BT    — futex-wait backtraces
    bool no_shared_futex = false;  // BIFROST_NO_SHARED_FUTEX — futexes on shared file mappings use the in-process table
    bool allbt      = false;  // BIFROST_ALLBT      — dump all thread stacks
    bool allbt2     = false;  // BIFROST_ALLBT2      — allbt frame walk
    bool btraw      = false;  // BIFROST_BTRAW       — raw (unsymbolized) frames
    bool exec_trace = false;  // BIFROST_EXEC_TRACE  — thread exec tracing
    // ── JIT instances (System/Core/Emulator/JitBridge.cpp) ───────────────────
    bool no_shared_jit = false;  // BIFROST_NO_SHARED_JIT: one JIT per thread instead of one shared instance
    // BIFROST_LAZY_TAG=0/1: strip address tags before every bound compare, or only after one fails. Unset (-1): late under the
    // Android runtime, early for a Linux program that enables the tagged-address ABI (Emulator::set_data_top_byte_ignore).
    int lazy_tag = -1;
    bool block_prof = false;  // BIFROST_BLOCK_PROF: print the block-end reason counters at exit
    bool process_trace = false; // BIFROST_PROCESS_TRACE — shared-VM process clones and group exits
    bool ptrace_trace = false; // BIFROST_PTRACE_TRACE — guest tracing requests and results
    // ── graphics-thunk traces ────────────────────────────────────────
    bool thunk_trace = false;  // BIFROST_THUNK_TRACE — GL/GLFW/SDL thunk dispatch
    bool audio_trace = false;  // BIFROST_AUDIO_TRACE — audio thunk calls with arguments and results
    bool audio_dump = false;   // BIFROST_AUDIO_DUMP=1 — keep the guest's PCM for the WAV that --audio-dump writes at exit
    // BIFROST_AUDIO_DUMP=/path — write the guest's PCM to the file as it arrives. The WAV above is written only when the
    // process returns from main, and a managed app's emulator is ended by a signal.
    std::string audio_dump_raw;
    bool vk_no_placed = false; // BIFROST_VK_NO_PLACED — keep vkMapMemory bounces (A/B control for placed maps)
    bool vk_copy_frames = false; // BIFROST_VK_COPY_FRAMES — copy an Android Vulkan app's frames through its buffers (A/B control for VulkanWindow)
    bool vk_no_astc = false;   // BIFROST_VK_NO_ASTC — do not offer ASTC to Vulkan guests (A/B control for the BC7 transcoder)
    unsigned astc_threads = 0; // BIFROST_ASTC_THREADS — transcoder threads per upload (1..64; 0 = half the host's cores, at most 8)
    unsigned astc_cache_mb = 256; // BIFROST_ASTC_CACHE_MB — finished BC7 transcodes kept for re-uploads (0 = off, at most 4096)
    bool astc_stats = false;   // BIFROST_ASTC_STATS — log transcoded and cached volume every 64 uploads
    bool vk_astc_gpu = true;   // BIFROST_VK_ASTC_GPU=0 — convert ASTC and ETC2 uploads on the CPU instead of in compute shaders on the GPU
    // BIFROST_TEXT_SCRIPT — key and text events pushed into the Android window's SDL queue once
    // text input starts: "down:H,text:h;up:H;edit:ni;text:..." (steps by ';' 100 ms apart, items
    // in a step pushed together; down:/up: take an SDL scancode name). For input tests.
    std::string text_script;
    std::vector<uint64_t> input_watch; // BIFROST_INPUT_WATCH — comma-separated guest u32 addresses
    bool input_trace = false;  // BIFROST_INPUT_TRACE — bounded SDL mouse/input-mode log
    // BIFROST_ANDROID_LOGICAL_PIXELS — A/B control: open the Android window
    // at its desktop size (compositor-upscaled, 160 dpi), not native density.
    bool android_logical_pixels = false;
    bool window_stats_title = false;
    bool window_stats_window = false;
    bool window_stats_overlay = false;
    bool render_log = true;
    // BIFROST_ANDROID_AMD_ETC2=0/1: ETC2 and ASTC textures decoded by Bifrost and no AMD/ATI prefix in the GLES renderer name
    // (GraphicThunk/CompressedTextures.hpp). 1 decodes on any GPU. Unset (-1): Android apps on an AMD GPU, for the formats it lacks.
    // For Vulkan, on any GPU without ETC2, it offers the guest ETC2 in the same cases (offers_etc2): Mesa's RADV decodes
    // it when asked (vk_require_etc2, set in Main.cpp), for other drivers Bifrost does (DisplayThunk/VulkanTextures.hpp).
    int amd_etc2 = -1;
    bool offers_etc2(bool android) const { return amd_etc2 < 0 ? android : amd_etc2 != 0; }
    // BIFROST_GPU_NAME=text: the graphics card name guests are told (Vulkan's deviceName, GL_RENDERER) instead of the
    // driver's, for a game that picks its quality by name. Only the name: vendor, limits and features stay the driver's.
    std::string gpu_name;
    // BIFROST_GRAPHICS_CARD=auto|dedicated|integrated: which card of a PC with two the guest draws on (Graphics/Display/GraphicsCard.hpp).
    std::string graphics_card;
    bool no_native_mutex = false;  // BIFROST_NO_NATIVE_MUTEX — Android's own pthread_mutex_lock and _unlock run even for a free mutex
    bool frame_trace = false;  // BIFROST_FRAME_TRACE — per-present frame counter
    // Where F9's recordings of an Android window go (Graphics/Display/Benchmark.hpp): BIFROST_BENCHMARK_DIR, and what the launcher says
    // about the run, BIFROST_BENCHMARK_LAUNCH. Without a folder the result is only shown.
    std::string benchmark_dir, benchmark_launch;
    bool benchmark_start = false;  // BIFROST_BENCHMARK_START=1: a profile begins with the program, as if Shift and F9 came first
    // BIFROST_PROF=tracy[:TARGET] — a Tracy timeline instead of the sampler (needs a `make USE_TRACY=1` build). Without a
    // target this process is profiled; with one, the process whose name or command line matches (External/frostjit/Source/System/Core/TracyProfile.hpp).
    bool tracy = false;
    std::string tracy_target;
    // ── loader / syscall diagnostics ─────────────────────────────────
    bool dynlink_trace = false;  // BIFROST_DYNLINK_TRACE — loader/dlsym lines
    bool trace_mmap = false;  // BIFROST_TRACE_MMAP — mmap/munmap/mremap lines
    bool trace_unimplemented = false;  // BIFROST_TRACE_UNIMPLEMENTED — each syscall ending in ENOSYS, each ioctl ending in ENOTTY, once
    bool syscall_trace = false;  // BIFROST_SYSCALL_TRACE — a line per call from the traced list, with its arguments and path
    bool syscall_trace_all = false;  // BIFROST_SYSCALL_TRACE_ALL — with BIFROST_SYSCALL_TRACE, every other call too
    bool binder_trace = false; // BIFROST_BINDER_TRACE — transaction failures and registry calls
    bool trace_madvise = false;  // BIFROST_TRACE_MADVISE — madvise lines
    // BIFROST_FORK_STUCK_SECONDS — a fork child that has not finished an execve after this many seconds
    // reports where its guest thread (library+offset) and host thread are blocked; 0 = off.
    unsigned fork_stuck_seconds = 0;
    // ── capture sinks (paths) ────────────────────────────────────────
    std::string xseqlog;  // BIFROST_XSEQLOG — X wire sequence capture file
    std::string xcap;     // BIFROST_XCAP    — X capture output root

    // Return the process-wide flags, parsed lazily on first use.
    static const DebugFlags& get() {
        static const DebugFlags f = parse();
        return f;
    }

 private:
    static DebugFlags parse() {
        using C = CoreDebugFlags;
        DebugFlags f;
        if (const char* backend = std::getenv("BIFROST_MEDIA_BACKEND")) {
            if (std::string(backend) == "cpu") f.media_backend = 1;
            else if (std::string(backend) == "gpu") f.media_backend = 2;
        }
        const bool all = C::env("BIFROST_TRACE");
        f.xtrace    = all || C::env("BIFROST_XTRACE");
        f.xfull     = all || C::env("BIFROST_XFULL");
        f.xbt       = all || C::env("BIFROST_XBT");
        f.xprobe    = all || C::env("BIFROST_XPROBE");
        f.xwrcheck  = all || C::env("BIFROST_XWRCHECK");
        f.xrecv     = all || C::env("BIFROST_XRECV_TRACE");
        f.xdelay    = all || C::env("BIFROST_XDELAY");
        f.ppoll       = all || C::env("BIFROST_PPOLL_TRACE");
        f.ppoll_peek  = all || C::env("BIFROST_PPOLL_PEEK");
        f.futex_trace = all || C::env("BIFROST_FUTEX_TRACE");
        f.futex_bt    = all || C::env("BIFROST_FUTEX_BT");
        f.no_shared_futex = C::env("BIFROST_NO_SHARED_FUTEX");
        f.allbt     = all || C::env("BIFROST_ALLBT");
        f.allbt2    = all || C::env("BIFROST_ALLBT2");
        f.btraw     = all || C::env("BIFROST_BTRAW");
        f.exec_trace= all || C::env("BIFROST_EXEC_TRACE");
        f.process_trace = all || C::env("BIFROST_PROCESS_TRACE");
        f.ptrace_trace = all || C::env("BIFROST_PTRACE_TRACE");
        f.no_shared_jit = C::env("BIFROST_NO_SHARED_JIT");
        f.block_prof = C::env("BIFROST_BLOCK_PROF");
        f.thunk_trace = all || C::env("BIFROST_THUNK_TRACE");
        f.audio_trace = all || C::env("BIFROST_AUDIO_TRACE");
        if (const char* dump = std::getenv("BIFROST_AUDIO_DUMP")) {
            if (dump[0] == '1') f.audio_dump = true;
            else if (dump[0] == '/') f.audio_dump_raw = dump;
        }
        f.vk_no_placed = C::env("BIFROST_VK_NO_PLACED");
        f.vk_copy_frames = C::env("BIFROST_VK_COPY_FRAMES");
        f.vk_no_astc = C::env("BIFROST_VK_NO_ASTC");
        f.astc_stats = C::env("BIFROST_ASTC_STATS");
        if (const char* mb = std::getenv("BIFROST_ASTC_CACHE_MB")) {
            char* end = nullptr;
            unsigned long n = std::strtoul(mb, &end, 10);
            if (end != mb && *end == '\0' && n <= 4096) f.astc_cache_mb = static_cast<unsigned>(n);
        }
        if (const char* threads = std::getenv("BIFROST_ASTC_THREADS")) {
            char* end = nullptr;
            unsigned long n = std::strtoul(threads, &end, 10);
            if (end != threads && *end == '\0' && n >= 1 && n <= 64) f.astc_threads = static_cast<unsigned>(n);
        }
        if (const char* script = std::getenv("BIFROST_TEXT_SCRIPT")) f.text_script = script;
        f.input_trace = all || C::env("BIFROST_INPUT_TRACE");
        f.android_logical_pixels = C::env("BIFROST_ANDROID_LOGICAL_PIXELS");
        if (const char* p = std::getenv("BIFROST_INPUT_WATCH")) {
            while (*p && f.input_watch.size() < 32) {
                char* end = nullptr;
                uint64_t address = std::strtoull(p, &end, 0);
                if (end == p || (*end && *end != ',')) break;
                f.input_watch.push_back(address);
                p = *end ? end + 1 : end;
            }
        }
        auto toggle = [](const char* key, bool fallback) {
            const char* v = std::getenv(key);
            return v ? std::string(v) != "0" && std::string(v) != "false" : fallback;
        };
        // Window stats are opt-in (BIFROST_WINDOW_STATS=1). BIFROST_WINDOW_STATS_MODE picks the layout:
        // 1 or minimal (title statistics), 2 or normal (title and overlay, the default), 3 or overlay
        // (overlay only). The per-display switches below override what the mode implies.
        const bool stats = toggle("BIFROST_WINDOW_STATS", false);
        int stats_mode = 2;
        if (const char* value = std::getenv("BIFROST_WINDOW_STATS_MODE")) {
            const std::string mode = value;
            stats_mode = mode == "1" || mode == "minimal" ? 1 : mode == "3" || mode == "overlay" ? 3 : 2;
        }
        f.window_stats_title = toggle("BIFROST_WINDOW_STATS_TITLE", stats && stats_mode != 3);
        f.window_stats_window = toggle("BIFROST_WINDOW_STATS_WINDOW", false);
        f.window_stats_overlay = toggle("BIFROST_WINDOW_STATS_OVERLAY", stats && stats_mode != 1);
        f.render_log = toggle("BIFROST_RENDER_LOG", true);
        f.vk_astc_gpu = toggle("BIFROST_VK_ASTC_GPU", true);
        if (const char* value = std::getenv("BIFROST_LAZY_TAG"); value && *value) f.lazy_tag = std::strcmp(value, "0") != 0;
        if (const char* value = std::getenv("BIFROST_ANDROID_AMD_ETC2"); value && *value) f.amd_etc2 = std::strcmp(value, "0") != 0;
        if (const char* value = std::getenv("BIFROST_GPU_NAME")) f.gpu_name = value;
        if (const char* value = std::getenv("BIFROST_GRAPHICS_CARD")) f.graphics_card = value;
        if (const char* value = std::getenv("BIFROST_BENCHMARK_DIR")) f.benchmark_dir = value;
        if (const char* value = std::getenv("BIFROST_BENCHMARK_LAUNCH")) f.benchmark_launch = value;
        f.benchmark_start = toggle("BIFROST_BENCHMARK_START", false);
        f.no_native_mutex = C::env("BIFROST_NO_NATIVE_MUTEX");
        f.frame_trace = all || C::env("BIFROST_FRAME_TRACE");
        // Any other BIFROST_PROF value turns on the core's sampler (CoreDebugFlags::cpu_profile).
        if (const char* prof = std::getenv("BIFROST_PROF")) {
            if (std::strncmp(prof, "tracy", 5) == 0 && (prof[5] == '\0' || prof[5] == ':')) {
                f.tracy = true;
                f.tracy_target = prof[5] == ':' ? prof + 6 : "";
            }
        }
        f.dynlink_trace = all || C::env("BIFROST_DYNLINK_TRACE");
        f.trace_mmap = all || C::env("BIFROST_TRACE_MMAP");
        f.trace_unimplemented = all || C::env("BIFROST_TRACE_UNIMPLEMENTED");
        f.syscall_trace = C::env("BIFROST_SYSCALL_TRACE");
        f.syscall_trace_all = C::env("BIFROST_SYSCALL_TRACE_ALL");
        f.binder_trace = all || C::env("BIFROST_BINDER_TRACE");
        f.media_trace = C::env("BIFROST_MEDIA_TRACE");
        f.trace_madvise = all || C::env("BIFROST_TRACE_MADVISE");
        if (const char* value = std::getenv("BIFROST_FORK_STUCK_SECONDS"))
            f.fork_stuck_seconds = static_cast<unsigned>(std::min(3600UL, std::strtoul(value, nullptr, 10)));
        if (const char* p = std::getenv("BIFROST_XSEQLOG")) f.xseqlog = C::host_path(p);
        if (const char* p = std::getenv("BIFROST_XCAP"))    f.xcap    = C::host_path(p);
        return f;
    }
};

}  // namespace bifrost

// Bifrost's switches at global scope, beside the core's dbg(), so both are reachable from the arm64emu:: syscall namespaces
// without qualification.
inline const bifrost::DebugFlags& sys_dbg() { return bifrost::DebugFlags::get(); }

# Host graphics, audio and input

Guest programs use the host's real GPU, audio and input devices. Graphics,
display and audio calls are forwarded through a **thunk** layer; input comes
from SDL and is exposed as Linux device nodes.

## Graphics, audio and display thunking

bifrost-emu forwards guest GL/EGL/SDL2/Vulkan calls to the host's
native libraries via a **thunk** layer. This is **enabled by default** —
no env var needed. Build with `make USE_SDL2=1 USE_THUNK_GL=1` so host
headers/libs are linked. [How thunks work](ARCHITECTURE.md#how-thunks-work) follows a call from the guest to the driver.

Marshalling supports AAPCS64 stack args (e.g. `glTexImage2D` data),
FP args in `v0..` (`glClearColor`, `glVertex3f`), host→guest string
returns (`glGetString`, `SDL_GetError`), nested `glShaderSource`
pointers, and bounce buffers for pointers whose range is not one accessible
host range (`SDL_PollEvent`). Trampolines end with `ret` after `svc`.
dlopen of libGL/libSDL2 uses the thunk when the on-disk `.so` is not
AArch64 (so host x86_64 libs are never executed as guest code).

Sound isn't forwarded to the host's audio libraries. bifrost-emu mixes every
guest stream itself and plays one 48 kHz stereo output on the host. A host
without a sound device behaves like a silent one: audio streams drain in real
time, so a guest neither hangs on `/dev/dsp` nor runs unpaced.

GL binding state follows the current EGL context. Mapped buffers belong to
its share group, so independent contexts can use the same buffer number.
`glMapBuffer`, `glMapBufferRange` and `glMapBufferRangeEXT` give the guest
a buffer in guest memory. Flush and unmap copy writes into the host mapping.
Draws and other consumers also see writes to persistent coherent mappings.
This works with immutable `glBufferStorage` buffers.

Common GL binding calls go straight to the host after checking for a
redundant bind. Unknown texture targets always reach the driver for
validation. Use `BIFROST_NO_ELIDE=1` to compare with every bind forwarded.

GL3.3+/4.x rows cover
uniform blocks, instancing, compute, transform feedback, sampler and
query objects, DSA (`glCreateBuffers`/`glCreateVertexArrays`),
`glBufferStorage`, and `glTexImage3D`. GLFW callback setters
(`glfwSetKeyCallback`, `glfwSetCursorPosCallback`, …) store guest
AArch64 callbacks and deliver them after each `glfwPollEvents`.

Demo:

```bash
make USE_SDL2=1 USE_THUNK_GL=1
make cross SRC=Tests/Apps/test_sdl_gl_triangle.c OUT=Tests/Apps/test_sdl_gl_triangle.elf
DISPLAY=:0 ./bifrost-emu Tests/Apps/test_sdl_gl_triangle.elf
```

Thunk switches (all thunking is on by default):

```bash
BIFROST_THUNK_TRACE=1            # Trace graphic/audio/display thunk calls
BIFROST_AUDIO_TRACE=1            # Trace only audio thunk calls: x0-x3 and the result
BIFROST_AUDIO_DUMP=1             # Keep the guest's PCM for the WAV that --audio-dump PATH writes at exit
BIFROST_AUDIO_DUMP=/tmp/a.pcm    # Write the guest's raw PCM to that absolute path as it arrives (survives a signal-ended managed app)
BIFROST_TEXT_SCRIPT='down:H,text:h;up:H;edit:ni;text:x'  # Android window tests: push key/text events
BIFROST_NO_THUNK_GRAPHICS=1      # Disable GL/EGL/SDL2 thunking
BIFROST_NO_THUNK_AUDIO=1         # Disable ALSA/PulseAudio thunking
BIFROST_NO_THUNK_DISPLAY=1       # Disable Vulkan/Wayland thunking
BIFROST_VK_NO_PLACED=1           # Keep vkMapMemory guest bounces instead of placed maps (A/B)
BIFROST_ANDROID_AMD_ETC2=0       # Leave ETC2 and ASTC textures to the OpenGL ES driver and keep AMD in the renderer name. 1 decodes them on any GPU; unset: Android apps on AMD GPUs that lack them. Unless it is 0, Vulkan apps on Android also get ETC2 on any GPU without it: from Mesa's RADV (started with vk_require_etc2=true; your own value wins), else from Bifrost
BIFROST_GPU_NAME='Adreno (TM) 750' # The graphics card name guests see in Vulkan and OpenGL (app setting gpu_name); vendor, limits and features stay the card's
BIFROST_GRAPHICS_CARD=dedicated # Which card of a PC with two the guest draws on: auto, dedicated or integrated (--graphics-card, app setting graphics_card)
BIFROST_VK_COPY_FRAMES=1         # Copy an Android Vulkan app's frames through its buffers instead of drawing them on the window (A/B)
BIFROST_VK_NO_ASTC=1             # Do not offer ASTC LDR textures to Vulkan guests on hosts without ASTC (A/B)
BIFROST_VK_ASTC_GPU=0            # Convert Vulkan ASTC and ETC2 uploads on the CPU instead of with compute shaders on the GPU
BIFROST_ASTC_THREADS=4           # CPU path: threads transcoding one ASTC upload (default: half the cores, at most 8); helpers run at nice 19
BIFROST_ASTC_CACHE_MB=256        # CPU path: finished BC7 transcodes kept for re-uploaded textures (0 = off, default 256)
BIFROST_ASTC_STATS=1             # Log ASTC upload volume, time and cache hits every 64 uploads
```

Graphical programs log their first successful frame presentation to stderr
(`--no-render-log` suppresses it). Presentation statistics in the window
title, a separate window or an overlay are described in
[window stats](window-stats.md). Android windows render at the host
display's native pixel density; see [window plugins](Android/ANDROID_WINDOW_PLUGINS.md).

## Diagnostic switches

These are for developers and bug reports; names and output can change without notice. Almost all are read by presence:
**any value, including `0`, turns the switch on**, so `unset` one to turn it off. Where a value is shown it is parsed.
The user-facing switches are listed above and in [Build, configure and contribute](BUILDING.md#configuration).

### Logging, crash reports and process control

| Switch | What it does |
|---|---|
| `BIFROST_VERBOSE` | Verbose logging (also `[log] verbose` in the config). |
| `BIFROST_CRASH_DUMP` | A detailed crash report: registers, which mapping each register points into (file and offset, or anonymous), 16 stack words and a frame-pointer call chain, after the one-line `[crash]` report that is always printed. |
| `BIFROST_TRACE_CRASH` | The registers at a `BRK #1000` (the emulator's own trap). |
| `BIFROST_DBG_GUARD` | Backtraces on decode errors. |
| `BIFROST_ALLBT / BIFROST_ALLBT2 / BIFROST_BTRAW` | Dump every thread's stack; the second walks frames differently; the third prints raw (unsymbolized) frames. |
| `BIFROST_TRAP_CORRUPT` | Raise a host SIGTRAP at the first corrupt Vulkan command-buffer handle (an odd, byte-shifted value), with the guest pc and lr still in place. |
| `BIFROST_ANDROID_TIMEOUT_SECS=N` | End an Android app's process after N seconds (tests). |
| `BIFROST_GUEST_ENV='A=1;B=2'` | Extra environment variables for the guest, split on `;`. |
| `BIFROST_NO_FAKE_TTY` | Disable synthetic `TCGETS` and `TCGETS2` replies on redirected stdout and stderr. These replies preserve line buffering by default. Inherited stdin always reports its actual terminal status. |

Inherited standard streams follow the underlying Linux file. Redirected regular files are seekable,
and positional reads and writes preserve the current offset. Pipes and terminals reject positional
I/O with `ESPIPE` rather than using the current position. This is independent of the synthetic
terminal replies used for line buffering.

### Tracing and watches

| Switch | What it does |
|---|---|
| `BIFROST_EXEC_TRACE` | Thread exec tracing. |
| `BIFROST_SYSCALL_TRACE / BIFROST_SYSCALL_TRACE_ALL` | Log a fixed list of syscalls with their six arguments and, for calls that take one, the path; the second also logs every other syscall, with its first three arguments. |
| `BIFROST_STEP_TRACE` | Log each interpreter fallback (`CALL_INTERP`) the JIT takes. |
| `BIFROST_FUTEX_TRACE / BIFROST_FUTEX_BT` | Futex wait and wake lines; backtraces on futex waits. |
| `BIFROST_PPOLL_TRACE / BIFROST_PPOLL_PEEK` | `ppoll` entry and revents; message peeks before and after. |
| `BIFROST_SIGNAL_TRACE` | Trace in the time and sleep syscalls (sleeps and signals). |
| `BIFROST_TRACE_MADVISE / BIFROST_TRACE_MMAP / BIFROST_TRACE_RUSAGE` | `madvise` lines; `mmap`, `munmap` and `mremap` lines; log a failing `getrusage`. |
| `BIFROST_TRACE_UNIMPLEMENTED` | Name each syscall that ends in `ENOSYS` and each ioctl that ends in `ENOTTY`, once. |
| `BIFROST_PTRACE_TRACE` | The requests and results of a guest debugger (`ptrace`). |
| `BIFROST_FORK_STUCK_SECONDS=N` | A fork child that hasn't finished an `execve` after N seconds reports where its thread is. |
| `BIFROST_ALLOC_TRACE / BIFROST_MAPFIX_TRACE / BIFROST_MEMGUARD` | Print every `mmap_alloc` (address, size); trace mappings that replace others (mimalloc commits and decommits arenas this way); check for allocation-accounting drift that would explain a zeroed live heap. |
| `BIFROST_MEMSTATS=N` | A reporter thread printing memory statistics every N seconds (5 when N is 0). |
| `BIFROST_TRACE_PC / BIFROST_TRACE_PC_MAX=N` | Trace executed guest pcs, at most N instructions (default 10000). |
| `BIFROST_WATCH=addr[:size]` | Log every store to that address (hex); `BIFROST_WATCH_TRAP` raises a host SIGTRAP on a hit; `BIFROST_WATCH_VAL=v` reports only stores of that value; `BIFROST_WATCH_BADEXT` flags 2-byte stores whose value exceeds 4096 in magnitude. |
| `BIFROST_WRITE_TRACE=path / BIFROST_WRITE_TRACE_RANGE=lo:hi` | A complete guest store log (address, size, thread, guest pc, value), optionally limited to a hex address range. |
| `BIFROST_INPUT_TRACE / BIFROST_INPUT_WATCH` | A bounded log of SDL mouse and input-mode events. For an Android window: its window events, each mouse button or finger press and release (`mouse`, `finger`), and what the app is sent for it (`pointer`, in app pixels, with a drag's moves counted and shown every 100 ms). Comma-separated guest `u32` addresses to watch. |
| `BIFROST_FRAME_TRACE` | A per-present frame counter. |
| `BIFROST_IFUNC_TRACE / BIFROST_SCRATCH_TRACE / BIFROST_LD2_DBG` | Log an `ifunc` resolver that threw during load; print the callback scratch-stack ranges per CPU; second-run dynamic-linker diagnostics. |
| `BIFROST_NAN_TRACE / BIFROST_SIMD_TRACE / BIFROST_SIMD_COLLECT` | NaN writes in floating-point helpers; a log of unhandled SIMD instructions; enumerate-and-nop mode for them. |
| `BIFROST_XTRACE` `BIFROST_XFULL` `BIFROST_XBT` `BIFROST_XPROBE` `BIFROST_XRECV_TRACE` `BIFROST_XDELAY` `BIFROST_XSEQLOG` `BIFROST_XCAP` `BIFROST_XWRCHECK` | The X11 forwarding diagnostics, in that order: wire and descriptor lifecycle, full request payloads, opcode backtraces, request probes, receive traces, a delayed-delivery simulation, a wire sequence capture file, a capture output root, and write-corruption checks. |

### JIT and the optimizer

| Switch | What it does |
|---|---|
| `BIFROST_JIT_THRESHOLD=N` | Interpret a block for N instructions before compiling it (0, the default, compiles from the start; `[jit] threshold` in the config). |
| `BIFROST_JIT_TRACE / BIFROST_JIT_DUMP / BIFROST_DUMP_PC=0x...` | Trace JIT dispatch; dump each block's IR after the optimizer; restrict that dump to one block pc. |
| `BIFROST_PERF_MAP` | Write `/tmp/perf-<pid>.map` with guest block names for `perf`. A forked process (an Android app from its Zygote) gets its own map, starting with the blocks it inherited. |
| `BIFROST_PROF / BIFROST_PC_HIST / BIFROST_STATS_PERIOD=N` | Where host CPU time goes by thread and part of the translated code, the hottest guest blocks and the hot loops among them, and each thread's time in futex, poll, sleep, I/O, ioctl and GL calls; every N seconds as well as at exit ([Profiling](PROFILING.md#where-host-time-goes-bifrost_prof)). `BIFROST_PROF=tracy[:TARGET]` sends a Tracy timeline instead, in a build made with `make USE_TRACY=1` ([Profiling](PROFILING.md#timeline-with-tracy-bifrost_proftracy)). |
| `BIFROST_BLOCK_PROF / BIFROST_CLASS_PROF / BIFROST_CLASS_PROF_PERIOD=N` | Print the JIT's per-block profile; count interpreter instruction classes, reported every N instructions (default 20,000,000). |
| `BIFROST_JIT_DISPATCH_STATS / BIFROST_REGALLOC_STATS / BIFROST_FALLBACK_PROFILE=path` | TLS dispatch-cache telemetry; per-block spill and reload density; a complete per-thread inventory of interpreter fallbacks (`%p` in the path becomes the host pid). |
| `BIFROST_JIT_VERIFY_EVERY=N / BIFROST_JIT_VERIFY_MEM / BIFROST_JIT_VERIFY_MEMFULL` | JIT differential verification: check every Nth block (default 1); also compare memory effects; snapshot and compare a whole memory range (range `BIFROST_MEMFULL_START` to `BIFROST_MEMFULL_END`, hex, default 0x10000000 to 0x14000000). |
| `BIFROST_JIT_STOP_STEPS=N` | For tests: about one in N of the interpreter steps that translated code makes returns without running its instruction, as when a stop request meets it. The program must not notice. `sequence_fuzz.py --programs` uses it. |
| `BIFROST_VERIFY_TRACE / BIFROST_VERIFY_UNTRACKED / BIFROST_INTERP_BL_CALL / BIFROST_TRACE_SIMDST16` | Print block entry state during verification; also verify blocks with untracked stores (their re-runs can apply stores twice, so trust only divergences that repeat); run `BL` callees interpreted so the full-memory verifier sees them; log unresolvable 16-byte SIMD stores. |
| `BIFROST_JIT_SLOW_STORES / BIFROST_GUARD_ALLOCS / BIFROST_MEM_TRACE / BIFROST_DBG_PC / BIFROST_DEBUG_INLINE` | Send JIT stores through the slow path so `BIFROST_WATCH` sees them with a pc (very slow); the first two also select the old checked memory path that `BIFROST_JIT_SOFTWARE_GUARD` does, for comparison; trace slow-path memory accesses; print the processor state at entry of chosen blocks; log leaf-inlining scans. |
| `BIFROST_NO_OPT / BIFROST_NO_DSE` | Skip the IR optimizer; skip dead-store elimination. |
| `BIFROST_CARRY=0` | Turn Carry off, and with it quick start and regions. On by default, it translates a block that runs often again: the new one goes on past forward conditional branches along the more common side (the other side is a mid-block exit), through a short jump or one call, and passes guest registers between chained blocks. See [Carry](../../External/frostjit/Docs/JIT.md#lean-first-carry-when-hot). |
| `BIFROST_QUICK_START=0` | Turns off quick start, which is on by default: a new block is first translated without IR and optimizer, and again with Carry once it runs often. Needs Carry. The `jit_quick_start` app setting does the same for one Android app. See [quick start](../../External/frostjit/Docs/JIT.md#quick-start). |
| `BIFROST_REGIONS=1` | Experimental, off by default: a promoted block becomes one longer path, through several calls, their returns and the usual target of an indirect branch. Needs Carry. The `jit_regions` app setting does the same for one Android app. See [regions](../../External/frostjit/Docs/JIT.md#regions-experimental-off-by-default). |
| `BIFROST_REGION_AFTER=N / BIFROST_REGION_INSTS=N` | How often a promoted block runs before it becomes a region if quick start's counts don't cover it (default 1024), and how many guest instructions a region gets (32 to 512, default 128). |
| `BIFROST_JIT_COMPILERS=N` | How many threads may translate at once in a multithreaded program, 1 to 16 (default: one per CPU, at most 16). 1 lets one thread translate at a time. |
| `BIFROST_JIT_LARGE_RETIRE_RING` | Shared JITs keep 16,384 retired addresses for budgets of 128 MiB and up, 4,096 otherwise. Set `0` for 4,096 or `1` for 16,384 (+128 KiB). Unset or invalid values use the budget. Per-thread JITs and allocation failures keep 4,096. |
| `BIFROST_NO_SIDE_EXIT` | Keep a loop whose inner branches are conditional exits (and every Carry block) split into several blocks. |
| `BIFROST_NO_LOOP_COPY / BIFROST_LOOP_COPY_AFTER=N` | Never translate a short loop's body twice in a row; or decide about it after N timer ticks have found the loop running (default 2; 0 copies every short loop at once, for tests). |
| `BIFROST_NO_RETURN_RING` | Every guest return looks its target up, instead of pairing guest calls and returns with host ones. |
| `BIFROST_NO_DIRECT_JUMPS` | Multithreaded blocks read where to jump from memory, instead of having the target in the jump itself. |
| `BIFROST_NO_POLL_PAGE` | Single-threaded loops compare a counter on every pass, instead of reading the page that a stop request locks. |
| `BIFROST_NO_BL_CALL / BIFROST_NO_BLR_CALL / BIFROST_NO_DIRECT_CALL` | Turn off the native call within a block for `BL` or `BLR`; make `BL` call through the helper instead of a patched direct call. |
| `BIFROST_NO_CHAIN` | Every block returns to the dispatcher instead of jumping to the next. |
| `BIFROST_NO_SELFLOOP / BIFROST_NO_PIN` | Keep a block that loops to itself as an ordinary block; keep no guest registers in fixed host registers in loops. |
| `BIFROST_NO_AVX2 / BIFROST_NO_FMA3 / BIFROST_NO_BZHI` | Translate as for a CPU without AVX2; split fused multiply-adds; clear address tags without `BZHI`. |
| `BIFROST_NO_SHARED_JIT` | One JIT for each thread instead of one for all. |
| `BIFROST_NO_CODE_PAGE_FILTER` | Look for translated code on every memory change, instead of skipping pages that never had any. |
| `BIFROST_MALLOC_INTERP` | Run the allocator's entry points in the interpreter. |
| `BIFROST_JIT_CACHE_INITIAL_MB=N` | How much of the code cache a program starts with (default 64), to test its growth. |
| `BIFROST_ENABLE_LEAF_INLINE / BIFROST_HOT_INTERP / BIFROST_REGALLOC_CHECK` | Enable leaf inlining (translations shaped by it are not recorded in the persistent cache); enable the hot-interpreter path (measured 8 to 10% slower in a game, so off); run the register-allocator checker. |
| `BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=s / BIFROST_JIT_DISK_CACHE_KB=n / BIFROST_JIT_DISK_CACHE_TOTAL_KB=n / BIFROST_JIT_DISK_CACHE_DRAIN=1` | Seconds to wait before compacting the persistent cache (default 15); a cache budget in KiB, for tests (the normal knob is `BIFROST_JIT_DISK_CACHE_MB`); the limit for all applications together in KiB (default 8 GiB, at most 64 GiB; normally saved in the config file as `[jit] disk_cache_total`, with `--jit-disk-cache-limit SIZE` or Asgard's **Library menu → Disk cache limit…**, so that every process has the same one); record everything that is queued before exiting, instead of leaving it to the next run. |

### Graphics, audio and Android

| Switch | What it does |
|---|---|
| `BIFROST_GRAPHICS_VERBOSE / BIFROST_AUDIO_VERBOSE` | Print why SDL video or audio failed to start. |
| `BIFROST_NO_DISPLAY_SUBST / BIFROST_NO_ELIDE / BIFROST_GUI_DBG / BIFROST_FB_DUMP` | Do not substitute the display in `eglGetDisplay`; do not elide redundant GL calls; log vertex-array pointer arguments; dump frames at `SDL_GL_SwapWindow`. |
| `BIFROST_AUDIO_STATS / BIFROST_AUDIO_PUMP=0 / BIFROST_AUDIO_NO_CB / BIFROST_AUDIO_FAIL_OPEN` | A roughly 2-second audio heartbeat (callbacks and per-stream backlog); use the inline fallback instead of the audio pump; do not use the guest callback for SDL devices; make SDL audio open fail so the guest takes its own no-audio path. |
| `BIFROST_ANDROID_THEME=light|dark` | Fix the system's night mode instead of following the desktop's colour scheme. A Google window a game opens is light unless this is set. |
| `BIFROST_ANDROID_LEGACY_CB / BIFROST_ANDROID_TAP` | Use the legacy surface callbacks; inject synthetic taps so the input path is exercised without a person (tests). |
| `BIFROST_ANDROID_NETWORK_INTERFACE` | The host interface the guest sees as its network; Asgard sets it (default `wlan0`). |

### Set by the emulator or used only by tests

| Switch | What it does |
|---|---|
| `BIFROST_NO_WEX` | Set by the emulator itself in shared-JIT mode. |
| `BIFROST_TEST_NO_BINDER_ATTACH / BIFROST_FIXTURE_EXIT_FAILURE` | Android framework test controls: skip preloading `libbifrost-binder-attach.so`; make a fixture exit with 23. |
| `BIFROST_TOOL_SEARCH=0 / BIFROST_HOST_BIN` | The setup scripts' host-tool search (`BIFROST_TOOL_SEARCH=0` turns the built-in directory list off) and the directory the tests of those scripts point it at. |

## Host input

With SDL2 enabled, `FrostInput` translates host keyboard, mouse, and game
controller events into Linux-style records. `/dev/input/event0` exposes
`input_event` records; `/dev/input/js0` exposes legacy `js_event` records.
Mouse movement uses relative axes, while absolute axes are reserved for
game controller sticks and triggers. Controller connection queues
`JS_EVENT_INIT` state, and focus loss synthesizes key releases to avoid
stuck keys. In headless builds input queues remain empty; `/dev/input/mice`
ImPS/2 reads are currently unsupported.

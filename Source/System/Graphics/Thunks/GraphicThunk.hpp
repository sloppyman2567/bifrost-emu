// GraphicThunk.hpp — forward guest GL/EGL/SDL2 calls to host.
//
// The GraphicThunk class is forward-
// declared in System/Graphics/Display/Graphics.hpp (so it doesn't pull in dlfcn.h
// / GL / EGL / SDL2 headers). This header provides the full class
// definition, needed by:
//   - System/Graphics/Display/Graphics.cpp (FrostGraphics destructor destroys
//     the unique_ptr<GraphicThunk> member)
//   - System/Graphics/Thunks/GraphicThunk/ (the class implementation)
//   - System/Loader/DynamicLinker/ (calls GraphicThunk::resolve)
//   - System/Syscalls/HostCalls/Thunks.cpp (calls GraphicThunk::dispatch)
//
// External consumers (libbifrost users) do NOT need to include this
// header — they use FrostGraphics::thunk() which returns a
// GraphicThunk* (forward-declared).
//
// ── How it works  ───────────────────────────────────
// The thunk maintains a registry of (library, symbol) → (host_fn_ptr,
// guest_trampoline_addr). Each registered symbol gets a 16-byte guest
// trampoline that:
//
//   1. Loads its symbol_id into x9.
//   2. Loads __NR_bifrost_thunk into x8.
//   3. Issues `svc #0` to trap into the host.
//
// The host's syscall dispatcher recognizes __NR_bifrost_thunk and calls
// GraphicThunk::dispatch(cpu, sym_id), which:
//
//   1. Looks up the host function pointer for sym_id.
//   2. Reads the first 8 args from cpu.regs[0..7] (per AArch64 AAPCS).
//   3. Calls the host function (with optional pointer-arg translation).
//   4. Writes the return value to cpu.regs[0].
//
// This is the standard "thunk" pattern used by user-mode emulators
// (QEMU user, Rosetta 2, FEX-Emu) to forward guest calls to host
// libraries without recompiling them.
//
// ── Why not just dlsym(RTLD_DEFAULT)? ─────────────────────────────────
// Returning host function pointers directly (dlsym(RTLD_DEFAULT, ...))
// cannot work: those are x86-64 function pointers in the host's address
// space, and the guest would try to execute them as AArch64 code,
// crashing with SIGILL. GetProcAddress therefore returns GUEST-CALLABLE
// trampoline addresses.
//
// ── Limitations ──────────────────────────────
//   - Pointer args outside the 4 GiB direct window bounce through a
//     host buffer (writeback). Nested structs of pointers may still
//     need per-symbol handlers (see glShaderSource).
//   - GL state tracking: GLStateTracker is a
//     software-side mirror of guest GL state (capabilities, blend,
//     depth, stencil, viewport, texture bindings, program, pixel
//     store, hints) so state queries (glIsEnabled, glGetIntegerv,
//     glGetFloatv, glGetBooleanv) return the values the guest set,
//     regardless of host context state. Untracked pnames fall through
//     to the host. See Source/System/Graphics/Thunks/GLState.hpp.
//   - No shader ISA translation (GLSL text is identical AArch64↔x86-64).
//   - Variadic functions are not supported (fixed ≤9 integer args).
//   - FP args: mark n_float at registration (glClearColor, glVertex3f).
//   - Mixed int+float: THUNK_MIXED_FP (glUniform*f).
//   - GetProcAddress returns guest trampolines for registered symbols.
//   - Pointer bounce default is 64 KiB (sized from glBufferData when possible).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
namespace arm64emu {
// Forward-declarations (full types defined in their own headers).
class Memory;
class CPU;
// Generated spec table type (Include/Generated/ThunkTable.hpp); only a pointer is
// stored in SymbolEntry, so a forward declaration is enough here.
namespace thunk { struct Spec; }
// Forward-declare the pimpl.
struct GraphicThunkImpl;
struct SymbolEntry;
class GraphicThunk {
public:
    GraphicThunk();
    ~GraphicThunk();
    // Non-copyable, non-movable (owns guest-side trampoline page +
    // host-side GL/EGL/SDL2 state).
    GraphicThunk(const GraphicThunk&) = delete;
    GraphicThunk& operator=(const GraphicThunk&) = delete;
    // Whether thunking is enabled (BIFROST_THUNK_GRAPHICS=1 env var).
    // When false, resolve() always returns 0 and dispatch() is a no-op.
    bool enabled() const;
    // The process lifecycle keeps SDL conversion descriptors coherent over
    // fork and closes the old image's descriptors on exec.
    std::mutex* sdl_iconv_mutex_for_fork();
    void clear_sdl_iconv();
    void abandon_sdl_iconv_after_fork();
    // ── Lifecycle ────────────────────────────────────────────────────
    // Initialize the thunk: allocate the guest trampoline page and
    // register the known GL/EGL/SDL2 entry points. Idempotent —
    // subsequent calls are no-ops. Must be called before resolve().
    // Returns true on success, false on failure (e.g., out of memory).
    //
    // The Memory reference is stored internally; the caller must ensure
    // it outlives the thunk (typically both are owned by the Emulator).
    bool init(Memory& mem);
    // ── Symbol resolution ────────────────────────────────────────────
    // Resolve a graphic API symbol from the guest's perspective.
    // `lib` is the library basename (e.g. "libGL.so.1").
    // `sym` is the symbol name (e.g. "glClear").
    // Returns a GUEST-CALLABLE trampoline address, or 0 if not thunked.
    //
    // The returned address points into the thunk's trampoline page in
    // guest memory. Calling it triggers the __NR_bifrost_thunk syscall
    // which dispatches to the host function.
    uint64_t resolve(const std::string& lib, const std::string& sym);
    // ── Per-library symbol enumeration ───────────────────────────────
    // Enumerate all registered symbols for `lib`. Calls `cb(name, addr)`
    // for each. Used by the dynamic linker to populate its symbol table
    // for synthetic graphic-library LoadedObjects.
    //
    // If `lib` is not a known graphic library, the callback is not
    // called. Returns the number of symbols enumerated.
    size_t enumerate_symbols(const std::string& lib,
                             const std::function<void(const std::string&,
                                                       uint64_t)>& cb) const;
    // ── Dispatch (called from syscall handler) ───────────────────────
    // Dispatch a thunk call. `symbol_id` is the value in x9 when the
    // trampoline trapped. Reads args from cpu.regs[0..7], calls the
    // host function, writes the return value to cpu.regs[0].
    //
    // Returns 0 on success, -errno on failure (unknown symbol_id,
    // dispatch error). The caller (syscall handler) writes the return
    // value to cpu.regs[0]; on success it's already set by dispatch().
    int64_t dispatch(CPU& cpu, uint32_t symbol_id);
    // ── Guest callback delivery hook (GLFW callbacks) ──────────────────
    // GLFW callback setters (glfwSetCursorPosCallback /
    // glfwSetKeyCallback / glfwSetMouseButtonCallback /
    // glfwSetFramebufferSizeCallback / glfwSetWindowSizeCallback /
    // glfwSetWindowFocusCallback / glfwSetErrorCallback) are *_CB-policy
    // symbols. dispatch() stores the guest callback instead of handing it
    // to host GLFW (host code can't invoke guest AArch64 callbacks).
    // After a GLFW_POLL-policy call (glfwPollEvents/glfwWaitEvents),
    // dispatch() reads the host state, detects changes, and invokes the
    // stored guest callbacks through this runner. SDL event filters also
    // use it and consume its integer return value.
    //
    // The runner borrows the guest CPU (save/restore all state, set
    // x0..=iargs, d0..=fargs, pc=cb, run step() to a sentinel LR), the
    // same pattern as DynamicLinker::guest_call_args_. The Emulator
    // wires it. iargs[0] is the window handle for window-scoped
    // callbacks (error callback: iargs={code, desc_guest}).
    using GlfwCbRunner = std::function<uint64_t(
        CPU& cpu, uint64_t fn,
        const int64_t* iargs, size_t n_iargs,
        const double* fargs, size_t n_fargs)>;
    // ── Vulkan proc-address lookup (vkQuake support) ──────────────────
    // SDL_Vulkan_GetVkGetInstanceProcAddr() must return a GUEST-CALLABLE
    // trampoline for vkGetInstanceProcAddr — the raw host pointer would
    // be invoked as AArch64 code and crash. The DisplayThunk owns the
    // Vulkan symbol registry; the Emulator wires this callback so
    // dispatch can resolve "vkGetInstanceProcAddr" to its guest
    // trampoline at call time.
    using VkProcLookup = std::function<uint64_t(const char* sym)>;
    void set_vk_proc_lookup(VkProcLookup lookup);
    void set_glfw_cb_runner(GlfwCbRunner runner);
    // SDL can invoke event filters on a host event thread. Give that
    // thread an isolated guest CPU/TLS instead of borrowing live state.
    using SdlFilterCpuFactory = std::function<std::unique_ptr<CPU>()>;
    void set_sdl_filter_cpu_factory(SdlFilterCpuFactory factory);
    // ── SDL thread runner (SDL_CreateThread / SDL_WaitThread) ──────────
    // The game spawns worker threads (a timer thread, a
    // music/audio thread, an event thread) via SDL_CreateThread and
    // joins them with SDL_WaitThread. Host SDL_CreateThread would try to
    // run the guest AArch64 function pointer as x86-64 (SIGSEGV), so the
    // thunk can't use it. Instead the Emulator wires a runner that spawns
    // a REAL guest thread (own CPU + guest stack + per-thread glibc TLS)
    // running the guest function, and joins it from SDL_WaitThread.
    //
    // op codes:
    //   op 0 = create: a0=fn, a1=name (ignored), a2=data → returns the
    //          guest SDL_Thread* handle (a guest-addressable struct the
    //          game stores and passes back to SDL_WaitThread), or 0.
    //   op 1 = wait:   a0=thread handle, a1=status ptr (may be 0) →
    //          blocks until the thread function returns, writes the exit
    //          code to *a1 if non-null, frees the thread's resources,
    //          returns 0.
    //   op 2 = detach: a0=thread handle.
    //   op 3 = id: a0=thread handle -> guest thread id, or 0 if unknown.
    using SdlThreadRunner = std::function<uint64_t(
        CPU& cpu, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2)>;
    void set_sdl_thread_runner(SdlThreadRunner runner);
    // Borrow the current guest-visible executable path for SDL_GetBasePath.
    void set_guest_executable_path(const std::string& path);
    void set_android_runtime(bool enabled);  // policies that apply to Android apps only (EtcTextures)
    // ── SDL shutdown wakeup ────────────────────────────────────────────
    // SDL_CreateThread spawns REAL host threads that run the
    // guest thread function. When the guest calls exit_group, only the
    // calling CPU stops; the SDL worker threads may still be blocked in
    // host SDL calls (SDL_SemWait, SDL_Delay). Teardown then destroys
    // joinable std::threads → std::terminate. This method posts every
    // host SDL semaphore created by the guest so a blocked SDL_SemWait
    // returns and the thread's interpreter loop observes cpu.running==false.
    void wake_sdl_semaphores();
    // Same for SDL_CondWait: broadcasts every host SDL_cond the guest created,
    // so a worker blocked on one returns and can see cpu.running==false.
    void wake_sdl_conditions();
    // ── Diagnostics ──────────────────────────────────────────────────
    size_t symbol_count() const;
    uint64_t trampoline_base() const;
    // The syscall number used by trampolines to trap into the host.
    // High enough to never collide with real Linux AArch64 syscalls
    // (which go up to ~451 as of kernel 6.x).
    static constexpr uint64_t SYSCALL_NUMBER = 0x1000;
    // Trampoline layout: 4 instructions × 4 bytes = 16 bytes.
    //   movz x9, #symbol_id       ; load symbol_id
    //   movz x8, #SYSCALL_NUMBER  ; load syscall number
    //   svc #0                    ; trap to host
    //   ret                       ; return to guest caller (x30)
    static constexpr uint64_t TRAMPOLINE_SIZE  = 16;
    static constexpr uint64_t MAX_SYMBOLS      = 8192;  // two id banks; 128 KiB of trampolines
    // per-thunk ID base to avoid collisions.
    // Each thunk type gets a non-overlapping range of symbol_ids.
    // The dispatch handler checks the range to route to the correct
    // thunk without trying each one sequentially.
    //   GraphicThunk: 0x0000 - 0x0FFF and 0x3000 - 0x3FFF  (8192 symbols)
    //   AudioThunk:   0x1000 - 0x1FFF  (4096 symbols)
    //   DisplayThunk: 0x2000 - 0x2FFF  (4096 symbols)
    // Ids stay below 0x4000, inside the trampoline's 16-bit MOVZ.
    static constexpr uint32_t ID_BASE_GRAPHICS = 0x0000;
    static constexpr uint32_t ID_BASE_AUDIO    = 0x1000;
    static constexpr uint32_t ID_BASE_DISPLAY  = 0x2000;
    static constexpr uint32_t ID_BASE_GRAPHICS_HIGH = 0x3000;  // second graphics bank
    static constexpr uint32_t ID_MASK          = 0x3000;  // range selector
    static constexpr uint32_t ID_BANK_SIZE     = 0x1000;
    static constexpr uint32_t graphics_symbol_id(uint32_t local) {
        return local < ID_BANK_SIZE ? ID_BASE_GRAPHICS + local
                                    : ID_BASE_GRAPHICS_HIGH + (local - ID_BANK_SIZE);
    }
    // Local index of a graphics symbol id, or UINT32_MAX for another thunk's id.
    static constexpr uint32_t graphics_local_index(uint32_t id) {
        if (id >= 0x4000) return UINT32_MAX;
        if ((id & ID_MASK) == ID_BASE_GRAPHICS) return id - ID_BASE_GRAPHICS;
        if ((id & ID_MASK) == ID_BASE_GRAPHICS_HIGH) return ID_BANK_SIZE + (id - ID_BASE_GRAPHICS_HIGH);
        return UINT32_MAX;
    }
private:
    std::unique_ptr<GraphicThunkImpl> impl_;
    // dispatch() stages that fully handle a symbol: a value means "return
    // it from dispatch()", nullopt continues to the next stage
    // (GraphicThunk/SpecialPolicies.cpp, Callbacks.cpp, FloatABI.cpp).
    std::optional<int64_t> dispatch_special_policies_(CPU& cpu, const SymbolEntry& entry);
    std::optional<uint64_t> call_guest_rwops_(CPU& cpu, const SymbolEntry& entry);
    std::optional<int64_t> dispatch_guest_callbacks_(CPU& cpu, const SymbolEntry& entry);
    std::optional<int64_t> dispatch_float_abi_(CPU& cpu, const SymbolEntry& entry);
    // Per-library registration helpers (GraphicThunk/GraphicThunk.cpp).
    // added pointer_args bitmask (bit N = arg N
    // is a pointer needing guest→host translation).
    void register_function_(const std::string& lib,
                            const std::string& sym,
                            void* host_fn,
                            uint16_t pointer_args = 0,
                            uint8_t n_stack = 0,
                            uint8_t n_float = 0,
                            uint8_t flags = 0,
                            const thunk::Spec* spec = nullptr);
    void* resolve_gl_(const std::string& sym);
    void* resolve_egl_(const std::string& sym);
    void* resolve_sdl_(const std::string& sym);
    // Write a trampoline at the given guest address for the given sym_id.
    void write_trampoline_(Memory& mem, uint64_t addr, uint32_t sym_id);
    // Register the known GL/EGL/SDL2 entry points. Called once by init().
    void register_known_symbols_();
};
} // namespace arm64emu

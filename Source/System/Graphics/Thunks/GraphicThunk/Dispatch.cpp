// GraphicThunk::dispatch — SVC entry: runs the policy stages, then the generic
// integer/pointer path (bounces, state tracking, writeback, presentation).
#include <algorithm>
#include "System/Graphics/Thunks/GraphicThunk/Gles1Contexts.hpp"
#include "System/Graphics/Thunks/GraphicThunk/GraphicThunkInternal.hpp"
#include "FrostJIT/Runtime/Host/HostCallRecord.hpp"
#include "System/Graphics/Display/LinuxDesktopEvent.hpp"
#include "System/Core/FrameTrace.hpp"
#include "System/Core/TracyProfile.hpp"
#include "System/Graphics/Thunks/GraphicThunk/ExtensionFilter.hpp"
#include "System/Graphics/Thunks/GraphicThunk/ShaderIndexConversion.hpp"
#include "System/Graphics/Thunks/VulkanMappedSync.hpp"
namespace arm64emu {
// glCompileShader on an ES 3.x source the driver rejected: compile once more with the uint array
// indices wrapped in int() (Mesa refuses `uint * 1 + 0`, mobile drivers accept it). If that still
// fails the shader gets the app's own source back and is compiled again, so its status, info log and
// glGetShaderSource are what the app would see without the retry.
static void retry_compile_with_index_fix(void* compile_fn, uint32_t shader, const std::string& source) {
    using Compile = void (*)(uint64_t);
    using Source = void (*)(unsigned, int, const char* const*, const int*);
    using GetIv = void (*)(unsigned, unsigned, int*);
    static const auto set_source = reinterpret_cast<Source>(dlsym(RTLD_DEFAULT, "glShaderSource"));
    static const auto get_iv = reinterpret_cast<GetIv>(dlsym(RTLD_DEFAULT, "glGetShaderiv"));
    constexpr unsigned kCompileStatus = 0x8B81;
    if (!set_source || !get_iv) return;
    int ok = 1;
    get_iv(shader, kCompileStatus, &ok);
    if (ok) return;
    const std::string fixed = shader_fix::wrap_scaled_index_operands(source);
    if (fixed.empty()) return;
    auto compile_text = [&](const std::string& text) {
        const char* p = text.c_str();
        const int len = static_cast<int>(text.size());
        set_source(shader, 1, &p, &len);
        reinterpret_cast<Compile>(compile_fn)(shader);
        int status = 0;
        get_iv(shader, kCompileStatus, &status);
        return status != 0;
    };
    const bool fixed_ok = compile_text(fixed);
    if (sys_dbg().thunk_trace)
        fprintf(stderr, "[thunk] compileShader: shader=%u rejected, uint index rewrite %s\n", shader,
                fixed_ok ? "compiled" : "did not help");
    if (!fixed_ok) compile_text(source);
}

// BIFROST_FRAME_TRACE: GL/EGL calls of this thread since its last swap.
static std::map<std::string, unsigned>& frame_calls() {
    thread_local std::map<std::string, unsigned> calls;
    return calls;
}
// The thread's last call other than glGetError, naming the call an error
// result belongs to.
static std::string& frame_last_call() {
    thread_local std::string last;
    return last;
}

// BIFROST_FRAME_TRACE: sample a 3x3 grid of the default back buffer before a
// swap, telling an empty frame from one the compositor hides, with the
// frame's call counts. Every binding and pack parameter it touches is
// restored. First three swaps, then 1/120.
static void trace_back_buffer(uint64_t surface) {
    using GetInt = void (*)(unsigned, int*);
    using Bind = void (*)(unsigned, unsigned);
    using Store = void (*)(unsigned, int);
    using Read = void (*)(int, int, int, int, unsigned, unsigned, void*);
    using ReadBuffer = void (*)(unsigned);
    using CurrentDisplay = void* (*)();
    using QuerySurface = unsigned (*)(void*, void*, int, int*);
    static const auto get = reinterpret_cast<GetInt>(dlsym(RTLD_DEFAULT, "glGetIntegerv"));
    static const auto bind_fb = reinterpret_cast<Bind>(dlsym(RTLD_DEFAULT, "glBindFramebuffer"));
    static const auto bind_buf = reinterpret_cast<Bind>(dlsym(RTLD_DEFAULT, "glBindBuffer"));
    static const auto store = reinterpret_cast<Store>(dlsym(RTLD_DEFAULT, "glPixelStorei"));
    static const auto read = reinterpret_cast<Read>(dlsym(RTLD_DEFAULT, "glReadPixels"));
    static const auto read_buffer = reinterpret_cast<ReadBuffer>(dlsym(RTLD_DEFAULT, "glReadBuffer"));
    static const auto display = reinterpret_cast<CurrentDisplay>(dlsym(RTLD_DEFAULT, "eglGetCurrentDisplay"));
    static const auto query = reinterpret_cast<QuerySurface>(dlsym(RTLD_DEFAULT, "eglQuerySurface"));
    static uint64_t swaps = 0;
    const uint64_t n = ++swaps;
    std::map<std::string, unsigned> calls;
    calls.swap(frame_calls());
    if (n > 3 && n % 120) return;
    std::string histogram;
    for (const auto& [name, count] : calls)
        histogram += " " + name + "x" + std::to_string(count);
    fprintf(stderr, "[frame] swap %llu calls:%s\n", static_cast<unsigned long long>(n),
            histogram.c_str());
    if (!get || !bind_fb || !bind_buf || !store || !read || !read_buffer || !display || !query) return;
    int width = 0, height = 0;
    void* dpy = display();
    if (!query(dpy, reinterpret_cast<void*>(surface), 0x3057 /*EGL_WIDTH*/, &width) ||
        !query(dpy, reinterpret_cast<void*>(surface), 0x3056 /*EGL_HEIGHT*/, &height) ||
        width <= 0 || height <= 0) return;
    constexpr unsigned kReadFb = 0x8CA8, kReadFbBinding = 0x8CAA, kPackBuffer = 0x88EB,
                       kPackBufferBinding = 0x88ED, kReadBufferState = 0x0C02, kBack = 0x0405;
    static constexpr unsigned kPack[] = {0x0D05 /*ALIGNMENT*/, 0x0D02 /*ROW_LENGTH*/,
                                         0x0D03 /*SKIP_ROWS*/, 0x0D04 /*SKIP_PIXELS*/};
    int read_fb = 0, pack_buffer = 0, read_state = 0, pack[4] = {};
    get(kReadFbBinding, &read_fb);
    get(kPackBufferBinding, &pack_buffer);
    for (int i = 0; i < 4; ++i) get(kPack[i], &pack[i]);
    bind_fb(kReadFb, 0);
    get(kReadBufferState, &read_state);
    read_buffer(kBack);
    bind_buf(kPackBuffer, 0);
    store(kPack[0], 4);
    for (int i = 1; i < 4; ++i) store(kPack[i], 0);
    char line[256];
    int used = snprintf(line, sizeof(line), "[frame] swap %llu surface 0x%llx %dx%d rgba:",
                        static_cast<unsigned long long>(n), static_cast<unsigned long long>(surface),
                        width, height);
    for (int y = 1; y <= 3; ++y)
        for (int x = 1; x <= 3; ++x) {
            uint32_t rgba = 0;
            read(width * x / 4, height * y / 4, 1, 1, 0x1908 /*RGBA*/, 0x1401 /*UNSIGNED_BYTE*/, &rgba);
            if (used > 0 && static_cast<size_t>(used) < sizeof(line))
                used += snprintf(line + used, sizeof(line) - used, " %08x", __builtin_bswap32(rgba));
        }
    fprintf(stderr, "%s\n", line);
    read_buffer(static_cast<unsigned>(read_state));
    bind_fb(kReadFb, static_cast<unsigned>(read_fb));
    bind_buf(kPackBuffer, static_cast<unsigned>(pack_buffer));
    for (int i = 0; i < 4; ++i) store(kPack[i], pack[i]);
}

// The host buffers one thunk call bounces its pointer arguments through. Most calls need none, and building and
// destroying eighteen vectors on every call was visible in a game's profile (about 8,000 calls per frame), so a call
// takes a set on first use and returns it on exit. Sets are reused with their capacity (a thread keeps a few), and a
// nested call (a guest callback that calls another thunk) takes its own. A buffer bigger than kKeepBytes is freed.
namespace {
constexpr int kBounceSlots = 16;
struct BounceSet {
    std::vector<uint8_t> buf[kBounceSlots];
    std::vector<const char*> string_array;                  // STRING_ARRAY: host pointers handed to the driver
    std::vector<std::vector<uint8_t>> string_array_bounces;  // and the bytes of any string that had to be copied
};
class BounceLease {
public:
    BounceLease() = default;
    BounceLease(const BounceLease&) = delete;
    BounceLease& operator=(const BounceLease&) = delete;
    ~BounceLease() {
        if (!set_) return;
        constexpr size_t kKeepBytes = 1 << 20;
        for (auto& b : set_->buf) {
            b.clear();
            if (b.capacity() > kKeepBytes) std::vector<uint8_t>().swap(b);
        }
        set_->string_array.clear();
        set_->string_array_bounces.clear();
        pool().push_back(std::move(set_));
    }
    BounceSet& get() {
        if (!set_) {
            auto& free_sets = pool();
            if (free_sets.empty()) {
                set_ = std::make_unique<BounceSet>();
            } else {
                set_ = std::move(free_sets.back());
                free_sets.pop_back();
            }
        }
        return *set_;
    }
private:
    static std::vector<std::unique_ptr<BounceSet>>& pool() {
        thread_local std::vector<std::unique_ptr<BounceSet>> free_sets;
        return free_sets;
    }
    std::unique_ptr<BounceSet> set_;
};
}  // namespace

int64_t GraphicThunk::dispatch(CPU& cpu, uint32_t symbol_id) {
    const auto& dbgf = sys_dbg();  // read once: each dbg() is a guarded static load, and a call makes dozens
    if (!impl_ || !impl_->enabled || !impl_->initialized) {
        return -ENOSYS;
    }
    const uint32_t local_id = GraphicThunk::graphics_local_index(symbol_id);
    if (local_id == UINT32_MAX) {
        return -ENOENT;
    }
    if (local_id >= impl_->id_to_idx_.size()) {
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] dispatch: unknown symbol_id=%u\n", symbol_id);
        }
        return -ENOENT;
    }
    auto [lib_idx, ent_idx] = impl_->id_to_idx_[local_id];
    const auto& entry = impl_->libs_[lib_idx].entries[ent_idx];
    if (entry.spec && !allowed_for_guest(entry.spec->lib)) return -ENOSYS;
    // The target whose buffer the call before this one, on this thread, gave new storage without contents (glBufferData with NULL).
    static thread_local uint32_t orphaned_target = 0;
    const uint32_t orphaned = std::exchange(
        orphaned_target, entry.sym == Sym::glBufferData && !cpu.regs[2] ? static_cast<uint32_t>(cpu.regs[0]) : 0);
    if (entry.buffer_effect != BufferEffect::None) impl_->note_buffer_effect(entry.buffer_effect, &cpu.regs[0]);
    // A host fault below (a driver or libc reading an untranslated guest pointer) names this call.
    host_call::Scope thunk_scope(entry.spec ? entry.spec->name : entry.name.c_str());
    BIFROST_ZONE_DYNAMIC(entry.spec ? entry.spec->name : entry.name.c_str());  // BIFROST_PROF=tracy: one zone per call, by symbol
    frame_trace::name_call(entry.spec ? entry.spec->name : entry.name.c_str());
    if (dbgf.frame_trace) ++frame_calls()[entry.name];
    // libGLESv1_CM's commands work in an ES 1 app's context only. Another may have no entry point for them.
    if (entry.spec && entry.spec->lib == thunk::LibFamily::GL &&
        frost::AndroidSurfaceManager::instance().android_runtime() && !impl_->gles1_current() &&
        gles1::fixed_function(entry.name)) {
        gles1::report_no_context(entry.name.c_str());
        cpu.regs[0] = 0;
        return 0;
    }

    // Core binding calls have only one or two unsigned arguments, no
    // pointers, callbacks or return value. Leave diagnostic host-call
    // tracing on the general path.
    if (entry.spec && entry.spec->policy == thunk::Policy::ELIDE_BIND && entry.host_fn &&
        (entry.sym == Sym::glBindBuffer || entry.sym == Sym::glBindTexture ||
         entry.sym == Sym::glUseProgram || entry.sym == Sym::glBindVertexArray ||
         entry.sym == Sym::glActiveTexture) && impl_->tracker()) {
        static const bool no_elide_ = getenv("BIFROST_NO_ELIDE") != nullptr;
        auto* trk = impl_->tracker();
        bool elided = false;
        if (entry.sym == Sym::glUseProgram) {
            elided = (trk->current_program() == static_cast<uint32_t>(cpu.regs[0]));
        } else if (entry.sym == Sym::glActiveTexture) {
            elided = (trk->active_texture() == static_cast<uint32_t>(cpu.regs[0]));
        } else if (entry.sym == Sym::glBindTexture) {
            // Unknown targets also read as zero from the tracker. Let GL
            // validate them, even when the caller is unbinding texture 0.
            const uint32_t target = cpu.regs[0];
            elided = (target == GL::TEXTURE_2D || target == 0x8513 /* GL_TEXTURE_CUBE_MAP */) &&
                     trk->texture_binding(target) == static_cast<uint32_t>(cpu.regs[1]);
        } else if (entry.sym == Sym::glBindVertexArray) {
            elided = trk->vao_binding() == static_cast<uint32_t>(cpu.regs[0]);
        } else if (entry.sym == Sym::glBindBuffer) {
            // ARRAY_BUFFER is global state; ELEMENT_ARRAY_BUFFER is VAO
            // state (per-VAO capture — a VAO switch restores it with no
            // BindBuffer call). Other/indexed targets never elide: the
            // general map is last-index-wins, not exact per index.
            uint32_t target = static_cast<uint32_t>(cpu.regs[0]);
            uint32_t buf = static_cast<uint32_t>(cpu.regs[1]);
            if (target == 0x8892) {  // GL_ARRAY_BUFFER
                elided = (trk->array_buffer_binding() == buf);
            } else if (target == 0x8893) {  // GL_ELEMENT_ARRAY_BUFFER
                bool known = false;
                uint32_t cur = trk->vao_element_binding(known);
                elided = (known && cur == buf);
            }
        }
        if (elided && !no_elide_) {
            if (dbgf.thunk_trace) {
                fprintf(stderr, "[thunk] elide %s (redundant)\n",
                        entry.name.c_str());
            }
            cpu.regs[0] = 0;
            return 0;
        }
        if (!dbgf.thunk_trace) {
            using One = void (*)(uint32_t);
            using Two = void (*)(uint32_t, uint32_t);
            if (entry.sym == Sym::glBindBuffer || entry.sym == Sym::glBindTexture)
                reinterpret_cast<Two>(entry.host_fn)(cpu.regs[0], cpu.regs[1]);
            else
                reinterpret_cast<One>(entry.host_fn)(cpu.regs[0]);
            trk->track_state_change(entry.sym, &cpu.regs[0]);
            if (dbgf.frame_trace) frame_last_call() = entry.name;
            cpu.regs[0] = 0;
            return 0;
        }
    }

#if defined(BIFROST_THUNK_HAVE_SDL2)
    struct SdlCpuScope {
        CPU* previous;
        SdlCpuScope(CPU& current):previous(GraphicThunkImpl::sdl_dispatch_cpu_) {
            GraphicThunkImpl::sdl_dispatch_cpu_ = &current;
        }
        ~SdlCpuScope() { GraphicThunkImpl::sdl_dispatch_cpu_ = previous; }
    } sdl_cpu_scope(cpu);
    if (entry.spec && entry.spec->policy == thunk::Policy::SDL_SURFACE) {
        uint64_t window = cpu.regs[0];
        cpu.regs[0] = impl_->surface_bridge.dispatch(*impl_->mem, cpu, entry.name);
        if (cpu.regs[0] == 0 && (entry.sym == Sym::SDL_UpdateWindowSurface || entry.sym == Sym::SDL_UpdateWindowSurfaceRects))
            window_stats::sdl_present(reinterpret_cast<void*>(window), "SDL surface");
        return 0;
    }
    if (entry.sym == Sym::SDL_DestroyWindow) window_stats::forget(reinterpret_cast<void*>(cpu.regs[0]));
    if (entry.sym == Sym::SDL_DestroyWindow || entry.sym == Sym::SDL_SetWindowSize)
        impl_->surface_bridge.forget_window(*impl_->mem, cpu.regs[0]);
    if (entry.sym == Sym::SDL_Quit) impl_->surface_bridge.clear(*impl_->mem);
#else
    if (entry.spec && entry.spec->policy == thunk::Policy::SDL_SURFACE) {
        cpu.regs[0] = 0;
        return 0;  // no SDL ABI support: never expose a host struct
    }
#endif
    if (auto handled = dispatch_special_policies_(cpu, entry)) return *handled;
    if (impl_->mem) {
        if (auto handled = impl_->android_buffer_images.dispatch(cpu, entry, *impl_->mem)) return *handled;
        if (auto handled = impl_->android_native_fences.dispatch(cpu, entry, *impl_->mem)) return *handled;
        if (auto handled = impl_->compressed_textures.dispatch(cpu, entry, *impl_->mem)) return *handled;
    }

    // ── Android surface interception (eglGetDisplay) ─────────────────
    // On a Wayland host, EGL_DEFAULT_DISPLAY must wrap SDL's wl_display —
    // the SAME connection the ANativeWindow's wl_surface lives on — or
    // Mesa rejects eglCreateWindowSurface cross-connection. An Android process
    // without a window gets its own connection (native_display).
    static const bool no_disp_subst =
        (getenv("BIFROST_NO_DISPLAY_SUBST") != nullptr);
    if (entry.sym == Sym::eglGetDisplay && !no_disp_subst) {
        auto& mgr = frost::AndroidSurfaceManager::instance();
        if (cpu.regs[0] == 0) {
            if (void* display = mgr.native_display())
                cpu.regs[0] = reinterpret_cast<uint64_t>(display);
        }
    }
    // ── Android surface interception (eglCreateWindowSurface) ────────
    // When the native-window argument is an ANativeWindow shim handle
    // (Android surface layer), substitute the HOST native window value so
    // host EGL creates a real window surface. eglSwapBuffers then presents
    // through the normal host path with no further interception.
    uint64_t android_surface_handle = 0;
    if (entry.sym == Sym::eglCreateWindowSurface) {
        auto& mgr = frost::AndroidSurfaceManager::instance();
        if ((android_surface_handle = mgr.surface_handle(cpu.regs[2]))) {
            uint64_t hw = mgr.host_native_window(android_surface_handle);
            if (hw == 0) {
                // No host window backing the shim — EGL_NO_SURFACE.
                if (dbgf.thunk_trace)
                    fprintf(stderr, "[thunk] eglCreateWindowSurface: "
                            "android shim without host window\n");
                cpu.regs[0] = 0;
                return 0;
            }
            if (dbgf.thunk_trace) {
                fprintf(stderr, "[thunk] eglCreateWindowSurface: android "
                        "shim 0x%llx -> host window 0x%llx\n",
                        static_cast<unsigned long long>(cpu.regs[2]),
                        static_cast<unsigned long long>(hw));
            }
            cpu.regs[2] = hw;
        }
    }

    if (auto handled = dispatch_guest_callbacks_(cpu, entry)) return *handled;
    if (auto handled = dispatch_float_abi_(cpu, entry)) return *handled;
    // ── Integer/pointer path with optional stack args ────────────────
    // 16-arg ceiling: glCopyImageSubData takes 15 (8 reg + 7 stack).
    // Anything past the ceiling reads as 0 (silent corruption), so the
    // cap must cover the widest table row.
    constexpr int kMaxArgs = 16;
    uint64_t args[kMaxArgs] = {0};
    for (int i = 0; i < 8; i++) args[i] = cpu.regs[i];
    // AAPCS64: args 8+ live on the guest stack at SP, 8-byte slots.
    if (entry.n_stack && impl_->mem) {
        for (uint8_t i = 0; i < entry.n_stack && (8 + i) < kMaxArgs; i++) {
            uint64_t slot = cpu.sp + static_cast<uint64_t>(i) * 8ull;
            impl_->mem->read(slot, &args[8 + i], sizeof(uint64_t));
        }
    }

    // ── SDL_JoystickGetGUID — 16-byte struct return by value ───────────
    // Host SysV x86-64 returns SDL_JoystickGUID (16 bytes, two INTEGER
    // fields) in RAX:RDX; the guest expects it in x0:x1. The row's ARGS is
    // 'i', so the pointer loop never translates the opaque SDL_Joystick*
    // handle — it round-trips as the host pointer SDL_JoystickOpen returned.
    // This arm MUST run before the pointer-args loop.
    if (entry.spec && entry.spec->policy == thunk::Policy::JOY_GUID) {
        struct Guid16 { uint64_t lo, hi; };
        Guid16 g{0, 0};
        if (entry.host_fn) {
            using Fn = Guid16 (*)(uint64_t);
            g = reinterpret_cast<Fn>(entry.host_fn)(cpu.regs[0]);
        }
        cpu.regs[0] = g.lo;
        cpu.regs[1] = g.hi;
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] SDL_JoystickGetGUID(0x%llx) -> %016llx%016llx\n",
                    static_cast<unsigned long long>(args[0]),
                    static_cast<unsigned long long>(g.hi),
                    static_cast<unsigned long long>(g.lo));
        }
        return 0;
    }

    // ── glMapBuffer / glMapBufferRange / glUnmapBuffer / glFlushMappedBufferRange ──
    // The host mapping is a HOST pointer the guest cannot dereference, so
    // the host buffer is mapped as requested and the guest gets a bounce in
    // the guest window, from the buffer's bounce region (kept across maps,
    // freed by glDeleteBuffers), which the guest JIT reads and writes
    // inline. The bounce starts with the buffer's contents, in a map for
    // writing only as well: what the guest does not write has to stay, and
    // the whole bounce goes back. What the region still has from an earlier
    // map is not read again (BufferContents.hpp). Not under GL_MAP_INVALIDATE_* or right
    // after glBufferData(NULL), where there are none, and not with
    // GL_MAP_FLUSH_EXPLICIT_BIT, where only the flushed ranges go back (a
    // flushed byte the guest did not write is then an old one).
    // Guest writes reach the host mapping on glFlushMappedBufferRange, on
    // unmap, and for persistent mappings before buffer-consuming calls;
    // unmap then unmaps the host buffer.
    constexpr uint32_t kGLMapReadBit = 0x0001;
    constexpr uint32_t kGLMapWriteBit = 0x0002;
    constexpr uint32_t kGLMapInvalidateRangeBit = 0x0004;
    constexpr uint32_t kGLMapInvalidateBufferBit = 0x0008;
    constexpr uint32_t kGLMapFlushExplicitBit = 0x0010;
    constexpr uint32_t kGLMapPersistentBit = 0x0040;
    constexpr uint32_t kGLMapCoherentBit = 0x0080;
    constexpr uint32_t kGLBufferSize = 0x8764;
    constexpr uint32_t coherent_write = kGLMapPersistentBit | kGLMapCoherentBit | kGLMapWriteBit;
    if (entry.spec) {
        thunk::Policy mpol = entry.spec->policy;
        if (mpol == thunk::Policy::MAP_BUFFER) {
            const bool is_range = entry.sym == Sym::glMapBufferRange || entry.sym == Sym::glMapBufferRangeEXT;
            uint32_t target = static_cast<uint32_t>(args[0]);
            uint32_t access = static_cast<uint32_t>(is_range ? args[3] : args[1]);
            if (!is_range) {
                // glMapBuffer takes an ACCESS ENUM, not a bitfield:
                // GL_READ_ONLY=0x88B8 / GL_WRITE_ONLY=0x88B9 /
                // GL_READ_WRITE=0x88BA. None of their bits overlap the
                // GL_MAP_*_BIT masks (e.g. 0x88B9 & GL_MAP_WRITE_BIT==0),
                // so without this normalization the writeback-on-unmap
                // check below silently dropped every glMapBuffer write.
                if (access == 0x88B8)      access = kGLMapReadBit;
                else if (access == 0x88B9) access = kGLMapWriteBit;
                else if (access == 0x88BA) access = kGLMapReadBit | kGLMapWriteBit;
            }
            uint64_t offset = is_range ? args[1] : 0;
            uint64_t length = is_range ? args[2] : 0;
            cpu.regs[0] = 0;
            auto& group = impl_->buffers();
            if (!impl_->mem || !impl_->tracker() ||
                !impl_->gl_get_buffer_parameteriv_fn_ || !impl_->gl_map_buffer_range_fn_ ||
                !impl_->gl_unmap_buffer_fn_) {
                if (dbgf.thunk_trace)
                    fprintf(stderr, "[thunk] %s: unavailable (mem/tracker/host fns)\n",
                            entry.name.c_str());
                return 0;
            }
            using MapFn = void* (*)(uint32_t, intptr_t, intptr_t, uint32_t);
            const auto host_map = reinterpret_cast<MapFn>(impl_->gl_map_buffer_range_fn_);
            uint32_t buffer = impl_->tracker()->buffer_binding(target);
            {
                // Reserve the buffer key with a PLACEHOLDER (bounce=0) under the lock: this is what makes the double-map check
                // atomic. (Re-checking here and inserting much later, after mmap_alloc + host GL queries, would let two threads both
                // pass the check and both allocate a bounce, and the second insert would silently orphan the first.) Holders see
                // bounce=0 and skip writeback/untrack until the real mapping lands.
                std::unique_lock<std::mutex> g(impl_->mu);
                if (buffer == 0 || group.mappings.count(buffer)) {
                    g.unlock();
                    if (dbgf.thunk_trace)
                        fprintf(stderr, "[thunk] %s: target 0x%x, buffer %u: nothing bound or already mapped\n",
                                entry.name.c_str(), target, buffer);
                    // The host refuses the map too, and has the error for glGetError.
                    host_map(target, static_cast<intptr_t>(offset), is_range ? static_cast<intptr_t>(length) : 1, access);
                    return 0;
                }
                group.mappings[buffer] =
                    GraphicThunkImpl::BufferMapping{0, 0, 0, target, access};
            }
            if (!is_range) {
                // Whole-buffer map: query the host for the buffer size.
                int32_t size = 0;
                using ParamFn = void (*)(uint32_t, uint32_t, int32_t*);
                reinterpret_cast<ParamFn>(impl_->gl_get_buffer_parameteriv_fn_)(
                    target, kGLBufferSize, &size);
                length = (size > 0) ? static_cast<uint64_t>(size) : 0;
            }
            // Slow-path failure cleanup: drop OUR placeholder (and only
            // the placeholder — bounce==0 — so a real mapping installed
            // by a racing map after our unmap can't be nuked) or the
            // buffer stays "mapped" forever.
            auto drop_placeholder_ = [&]() {
                std::lock_guard<std::mutex> g(impl_->mu);
                auto it = group.mappings.find(buffer);
                if (it != group.mappings.end() && it->second.bounce == 0)
                    group.mappings.erase(it);
            };
            // The host validates the access bits against the buffer's storage
            // (persistent maps need immutable storage, ...). A refused map
            // returns NULL and leaves the host's error for glGetError.
            auto* host = static_cast<uint8_t*>(
                host_map(target, static_cast<intptr_t>(offset), static_cast<intptr_t>(length), access));
            if (!host) {
                drop_placeholder_();
                return 0;
            }
            using UnmapFn = uint8_t (*)(uint32_t);
            // The buffer's bounce region, kept across maps: Memory is called
            // only to replace a region that is too small. The placeholder
            // above keeps a second map of this buffer out until this one ends.
            uint64_t bounce = 0;
            GraphicThunkImpl::BounceRegion outgrown{};
            const bool has_contents = orphaned != target && !(access & (kGLMapInvalidateRangeBit | kGLMapInvalidateBufferBit));
            const bool reads_contents = has_contents && ((access & kGLMapReadBit) || !(access & kGLMapFlushExplicitBit));
            // A region holds a buffer up to this size at the buffer's own offsets, so that maps of other ranges don't overwrite it.
            constexpr uint64_t most_placed = uint64_t{64} << 20;
            uint64_t at = 0;  // where in the region this map lies
            std::vector<std::pair<uint64_t, uint64_t>> missing;
            {
                std::lock_guard<std::mutex> g(impl_->mu);
                const auto known = group.contents.find(buffer);
                BufferContents* contents = known != group.contents.end() ? &known->second : nullptr;
                if (group.followed && buffer != GLStateTracker::kDeletedName && !(access & kGLMapPersistentBit) &&
                    offset + length <= most_placed && !(contents && contents->gpu_writes)) {
                    if (reads_contents) {
                        if (!contents) contents = &group.contents[buffer];
                        contents->placed = true;
                        contents->current.gaps(offset, offset + length, [&](uint64_t from, uint64_t to) { missing.emplace_back(from, to); });
                    }
                    if (contents && contents->placed) at = offset;
                } else if (reads_contents) {
                    missing.emplace_back(offset, offset + length);
                }
                if (contents && at != offset) contents->current.clear();
                // The bounce and the buffer differ until the unmap. Nothing looks at the range before, but after these it stays so.
                if (contents && (access & (kGLMapFlushExplicitBit | kGLMapPersistentBit))) contents->current.remove(offset, offset + length);
                auto it = group.bounces.find(buffer);
                if (it != group.bounces.end()) {
                    if (it->second.capacity >= at + length) {
                        bounce = it->second.addr;
                    } else {
                        outgrown = it->second;
                        group.bounces.erase(it);
                    }
                }
            }
            if (!bounce) {
                const uint64_t capacity =
                    (std::max(at + length, 2 * outgrown.capacity) + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
                bounce = impl_->mem->mmap_alloc(capacity);
                // What the region held of other ranges is still current.
                if (bounce && outgrown.addr && at == offset) {
                    uint8_t* const to = impl_->mem->guest_to_host_ptr(bounce);
                    const uint8_t* const from = impl_->mem->guest_to_host_ptr(outgrown.addr);
                    if (to && from) memcpy(to, from, outgrown.capacity);
                }
                if (bounce) {
                    std::lock_guard<std::mutex> g(impl_->mu);
                    group.bounces[buffer] = GraphicThunkImpl::BounceRegion{bounce, capacity};
                }
            }
            if (outgrown.addr) impl_->mem->untrack_allocation(outgrown.addr, outgrown.capacity);
            if (bounce) bounce += at;
            uint8_t* bounce_ptr = bounce ? impl_->mem->guest_to_host_ptr(bounce) : nullptr;
            if (!bounce_ptr) {
                if (dbgf.thunk_trace)
                    fprintf(stderr, "[thunk] %s: no bounce for %llu bytes\n",
                            entry.name.c_str(),
                            static_cast<unsigned long long>(length));
                reinterpret_cast<UnmapFn>(impl_->gl_unmap_buffer_fn_)(target);
                drop_placeholder_();
                std::lock_guard<std::mutex> g(impl_->mu);
                if (const auto it = group.contents.find(buffer); it != group.contents.end()) it->second.current.clear();
                return 0;
            }
            // The mapping may be the card's memory, where ordinary loads take 2 ms for 64 KB and streaming ones 0.15 ms.
            if (!missing.empty()) _mm_mfence();  // streaming loads may not use a line fetched before the GPU wrote it
            for (const auto& [from, to] : missing)
                vk_mapped::copy_from_mapping(bounce_ptr + (from - offset), host + (from - offset), to - from);
            {
                std::lock_guard<std::mutex> g(impl_->mu);
                group.mappings[buffer] =
                    GraphicThunkImpl::BufferMapping{bounce, length, offset,
                                                    target, access, host};
                if ((access & coherent_write) == coherent_write)
                    group.has_coherent.store(true, std::memory_order_release);
            }
            cpu.regs[0] = bounce;
            if (dbgf.thunk_trace) {
                fprintf(stderr, "[thunk] %s: buffer=%u target=0x%x off=%llu "
                        "len=%llu acc=0x%x → bounce=0x%llx\n",
                        entry.name.c_str(), buffer, target,
                        static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(length), access,
                        static_cast<unsigned long long>(bounce));
            }
            return 0;
        }
        if (mpol == thunk::Policy::UNMAP_BUFFER) {
            // glUnmapBuffer ends every mapping, persistent ones included
            // (GL 4.6 / ES 3.2 6.3.1). The host returns GL_FALSE with
            // INVALID_OPERATION for a buffer that is not mapped.
            uint32_t target = static_cast<uint32_t>(args[0]);
            cpu.regs[0] = 0;
            auto& group = impl_->buffers();
            if (!impl_->mem || !impl_->tracker() || !impl_->gl_unmap_buffer_fn_) return 0;
            uint32_t buffer = impl_->tracker()->buffer_binding(target);
            GraphicThunkImpl::BufferMapping m{};
            bool found = false;
            {
                std::lock_guard<std::mutex> g(impl_->mu);
                auto it = group.mappings.find(buffer);
                if (it != group.mappings.end() && it->second.host) {
                    m = it->second;
                    group.mappings.erase(it);
                    found = true;
                }
            }
            if (found && (m.access & kGLMapWriteBit) && !(m.access & kGLMapFlushExplicitBit))
                if (const uint8_t* bounce = impl_->mem->guest_to_host_ptr(m.bounce))
                    memcpy(m.host, bounce, m.size);
            // The bounce stays in the buffer's region for its next map.
            using UnmapFn = uint8_t (*)(uint32_t);
            cpu.regs[0] = reinterpret_cast<UnmapFn>(impl_->gl_unmap_buffer_fn_)(target);
            if (found) {
                std::lock_guard<std::mutex> g(impl_->mu);
                if (const auto it = group.contents.find(buffer); it != group.contents.end()) {
                    auto& contents = it->second;
                    if (!static_cast<uint8_t>(cpu.regs[0])) contents.current.clear();  // the contents were lost
                    else if (!contents.gpu_writes && (contents.placed || m.offset == 0) &&
                             !(m.access & (kGLMapFlushExplicitBit | kGLMapPersistentBit)) &&
                             ((m.access & kGLMapWriteBit) || !(m.access & (kGLMapInvalidateRangeBit | kGLMapInvalidateBufferBit))))
                        contents.current.add(m.offset, m.offset + m.size);
                }
            }
            if (dbgf.thunk_trace)
                fprintf(stderr, "[thunk] glUnmapBuffer: buffer=%u target=0x%x %s -> %llu\n",
                        buffer, target, found ? "ok" : "(not mapped)",
                        static_cast<unsigned long long>(cpu.regs[0]));
            return 0;
        }
        if (mpol == thunk::Policy::FLUSH_BUFFER) {
            // glFlushMappedBufferRange(target, offset, length): the offset
            // is relative to the mapping. Copy that bounce range into the
            // host mapping, then let the host flush and validate it
            // (INVALID_OPERATION without GL_MAP_FLUSH_EXPLICIT_BIT, ...).
            uint32_t target = static_cast<uint32_t>(args[0]);
            uint64_t offset = args[1];
            uint64_t length = args[2];
            cpu.regs[0] = 0;
            auto& group = impl_->buffers();
            if (!impl_->mem || !impl_->tracker() || !impl_->gl_flush_mapped_buffer_range_fn_)
                return 0;
            uint32_t buffer = impl_->tracker()->buffer_binding(target);
            {
                std::lock_guard<std::mutex> g(impl_->mu);
                auto it = group.mappings.find(buffer);
                if (it != group.mappings.end() && it->second.host &&
                    (it->second.access & kGLMapWriteBit) && offset <= it->second.size &&
                    length <= it->second.size - offset) {
                    const auto& m = it->second;
                    if (const uint8_t* bounce = impl_->mem->guest_to_host_ptr(m.bounce + offset))
                        memcpy(m.host + offset, bounce, length);
                }
            }
            using FlushFn = void (*)(uint32_t, intptr_t, intptr_t);
            reinterpret_cast<FlushFn>(impl_->gl_flush_mapped_buffer_range_fn_)(
                target, static_cast<intptr_t>(offset), static_cast<intptr_t>(length));
            if (dbgf.thunk_trace)
                fprintf(stderr, "[thunk] glFlushMappedBufferRange: buffer=%u "
                        "target=0x%x off=%llu len=%llu\n", buffer, target,
                        static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(length));
            return 0;
        }
    }

    // GetProcAddress(name): return guest trampoline for a registered
    // GL/EGL/SDL symbol, or 0 if unknown. Games resolve most GL via this.
    // A function the driver lacks is 0 too, since a program checks the pointer
    // to choose its path. Android's own libEGL answers for EGL functions
    // whatever the driver has (sExtensionMap in egl_platform_entries.cpp), and
    // apps rely on it: WebView calls eglDupNativeFenceFDANDROID unchecked.
    if (entry.flags & THUNK_GET_PROC) {
        char namebuf[256];
        const char* name = nullptr;
        if (args[0] && impl_->mem) {
            uint8_t* hp = impl_->mem->guest_to_host_ptr(args[0]);
            if (hp) {
                // Window alias reads can't fault (full reservation), but
                // an unterminated guest pointer would run into garbage:
                // accept it only with a NUL inside 255 bytes, else fall
                // through to the bounded copy below.
                size_t n = 0;
                while (n < sizeof(namebuf) - 1 && hp[n]) n++;
                if (hp[n] == 0) {
                    name = reinterpret_cast<const char*>(hp);
                }
            }
            if (!name) {
                size_t n = 0;
                for (; n + 1 < sizeof(namebuf); n++) {
                    uint8_t c = 0;
                    try { impl_->mem->read(args[0] + n, &c, 1); }
                    catch (...) { break; }
                    namebuf[n] = static_cast<char>(c);
                    if (c == 0) break;
                }
                namebuf[sizeof(namebuf) - 1] = 0;
                name = namebuf;
            }
        }
        const auto absent = [](const SymbolEntry& e) {
            return (e.flags & THUNK_NOT_ON_HOST) &&
                   !(e.spec->lib == thunk::LibFamily::EGL && frost::AndroidSurfaceManager::instance().android_runtime());
        };
        uint64_t found = 0;
        if (name && name[0]) {
            // ARB-suffixed aliases (glBindBufferARB, glActiveTextureARB,
            // …): games built against GL_ARB_* extensions fetch the
            // suffixed name while the table registers the core name.
            // Strip a trailing "ARB" and retry before giving up.
            char corebuf[256];
            const char* try_names[2] = { name, nullptr };
            size_t len = strlen(name);
            if (len > 3 && len < sizeof(corebuf) &&
                    !strcmp(name + len - 3, "ARB")) {
                memcpy(corebuf, name, len - 3);
                corebuf[len - 3] = 0;
                try_names[1] = corebuf;
            }
            for (int ti = 0; ti < 2 && !found; ti++) {
                if (!try_names[ti]) break;
                for (const auto& lib : impl_->libs_) {
                    for (const auto& e : lib.entries) {
                        if (e.name == try_names[ti] && !absent(e)) {
                            found = e.guest_addr;
                            break;
                        }
                    }
                    if (found) break;
                }
            }
        }
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] GetProcAddress('%s') → 0x%llx\n",
                    name ? name : "(null)",
                    static_cast<unsigned long long>(found));
        }
        cpu.regs[0] = found;
        return 0;
    }

    // SizeKinds whose pointer arg is a pure HOST INPUT (upload/read):
    // the host never writes through that bounce, so marking it
    // need_wb would copy stale bounce bytes back over live guest
    // memory after the call. Download/query kinds (READPIXELS,
    // STIPPLE, X_*) still write back normally.
    auto input_only_size = [](thunk::SizeKind sk) {
        switch (sk) {
            case thunk::SizeKind::ARG1: case thunk::SizeKind::ARG2:
            case thunk::SizeKind::ARG6:
            case thunk::SizeKind::TEX2D: case thunk::SizeKind::TEXSUB:
            case thunk::SizeKind::TEX3D:
            case thunk::SizeKind::TEXIMAGE1D: case thunk::SizeKind::TEXSUBIMAGE1D:
            case thunk::SizeKind::TEXSUBIMAGE3D:
            case thunk::SizeKind::DRAWPIXELS: case thunk::SizeKind::BITMAP:
            case thunk::SizeKind::QUEUEAUDIO: case thunk::SizeKind::PITCH_H:
                return true;
            default:
                return false;
        }
    };

    auto translate_ptr = [&](uint64_t& a, int idx,
                             std::vector<uint8_t>* bounce,
                             uint64_t* guest_orig,
                             bool* need_wb) {
        if (a == 0 || !impl_->mem) return;
        uint8_t* host_ptr = impl_->mem->guest_to_host_ptr(a);
        if (host_ptr) {
            a = reinterpret_cast<uint64_t>(host_ptr);
            return;
        }
        // High-stack / sparse-page pointer: bounce through a host buffer.
        // Default 64 KiB covers modest textures/VBO uploads; the SIZE
        // column of the spec overrides it where the exact size is known.
        size_t kBounce = 65536;
#if defined(BIFROST_THUNK_HAVE_SDL2)
        // SDL event/out-int buffers are small fixed ABI objects. Reading
        // a generic 64 KiB bounce across a callback stack's guard page
        // fails and substitutes zeros, silently losing nested input.
        if (idx == 0 && (entry.sym == Sym::SDL_PushEvent ||
                         entry.sym == Sym::SDL_PollEvent ||
                         entry.sym == Sym::SDL_WaitEvent ||
                         entry.sym == Sym::SDL_WaitEventTimeout))
            kBounce = sizeof(SDL_Event);
        if ((entry.sym == Sym::SDL_GetMouseState ||
             entry.sym == Sym::SDL_GetRelativeMouseState) && idx < 2)
            kBounce = sizeof(int);
#endif
#if defined(BIFROST_THUNK_HAVE_SDL2)
        if ((entry.sym == Sym::SDL_GetWindowPosition ||
             entry.sym == Sym::SDL_GetWindowSize) && idx >= 1)
            kBounce = sizeof(int);
        if (entry.sym == Sym::SDL_GetDisplayDPI && idx >= 1)
            kBounce = sizeof(float);
        if (entry.sym == Sym::SDL_GetWindowDisplayMode && idx == 1)
            kBounce = sizeof(SDL_DisplayMode);
        if (entry.sym == Sym::SDL_SetTextInputRect && idx == 0)
            kBounce = sizeof(SDL_Rect);
        if (entry.sym == Sym::SDL_GetWindowGammaRamp && idx >= 1)
            kBounce = 256 * sizeof(uint16_t);
#endif
        // What the host driver accesses on a pixel transfer: rows, images and skips as glPixelStorei set them.
        uint64_t pad_extent = 0;
        auto pixel_extent_ = [&](bool upload, uint64_t w, uint64_t h, uint64_t images, uint64_t pixel_bytes) {
            return impl_->tracker() ? impl_->tracker()->picture_bytes(upload, w, h, images, pixel_bytes) : 0;
        };
        // Bytes per pixel for a GL format/type pair. Packed pixel types
        // have fixed sizes independent of format component count.
        // Unknown combos conservatively default to one byte/pixel.
        auto pixel_bps_ = [](uint64_t fmt, uint64_t type) -> uint64_t {
            uint64_t channels = 1;
            switch (fmt) {
                case 0x1907: case 0x80E0: channels = 3; break;  // GL_RGB / GL_BGR
                case 0x1908: case 0x80E1: channels = 4; break;  // GL_RGBA / GL_BGRA
                case 0x190A: case 0x8227: case 0x8228:
                case 0x822B: case 0x822C: channels = 2; break;  // LA / RG
                case 0x84F9: channels = 2; break;               // GL_DEPTH_STENCIL
                case 0x8229: case 0x822A: case 0x8D94:
                case 0x1903: case 0x1904: case 0x1905:
                case 0x1906: case 0x1909: case 0x1902:
                    channels = 1; break;                         // RED / ALPHA / DEPTH
                default: break;                                  // 1 (GL_RED/GL_ALPHA/...)
            }
            switch (type) {
                case 0x8032: case 0x8362: return 1;              // packed 3-3-2
                case 0x8363: case 0x8364:                       // packed 5-6-5
                case 0x8033: case 0x8365:                       // packed 4-4-4-4
                case 0x8034: case 0x8366: return 2;             // packed 5-5-5-1
                case 0x8035: case 0x8367:                       // packed 8-8-8-8
                case 0x8036: case 0x8368:                       // packed 10-10-10-2
                case 0x8C3B: case 0x8C3E: case 0x84FA: return 4;// packed 32-bit
                case 0x8DAD: return 8;                          // packed depth/stencil
                case 0x1400: case 0x1401: return channels;      // BYTE/UBYTE
                case 0x1402: case 0x1403: case 0x140B:
                    return channels * 2;                        // SHORT/USHORT/HALF
                case 0x1404: case 0x1405: case 0x1406: case 0x140C:
                    return channels * 4;                        // INT/UINT/FLOAT/FIXED
                default: return channels;
            }
        };
        const thunk::SizeKind sk = entry.spec ? entry.spec->size
                                              : thunk::SizeKind::NONE;
        switch (sk) {
        case thunk::SizeKind::ARG1:
            // glBufferData(target, size, data, usage): data is arg2.
            if (idx == 2) {
                uint64_t sz = args[1];
                if (sz > 0 && sz < (16ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        case thunk::SizeKind::ARG2:
            // glBufferSubData(target, offset, size, data): data is arg3.
            if (idx == 3) {
                uint64_t sz = args[2];
                if (sz > 0 && sz < (16ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        case thunk::SizeKind::ARG6:
            // glCompressedTexImage2D(target, level, internalformat, width,
            // height, border, imageSize, data): data is arg7, sized by
            // arg6 (imageSize).
            if (idx == 7) {
                uint64_t sz = args[6];
                if (sz > 0 && sz < (16ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        case thunk::SizeKind::TEX2D:
            // glTexImage2D(target, level, internalformat, width, height,
            // border, format, type, pixels): pixels is arg8. Width/height
            // are args 3/4.
            if (idx == 8) {
                uint64_t w = args[3], h = args[4];
                uint64_t fmt = args[6], type = args[7];
                const uint64_t bps = pixel_bps_(fmt, type);
                uint64_t sz = w * h * bps;
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, h, 0, bps);
                }
            }
            break;
        case thunk::SizeKind::TEXSUB:
            // glTexSubImage2D(target, level, xoffset, yoffset, width,
            // height, format, type, pixels): pixels is arg8. Width/height
            // are args 4/5 (args 3 is yoffset, NOT width).
            if (idx == 8) {
                uint64_t w = args[4], h = args[5];
                uint64_t fmt = args[6], type = args[7];
                const uint64_t bps = pixel_bps_(fmt, type);
                uint64_t sz = w * h * bps;
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, h, 0, bps);
                }
            }
            break;
        case thunk::SizeKind::TEX3D:
            // glTexImage3D(target, level, internalformat, width, height,
            // depth, border, format, type, pixels): pixels is arg9. Host
            // reads width*height*depth*channels*type_size — a font atlas
            // volume dwarfs the default 64 KiB bounce.
            if (idx == 9) {
                uint64_t w = args[3], h = args[4], d = args[5];
                uint64_t fmt = args[7], type = args[8];
                const uint64_t bps = pixel_bps_(fmt, type);
                uint64_t sz = w * h * d * bps;
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, h, d, bps);
                }
            }
            break;
        case thunk::SizeKind::DRAWPIXELS:
            // glDrawPixels(width, height, format, type, pixels): pixels is
            // arg4 (upload — host reads it).
            if (idx == 4) {
                uint64_t w = args[0], h = args[1];
                uint64_t sz = w * h * pixel_bps_(args[2], args[3]);
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, h, 0, pixel_bps_(args[2], args[3]));
                }
            }
            break;
        case thunk::SizeKind::BITMAP:  // FloatABI.cpp makes this call
            break;
        case thunk::SizeKind::TEXIMAGE1D:
            // glTexImage1D(target, level, internalformat, width, border,
            // format, type, data): data is arg7, one row of width pixels.
            if (idx == 7) {
                uint64_t w = args[3];
                uint64_t sz = w * pixel_bps_(args[5], args[6]);
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, 1, 0, pixel_bps_(args[5], args[6]));
                }
            }
            break;
        case thunk::SizeKind::TEXSUBIMAGE1D:
            // glTexSubImage1D(target, level, xoffset, width, format, type,
            // data): data is arg6, one row of width pixels.
            if (idx == 6) {
                uint64_t w = args[3];
                uint64_t sz = w * pixel_bps_(args[4], args[5]);
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, 1, 0, pixel_bps_(args[4], args[5]));
                }
            }
            break;
        case thunk::SizeKind::TEXSUBIMAGE3D:
            // glTexSubImage3D(target, level, xo, yo, zo, w, h, d, format,
            // type, data): data is arg10.
            if (idx == 10) {
                uint64_t w = args[5], h = args[6], d = args[7];
                uint64_t bps = pixel_bps_(args[8], args[9]);
                uint64_t sz = w * h * d * bps;
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(true, w, h, d, bps);
                }
            }
            break;
        case thunk::SizeKind::STIPPLE:
            // glPolygonStipple/glGetPolygonStipple(mask): fixed 32×32-bit
            // image = 128 bytes (rows of 4 bytes match default alignment).
            kBounce = 128;
            break;
        case thunk::SizeKind::PITCH_H:
            // SDL_UpdateTexture: pixels buffer = pitch (args[3]) * height.
            if (idx == 2) {
                uint64_t h = 0;
                {
                    std::lock_guard<std::mutex> lk(impl_->state_mu);
                    auto it = impl_->sdl_tex_sizes_.find(args[0]);
                    if (it != impl_->sdl_tex_sizes_.end()) h = it->second.second;
                }
                if (h) {
                    uint64_t sz = args[3] * h;
                    if (sz > 0 && sz < (16ull << 20)) kBounce = static_cast<size_t>(sz);
                }
            }
            break;
        case thunk::SizeKind::READPIXELS:
            // glReadPixels(x, y, width, height, format, type, pixels):
            // host writes width*height*channels*type_size into the out-buffer.
            if (idx == 6) {
                uint64_t w = args[2], h = args[3];
                uint64_t fmt = args[4], type = args[5];
                const uint64_t bps = pixel_bps_(fmt, type);
                uint64_t sz = w * h * bps;
                if (sz > 0 && sz < (64ull << 20)) {
                    kBounce = static_cast<size_t>(sz);
                    pad_extent = pixel_extent_(false, w, h, 0, bps);
                }
            }
            break;
        case thunk::SizeKind::QUEUEAUDIO:
            // SDL_QueueAudio(dev, data, len): host reads exactly len bytes.
            if (idx == 1) {
                uint64_t sz = args[2];
                if (sz > 0 && sz < (64ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        default:
            break;
        }
        if (entry.sym == Sym::glTexImage2D && dbgf.thunk_trace) {
            static int tex_trace_n = 0;
            if (tex_trace_n++ < 80) {
                fprintf(stderr,
                        "[thunk] glTexImage2D full: target=0x%llx level=%llu "
                        "internal=0x%llx %llux%llu border=%llu format=0x%llx "
                        "type=0x%llx bytes=%zu\n",
                        (unsigned long long)args[0],
                        (unsigned long long)args[1],
                        (unsigned long long)args[2],
                        (unsigned long long)args[3],
                        (unsigned long long)args[4],
                        (unsigned long long)args[5],
                        (unsigned long long)args[6],
                        (unsigned long long)args[7], kBounce);
            }
        }
        // Copy the full pixel-store extent. Reserving capacity alone is not
        // enough: GL reads/writes row padding too, and uploads need those
        // guest bytes at the offsets the host driver will consume.
        if (pad_extent > static_cast<uint64_t>(kBounce) &&
            pad_extent < (64ull << 20))
            kBounce = static_cast<size_t>(pad_extent);
        bounce->resize(kBounce);
        try {
            impl_->mem->read(a, bounce->data(), kBounce);
        } catch (...) {
            // Keep the full padded extent available to the host driver.
            std::fill(bounce->begin(), bounce->end(), 0);
        }
        *guest_orig = a;
        *need_wb = !input_only_size(sk);
        a = reinterpret_cast<uint64_t>(bounce->data());
        (void)idx;
    };

    // Taken on the first pointer argument that needs a bounce, returned when the call ends (BounceLease above).
    // STRING_ARRAY keeps its host string pointers (and any bounced string bytes) in the same set: they replace a
    // guest `const char* const*` and must live until the host call returns.
    static_assert(kMaxArgs == kBounceSlots, "bounce slots follow the argument ceiling");
    BounceLease bounce_lease;
    uint64_t bounce_guest[kMaxArgs] = {0};
    bool bounce_wb[kMaxArgs] = {false};

    // VA_PTR/EL_PTR symbols own their pointer args (the binding-aware block
    // below translates them ONLY when no VBO is bound — with a buffer bound
    // the arg is a byte offset into that buffer and must pass through raw).
    // EL_PTR_ARRAY/INDIRECT_PTR own theirs the same way (nested/indirect
    // arms below). The generic loop must NOT touch them: translating offset
    // 4/12 as guest addresses turned them into host alias pointers that
    // host GL then reinterpreted as ~2^47 byte offsets (neverball's menu
    // GUI drew nothing). Also prevents a double translation when
    // binding==0.
    const bool va_ptr_owned =
        entry.spec && (entry.spec->policy == thunk::Policy::VA_PTR ||
                       entry.spec->policy == thunk::Policy::EL_PTR ||
                       entry.spec->policy == thunk::Policy::EL_PTR_ARRAY ||
                       entry.spec->policy == thunk::Policy::INDIRECT_PTR);
    // Pixel pack/unpack buffer arguments are byte offsets, not CPU pointers.
    // Leave them untouched so host GL can interpret them relative to the
    // currently bound PBO. This covers the sized paths and other registered
    // texture transfer calls whose signature still carries a pointer.
    // The families are matched by name once, at registration (SymbolIds.hpp).
    const bool pixel_unpack_call = (entry.pixel_xfer & kPixelUnpack) != 0;
    const bool pixel_pack_call = (entry.pixel_xfer & kPixelPack) != 0;
    bool pixel_data_is_pbo_offset = false;
    if (impl_->tracker()) {
        constexpr uint32_t pixel_pack_buffer_target = 0x88EB;
        constexpr uint32_t pixel_unpack_buffer_target = 0x88EC;
        if (pixel_unpack_call)
            pixel_data_is_pbo_offset =
                impl_->tracker()->buffer_binding(pixel_unpack_buffer_target) != 0;
        else if (pixel_pack_call)
            pixel_data_is_pbo_offset =
                impl_->tracker()->buffer_binding(pixel_pack_buffer_target) != 0;
    }
    // ── DELETE_TRACK: mirror deletes into the state tracker ──────
    // Deleting a bound object unbinds it; without mirroring, name reuse
    // would observe a stale "already bound" and elide a real bind. A
    // program in use stays in use (and keeps its name) until another one is.
    // Rare calls (resource teardown, not per-frame). Falls through.
    if (entry.spec && entry.spec->policy == thunk::Policy::DELETE_TRACK &&
        entry.sym != Sym::glDeleteProgram && impl_->tracker() && impl_->mem) {
        const auto n = static_cast<int32_t>(args[0]);
        if (n > 0 && n <= (1 << 20) && args[1]) {
            std::vector<uint32_t> names(static_cast<size_t>(n));
            try {
                impl_->mem->read(args[1], names.data(), names.size() * 4);
                if (entry.sym == Sym::glDeleteTextures)
                    impl_->for_sharing_trackers([&](GLStateTracker& tracker, bool here) { tracker.unbind_textures(names.data(), names.size(), here); });
                else
                    impl_->tracker()->unbind_vaos(names.data(), names.size());
            } catch (...) {}  // an unreadable list deletes nothing
        }
        // Fall through to the generic path for the real call.
    }
    if (entry.pointer_args && impl_->mem && !va_ptr_owned &&
        !pixel_data_is_pbo_offset) {
        for (int i = 0; i < kMaxArgs; i++) {
            if (entry.pointer_args & (1u << i)) {
                translate_ptr(args[i], i, &bounce_lease.get().buf[i],
                              &bounce_guest[i], &bounce_wb[i]);
            }
        }
    }

    // ── SDL_JoystickGetGUIDString — guid BY VALUE, out-buffer bounce ──
    // Guest AAPCS64: x0/x1 = 16-byte SDL_JoystickGUID (by value), x2 =
    // char* pszGUID (OUT), x3 = cbGUID. The pointer-args loop above already
    // translated args[2]: either a bounce (write back below) or a direct
    // host alias (host wrote into guest memory in place, nothing to copy).
    // Must run AFTER the pointer-args loop so args[2] is host-addressable.
    if (entry.spec && entry.spec->policy == thunk::Policy::JOY_GUID_STR) {
        if (entry.host_fn && args[2] != 0) {
            uint64_t lo = args[0], hi = args[1];
            int size = static_cast<int>(args[3]);
            if (size < 0) size = 0;
            using Fn = void (*)(uint64_t, uint64_t, char*, int);
            reinterpret_cast<Fn>(entry.host_fn)(
                lo, hi, reinterpret_cast<char*>(args[2]), size);
            if (impl_->mem && bounce_guest[2] && bounce_wb[2]) {
                // Clamp the writeback to the guest's buffer capacity
                // (cbGUID) so we never overrun pszGUID[cbGUID].
                size_t wb = static_cast<size_t>(size);
                if (wb > bounce_lease.get().buf[2].size()) wb = bounce_lease.get().buf[2].size();
                impl_->mem->write(bounce_guest[2], bounce_lease.get().buf[2].data(), wb);
            }
        }
        cpu.regs[0] = 0;
        return 0;
    }

    // ── glfwCreateWindow HiDPI compensation ───────────────────────────
    // the game requests a LOGICAL window size (1280x720),
    // but on HiDPI sessions (KDE Scale=2, Wayland/X11) host GLFW makes
    // the PHYSICAL framebuffer scale * the request (2560x1440), and
    // window.c then adopts the framebuffer size as window.size — the
    // game runs at double resolution and the HUD/matrices are laid out
    // for a fullscreen-scale window. Resize the host window by
    // 1/content_scale so glfwGetFramebufferSize returns exactly the
    // requested size. args[2] (title) was translated to a host pointer
    // by the pointer-args loop above.
    if (entry.spec && entry.spec->policy == thunk::Policy::GLFW_CREATE) {
        if (!impl_->glfw_get_window_content_scale_fn_ ||
            !impl_->glfw_set_window_size_fn_ || !entry.host_fn) {
            if (dbgf.thunk_trace)
                fprintf(stderr, "[thunk] glfwCreateWindow: host fns unavailable\n");
            cpu.regs[0] = 0;
            return 0;
        }
        using CreateFn = uint64_t (*)(int, int, const char*, uint64_t, uint64_t);
        uint64_t win = reinterpret_cast<CreateFn>(entry.host_fn)(
            static_cast<int>(args[0]), static_cast<int>(args[1]),
            reinterpret_cast<const char*>(args[2]), args[3], args[4]);
        cpu.regs[0] = win;
        window_stats::api(entry.name,args,win);
        if (win) {
            float xs = 1.0f, ys = 1.0f;
            using ScaleFn = void (*)(uint64_t, float*, float*);
            reinterpret_cast<ScaleFn>(impl_->glfw_get_window_content_scale_fn_)(
                win, &xs, &ys);
            if (xs > 1.01f || ys > 1.01f) {
                int nw = static_cast<int>(static_cast<int64_t>(args[0]) / xs + 0.5f);
                int nh = static_cast<int>(static_cast<int64_t>(args[1]) / ys + 0.5f);
                using SizeFn = void (*)(uint64_t, int, int);
                reinterpret_cast<SizeFn>(impl_->glfw_set_window_size_fn_)(win, nw, nh);
                if (dbgf.thunk_trace)
                    fprintf(stderr, "[thunk] glfwCreateWindow %llux%llu -> resize "
                            "%dx%d (scale %.2f)\n",
                            static_cast<unsigned long long>(args[0]),
                            static_cast<unsigned long long>(args[1]), nw, nh, xs);
            } else if (dbgf.thunk_trace) {
                fprintf(stderr, "[thunk] glfwCreateWindow %llux%llu (scale %.2f)\n",
                        static_cast<unsigned long long>(args[0]),
                        static_cast<unsigned long long>(args[1]), xs);
            }
        }
        return 0;
    }

    // VA_PTR/EL_PTR: these take a *byte offset* into the bound buffer (must
    // NOT be translated) when a buffer is bound, but a real guest pointer
    // for client-side vertex / index arrays (must be translated).
    // GLStateTracker knows the binding; the policy comes from the spec.
    if (impl_->tracker() && entry.spec) {
        if (entry.spec->policy == thunk::Policy::VA_PTR) {
            // Pointer-arg position differs per function:
            //   glVertexAttribPointer*(index,...,stride,ptr) -> arg5
            //   glVertexPointer(size,type,stride,ptr)        -> arg3
            //   glColorPointer(size,size,type,stride,ptr)    -> arg4
            //   glTexCoordPointer(size,type,stride,ptr)      -> arg1
            //   glNormalPointer(type,stride,ptr)             -> arg2
            int pi = 5;
            const char* nm = entry.name.c_str();
            if (!strcmp(nm, "glVertexAttribIPointer") || !strcmp(nm, "glVertexAttribLPointer"))
                pi = 4;  // these variants omit the normalized argument
            if (!strcmp(nm, "glVertexPointer") || !strcmp(nm, "glColorPointer"))
                pi = 3;                               // (size,type,stride,ptr)
            else if (!strcmp(nm, "glTexCoordPointer")) pi = 3;  // (size,type,stride,ptr)
            else if (!strcmp(nm, "glNormalPointer"))   pi = 2;  // (type,stride,ptr)
            static const bool vaptr_dbg = getenv("BIFROST_GUI_DBG");
            if (vaptr_dbg && (!strcmp(nm, "glVertexPointer") ||
                              !strcmp(nm, "glTexCoordPointer")))
                fprintf(stderr, "[vaptr] %s binding=%u arg=%llx -> %s\n",
                        nm, impl_->tracker()->array_buffer_binding(),
                        (unsigned long long)args[pi],
                        impl_->tracker()->array_buffer_binding() ?
                            "OFFSET" : "translate");
            if (impl_->tracker()->array_buffer_binding() == 0 &&
                args[pi] != 0) {
                translate_ptr(args[pi], pi, &bounce_lease.get().buf[pi],
                              &bounce_guest[pi], &bounce_wb[pi]);
            }
        } else if (entry.spec->policy == thunk::Policy::EL_PTR) {
            // Index-array arg position differs per function:
            //   glDrawElements*/glDrawElementsInstanced -> arg3
            //   glDrawRangeElements(mode,start,end,count,type,indices) -> arg5
            //   glDrawRangeElementsBaseVertex(...,type,indices,base) -> arg5
            int pi = 3;
            if (entry.sym == Sym::glDrawRangeElements ||
                entry.sym == Sym::glDrawRangeElementsBaseVertex) pi = 5;
            if (impl_->tracker()->element_array_buffer_binding() == 0 &&
                args[pi] != 0) {
                translate_ptr(args[pi], pi, &bounce_lease.get().buf[pi],
                              &bounce_guest[pi], &bounce_wb[pi]);
            }
        } else if (entry.spec->policy == thunk::Policy::EL_PTR_ARRAY) {
            // glMultiDrawElements(mode, count[], type, indices[], primcount)
            // [+ basevertex[]]: bounce the outer arrays; each inner
            // indices element is a byte offset iff an EBO is bound, else
            // a translated client pointer sized by count[i]*index_size.
            // Input-only: no writeback of the index data.
            do {
                uint64_t n64 = args[4];
                if (n64 == 0 || n64 > 256 || !impl_->mem) break;
                uint32_t n = static_cast<uint32_t>(n64);
                uint32_t isz = 1;
                switch (static_cast<uint32_t>(args[2])) {
                case 0x1401: isz = 1; break;  // UNSIGNED_BYTE
                case 0x1403: isz = 2; break;  // UNSIGNED_SHORT
                case 0x1405: isz = 4; break;  // UNSIGNED_INT
                default: break;
                }
                bool ebo = impl_->tracker()->
                    element_array_buffer_binding() != 0;
                // BaseVertex form has a 6th arg: int32 basevertex array.
                bool has_bv = entry.spec->args &&
                    strlen(entry.spec->args) == 6;
                // Frame-lived staging: the generic emission below reads
                // args[] synchronously, so thread-locals outlive the call.
                // (Vector move transfers element buffers without
                // reallocating, so inner data pointers stay stable.)
                static thread_local std::vector<uint8_t> live_counts;
                static thread_local std::vector<uint64_t> live_outer;
                static thread_local std::vector<std::vector<uint8_t>> live_in;
                static thread_local std::vector<uint8_t> live_bv;
                // Outer count array (int32[], always a guest pointer).
                live_counts.resize((size_t)n * 4);
                {
                    uint8_t* hp = impl_->mem->guest_to_host_ptr(args[1]);
                    if (hp) {
                        memcpy(live_counts.data(), hp, (size_t)n * 4);
                    } else {
                        try {
                            impl_->mem->read(args[1], live_counts.data(),
                                             (size_t)n * 4);
                        } catch (...) { break; }
                    }
                }
                const uint32_t* counts =
                    reinterpret_cast<const uint32_t*>(live_counts.data());
                // Outer indices array (guest ptr[]).
                std::vector<uint64_t> guest_ptrs(n, 0);
                try {
                    impl_->mem->read(args[3], guest_ptrs.data(),
                                     (size_t)n * 8);
                } catch (...) { break; }
                live_in.clear();
                live_in.resize(n);
                live_outer.assign(n, 0);
                bool ok = true;
                for (uint32_t i = 0; i < n; i++) {
                    if (ebo || guest_ptrs[i] == 0) {
                        live_outer[i] = guest_ptrs[i];  // offset or NULL
                        continue;
                    }
                    uint64_t bytes = (uint64_t)counts[i] * isz;
                    if (bytes == 0) {
                        live_outer[i] = 0;
                        continue;
                    }
                    uint8_t* hp = nullptr;
                    // Alias only if the WHOLE index buffer is readable.
                    hp = impl_->mem->guest_to_host_ptr(
                        guest_ptrs[i], Memory::GUEST_PROT_READ, bytes);
                    if (hp) {
                        // Direct-window alias: host reads guest memory
                        // directly, no bounce size cap needed.
                        live_outer[i] = reinterpret_cast<uint64_t>(hp);
                    } else {
                        // Bounce path only: cap to avoid a huge host alloc.
                        // Bogus counts fail closed (NULL + count would
                        // make the host over-read).
                        if (bytes > (16ull << 20)) {
                            cpu.regs[0] = 0;
                            return 0;
                        }
                        live_in[i].resize((size_t)bytes);
                        try {
                            impl_->mem->read(guest_ptrs[i],
                                             live_in[i].data(),
                                             (size_t)bytes);
                        } catch (...) { ok = false; break; }
                        live_outer[i] = reinterpret_cast<uint64_t>(
                            live_in[i].data());
                    }
                }
                if (!ok) break;
                args[1] = reinterpret_cast<uint64_t>(live_counts.data());
                args[3] = reinterpret_cast<uint64_t>(live_outer.data());
                if (has_bv) {
                    // Basevertex int32 array (always a guest pointer).
                    live_bv.resize((size_t)n * 4);
                    uint8_t* hp = impl_->mem->guest_to_host_ptr(args[5]);
                    if (hp) {
                        memcpy(live_bv.data(), hp, (size_t)n * 4);
                    } else {
                        try {
                            impl_->mem->read(args[5], live_bv.data(),
                                             (size_t)n * 4);
                        } catch (...) { break; }
                    }
                    args[5] = reinterpret_cast<uint64_t>(live_bv.data());
                }
            } while (0);
        } else if (entry.spec->policy == thunk::Policy::INDIRECT_PTR) {
            // glDrawArraysIndirect(mode, indirect) / glDrawElementsIndirect
            // (mode, type, indirect): 16/20-byte command struct. Offset
            // into DRAW_INDIRECT_BUFFER when bound, else a translated
            // client struct.
            do {
                bool is_elem = entry.sym == Sym::glDrawElementsIndirect;
                int pi = is_elem ? 2 : 1;
                size_t sz = is_elem ? 20 : 16;
                if (impl_->tracker()->buffer_binding(GL::DRAW_INDIRECT_BUFFER) != 0 ||
                    args[pi] == 0)
                    break;  // bound offset or NULL: pass through raw
                uint8_t* hp = impl_->mem ?
                    impl_->mem->guest_to_host_ptr(args[pi]) : nullptr;
                if (hp) {
                    args[pi] = reinterpret_cast<uint64_t>(hp);
                    break;
                }
                static thread_local std::vector<uint8_t> live_ind;
                live_ind.resize(sz);
                try {
                    impl_->mem->read(args[pi], live_ind.data(), sz);
                } catch (...) { break; }
                args[pi] = reinterpret_cast<uint64_t>(live_ind.data());
            } while (0);
        }
    }

    // glShaderSource(shader, count, const char* const* strings, const int* len)
    if (entry.flags & THUNK_SHADER_SOURCE) {
        int count = static_cast<int>(args[1]);
        if (count < 0) count = 0;
        if (count > 64) count = 64;
        const char* host_strs[64];
        std::vector<std::vector<uint8_t>> bounces;
        bounces.reserve(static_cast<size_t>(count));
        // args[2] already translated to host pointer to guest pointer array
        const uint64_t* guest_arr = reinterpret_cast<const uint64_t*>(args[2]);
        // args[3] (guest GLint* lengths, may be NULL) is already translated.
        const int* lens = args[3] ? reinterpret_cast<const int*>(args[3]) : nullptr;
        for (int i = 0; i < count; i++) {
            uint64_t gp = guest_arr ? guest_arr[i] : 0;
            if (gp == 0) { host_strs[i] = ""; continue; }
            uint8_t* hp = impl_->mem ? impl_->mem->guest_to_host_ptr(gp) : nullptr;
            if (hp) { host_strs[i] = reinterpret_cast<const char*>(hp); continue; }
            // Not readable as one host range (e.g. ends on a guard page): bounce it.
            size_t n = (lens && lens[i] > 0)
                           ? static_cast<size_t>(lens[i])
                           : (lens ? 0 : 65536);
            if (n == 0 && lens && lens[i] <= 0) n = 0;
            if (n == 0) {
                // Null-terminated string; scan for the terminator.
                constexpr size_t kMaxStr = 1 << 20;
                for (; n < kMaxStr; n++) {
                    uint8_t c = 0;
                    try { impl_->mem->read(gp + n, &c, 1); } catch (...) { break; }
                    if (c == 0) break;
                }
            }
            if (n > (16ull << 20)) n = 16ull << 20;
            bounces.emplace_back(n + 1, 0);
            try {
                impl_->mem->read(gp, bounces.back().data(), n);
            } catch (...) {
                bounces.back().assign(n + 1, 0);
            }
            host_strs[i] = reinterpret_cast<const char*>(bounces.back().data());
        }
        using Fn = void (*)(uint64_t, int, const char* const*, const int*);
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] shaderSource: shader=0x%llx count=%d "
                    "str0='%.60s' len0=%d\n",
                    static_cast<unsigned long long>(args[0]), count,
                    (host_strs[0] ? host_strs[0] : ""),
                    (lens ? lens[0] : -1));
        }
        reinterpret_cast<Fn>(entry.host_fn)(
            args[0], count, host_strs,
            args[3] ? reinterpret_cast<const int*>(args[3]) : nullptr);
        // Keep an ES 3.x source until glCompileShader, which may have to retry it (see
        // retry_compile_with_index_fix). Other sources are not copied.
        const size_t head_len = (count > 0 && host_strs[0])
            ? ((lens && lens[0] >= 0) ? std::min<size_t>(lens[0], 512) : strnlen(host_strs[0], 512)) : 0;
        if (head_len && shader_fix::is_es3_source({host_strs[0], head_len})) {
            constexpr size_t kMaxSource = 4u << 20;
            std::string text;
            for (int i = 0; i < count && text.size() <= kMaxSource; i++) {
                if (!host_strs[i]) continue;
                const size_t n = (lens && lens[i] >= 0) ? static_cast<size_t>(lens[i]) : strlen(host_strs[i]);
                text.append(host_strs[i], n);
            }
            if (text.size() <= kMaxSource) {
                std::lock_guard<std::mutex> lock(impl_->state_mu);
                if (impl_->es_shader_sources.size() >= 4096) impl_->es_shader_sources.clear();
                impl_->es_shader_sources[{reinterpret_cast<uint64_t>(impl_->tracker()),
                                          static_cast<uint32_t>(args[0])}] = std::move(text);
            }
        }
        cpu.regs[0] = 0;
        return 0;
    }

    // glCompileShader(shader): compile, and retry an ES 3.x source the driver rejected.
    if (entry.spec && entry.spec->policy == thunk::Policy::COMPILE_SHADER && entry.host_fn) {
        const std::pair<uint64_t, uint32_t> key{reinterpret_cast<uint64_t>(impl_->tracker()),
                                                static_cast<uint32_t>(args[0])};
        std::string source;
        {
            std::lock_guard<std::mutex> lock(impl_->state_mu);
            const auto it = impl_->es_shader_sources.find(key);
            if (it != impl_->es_shader_sources.end()) {
                source = std::move(it->second);
                impl_->es_shader_sources.erase(it);
            }
        }
        reinterpret_cast<void (*)(uint64_t)>(entry.host_fn)(args[0]);
        if (!source.empty()) retry_compile_with_index_fix(entry.host_fn, key.second, source);
        cpu.regs[0] = 0;
        return 0;
    }

    // glTransformFeedbackVaryings(program, count, const GLchar *const *varyings,
    // bufferMode): the varyings array is a nested array of C-string pointers
    // (exactly like glShaderSource's strings), so it needs the same per-string
    // translation/bounce. args[3] is bufferMode (a GLenum, NOT a length array),
    // so unlike shaderSource there is no lens vector — strings are read until
    // their NUL terminator.
    if (entry.flags & THUNK_TF_VARYINGS) {
        int count = static_cast<int>(args[1]);
        if (count < 0) count = 0;
        if (count > 64) count = 64;
        const char* host_strs[64];
        std::vector<std::vector<uint8_t>> bounces;
        bounces.reserve(static_cast<size_t>(count));
        // args[2] already translated to a host pointer to the guest pointer array.
        const uint64_t* guest_arr = reinterpret_cast<const uint64_t*>(args[2]);
        for (int i = 0; i < count; i++) {
            uint64_t gp = guest_arr ? guest_arr[i] : 0;
            if (gp == 0) { host_strs[i] = ""; continue; }
            uint8_t* hp = impl_->mem ? impl_->mem->guest_to_host_ptr(gp) : nullptr;
            if (hp) { host_strs[i] = reinterpret_cast<const char*>(hp); continue; }
            size_t n = 0;
            constexpr size_t kMaxStr = 1 << 20;
            for (; n < kMaxStr; n++) {
                uint8_t c = 0;
                try { impl_->mem->read(gp + n, &c, 1); } catch (...) { break; }
                if (c == 0) break;
            }
            if (n > (16ull << 20)) n = 16ull << 20;
            bounces.emplace_back(n + 1, 0);
            try {
                impl_->mem->read(gp, bounces.back().data(), n);
            } catch (...) {
                bounces.back().assign(n + 1, 0);
            }
            host_strs[i] = reinterpret_cast<const char*>(bounces.back().data());
        }
        using Fn = void (*)(uint64_t, int, const char* const*, uint32_t);
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] transformFeedbackVaryings: program=0x%llx "
                    "count=%d str0='%.60s' mode=0x%llx\n",
                    static_cast<unsigned long long>(args[0]), count,
                    (host_strs[0] ? host_strs[0] : ""),
                    static_cast<unsigned long long>(args[3]));
        }
        reinterpret_cast<Fn>(entry.host_fn)(
            args[0], count, host_strs, static_cast<uint32_t>(args[3]));
        cpu.regs[0] = 0;
        return 0;
    }

    // glGetUniformIndices(program, count, const GLchar* const* names, GLuint* indices) and
    // glCreateShaderProgramv(type, count, const GLchar* const* strings): arg 2 is an array of
    // guest C-string pointers. The generic translation above turned args[2] into a host pointer to
    // that array, whose entries are still guest addresses; the driver would run strlen on them (the
    // WebView ad that did this killed Geometry Dash Lite). Rebuild the array from host string
    // pointers, bouncing any string that is not one accessible host range, and let the ordinary
    // call, return value and output writeback follow. The array is read through guest memory, so a
    // count that outruns it reads as empty strings instead of faulting here.
    if ((entry.flags & THUNK_STRING_ARRAY) && impl_->mem && args[2]) {
        constexpr int kMaxStrings = 1 << 16;
        constexpr size_t kMaxString = 1 << 20;
        int count = static_cast<int>(args[1]);
        if (count < 0) count = 0;
        if (count > kMaxStrings) count = kMaxStrings;
        std::vector<uint64_t> guest_strings(static_cast<size_t>(count), 0);
        try {
            impl_->mem->read(cpu.regs[2], guest_strings.data(), guest_strings.size() * sizeof(uint64_t));
        } catch (...) {
            std::fill(guest_strings.begin(), guest_strings.end(), 0);
        }
        auto& string_array = bounce_lease.get().string_array;
        auto& string_array_bounces = bounce_lease.get().string_array_bounces;
        string_array.assign(static_cast<size_t>(count), "");
        for (int i = 0; i < count; i++) {
            const uint64_t gp = guest_strings[static_cast<size_t>(i)];
            if (gp == 0) continue;
            if (uint8_t* hp = impl_->mem->guest_to_host_ptr(gp)) {
                string_array[static_cast<size_t>(i)] = reinterpret_cast<const char*>(hp);
                continue;
            }
            size_t n = 0;
            for (; n < kMaxString; n++) {
                uint8_t c = 0;
                try { impl_->mem->read(gp + n, &c, 1); } catch (...) { break; }
                if (c == 0) break;
            }
            string_array_bounces.emplace_back(n + 1, 0);
            try {
                impl_->mem->read(gp, string_array_bounces.back().data(), n);
            } catch (...) {
                string_array_bounces.back().assign(n + 1, 0);
            }
            string_array[static_cast<size_t>(i)] =
                reinterpret_cast<const char*>(string_array_bounces.back().data());
        }
        if (count > 0) args[2] = reinterpret_cast<uint64_t>(string_array.data());
    }

    if (dbgf.thunk_trace) {
        fprintf(stderr, "[thunk] dispatch[T%lx]: %s (host_fn=%p) "
                "a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx "
                "a8=0x%llx ptrs=0x%x stack=%u\n",
                (unsigned long)pthread_self(),
                entry.name.c_str(), entry.host_fn,
                static_cast<unsigned long long>(args[0]),
                static_cast<unsigned long long>(args[1]),
                static_cast<unsigned long long>(args[2]),
                static_cast<unsigned long long>(args[3]),
                static_cast<unsigned long long>(args[8]),
                entry.pointer_args, entry.n_stack);
    }

    // ── Writeback with LIVE-RANGE CLAMP (heap-shredder fix) ───────────
    // Each bounced pointer arg is written back only up to the end of the
    // enclosing tracked guest allocation, and never at all when no live
    // allocation encloses it (untracked space must not be written).
    // A pointer only bounces when its default-size range is not one
    // accessible host range; the old unconditional full-bounce writeback
    // sprayed up to 64 KiB of stale bytes over adjacent live allocations
    // per thunk call (vkQuake/mimalloc arenas).
    auto safe_writeback_all = [&]() {
        if (!impl_->mem) return;
        static int wb_skip_diag = 4, wb_clamp_diag = 4;
        for (int i = 0; i < kMaxArgs; i++) {
            if (!bounce_wb[i] || !bounce_guest[i]) continue;
            const uint64_t g = bounce_guest[i];
            const size_t want = bounce_lease.get().buf[i].size();
            if (!want) continue;
            // One map lookup per bounced arg; 0 = not inside a tracked
            // allocation.
            const size_t wb = impl_->mem->allocation_room(g, want, false);
            if (!wb) {
                if (wb_skip_diag > 0) {
                    --wb_skip_diag;
                    fprintf(stderr,
                            "[thunk] wb-skip %s arg%d @0x%llx: target "
                            "UNTRACKED, %zu B writeback dropped\n",
                            entry.name.c_str(), i,
                            (unsigned long long)g, want);
                }
                continue;
            }
            if (wb != want && wb_clamp_diag > 0) {
                --wb_clamp_diag;
                fprintf(stderr,
                        "[thunk] wb-clamp %s arg%d @0x%llx: %zu → %zu B "
                        "(live allocation end)\n",
                        entry.name.c_str(), i, (unsigned long long)g,
                        want, wb);
            }
            try {
                impl_->mem->write(g, bounce_lease.get().buf[i].data(), wb);
            } catch (...) { /* best-effort: host call already happened */ }
        }
    };

    // SurfaceView's OPAQUE flag is independent of its EGLConfig alpha bits.
    // Android's compositor ignores buffer alpha on that layer; a Wayland
    // compositor otherwise exposes the desktop when Unity clears alpha to 0.
    // Copy the guest list without mutating it, preserving colorspace and other
    // attributes. This is presentation policy, not a change to GL pixels.
    // Only a display that has the extension is asked: any other refuses the
    // whole surface for it (EGL_BAD_ATTRIBUTE), and the game stays black. Mesa
    // does not have it on X11, where X11Layers gives an opaque surface a window
    // without alpha instead.
    std::vector<int32_t> android_window_attribs;
#if defined(BIFROST_THUNK_HAVE_EGL)
    if (android_surface_handle &&
        frost::AndroidSurfaceManager::instance().surface_opaque(android_surface_handle)) {
        constexpr int32_t present_opaque = 0x31DF; // EGL_EXT_present_opaque
        auto display = reinterpret_cast<EGLDisplay>(args[0]);
        const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
        bool supported = false;
        if (extensions) {
            constexpr const char* name = "EGL_EXT_present_opaque";
            const size_t length = std::strlen(name);
            for (const char* at = extensions; (at = std::strstr(at, name)); at += length)
                if ((at == extensions || at[-1] == ' ') &&
                    (at[length] == ' ' || at[length] == '\0')) { supported = true; break; }
        }
        if (supported) {
            const uint64_t guest_list = cpu.regs[3];
            bool terminated = !guest_list;
            for (size_t i = 0; guest_list && i < 256; ++i) {
                int32_t key = impl_->mem->load<int32_t>(guest_list + i * 8);
                if (key == EGL_NONE) { terminated = true; break; }
                int32_t value = impl_->mem->load<int32_t>(guest_list + i * 8 + 4);
                if (key != present_opaque) {
                    android_window_attribs.push_back(key);
                    android_window_attribs.push_back(value);
                }
            }
            if (terminated) {
                android_window_attribs.push_back(present_opaque);
                android_window_attribs.push_back(EGL_TRUE);
            } else {
                // Bound malformed lists and let EGL report BAD_ATTRIBUTE.
                android_window_attribs = {-1, 0};
            }
            android_window_attribs.push_back(EGL_NONE);
            args[3] = reinterpret_cast<uint64_t>(android_window_attribs.data());
        }
    }
#endif

    // An Android window's frame reaches the host at its display-clock boundary,
    // as SurfaceFlinger shows it, so frame times stay on the grid however early
    // in the period the app finished; a late frame goes at once or keeps the game's beat (PresentPacer).
    // eglSwapInterval applies to the surface bound on the calling thread (EGL's
    // default is 1).
    auto present_now_us = []() -> int64_t {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    int64_t pacing_us = 0;
    thread_local int egl_swap_interval = 1;
    if (entry.sym == Sym::eglSwapBuffers) {
        const int64_t due = frost::AndroidSurfaceManager::instance().present_deadline(args[1], egl_swap_interval);
        if (due) {
            const int64_t start = dbgf.frame_trace ? present_now_us() : 0;
            const timespec at{static_cast<time_t>(due / 1000000000LL), static_cast<long>(due % 1000000000LL)};
            while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr) == EINTR) {}
            if (dbgf.frame_trace) pacing_us = present_now_us() - start;
        }
    }
    // Every time: the app's own eglSwapInterval reaches the host too. HWUI, which draws an app's Views, swaps with damage.
    if ((entry.sym == Sym::eglSwapBuffers || entry.sym == Sym::eglSwapBuffersWithDamageKHR) &&
        frost::AndroidSurfaceManager::instance().paces_without_host(args[1])) {
        using SwapInterval = unsigned (*)(uint64_t, int);
        static const auto host_interval = reinterpret_cast<SwapInterval>(dlsym(RTLD_DEFAULT, "eglSwapInterval"));
        if (host_interval) host_interval(args[0], 0);
    }
    // Bracket EGL calls to distinguish blocked calls from failed swaps.
    // Never query eglGetError here: that would consume the guest's error.
    const bool trace_present = dbgf.frame_trace &&
        (entry.sym == Sym::eglSwapBuffers || entry.sym == Sym::eglCreateWindowSurface ||
         entry.sym == Sym::eglDestroySurface || entry.sym == Sym::eglMakeCurrent ||
         entry.sym == Sym::eglGetError || entry.sym == Sym::eglTerminate);
    const int64_t present_started = trace_present ? present_now_us() : 0;
    if (trace_present)
        fprintf(stderr, "[present] begin mono_us=%lld tid=%u pc=0x%llx lr=0x%llx %s a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx pacing_us=%lld\n",
                static_cast<long long>(present_started), static_cast<unsigned>(cpu.tid),
                static_cast<unsigned long long>(cpu.pc),
                static_cast<unsigned long long>(cpu.regs[30]), entry.name.c_str(),
                static_cast<unsigned long long>(args[0]), static_cast<unsigned long long>(args[1]),
                static_cast<unsigned long long>(args[2]), static_cast<unsigned long long>(args[3]), static_cast<long long>(pacing_us));
    if (trace_present && entry.sym == Sym::eglSwapBuffers) trace_back_buffer(args[1]);
    uint64_t ret = 0;
    // Consumers see coherent writes from their own share group. Keep the
    // copy under the mapping lock so unmap cannot invalidate the host pointer.
    if (entry.spec && entry.spec->sync_before) {
        auto& group = impl_->buffers();
        if (group.has_coherent.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> g(impl_->mu);
            bool live = false;
            for (const auto& [_, m] : group.mappings) {
                if (!m.host || (m.access & coherent_write) != coherent_write) continue;
                live = true;
                if (const auto* src = impl_->mem->guest_to_host_ptr(m.bounce))
                    memcpy(m.host, src, m.size);
            }
            if (!live) group.has_coherent.store(false, std::memory_order_release);
        }
    }
    // New storage ends the buffer's mapping without glUnmapBuffer, and the bounce stays for the next one. Mesa 26.3 would write what was
    // mapped for reading and writing over the new contents, so the host's mapping ends before the call.
    if ((entry.sym == Sym::glBufferData || entry.sym == Sym::glBufferStorage) && impl_->tracker()) {
        auto& mappings = impl_->buffers().mappings;
        std::lock_guard<std::mutex> g(impl_->mu);
        const auto target = static_cast<uint32_t>(args[0]);
        const auto it = mappings.empty() ? mappings.end() : mappings.find(impl_->tracker()->buffer_binding(target));
        if (it != mappings.end() && it->second.host) {
            reinterpret_cast<uint8_t (*)(uint32_t)>(impl_->gl_unmap_buffer_fn_)(target);
            mappings.erase(it);
        }
    }
    // glBufferSubData on a part of a buffer while another part is mapped is allowed. Mesa (26.3, u_threaded_context) then frees the memory
    // behind the mapping of a small buffer, and the copy at unmap would go there (a native program's writes are lost there). So the host's
    // mapping ends before the call and starts again after it.
    struct Remap {
        GraphicThunkImpl& impl;
        uint32_t target = 0, buffer = 0;
        ~Remap() {
            if (!buffer) return;
            std::lock_guard<std::mutex> g(impl.mu);
            auto& mappings = impl.buffers().mappings;
            const auto it = mappings.find(buffer);
            if (it == mappings.end()) return;
            auto& m = it->second;
            using MapFn = void* (*)(uint32_t, intptr_t, intptr_t, uint32_t);
            m.host = static_cast<uint8_t*>(reinterpret_cast<MapFn>(impl.gl_map_buffer_range_fn_)(
                target, static_cast<intptr_t>(m.offset), static_cast<intptr_t>(m.size),
                m.access & ~(kGLMapInvalidateRangeBit | kGLMapInvalidateBufferBit)));
            if (!m.host) {
                mappings.erase(it);
                if (const auto known = impl.buffers().contents.find(buffer); known != impl.buffers().contents.end()) known->second.current.clear();
            }
        }
    } remap{*impl_};
    if (entry.sym == Sym::glBufferSubData && impl_->tracker()) {
        const auto target = static_cast<uint32_t>(args[0]);
        const uint64_t at = args[1], size = args[2];
        auto& mappings = impl_->buffers().mappings;
        std::lock_guard<std::mutex> g(impl_->mu);
        const auto it = mappings.empty() ? mappings.end() : mappings.find(impl_->tracker()->buffer_binding(target));
        // The driver refuses a range that is mapped. A persistent mapping has storage of its own kind and stays.
        if (it != mappings.end() && it->second.host && !(it->second.access & kGLMapPersistentBit) &&
            (at >= it->second.offset + it->second.size || at + size <= it->second.offset)) {
            auto& m = it->second;
            const uint8_t* bounce = impl_->mem->guest_to_host_ptr(m.bounce);
            if (bounce && (m.access & kGLMapWriteBit) && !(m.access & kGLMapFlushExplicitBit)) memcpy(m.host, bounce, m.size);
            reinterpret_cast<uint8_t (*)(uint32_t)>(impl_->gl_unmap_buffer_fn_)(target);
            remap.target = target;
            remap.buffer = it->first;
        }
    }
    if (entry.sym == Sym::glTexImage2D && dbgf.thunk_trace) {
        static int full_tex_trace_n = 0;
        if (full_tex_trace_n++ < 80)
            fprintf(stderr, "[thunk] glTexImage2D call: %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",
                    (unsigned long long)args[0], (unsigned long long)args[1],
                    (unsigned long long)args[2], (unsigned long long)args[3],
                    (unsigned long long)args[4], (unsigned long long)args[5],
                    (unsigned long long)args[6], (unsigned long long)args[7],
                    (unsigned long long)args[8]);
    }
    // GL string queries (GET_STRING policy) have a single GLenum argument
    // (glGetString) or GLenum+GLuint (glGetStringi) and a const GLubyte*
    // return.  Do not route them through the generic integer Fn8 call: the
    // result is a host pointer which is consumed by the string-cache path
    // below, and an untyped variadic-shaped call is especially fragile on
    // hosts where glGetString is dispatched through a GL ABI wrapper.
    // Calling it with its exact prototype also keeps the pname intact.
    const uint64_t gles1_context =
        entry.sym == Sym::eglCreateContext && frost::AndroidSurfaceManager::instance().android_runtime()
            ? gles1::create_context(args[0], args[1], args[2], reinterpret_cast<const int32_t*>(args[3])) : 0;
    bool is_get_string = entry.spec &&
                         entry.spec->policy == thunk::Policy::GET_STRING;
    if (gles1_context) {
        ret = gles1_context;
    } else if (is_get_string && entry.spec->args &&
               entry.spec->args[1] == '\0') {  // "i" — glGetString
        using GetStringFn = const unsigned char* (*)(unsigned int);
        const unsigned char* s = entry.host_fn
            ? reinterpret_cast<GetStringFn>(entry.host_fn)(
                  static_cast<unsigned int>(args[0]))
            : nullptr;
        ret = reinterpret_cast<uint64_t>(s);
        if (s && args[0] == GL::RENDERER && entry.spec->lib == thunk::LibFamily::GLES)
            ret = reinterpret_cast<uint64_t>(impl_->compressed_textures.renderer(
                reinterpret_cast<const char*>(s),
                reinterpret_cast<const char*>(reinterpret_cast<GetStringFn>(entry.host_fn)(GL::VERSION))));
        if (s && args[0] == GL::RENDERER && !dbgf.gpu_name.empty())  // the name the user chose for the card
            ret = reinterpret_cast<uint64_t>(dbgf.gpu_name.c_str());
        if (s && args[0] == GL::EXTENSIONS) {
            if (const char* guest_list = gl_extensions::filtered_string())
                ret = reinterpret_cast<uint64_t>(guest_list);
        }
        if (s && impl_->gles1_current() && (args[0] == GL::VERSION || args[0] == GL::EXTENSIONS)) {
            const char* host = reinterpret_cast<const char*>(s);
            ret = reinterpret_cast<uint64_t>(args[0] == GL::VERSION ? gles1::version(host) : gles1::extensions(host));
        }
        if (dbgf.thunk_trace) {
            fprintf(stderr, "[thunk] %s pname=0x%x host='%.*s'\n",
                    entry.name.c_str(),
                    static_cast<unsigned int>(args[0]), 48,
                    s ? reinterpret_cast<const char*>(s) : "(null)");
        }
    } else if (is_get_string) {         // "ii" — glGetStringi
        using GetStringIFn = const unsigned char* (*)(unsigned int, unsigned int);
        const char* name = nullptr;
        const bool filtered = args[0] == GL::EXTENSIONS &&
            gl_extensions::filtered_at(static_cast<uint32_t>(args[1]), &name);
        if (name) {
            ret = reinterpret_cast<uint64_t>(name);
        } else {
            // Past the filtered list, query an index past the host list so
            // the host raises GL_INVALID_VALUE and returns NULL.
            const unsigned char* s = entry.host_fn
                ? reinterpret_cast<GetStringIFn>(entry.host_fn)(
                      static_cast<unsigned int>(args[0]),
                      filtered ? 0xFFFFFFFFu : static_cast<unsigned int>(args[1]))
                : nullptr;
            ret = reinterpret_cast<uint64_t>(s);
        }
    } else if (entry.n_float) {
        ret = call_with_floats_(cpu, entry, args);
    } else if (entry.n_stack >= 7) {
        using Fn15 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn15>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10], args[11],
            args[12], args[13], args[14]);
    } else if (entry.n_stack >= 4) {
        using Fn12 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn12>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10], args[11]);
    } else if (entry.n_stack == 3) {
        using Fn11 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn11>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10]);
    } else if (entry.n_stack == 2) {
        using Fn10 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t);
        ret = reinterpret_cast<Fn10>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9]);
    } else if (entry.n_stack == 1) {
        using Fn9 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t);
        ret = reinterpret_cast<Fn9>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7], args[8]);
    } else {
        using Fn8 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn8>(entry.host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7]);
    }

    if (trace_present) {
        const int64_t finished = present_now_us();
        fprintf(stderr, "[present] end mono_us=%lld tid=%u %s ret=0x%llx duration_us=%lld\n",
                static_cast<long long>(finished), static_cast<unsigned>(cpu.tid),
                entry.name.c_str(), static_cast<unsigned long long>(ret),
                static_cast<long long>(finished - present_started));
    }

    // Select the thread's per-context GL state (see GraphicThunkImpl::tracker).
    if (ret && entry.sym == Sym::eglCreateContext) impl_->create_context(ret, args[2], gles1_context != 0);
    else if (static_cast<uint32_t>(ret) && entry.sym == Sym::eglReleaseThread) impl_->make_current(0);
    else if (static_cast<uint32_t>(ret) && entry.sym == Sym::eglMakeCurrent) impl_->make_current(args[3]);
    else if (static_cast<uint32_t>(ret) && entry.sym == Sym::eglDestroyContext) {
        impl_->destroy_context(args[1]);
        impl_->android_buffer_images.forget_context(args[1]);
        impl_->compressed_textures.forget_context(args[1]);
    }
    else if (static_cast<uint32_t>(ret) && entry.sym == Sym::eglTerminate) impl_->compressed_textures.forget_all_contexts();
    else if (static_cast<uint32_t>(ret) && entry.name == "eglQueryContext" && args[2] == gles1::kClientVersion && args[3] &&
             impl_->is_gles1(args[1]))
        *reinterpret_cast<int32_t*>(args[3]) = 1;

    // The extension count must match the filtered glGetStringi list. args[1]
    // is the host-side result buffer; the writeback below copies it out.
    if (entry.spec && entry.spec->policy == thunk::Policy::QUERY && args[0] == GL::NUM_EXTENSIONS && args[1]) {
        int32_t count;
        if (gl_extensions::filtered_count(&count))
            *reinterpret_cast<int32_t*>(args[1]) = count;
    }
    // glGetPointerv / glGetBufferPointerv / glGetVertexAttribPointerv write a pointer into a guest
    // `void *`. What the driver wrote is its own: the host mapping behind a mapped buffer, the
    // host-translated address of a client vertex array, nothing for the debug callback (the thunk
    // keeps it, the driver never sees it). The guest compares and dereferences the value, so give
    // it the one it was handed. args[slot] is the host-side result word (the guest's own word or
    // the bounce the writeback below copies out).
    if (entry.spec && entry.spec->policy == thunk::Policy::POINTER_QUERY && impl_->mem) {
        const auto starts = [&](const char* prefix) { return entry.name.rfind(prefix, 0) == 0; };
        const bool buffer_query = starts("glGetBufferPointerv");
        const bool attrib_query = starts("glGetVertexAttribPointerv");
        const int slot = (buffer_query || attrib_query) ? 2 : 1;
        const uint64_t pname = (buffer_query || attrib_query) ? args[1] : args[0];
        if (args[slot]) {
            auto* word = reinterpret_cast<uint64_t*>(args[slot]);
            constexpr uint64_t kBufferMapPointer = 0x88BD;
            constexpr uint64_t kDebugCallbackFunction = 0x8244, kDebugCallbackUserParam = 0x8245;
            if (buffer_query) {
                if (pname == kBufferMapPointer) {  // any other pname is the host's INVALID_ENUM
                    uint64_t pointer = 0;
                    const uint32_t buffer = impl_->tracker() ? impl_->tracker()->buffer_binding(
                                                                   static_cast<uint32_t>(args[0])) : 0;
                    std::lock_guard<std::mutex> g(impl_->mu);
                    auto& group = impl_->buffers();
                    auto it = group.mappings.find(buffer);
                    if (buffer && it != group.mappings.end()) pointer = it->second.bounce;
                    *word = pointer;
                }
            } else if (!attrib_query && (pname == kDebugCallbackFunction || pname == kDebugCallbackUserParam)) {
                std::lock_guard<std::mutex> lk(impl_->state_mu);
                *word = pname == kDebugCallbackFunction ? impl_->gl_debug_cb_ : impl_->gl_debug_param_;
            } else {
                // A client array reached the driver as an address inside the host window that
                // aliases guest memory; a byte offset into a bound buffer is small and stays.
                const uint64_t base = reinterpret_cast<uint64_t>(impl_->mem->direct_window());
                if (base && *word >= base && *word - base < impl_->mem->window_size())
                    *word -= base;
            }
        }
    }
    // Write bounced pointer args back into guest memory (clamped to the
    // enclosing live allocation — see safe_writeback_all above).
    safe_writeback_all();

#if defined(BIFROST_THUNK_HAVE_SDL2)
    if ((entry.sym == Sym::SDL_CreateWindow && ret && !(args[5] & SDL_WINDOW_HIDDEN)) ||
        (entry.sym == Sym::SDL_CreateWindowAndRenderer && !ret && !(args[2] & SDL_WINDOW_HIDDEN)) ||
        (entry.sym == Sym::SDL_ShowWindow && (SDL_GetWindowFlags(reinterpret_cast<SDL_Window*>(args[0])) & SDL_WINDOW_SHOWN)))
        linux_desktop_window_opened(SDL_GetCurrentVideoDriver());
#endif

    static int gui_dbg_n_ = -1;
    if (gui_dbg_n_ < 0) gui_dbg_n_ = getenv("BIFROST_GUI_DBG") ? 4000 : 0;
    if (gui_dbg_n_ > 0) {
        --gui_dbg_n_;
        fprintf(stderr, "[g] %s(%llx,%llx,%llx,%llx)%s\n",
                entry.name.c_str(),
                (unsigned long long)args[0], (unsigned long long)args[1],
                (unsigned long long)args[2], (unsigned long long)args[3],
                "");
    }
    if (entry.sym == Sym::SDL_GL_SwapWindow && getenv("BIFROST_FB_DUMP")) {
        static int frame_n = 0;
        static bool warned = false;
        if (!warned) {
            warned = true;
            fprintf(stderr,
                    "[fbdump] BIFROST_FB_DUMP is set — frames WILL stall for "
                    "screenshots. Unset it for normal gameplay!\n");
        }
        // BIFROST_FB_DUMP="1" → default list; "300,600,900" → explicit.
        static const int* dump_frames = nullptr;
        static int dump_n = 0;
        if (!dump_frames) {
            static int list_buf[64];
            int n = 0;
            const char* spec = getenv("BIFROST_FB_DUMP");
            if (spec && strcmp(spec, "1") != 0) {
                for (const char* p = spec; *p && n < 64; ) {
                    char* end = nullptr;
                    long v = strtol(p, &end, 10);
                    if (end == p) break;
                    list_buf[n++] = static_cast<int>(v);
                    p = end;
                    while (*p == ',' || *p == ' ') p++;
                }
            }
            if (n == 0) {
                static const int def[] = {20, 100, 300, 600, 1000, 1500};
                memcpy(list_buf, def, sizeof(def));
                n = 6;
            }
            dump_frames = list_buf;
            dump_n = n;
        }
        bool do_dump = false;
        int dump_at = 0;
        for (int di = 0; di < dump_n; di++)
            if (frame_n == dump_frames[di]) {
                dump_at = dump_frames[di];
                do_dump = true;
                break;
            }
        if (do_dump) {
            using GSzFn = void (*)(void*, int*, int*);
            auto gsz = reinterpret_cast<GSzFn>(
                dlsym(RTLD_DEFAULT, "SDL_GL_GetDrawableSize"));
            auto rpx = reinterpret_cast<void (*)(int,int,int,int,
                          unsigned,unsigned,void*)>(
                dlsym(RTLD_DEFAULT, "glReadPixels"));
            int dw = 0, dh = 0;
            if (gsz) gsz(reinterpret_cast<void*>(args[0]), &dw, &dh);
            if (rpx && dw > 0 && dh > 0 && impl_->mem) {
                std::vector<uint8_t> px((size_t)dw * dh * 4);
                rpx(0, 0, dw, dh, 0x1908 /*GL_RGBA*/, 0x1401 /*UNSIGNED_BYTE*/,
                    px.data());
                char fbpath[64];
                snprintf(fbpath, sizeof(fbpath), "/tmp/opencode/fb%d.ppm",
                         dump_at);
                FILE* f = fopen(fbpath, "wb");
                if (f) {
                    fprintf(f, "P6\n%d %d\n255\n", dw, dh);
                    for (int i = 0; i < dw * dh; i++)
                        fwrite(&px[i*4], 1, 3, f);
                    fclose(f);
                    fprintf(stderr, "[fbdump] wrote %dx%d\n", dw, dh);
                }
            }
        }
        ++frame_n;
    }
    // GLFW event pump — after the host poll/ wait returns,
    // deliver any registered guest cursor-position callbacks (the game
    // computes per-frame mouse deltas from them, which drives camera
    // look). The guest callback runs via the borrow-CPU runner.
    if (entry.spec && entry.spec->policy == thunk::Policy::GLFW_POLL) {
        impl_->deliver_glfw_callbacks_(cpu);
    }

    if (entry.sym == Sym::SDL_PumpEvents || entry.sym == Sym::SDL_PollEvent ||
        entry.sym == Sym::SDL_WaitEvent || entry.sym == Sym::SDL_WaitEventTimeout ||
        entry.sym == Sym::SDL_PeepEvents || entry.sym == Sym::SDL_ResetKeyboard)
        impl_->refresh_keyboard();

    // Track SDL_Texture* dimensions for SDL_UpdateTexture bounce sizing
    // (TRACK_TEX records on create, UNTRACK_TEX drops on destroy).
    if (entry.spec) {
        if (entry.spec->policy == thunk::Policy::TRACK_TEX) {
            std::lock_guard<std::mutex> lk(impl_->state_mu);
            impl_->sdl_tex_sizes_[ret] = {static_cast<uint32_t>(args[3]),
                                          static_cast<uint32_t>(args[4])};
        } else if (entry.spec->policy == thunk::Policy::UNTRACK_TEX) {
            std::lock_guard<std::mutex> lk(impl_->state_mu);
            impl_->sdl_tex_sizes_.erase(args[0]);
        }
    }

    // Track host SDL semaphores the guest creates so wake_sdl_semaphores()
    // can release a worker thread blocked in SDL_SemWait when the guest
    // exits (exit_group only stops the calling CPU). SDL_CreateSemaphore
    // returns the host SDL_sem*; SDL_DestroySemaphore takes it as a0.
    if (entry.sym == Sym::SDL_CreateSemaphore) {
        if (ret) {
            std::lock_guard<std::mutex> g(impl_->mu);
            impl_->sdl_sems_.insert(ret);
        }
    } else if (entry.sym == Sym::SDL_DestroySemaphore) {
        std::lock_guard<std::mutex> g(impl_->mu);
        impl_->sdl_sems_.erase(args[0]);
    } else if (entry.sym == Sym::SDL_CreateCond) {
        // Same contract for SDL_CondWait (see wake_sdl_conditions).
        if (ret) {
            std::lock_guard<std::mutex> g(impl_->mu);
            impl_->sdl_conds_.insert(ret);
        }
    } else if (entry.sym == Sym::SDL_DestroyCond) {
        std::lock_guard<std::mutex> g(impl_->mu);
        impl_->sdl_conds_.erase(args[0]);
    }

    // glDeleteBuffers(n, names) [DELETE_BUFFERS policy]: end any live
    // mapping (deleting a mapped buffer unmaps it) and free the buffer's
    // bounce region, which outlives unmaps and is released only here.
    if (entry.spec && entry.spec->policy == thunk::Policy::DELETE_BUFFERS &&
        impl_->mem) {
        uint32_t n = static_cast<uint32_t>(args[0]);
        if (n > 0 && n < 1024 && args[1]) {
            const uint32_t* names =
                reinterpret_cast<const uint32_t*>(args[1]);
            // Erase under the lock (so concurrent map/unmap can't see a
            // half-freed mapping), then untrack the regions OUTSIDE it
            // (untrack_allocation takes Memory's own locks and must not run
            // under impl_->mu). A live mapping's bounce lies in its region. A
            // placeholder (bounce 0) is a map still being set up on another
            // thread, which may hold the region's address: its region stays.
            auto& group = impl_->buffers();
            std::vector<GraphicThunkImpl::BounceRegion> freed;
            {
                std::lock_guard<std::mutex> g(impl_->mu);
                for (uint32_t i = 0; i < n; i++) {
                    auto mapping = group.mappings.find(names[i]);
                    const bool in_flight = mapping != group.mappings.end() &&
                                           mapping->second.bounce == 0;
                    if (mapping != group.mappings.end()) group.mappings.erase(mapping);
                    group.contents.erase(names[i]);
                    auto it = group.bounces.find(names[i]);
                    if (it != group.bounces.end() && !in_flight) {
                        freed.push_back(it->second);
                        group.bounces.erase(it);
                    }
                }
            }
            for (const auto& region : freed)
                impl_->mem->untrack_allocation(region.addr, region.capacity);
            // Mirror into the state tracker: deleting a bound buffer
            // unbinds it (else a later re-generated name would observe a
            // stale "already bound" and get elided). args[1] is host-
            // readable here (bounce or window alias).
            impl_->for_sharing_trackers([&](GLStateTracker& tracker, bool here) { tracker.unbind_buffers(names, n, here); });
        }
    }

#if defined(BIFROST_THUNK_HAVE_SDL2)
    if (dbgf.input_trace && (entry.sym == Sym::SDL_SetRelativeMouseMode ||
                             entry.sym == Sym::SDL_SetWindowGrab))
        fprintf(stderr, "[input] %s arg=%llu result=%d\n", entry.name.c_str(),
                static_cast<unsigned long long>(args[entry.sym == Sym::SDL_SetWindowGrab ? 1 : 0]),
                static_cast<int32_t>(ret));
    if (entry.sym == Sym::SDL_PollEvent && dbgf.input_trace && !dbgf.input_watch.empty()) {
        static thread_local std::vector<uint32_t> last;
        static thread_local unsigned captures = 0;
        if (captures < 4096) {
            std::vector<uint32_t> values;
            bool readable = true;
            for (uint64_t address : dbgf.input_watch) {
                uint32_t value = 0;
                try { impl_->mem->read(address, &value, sizeof(value)); }
                catch (...) { readable = false; break; }
                values.push_back(value);
            }
            if (readable && values != last) {
                fprintf(stderr, "[input] guest-state");
                for (size_t i = 0; i < values.size(); ++i)
                    fprintf(stderr, " %llx=%08x", static_cast<unsigned long long>(dbgf.input_watch[i]), values[i]);
                fprintf(stderr, "\n");
                last = std::move(values);
                ++captures;
            }
        }
    }
    if (entry.sym == Sym::SDL_PollEvent && (dbgf.thunk_trace || dbgf.input_trace) &&
        ret && args[0]) {
        SDL_Event event;
        const void* hp = bounce_guest[0] ? bounce_lease.get().buf[0].data()
                                        : reinterpret_cast<void*>(args[0]);
        std::memcpy(&event, hp, sizeof(event));
        if (event.type == SDL_MOUSEMOTION) {
            static std::atomic<unsigned> motion_count{0};
            // Bound opt-in capture so a long play session cannot grow an
            // input log without limit. Full thunk tracing remains unlimited.
            unsigned count = dbgf.input_trace ? motion_count.fetch_add(1) : 0;
            if (dbgf.thunk_trace || count < 4096)
                fprintf(stderr, "[input] motion window=%u device=%u state=%u x=%d y=%d dx=%d dy=%d relative=%d\n",
                        event.motion.windowID, event.motion.which, event.motion.state,
                        event.motion.x, event.motion.y, event.motion.xrel, event.motion.yrel,
                        SDL_GetRelativeMouseMode());
        } else if (dbgf.input_trace && event.type == SDL_WINDOWEVENT) {
            fprintf(stderr, "[input] window=%u event=%u data=%d,%d\n",
                    event.window.windowID, event.window.event, event.window.data1, event.window.data2);
        }
    }
#endif
    if (entry.spec && entry.spec->ret == thunk::RetKind::STRING) {
        ret = impl_->cache_host_string_(reinterpret_cast<const char*>(ret));
    }
    if (android_surface_handle && ret)
        frost::AndroidSurfaceManager::instance().register_egl_surface(ret, android_surface_handle);
    if (entry.sym == Sym::eglDestroySurface && ret)
        frost::AndroidSurfaceManager::instance().destroy_egl_surface(args[1]);
    // Window lifetime and presentation events never come from GL state or draws.
    if (!entry.spec || (entry.spec->lib != thunk::LibFamily::GL && entry.spec->lib != thunk::LibFamily::GLES))
        window_stats::api(entry.name,args,ret);
    if (entry.sym == Sym::eglSwapInterval && ret) egl_swap_interval = std::max(0, static_cast<int>(args[1]));
    if (entry.sym == Sym::eglSwapBuffers || entry.sym == Sym::SDL_GL_SwapWindow) BIFROST_FRAME();
    if (entry.sym == Sym::eglSwapBuffers && ret &&
        !frost::AndroidSurfaceManager::instance().present_egl_surface(args[1], args[0])) {
#if defined(BIFROST_THUNK_HAVE_SDL2)
        window_stats::sdl_present(impl_->sdl_window,"EGL");
#endif
    }
    cpu.regs[0] = ret;
    if (dbgf.frame_trace) {
        if (entry.sym != Sym::glGetError) {
            frame_last_call() = entry.name;
        } else if (ret) {
            char key[96];
            snprintf(key, sizeof(key), "ERROR(0x%llx after %s)",
                     static_cast<unsigned long long>(ret), frame_last_call().c_str());
            ++frame_calls()[key];
        }
    }
    if (entry.tracks_state && impl_->tracker()) {
        impl_->tracker()->track_state_change(entry.sym, args);
    }
    // Per-frame timing: one line per present/swap when BIFROST_FRAME_TRACE=1, so a stutter shows up
    // as one long dt instead of being averaged into an fps figure, plus a summary every 100 frames.
    // Off by default: a line per frame is a lot of output. Gate is cached in dbgf — getenv() on
    // every dispatch was measurable.
    if (dbgf.frame_trace && entry.spec &&
        entry.spec->policy == thunk::Policy::PRESENT) {
        static constexpr uint64_t FRAME_WINDOW = 100;
        static uint64_t frame_count = 0;
        static uint64_t t0 = 0, last_us = 0;
        static uint64_t sum_dt = 0, max_dt = 0, over33 = 0, over50 = 0, over100 = 0;
        auto now_us = []() -> uint64_t {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        };
        const uint64_t now = now_us();
        if (frame_count == 0) t0 = last_us = now;
        const uint64_t dt = now - last_us;
        last_us = now;
        ++frame_count;
        // Wall-clock milliseconds so a frame can be lined up with logcat lines (GC, monitor
        // contention) from the same session.
        const uint64_t at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
        fprintf(stderr, "[frame] %s n=%llu at=%llu dt=%.2fms\n", entry.name.c_str(),
                static_cast<unsigned long long>(frame_count),
                static_cast<unsigned long long>(at_ms), dt / 1000.0);
        sum_dt += dt;
        if (dt > max_dt) max_dt = dt;
        if (dt > 33'000) ++over33;
        if (dt > 50'000) ++over50;
        if (dt > 100'000) ++over100;
        if (frame_count % FRAME_WINDOW == 0) {
            const uint64_t span = now - t0;
            fprintf(stderr, "[frame] %s last %llu: fps=%.1f mean=%.2fms max=%.2fms over33ms=%llu over50ms=%llu over100ms=%llu\n",
                    entry.name.c_str(), static_cast<unsigned long long>(FRAME_WINDOW),
                    frame_count * 1e6 / static_cast<double>(span),
                    sum_dt / 1000.0 / static_cast<double>(FRAME_WINDOW), max_dt / 1000.0,
                    static_cast<unsigned long long>(over33), static_cast<unsigned long long>(over50),
                    static_cast<unsigned long long>(over100));
            sum_dt = max_dt = over33 = over50 = over100 = 0;
        }
    }
    return 0;
}
}  // namespace arm64emu

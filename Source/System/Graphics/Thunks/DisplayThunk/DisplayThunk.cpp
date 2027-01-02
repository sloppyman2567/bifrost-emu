#include "System/Graphics/Display/WindowStats.hpp"
// DisplayThunk.cpp — DisplayThunk implementation.
//
// See Source/System/Graphics/Thunks/DisplayThunk.hpp for the design overview. This file
// implements the DisplayThunk class for Vulkan / Wayland / X11 / GBM.
//
// Its generic calls take integer, pointer and stack arguments and string returns; DisplayProxy is the X11/Wayland
// fallback and Vulkan has a path of its own.
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
namespace arm64emu {
DisplayThunk::DisplayThunk() {
    impl_ = std::make_unique<DisplayThunkImpl>();
    // display thunking enabled by default.
    // Set BIFROST_NO_THUNK_DISPLAY=1 to disable.
    const char* disable = getenv("BIFROST_NO_THUNK_DISPLAY");
    impl_->enabled = !(disable && disable[0] != '0');
    if (impl_->enabled) {
        if (sys_dbg().thunk_trace || getenv("BIFROST_VERBOSE")) {
            fprintf(stderr, "[display-thunk] display API thunking enabled "
                    "(Vulkan/Wayland/X11/GBM → host, with fallback)\n");
        }
    }
}
DisplayThunk::~DisplayThunk() = default;
bool DisplayThunk::enabled() const { return impl_ && impl_->enabled; }
bool DisplayThunk::init(Memory& mem) {
    if (!impl_->enabled) return false;
    if (impl_->initialized) return true;
    std::lock_guard<std::mutex> g(impl_->mu);
    impl_->mem = &mem;
    impl_->trampoline_base = mem.mmap_alloc(DisplayThunkImpl::TRAMPOLINE_PAGE_SIZE);
    if (impl_->trampoline_base == 0) {
        fprintf(stderr, "[display-thunk] init: failed to allocate trampoline page\n");
        return false;
    }
    impl_->string_cache_base = mem.mmap_alloc(DisplayThunkImpl::STRING_CACHE_SIZE);
    if (impl_->string_cache_base == 0) {
        fprintf(stderr, "[display-thunk] init: failed to allocate string cache\n");
        return false;
    }
    impl_->string_cache_off = 0;
    // lazily create the DisplayProxy. It owns an SDL2 window
    // and provides a software fallback for X11/Wayland calls when the host
    // libraries are unavailable or have no display.
    impl_->proxy_ = std::make_unique<DisplayProxy>();
    impl_->proxy_->set_memory(&mem);
    if (impl_->wl_fd_publisher_) impl_->proxy_->set_fd_publisher(impl_->wl_fd_publisher_);
    register_known_symbols_();
    if (!mem.mprotect_guest(impl_->trampoline_base, DisplayThunkImpl::TRAMPOLINE_PAGE_SIZE,
                            Memory::GUEST_PROT_READ | Memory::GUEST_PROT_EXEC)) {
        fprintf(stderr, "[display-thunk] init: failed to protect trampoline page\n");
        return false;
    }
    impl_->initialized = true;
    if (sys_dbg().thunk_trace) {
        fprintf(stderr, "[display-thunk] init: %zu symbols registered, "
                "trampoline_base=0x%llx\n",
                impl_->id_to_idx_.size(),
                static_cast<unsigned long long>(impl_->trampoline_base));
    }
    return true;
}
DisplayProxy* DisplayThunk::proxy() {
    if (!impl_ || !impl_->initialized) return nullptr;
    return impl_->proxy_.get();
}
void DisplayThunk::set_wl_fd_resolver(std::function<int(int)> r) {
    if (!impl_ || !impl_->proxy_) return;
    impl_->proxy_->set_fd_resolver(std::move(r));
}
void DisplayThunk::set_wl_fd_publisher(WlFdPublisher p) {
    if (!impl_) return;
    impl_->wl_fd_publisher_ = std::move(p);
    if (impl_->proxy_) impl_->proxy_->set_fd_publisher(impl_->wl_fd_publisher_);
}
bool DisplayThunk::ensure_android_window() {
    if (!impl_ || !impl_->mem) return false;
    auto& mgr = frost::AndroidSurfaceManager::instance();
    mgr.set_memory(impl_->mem);
    if (!mgr.open_native_app_window()) return false;
    return mgr.host_native_window() != 0;
}
// One trampoline per table row, found under every soname of its family.
void DisplayThunk::register_function_(const char* const* sonames, uint32_t n_sonames, const thunk::Spec& spec,
                                      void* host_fn, uint16_t pointer_args, uint8_t n_stack, uint8_t flags) {
    const auto local_id = static_cast<uint32_t>(impl_->id_to_idx_.size());
    if (local_id >= DisplayThunk::MAX_SYMBOLS) {
        fprintf(stderr, "[display-thunk] register: symbol table full (%zu)\n", impl_->id_to_idx_.size());
        return;
    }
    const uint32_t sym_id = DisplayThunk::ID_BASE + local_id;
    const uint64_t addr = impl_->trampoline_base + local_id * DisplayThunk::TRAMPOLINE_SIZE;
    // The shared helper loads sym_id into x9. A hand-written encoding here once put it in x0, and every call misrouted.
    write_thunk_trampoline(*impl_->mem, addr, sym_id, static_cast<uint16_t>(DisplayThunk::SYSCALL_NUMBER));
    SymbolEntry entry{spec.name, host_fn, addr, sym_id, pointer_args, n_stack, 0, flags, &spec};
    if (spec.lib == thunk::LibFamily::VK) {
        entry.vk = thunk::vk_find_command(spec.name);
        entry.vk_arm = spec.policy == thunk::Policy::VK_ARM;
        entry.vk_hook = VulkanTextures::hook_for(entry.name);
    }
    for (uint32_t i = 0; i < n_sonames; i++) {
        size_t lib = 0;
        while (lib < impl_->libs_.size() && impl_->libs_[lib].lib != sonames[i]) lib++;
        if (lib == impl_->libs_.size()) impl_->libs_.push_back({sonames[i], {}, {}});
        std::vector<SymbolEntry>& entries = impl_->libs_[lib].entries;
        if (i == 0) impl_->id_to_idx_.push_back({static_cast<uint32_t>(lib), static_cast<uint32_t>(entries.size())});
        impl_->libs_[lib].by_name.emplace(entry.name, static_cast<uint32_t>(entries.size()));
        entries.push_back(entry);
        if (spec.lib == thunk::LibFamily::VK) impl_->vk_table_ = lib;
    }
    if (sys_dbg().thunk_trace)
        fprintf(stderr, "[display-thunk] registered %s:%s -> 0x%llx (id=%u ptrs=0x%x stack=%u flags=0x%x)\n", sonames[0],
                spec.name, static_cast<unsigned long long>(addr), sym_id, pointer_args, n_stack, flags);
}
void DisplayThunk::write_trampoline_(Memory& mem, uint64_t addr, uint32_t sym_id) {
    write_thunk_trampoline(mem, addr, sym_id,
                           static_cast<uint16_t>(DisplayThunk::SYSCALL_NUMBER));
}
uint64_t DisplayThunk::resolve(const std::string& lib, const std::string& sym) {
    if (!impl_ || !impl_->enabled || !impl_->initialized) return 0;
    std::lock_guard<std::mutex> g(impl_->mu);
    for (const auto& l : impl_->libs_) {
        if (l.lib != lib) continue;
        const SymbolEntry* e = l.find(sym);
        return e ? e->guest_addr : 0;
    }
    return 0;
}
size_t DisplayThunk::enumerate_symbols(const std::string& lib,
    const std::function<void(const std::string&, uint64_t)>& cb) const {
    if (!impl_ || !impl_->enabled || !impl_->initialized) return 0;
    std::lock_guard<std::mutex> g(impl_->mu);
    for (auto& l : impl_->libs_) {
        if (l.lib == lib) {
            for (const auto& e : l.entries) {
                cb(e.name, e.guest_addr);
            }
            return l.entries.size();
        }
    }
    return 0;
}
size_t DisplayThunk::symbol_count() const {
    if (!impl_) return 0;
    return impl_->id_to_idx_.size();
}
uint64_t DisplayThunk::trampoline_base() const {
    if (!impl_) return 0;
    return impl_->trampoline_base;
}
// ── register_known_symbols_ ────────────────────────────────────────────
// Table-driven: every row of Tools/CodeGen/thunk_dp.txt (Include/Generated/ThunkTable.hpp) that belongs to a display
// family (VK, WL, X11, GBM, ...) gets a trampoline.
//
// 'p' and 'z' in ARGS mark a translated pointer, 'i' an argument passed as it is. Handles (Vk*, wl_*, XID, Display*) are
// such arguments: the guest stores what the host returned, so a handle round-trips. ARGS longer than 8 implies stack
// arguments. Vulkan rows use none of this: their commands have a generated plan (VulkanCall.cpp).
void DisplayThunk::register_known_symbols_() {
    struct FamilyDef {
        const char* const* sonames;
        uint32_t n;
        void* handle;  // dlopen'd host handle (null = host lib unavailable)
    };
    static const char* kVkSonames[]   = {"libvulkan.so.1", "libvulkan.so"};
    static const char* kWlSonames[]   = {"libwayland-client.so.0", "libwayland-client.so"};
    static const char* kWlEglSonames[] = {"libwayland-egl.so.1", "libwayland-egl.so"};
    static const char* kX11Sonames[]  = {"libX11.so.6", "libX11.so"};
    static const char* kX11XcbSonames[] = {"libX11-xcb.so.1", "libX11-xcb.so"};
    static const char* kXcbSonames[]  = {"libxcb.so.1", "libxcb.so"};
    static const char* kGbmSonames[]  = {"libgbm.so.1", "libgbm.so"};
    static const char* kXextSonames[] = {"libXext.so.6", "libXext.so"};
    static const char* kGlxSonames[]  = {"libGLX.so.2", "libGLX.so"};
    static const char* kRandrSonames[] = {"libXrandr.so.2", "libXrandr.so"};
    static const char* kXkbSonames[]  = {"libXkblib.so", "libX11-xcb.so"};
    static const char* kAndroidSonames[] = {"libandroid.so", "liblog.so"};
    // Indexed by (LibFamily - LibFamily::VK). The generator emits the
    // display families contiguously after the GraphicThunk families, so
    // VK is the first DisplayThunk family.
    static FamilyDef kFamilies[] = {
        {kVkSonames, 2, nullptr},    // VK
        {kWlSonames, 2, nullptr},    // WL
        {kWlEglSonames, 2, nullptr}, // WL_EGL
        {kX11Sonames, 2, nullptr},   // X11
        {kX11XcbSonames, 2, nullptr},// X11XCB
        {kXcbSonames, 2, nullptr},   // XCB
        {kGbmSonames, 2, nullptr},   // GBM
        {kXextSonames, 2, nullptr},  // XEXT
        {kGlxSonames, 2, nullptr},   // GLX
        {kRandrSonames, 2, nullptr}, // RANDR
        {kXkbSonames, 2, nullptr},   // XKB
        {kAndroidSonames, 2, nullptr}, // ANDROID (host lib never present —
                                       // the dispatch arm owns everything)
    };

    constexpr int kFirstDisplayFamily = static_cast<int>(thunk::LibFamily::VK);

    for (const thunk::Spec& spec : thunk::specs) {
        const int fam = static_cast<int>(spec.lib) - kFirstDisplayFamily;
        if (fam < 0 || fam >= static_cast<int>(sizeof(kFamilies) / sizeof(kFamilies[0]))) {
            continue;  // GraphicThunk's families (GL/GLES/EGL/SDL/GLFW) or UNKNOWN
        }
        FamilyDef& fd = kFamilies[fam];
        // Lazy host-library load: first soname, then the second.
        if (!fd.handle) {
            fd.handle = dlopen(fd.sonames[0], RTLD_LAZY);
            if (!fd.handle) fd.handle = dlopen(fd.sonames[1], RTLD_LAZY);
        }
        void* host_fn = fd.handle ? dlsym(fd.handle, spec.name) : nullptr;
        // The Vulkan loader exports the core commands it knows. An extension's command has no host_fn here: it exists per
        // instance or device (VulkanHostFunctions.cpp).

        uint16_t pointer_args = 0;
        uint8_t n_args = 0;
        for (const char* a = spec.args; *a; ++a, ++n_args)
            if (*a == 'p' || *a == 'z') pointer_args |= static_cast<uint16_t>(1u << n_args);
        // Args 8+ live on the guest stack at SP (AAPCS64). No row the generic path serves has a float argument: Vulkan
        // reads the registers itself, and so does the Android window arm.
        const uint8_t n_stack = n_args > 8 ? static_cast<uint8_t>(n_args - 8) : 0;
        uint8_t flags = 0;
        switch (spec.policy) {
        case thunk::Policy::PROXY:
            flags |= THUNK_PROXY;
            break;
        case thunk::Policy::ANDROID_WINDOW:
            flags |= THUNK_ANDROID_WINDOW;
            break;
        case thunk::Policy::VULKAN:
        case thunk::Policy::VK_ARM:
            flags |= THUNK_VULKAN;
            break;
        default:
            break;
        }
        if (spec.ret == thunk::RetKind::STRING) flags |= THUNK_RET_STRING;

        register_function_(fd.sonames, fd.n, spec, host_fn, pointer_args, n_stack, flags);
    }
    // Cache the host vkUnmapMemory for the map/unmap/free arms (they must
    // never call the MAP arm's entry.host_fn as a 2-arg unmap).
    if (kFamilies[0].handle) {
        impl_->vk_unmap_host_ = dlsym(kFamilies[0].handle, "vkUnmapMemory");
        impl_->vk_lib_ = kFamilies[0].handle;  // placed-map capability queries
    }
}
}  // namespace arm64emu

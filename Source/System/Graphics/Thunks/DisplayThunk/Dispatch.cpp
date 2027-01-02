// DisplayThunk::dispatch — the SVC entry for every display-API symbol.
#include "System/Graphics/Thunks/DisplayThunk/DisplayThunkInternal.hpp"
#include "FrostJIT/Runtime/Host/HostCallRecord.hpp"
namespace arm64emu {

int64_t DisplayThunk::dispatch(CPU& cpu, uint32_t symbol_id) {
    if (!impl_ || !impl_->enabled || !impl_->initialized) {
        return -ENOSYS;
    }
    if ((symbol_id & DisplayThunk::ID_MASK) != DisplayThunk::ID_BASE) {
        return -ENOENT;
    }
    uint32_t local_id = symbol_id - DisplayThunk::ID_BASE;
    if (local_id >= impl_->id_to_idx_.size()) {
        return -ENOENT;
    }
    auto [lib_idx, ent_idx] = impl_->id_to_idx_[local_id];
    const auto& entry = impl_->libs_[lib_idx].entries[ent_idx];
    if (entry.spec && !allowed_for_guest(entry.spec->lib)) return -ENOSYS;
    // A host fault in the driver or libc during this call names it
    // (`thunk=` in the fault report). The registered entry outlives the call.
    host_call::Scope thunk_scope(entry.spec ? entry.spec->name : entry.name.c_str());
    const bool trace = sys_dbg().thunk_trace;
    if (entry.flags & THUNK_VULKAN) {
        vk_call_(cpu, entry, trace);
        return 0;
    }
    return display_call_(cpu, entry, trace);
}

// The X11, Wayland, GBM and Android window symbols. Apart from dispatch(), whose Vulkan calls come by the thousand per
// frame and would pay for this function's large frame.
int64_t DisplayThunk::display_call_(CPU& cpu, const SymbolEntry& entry, bool trace) {
    // ── Proxy dispatch: route X11/Wayland calls to DisplayProxy ──────
    // When the THUNK_PROXY flag is set, the symbol is handled by the
    // DisplayProxy (SDL2-based software fallback). The proxy is preferred
    // over the host library: its handles (Display*, Window, GC) are guest
    // addresses, so they round-trip through guest memory correctly. The
    // host-lib path returns a HOST Display* which cannot be translated
    // back through guest memory — marking it as a pointer arg bounces it
    // and crashes. The host library is only a fallback when no SDL proxy
    // can be initialized (headless host).
    if ((entry.flags & THUNK_PROXY) && !proxy_symbol_needs_sdl(entry.name)) {
        // Wayland bridge symbols do not need an SDL window. In particular,
        // don't create an extra SDL window before wl_display_connect; the
        // proxy forwards these calls to the host compositor directly.
        return proxy_dispatch_(cpu, entry.name);
    }
    if (entry.flags & THUNK_PROXY) {
        // Serialize lazy init under mu: two guest threads racing here both
        // saw !ready() and double-created the SDL window (leak + torn
        // window_). ready() is re-checked inside the lock; proxy_dispatch_
        // below takes the same lock around its own init.
        bool proxy_ok = false;
        {
            std::lock_guard<std::mutex> g(impl_->mu);
            if (impl_->proxy_) {
                if (!impl_->proxy_->ready()) {
                    impl_->proxy_->init(640, 480, impl_->mem);
                }
                proxy_ok = impl_->proxy_->ready();
            }
        }
        if (proxy_ok) {
            return proxy_dispatch_(cpu, entry.name);
        }
        if (!entry.host_fn) {
            // No host function and no proxy — return 0 (NULL).
            cpu.regs[0] = 0;
            return 0;
        }
        // Proxy unavailable (headless) — fall through to host dispatch.
    }

    // ── Android NativeActivity surface layer (ANDROID_WINDOW) ────────
    // v1: ANativeWindow shims backed by the DisplayProxy host SDL window
    // (the window argument is a GUEST shim handle — raw integer, never
    // translated). fromSurface lazily initializes the proxy so a pure
    // Android app still gets a host window.
    // v2 (2026-08): the framework plumbing
    // (ALooper/AInputQueue/event getters/AConfiguration/liblog stubs) is
    // dispatched here too and must NOT require the proxy — glue code
    // calls AConfiguration_* before any window exists.
    if (entry.flags & THUNK_ANDROID_WINDOW) {
        auto& mgr = frost::AndroidSurfaceManager::instance();
        if (impl_->mem) mgr.set_memory(impl_->mem);
        const std::string& n = entry.name;

        auto set_f32 = [&](float f) {
            std::memcpy(&cpu.v[0].lo, &f, sizeof(float));
            cpu.v[0].hi = 0;
            cpu.regs[0] = 0;
        };
        static constexpr uint64_t kFakeConfig = 0xA90004000005ULL;
        // Guest NUL-string reader (up to 1 KiB; tolerant of unmapped).
        auto guest_str = [&](uint64_t addr) -> std::string {
            if (!addr || !impl_->mem) return {};
            std::string s;
            char tmp[64];
            for (size_t off = 0; off < 1024;) {
                size_t want = std::min(sizeof(tmp), size_t(1024 - off));
                try {
                    impl_->mem->read(addr + off, tmp, want);
                } catch (...) {
                    break;
                }
                size_t i = 0;
                for (; i < want; i++) {
                    if (tmp[i] == '\0') {
                        s.append(tmp, i);
                        return s;
                    }
                }
                s.append(tmp, want);
                off += want;
            }
            return s;
        };

        // ── Framework plumbing: no host window required ───────────────
        if (n.rfind("ALooper_", 0) == 0) {
            if (n == "ALooper_prepare") {
                cpu.regs[0] = mgr.looper_prepare(
                    cpu.tid, static_cast<int>(cpu.regs[0]));
            } else if (n == "ALooper_forThread") {
                cpu.regs[0] = mgr.looper_for_thread(cpu.tid);
            } else if (n == "ALooper_acquire" || n == "ALooper_release") {
                cpu.regs[0] = 0;
            } else if (n == "ALooper_pollOnce" || n == "ALooper_pollAll") {
                int timeout = static_cast<int>(static_cast<int32_t>(cpu.regs[0]));
                int ofd = -1, oev = 0;
                void* odata = nullptr;
                // pollAll keeps waiting after callbacks; pollOnce reports
                // POLL_CALLBACK (-2) once any callback ran.
                int ident = mgr.looper_poll(cpu, timeout, &ofd, &oev, &odata,
                                            n == "ALooper_pollAll");
                if (cpu.regs[1] && impl_->mem) {
                    int32_t v = ofd;
                    impl_->mem->write(cpu.regs[1], &v, sizeof(v));
                }
                if (cpu.regs[2] && impl_->mem) {
                    int32_t v = oev;
                    impl_->mem->write(cpu.regs[2], &v, sizeof(v));
                }
                if (cpu.regs[3] && impl_->mem) {
                    uint64_t v = reinterpret_cast<uintptr_t>(odata);
                    impl_->mem->write(cpu.regs[3], &v, sizeof(v));
                }
                cpu.regs[0] = static_cast<uint64_t>(
                    static_cast<int64_t>(ident));
            } else if (n == "ALooper_addFd") {
                cpu.regs[0] = static_cast<uint64_t>(mgr.looper_add_fd(
                    cpu.regs[0], static_cast<int>(cpu.regs[1]),
                    static_cast<int>(cpu.regs[2]),
                    static_cast<int>(cpu.regs[3]), cpu.regs[4],
                    reinterpret_cast<void*>(cpu.regs[5])));
            } else if (n == "ALooper_removeFd") {
                cpu.regs[0] = static_cast<uint64_t>(mgr.looper_remove_fd(
                    cpu.regs[0], static_cast<int>(cpu.regs[1])));
            } else if (n == "ALooper_wake") {
                mgr.looper_wake(cpu.regs[0]);
                cpu.regs[0] = 0;
            } else {
                cpu.regs[0] = static_cast<uint64_t>(-22);
            }
            return 0;
        }
        if (n.rfind("AChoreographer_", 0) == 0) {
            // AOSP AChoreographer.cpp: the 32- and 64-bit frame callbacks
            // share one queue; both receive (frameTimeNanos, data).
            if (n == "AChoreographer_getInstance") {
                cpu.regs[0] = mgr.choreographer_for_thread(cpu.tid);
            } else {
                int64_t delay_ns = 0;
                if (n == "AChoreographer_postFrameCallbackDelayed")
                    delay_ns = static_cast<int64_t>(cpu.regs[3]) * 1000000LL;
                else if (n == "AChoreographer_postFrameCallbackDelayed64")
                    delay_ns = static_cast<int64_t>(
                        static_cast<uint32_t>(cpu.regs[3])) * 1000000LL;
                mgr.choreographer_post(cpu.regs[0], cpu.regs[1], cpu.regs[2],
                                       delay_ns);
                cpu.regs[0] = 0;
            }
            return 0;
        }
        if (n.rfind("ASensor", 0) == 0) {
            // A device with no sensors, following AOSP sensor.cpp: no
            // ASensor exists, so every sensor argument takes the NULL-sensor
            // path. BAD_VALUE is -EINVAL. An empty queue matches BitTube:
            // getEvents reads nothing (0) and hasEvents' poll sees
            // revents != POLLIN (-1).
            constexpr int64_t kBadValue = -22;
            const uint64_t a0 = cpu.regs[0];
            int64_t r = 0;
            if (n == "ASensorManager_getInstance" ||
                n == "ASensorManager_getInstanceForPackage") {
                r = static_cast<int64_t>(frost::AndroidSurfaceManager::kSensorManager);
            } else if (n == "ASensorManager_getSensorList" ||
                       n == "ASensorManager_getDynamicSensorList") {
                if (a0 != frost::AndroidSurfaceManager::kSensorManager) {
                    r = kBadValue;
                } else {
                    if (cpu.regs[1] && impl_->mem) {
                        uint64_t list = mgr.sensor_empty_list();
                        impl_->mem->write(cpu.regs[1], &list, sizeof(list));
                    }
                    r = 0;
                }
            } else if (n == "ASensorManager_getDefaultSensor" ||
                       n == "ASensorManager_getDefaultSensorEx") {
                r = 0;
            } else if (n == "ASensorManager_createEventQueue") {
                r = a0 == frost::AndroidSurfaceManager::kSensorManager
                        ? static_cast<int64_t>(mgr.sensor_create_queue(cpu.regs[1]))
                        : 0;
            } else if (n == "ASensorManager_destroyEventQueue") {
                r = a0 == frost::AndroidSurfaceManager::kSensorManager &&
                            mgr.sensor_destroy_queue(cpu.regs[1])
                        ? 0 : kBadValue;
            } else if (n == "ASensorEventQueue_hasEvents") {
                r = mgr.sensor_is_queue(a0) ? -1 : kBadValue;
            } else if (n == "ASensorEventQueue_getEvents") {
                r = mgr.sensor_is_queue(a0) && cpu.regs[1] ? 0 : kBadValue;
            } else if (n == "ASensorEventQueue_requestAdditionalInfoEvents") {
                r = mgr.sensor_is_queue(a0) ? 0 : kBadValue;
            } else if (n.rfind("ASensorEventQueue_", 0) == 0) {
                // enable/disable/setEventRate/registerSensor need a sensor.
                r = kBadValue;
            } else if (n == "ASensor_getResolution") {
                set_f32(std::numeric_limits<float>::quiet_NaN());
                return 0;
            } else if (n == "ASensor_getMinDelay") {
                r = INT32_MIN;
            } else if (n == "ASensor_getName" || n == "ASensor_getVendor" ||
                       n == "ASensor_getStringType" ||
                       n == "ASensor_isWakeUpSensor") {
                r = 0;
            } else {
                // getType/getFifo*/getReportingMode/getHandle: *_INVALID (-1).
                r = -1;
            }
            cpu.regs[0] = static_cast<uint64_t>(r);
            return 0;
        }
        if (n.rfind("AInputQueue_", 0) == 0) {
            if (n == "AInputQueue_attachLooper") {
                mgr.queue_attach_looper(cpu.regs[0], cpu.regs[1],
                                        static_cast<int>(cpu.regs[2]),
                                        cpu.regs[3],
                                        reinterpret_cast<void*>(cpu.regs[4]));
                cpu.regs[0] = 0;
            } else if (n == "AInputQueue_detachLooper") {
                mgr.queue_detach_looper(cpu.regs[0]);
                cpu.regs[0] = 0;
            } else if (n == "AInputQueue_getEvent") {
                uint64_t evh = 0;
                int rc = mgr.queue_get_event(cpu.regs[0], &evh);
                if (rc == 0 && cpu.regs[1] && impl_->mem) {
                    impl_->mem->write(cpu.regs[1], &evh, sizeof(evh));
                }
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
            } else if (n == "AInputQueue_preDispatchEvent") {
                cpu.regs[0] = static_cast<uint64_t>(
                    mgr.queue_pre_dispatch(cpu.regs[0], cpu.regs[1]));
            } else if (n == "AInputQueue_finishEvent") {
                mgr.queue_finish_event(cpu.regs[0], cpu.regs[1]);
                cpu.regs[0] = 0;
            } else {
                cpu.regs[0] = static_cast<uint64_t>(-22);
            }
            return 0;
        }
        if (n.rfind("AInputEvent_", 0) == 0) {
            if (n == "AInputEvent_getType")
                cpu.regs[0] = static_cast<uint64_t>(mgr.event_type(cpu.regs[0]));
            else if (n == "AInputEvent_getDeviceId")
                cpu.regs[0] = static_cast<uint64_t>(mgr.event_device_id(cpu.regs[0]));
            else if (n == "AInputEvent_getSource")
                cpu.regs[0] = static_cast<uint64_t>(mgr.event_source(cpu.regs[0]));
            else
                cpu.regs[0] = 0;
            return 0;
        }
        if (n.rfind("AMotionEvent_", 0) == 0) {
            if (n == "AMotionEvent_getAction")
                cpu.regs[0] = static_cast<uint64_t>(mgr.motion_action(cpu.regs[0]));
            else if (n == "AMotionEvent_getPointerCount")
                cpu.regs[0] = static_cast<uint64_t>(mgr.motion_pointer_count(cpu.regs[0]));
            else if (n == "AMotionEvent_getDownTime")
                cpu.regs[0] = static_cast<uint64_t>(
                    static_cast<int64_t>(mgr.motion_down_time(cpu.regs[0])));
            else if (n == "AMotionEvent_getEventTime")
                cpu.regs[0] = static_cast<uint64_t>(
                    static_cast<int64_t>(mgr.motion_event_time(cpu.regs[0])));
            else if (n == "AMotionEvent_getEdgeFlags")
                cpu.regs[0] = 0;
            else if (n == "AMotionEvent_getXPrecision" || n == "AMotionEvent_getYPrecision")
                set_f32(1.0f);
            else if (n == "AMotionEvent_getHistorySize")
                cpu.regs[0] = 0;
            else if (n == "AMotionEvent_getPointerId")
                cpu.regs[0] = static_cast<uint64_t>(mgr.motion_pointer_id(
                    cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getX")
                set_f32(mgr.motion_x(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getY")
                set_f32(mgr.motion_y(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getRawX")
                set_f32(mgr.motion_x(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getRawY")
                set_f32(mgr.motion_y(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getPressure")
                set_f32(mgr.motion_pressure(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getSize")
                set_f32(mgr.motion_size(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getTouchMajor")
                set_f32(mgr.motion_touch_major(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getTouchMinor")
                set_f32(mgr.motion_touch_minor(cpu.regs[0], static_cast<size_t>(cpu.regs[1])));
            else if (n == "AMotionEvent_getAxisValue")
                set_f32(mgr.motion_axis_value(cpu.regs[0],
                                              static_cast<int>(cpu.regs[1]),
                                              static_cast<size_t>(cpu.regs[2])));
            else
                cpu.regs[0] = 0;
            return 0;
        }
        if (n.rfind("AKeyEvent_", 0) == 0) {
            if (n == "AKeyEvent_getAction")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_action(cpu.regs[0]));
            else if (n == "AKeyEvent_getKeyCode")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_code(cpu.regs[0]));
            else if (n == "AKeyEvent_getMetaState")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_meta_state(cpu.regs[0]));
            else if (n == "AKeyEvent_getRepeatCount")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_repeat_count(cpu.regs[0]));
            else if (n == "AKeyEvent_getScanCode")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_scan_code(cpu.regs[0]));
            else if (n == "AKeyEvent_getFlags")
                cpu.regs[0] = static_cast<uint64_t>(mgr.key_flags(cpu.regs[0]));
            else if (n == "AKeyEvent_getDownTime")
                cpu.regs[0] = static_cast<uint64_t>(
                    static_cast<int64_t>(mgr.key_down_time(cpu.regs[0])));
            else if (n == "AKeyEvent_getEventTime")
                cpu.regs[0] = static_cast<uint64_t>(
                    static_cast<int64_t>(mgr.key_event_time(cpu.regs[0])));
            else
                cpu.regs[0] = 0;
            return 0;
        }
        if (n.rfind("AConfiguration_", 0) == 0) {
            if (n == "AConfiguration_new") {
                cpu.regs[0] = kFakeConfig;
            } else if (n == "AConfiguration_getLanguage") {
                if (impl_->mem && cpu.regs[1]) {
                    const char s[] = "en";
                    impl_->mem->write(cpu.regs[1], s, sizeof(s));
                }
                cpu.regs[0] = 0;
            } else if (n == "AConfiguration_getCountry") {
                if (impl_->mem && cpu.regs[1]) {
                    const char s[] = "US";
                    impl_->mem->write(cpu.regs[1], s, sizeof(s));
                }
                cpu.regs[0] = 0;
            } else if (n == "AConfiguration_getDensity") {
                cpu.regs[0] = 160;
            } else if (n == "AConfiguration_getSdkVersion") {
                cpu.regs[0] = 34;
            } else if (n == "AConfiguration_getOrientation") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getTouchscreen") {
                cpu.regs[0] = 3;
            } else if (n == "AConfiguration_getKeyboard") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getNavigation") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getKeysHidden") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getNavHidden") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getScreenSize") {
                cpu.regs[0] = 2;
            } else if (n == "AConfiguration_getScreenLong") {
                cpu.regs[0] = 0;
            } else if (n == "AConfiguration_getUiModeType") {
                cpu.regs[0] = 1;
            } else if (n == "AConfiguration_getUiModeNight") {
                cpu.regs[0] = 0x10;
            } else if (n == "AConfiguration_getMcc" || n == "AConfiguration_getMnc") {
                cpu.regs[0] = 0;
            } else {
                // delete / fromAssetManager / setTo / diff — no-op
                cpu.regs[0] = 0;
            }
            return 0;
        }
        if (n.rfind("__android_log", 0) == 0) {
            std::string tag = guest_str(cpu.regs[1]);
            if (n == "__android_log_write" || n == "__android_log_buf_write") {
                std::string text = guest_str(cpu.regs[2]);
                std::fprintf(stderr, "[android-log] %s: %s\n",
                             tag.c_str(), text.c_str());
                cpu.regs[0] = 1;
                return 0;
            }
            // __android_log_print / __android_log_buf_print: varargs fmt
            std::string fmt = guest_str(cpu.regs[2]);
            uint64_t slots[12] = {0};
            size_t nslots = 0;
            for (int r = 3; r < 8 && nslots < 12; r++)
                slots[nslots++] = cpu.regs[r];
            for (size_t i = 0; i < 7 && nslots < 12; i++) {
                uint64_t v = 0;
                try { impl_->mem->read(cpu.sp + i * 8, &v, sizeof(v)); }
                catch (...) { break; }
                slots[nslots++] = v;
            }
            std::string out;
            out.reserve(512);
            size_t si = 0;
            for (size_t i = 0; i < fmt.size() && out.size() < 1024; i++) {
                char c = fmt[i];
                if (c != '%') { out.push_back(c); continue; }
                if (i + 1 >= fmt.size()) break;
                size_t j = i + 1;
                while (j < fmt.size() && (fmt[j]=='-'||fmt[j]=='+'||fmt[j]==' '||fmt[j]=='#'||(fmt[j]>='0'&&fmt[j]<='9')||fmt[j]=='.')) j++;
                std::string lm;
                while (j < fmt.size() && (fmt[j]=='l'||fmt[j]=='z'||fmt[j]=='h'||fmt[j]=='j'||fmt[j]=='t')) { lm.push_back(fmt[j]); j++; }
                if (j >= fmt.size()) break;
                char conv = fmt[j];
                i = j;
                if (conv == '%') { out.push_back('%'); continue; }
                uint64_t iv = si < nslots ? slots[si++] : 0;
                char tmp[64];
                switch (conv) {
                case 's': {
                    std::string s = guest_str(iv);
                    out += s.empty() ? std::string("(null)") : s;
                    break;
                }
                case 'd': case 'i': {
                    if (lm == "ll" || lm == "j")
                        std::snprintf(tmp, sizeof(tmp), "%lld", (long long)iv);
                    else if (lm == "l")
                        std::snprintf(tmp, sizeof(tmp), "%ld", (long)iv);
                    else if (lm == "z")
                        std::snprintf(tmp, sizeof(tmp), "%zd", (ssize_t)iv);
                    else
                        std::snprintf(tmp, sizeof(tmp), "%d", (int)(int32_t)iv);
                    out += tmp;
                    break;
                }
                case 'u': {
                    if (lm == "ll" || lm == "l")
                        std::snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)iv);
                    else
                        std::snprintf(tmp, sizeof(tmp), "%u", (unsigned)iv);
                    out += tmp;
                    break;
                }
                case 'x': case 'X': {
                    std::snprintf(tmp, sizeof(tmp), conv=='x'?"%llx":"%llX",
                                  (unsigned long long)iv);
                    out += tmp;
                    break;
                }
                case 'o':
                    std::snprintf(tmp, sizeof(tmp), "%llo", (unsigned long long)iv);
                    out += tmp;
                    break;
                case 'p':
                    std::snprintf(tmp, sizeof(tmp), "%p",
                                  reinterpret_cast<void*>(uintptr_t(iv)));
                    out += tmp;
                    break;
                case 'c': {
                    out.push_back(char(iv & 0xFF));
                    break;
                }
                case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': {
                    double d = 0;
                    if (conv == 'f' || conv == 'F') {
                        // Varargs double promotion: 64-bit pattern in integer slot.
                        std::memcpy(&d, &iv, sizeof(d));
                    } else {
                        std::memcpy(&d, &iv, sizeof(d));
                    }
                    std::snprintf(tmp, sizeof(tmp), "%g", d);
                    out += tmp;
                    break;
                }
                default:
                    out.push_back('%');
                    out.push_back(conv);
                    break;
                }
            }
            std::fprintf(stderr, "[android-log] %s: %s\n",
                         tag.c_str(), out.c_str());
            cpu.regs[0] = static_cast<uint64_t>(out.size());
            return 0;
        }

        // Open the backend-owned window before resolving the EGL pair.
        ensure_android_window();
        if (n == "ANativeWindow_fromSurface") {
            // The managed adapter supplies a stable identity, not a JNI pointer.
            // Returns 0 (NULL) when no host window exists,
            // matching Android's behavior without a valid surface.
            cpu.regs[0] = cpu.regs[1] ? mgr.from_surface(cpu.regs[1]) : 0;
            if (trace) fprintf(stderr, "[android] fromSurface -> 0x%llx\n",
                               static_cast<unsigned long long>(cpu.regs[0]));
            return 0;
        }
        if (!frost::AndroidSurfaceManager::is_shim(cpu.regs[0])) {
            // Unknown/foreign handle — mirror Android's EINVAL-ish 0xBAD.../
            // -EINVAL convention loosely: return -EINVAL.
            cpu.regs[0] = static_cast<uint64_t>(-22);
            return 0;
        }
        if (n == "ANativeWindow_acquire") {
            mgr.acquire(cpu.regs[0]);
            cpu.regs[0] = 0;
        } else if (n == "ANativeWindow_release" || n == "ANativeWindow_free") {
            mgr.release(cpu.regs[0]);
            cpu.regs[0] = 0;
        } else if (n == "ANativeWindow_getWidth") {
            cpu.regs[0] = static_cast<uint64_t>(
                static_cast<int64_t>(mgr.width(cpu.regs[0])));
        } else if (n == "ANativeWindow_getHeight") {
            cpu.regs[0] = static_cast<uint64_t>(
                static_cast<int64_t>(mgr.height(cpu.regs[0])));
        } else if (n == "ANativeWindow_getFormat") {
            cpu.regs[0] = static_cast<uint64_t>(
                static_cast<int64_t>(mgr.format(cpu.regs[0])));
        } else if (n == "ANativeWindow_setFrameRate" ||
                   n == "ANativeWindow_setFrameRateWithChangeStrategy") {
            float rate;
            std::memcpy(&rate, &cpu.v[0].lo, sizeof(rate));
            cpu.regs[0] = static_cast<uint64_t>(mgr.set_frame_rate(cpu.regs[0], rate,
                static_cast<int8_t>(cpu.regs[1]), n == "ANativeWindow_setFrameRate" ? 0 :
                static_cast<int8_t>(cpu.regs[2])));
        } else if (n == "ANativeWindow_setBuffersGeometry") {
            // (window, width, height, format): the buffers' size, scaled to the window; zero restores the default.
            cpu.regs[0] = static_cast<uint64_t>(mgr.native_window_geometry(cpu.regs[0],
                static_cast<int32_t>(cpu.regs[1]),
                static_cast<int32_t>(cpu.regs[2]),
                static_cast<int32_t>(cpu.regs[3])));
        } else {
            cpu.regs[0] = 0;
        }
        return 0;
    }

    // ── Integer/pointer path with optional stack args ─────────────────
    // 16-arg ceiling, mirroring GraphicThunk (glCopyImageSubData takes
    // 15). Anything past the ceiling reads as 0 (silent corruption).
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

    void* const host_fn = entry.host_fn;
    // ── GetProcAddress: return guest trampoline for a registered symbol ─
    if (entry.flags & THUNK_GET_PROC) {
        char namebuf[256];
        const char* name = nullptr;
        if (args[0] && impl_->mem) {
            uint8_t* hp = impl_->mem->guest_to_host_ptr(args[0]);
            if (hp) {
                name = reinterpret_cast<const char*>(hp);
            } else {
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
        uint64_t found = 0;
        if (name && name[0]) {
            for (const auto& lib : impl_->libs_) {
                for (const auto& e : lib.entries) {
                    if (e.name == name) { found = e.guest_addr; break; }
                }
                if (found) break;
            }
        }
        if (trace) {
            fprintf(stderr, "[display-thunk] GetProcAddress('%s') → 0x%llx\n",
                    name ? name : "(null)",
                    static_cast<unsigned long long>(found));
        }
        cpu.regs[0] = found;
        return 0;
    }

    // ── Pointer arg translation ────────────────────────────────────────
    auto translate_ptr = [&](uint64_t& a, int idx,
                             std::vector<uint8_t>* bounce,
                             std::vector<uint8_t>* pristine,
                             uint64_t* guest_orig, bool* need_wb) {
        if (a == 0 || !impl_->mem) return;
        // Always record the original guest address: the writeback needs it,
        // and the direct branch below overwrites `a` with the host
        // address (reading that back as guest silently yields nothing).
        if (guest_orig) *guest_orig = a;
        uint8_t* host_ptr = impl_->mem->guest_to_host_ptr(a);
        if (host_ptr) { a = reinterpret_cast<uint64_t>(host_ptr); return; }
        // High-stack / sparse-page pointer: bounce through a host buffer.
        // Default 64 KiB covers fixed-size output structs (XEvent, etc.);
        // known big-buffer functions size the bounce from their args so we
        // neither truncate the data nor write 64 KiB of garbage back over a
        // small guest object. The per-symbol SIZE column of the spec
        // overrides it (mirrors the SizeKind sizing in GraphicThunk.cpp); the
        // argument positions are implied by the symbol, so no name compares.
        size_t kBounce = 65536;
        const thunk::SizeKind sk = entry.spec ? entry.spec->size
                                              : thunk::SizeKind::NONE;
        switch (sk) {
        case thunk::SizeKind::X_DRAWSTR:
            // XDrawString/XDrawImageString(display, d, gc, x, y, string, len):
            // the string (arg 5) is sized by the length arg 6.
            if (idx == 5) {
                uint64_t sz = args[6];
                if (sz > 0 && sz < (64ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        case thunk::SizeKind::X_SETWMPROTO:
            // XSetWMProtocols(display, w, protocols, count): the Atom array
            // (arg 2) is sized by the count arg 3 (Atom = 8 bytes).
            if (idx == 2) {
                uint64_t sz = args[3] * sizeof(unsigned long);
                if (sz > 0 && sz < (64ull << 20)) kBounce = static_cast<size_t>(sz);
            }
            break;
        default:
            break;
        }
        bounce->resize(kBounce);
        try { impl_->mem->read(a, bounce->data(), kBounce); }
        catch (...) { bounce->assign(kBounce, 0); }
        *pristine = *bounce;   // snapshot before the host call
        *guest_orig = a;
        *need_wb = true;
        a = reinterpret_cast<uint64_t>(bounce->data());
    };

    std::vector<uint8_t> bounce_bufs[kMaxArgs];
    std::vector<uint8_t> bounce_pristine[kMaxArgs];
    uint64_t bounce_guest[kMaxArgs] = {0};
    bool bounce_wb[kMaxArgs] = {false};
    if (entry.pointer_args && impl_->mem) {
        for (int i = 0; i < kMaxArgs; i++) {
            if (entry.pointer_args & (1u << i)) {
                translate_ptr(args[i], i, &bounce_bufs[i],
                              &bounce_pristine[i],
                              &bounce_guest[i], &bounce_wb[i]);
            }
        }
    }

    if (trace) {
        fprintf(stderr, "[display-thunk] dispatch[T%lx]: %s (host_fn=%p) "
                "a0=0x%llx a1=0x%llx a2=0x%llx a3=0x%llx "
                "a8=0x%llx ptrs=0x%x stack=%u\n",
                (unsigned long)pthread_self(),
                entry.name.c_str(), host_fn,
                static_cast<unsigned long long>(args[0]),
                static_cast<unsigned long long>(args[1]),
                static_cast<unsigned long long>(args[2]),
                static_cast<unsigned long long>(args[3]),
                static_cast<unsigned long long>(args[8]),
                entry.pointer_args, entry.n_stack);
    }

    // A row can be registered without a host symbol (an older or missing library).
    if (!host_fn) {
        cpu.regs[0] = 0;
        return 0;
    }

    uint64_t ret = 0;
    if (entry.n_stack >= 7) {
        using Fn15 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn15>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10], args[11],
            args[12], args[13], args[14]);
    } else if (entry.n_stack >= 4) {
        using Fn12 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn12>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10], args[11]);
    } else if (entry.n_stack == 3) {
        using Fn11 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn11>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9], args[10]);
    } else if (entry.n_stack == 2) {
        using Fn10 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t);
        ret = reinterpret_cast<Fn10>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7],
            args[8], args[9]);
    } else if (entry.n_stack == 1) {
        using Fn9 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t);
        ret = reinterpret_cast<Fn9>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7], args[8]);
    } else {
        using Fn8 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t,
                                  uint64_t, uint64_t, uint64_t, uint64_t);
        ret = reinterpret_cast<Fn8>(host_fn)(
            args[0], args[1], args[2], args[3],
            args[4], args[5], args[6], args[7]);
    }

    // Write bounced pointer args back into guest memory. Only the byte
    // range the host actually modified is written back — writing the full
    // bounce (64 KiB by default) over a small guest object (e.g. a stack
    // XEvent or XColor) clobbered adjacent
    // guest memory. Diffing against the pre-call snapshot also makes
    // input-only pointers (host never writes them) a no-op writeback.
    // A wrong pointer mask (e.g. an XID marked as a pointer) can bounce an
    // unmapped guest address; Memory::write throws UnmappedMemory there, so
    // guard the writeback or the exception escapes dispatch into the
    // syscall handler.
    // bounced diff writeback with live-range clamp (mirror of the gl
    // safe_writeback_all heap-shredder fix in GraphicThunk/Dispatch.cpp): only bytes inside
    // a tracked live allocation go back, clamped to its end. without this
    // a 64k default bounce over a small out object sprays neighbor heap.
    // Only args that actually bounced need it (window aliases need no
    // writeback).
    if (impl_->mem) {
        bool any_bounced = false;
        for (int i = 0; i < kMaxArgs; i++) {
            if (bounce_wb[i] && bounce_guest[i]) { any_bounced = true; break; }
        }
        if (any_bounced) {
        static int dwb_skip_diag = 4, dwb_clamp_diag = 4;
        for (int i = 0; i < kMaxArgs; i++) {
            if (bounce_wb[i] && bounce_guest[i]) {
                const auto& after = bounce_bufs[i];
                const auto& before = bounce_pristine[i];
                if (after.size() != before.size()) continue;
                size_t first = after.size(), last = 0;
                for (size_t j = 0; j < after.size(); j++) {
                    if (after[j] != before[j]) {
                        if (first > j) first = j;
                        last = j + 1;
                    }
                }
                if (last <= first) continue;  // host didn't touch it
                const uint64_t g = bounce_guest[i];
                size_t room = impl_->live_room(g, last);
                if (first >= room) {
                    if (dwb_skip_diag > 0) {
                        --dwb_skip_diag;
                        fprintf(stderr,
                                "[display-thunk] wb-skip %s arg%d @0x%llx: target "
                                "no-safe-room, %zu b dropped\n",
                                entry.name.c_str(), i,
                                (unsigned long long)g, last - first);
                    }
                    continue;
                }
                if (last > room) {
                    if (dwb_clamp_diag > 0) {
                        --dwb_clamp_diag;
                        fprintf(stderr,
                                "[display-thunk] wb-clamp %s arg%d @0x%llx: %zu -> %llu b "
                                "(live end)\n",
                                entry.name.c_str(), i,
                                (unsigned long long)g, last - first,
                                (unsigned long long)(room - first));
                    }
                    last = room;
                }
                try {
                    impl_->mem->write(g + first,
                                      after.data() + first, last - first);
                } catch (...) {
                    // best-effort: host call already happened, don't break flow.
                }
            }
        }
        }
    }

    if (entry.flags & THUNK_RET_STRING) {
        // Cache the host string into guest memory and return the guest address.
        if (ret) {
            ret = impl_->cache_host_string_(reinterpret_cast<const char*>(ret));
        }
    }

    window_stats::api(entry.name,args,ret);
    cpu.regs[0] = ret;
    return 0;
}
}  // namespace arm64emu

// dispatch() stage 3: typed legacy GL and calls with floating-point arguments or results.
#include "System/Graphics/Thunks/GraphicThunk/GraphicThunkInternal.hpp"
namespace arm64emu {
namespace {
// AAPCS64 and the SysV x86-64 ABI both number integer and SIMD argument registers separately, so where the floats stand among the
// integers does not matter, and one prototype fits every call. A SIMD register is passed on with all its 64 bits: the callee reads a float
// or a double out of it. What has no register goes on the stack in the order of the parameters, in 8-byte slots on both sides.
struct FloatCall {
    static constexpr int kInts = 6, kFloats = 8, kStack = 8;  // glcoverage.py makes no row that needs more stack
    uint64_t ints[kInts] = {};
    double floats[kFloats] = {};
    uint64_t stack[kStack] = {};

    // `integers`: the integer and pointer arguments if they were translated already, else they are the guest's own.
    FloatCall(const char* shape, const CPU& cpu, Memory* mem, const uint64_t* integers) {
        int n_int = 0, n_float = 0, n_stack = 0, guest_stack = 0;
        for (const char* kind = shape; *kind; ++kind) {
            const bool simd = *kind == 'f' || *kind == 'd';
            const int index = simd ? n_float++ : n_int++;
            uint64_t value = 0;
            if (!simd && integers) value = integers[index];
            else if (index < 8) value = simd ? cpu.v[index].lo : cpu.regs[index];
            else if (mem) mem->read(cpu.sp + 8ull * static_cast<uint64_t>(guest_stack++), &value, sizeof(value));
            if (simd && index < kFloats) std::memcpy(&floats[index], &value, sizeof(value));
            else if (!simd && index < kInts) ints[index] = value;
            else if (n_stack < kStack) stack[n_stack++] = value;
        }
    }
    template <typename Result>
    Result call(void* fn) const {
        using Fn = Result (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double,
                              double, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        return reinterpret_cast<Fn>(fn)(ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], floats[0], floats[1], floats[2], floats[3], floats[4],
                                        floats[5], floats[6], floats[7], stack[0], stack[1], stack[2], stack[3], stack[4], stack[5], stack[6], stack[7]);
    }
};
}  // namespace

uint64_t GraphicThunk::call_with_floats_(CPU& cpu, const SymbolEntry& entry, const uint64_t* integers) {
    return FloatCall(entry.spec->args, cpu, impl_->mem, integers).call<uint64_t>(entry.host_fn);
}

std::optional<int64_t> GraphicThunk::dispatch_float_abi_(CPU& cpu, const SymbolEntry& entry) {
    if (entry.spec && entry.spec->policy == thunk::Policy::GL_TYPED) {
        dispatch_legacy_gl(*impl_->mem, cpu, *entry.spec, entry.host_fn);
        return 0;
    }

    // Return type is independent of argument type: the math APIs return
    // in v0, whereas GL setters with the same arguments return void.
    if (entry.spec && (entry.spec->ret == thunk::RetKind::FLOAT || entry.spec->ret == thunk::RetKind::DOUBLE)) {
        const double result = FloatCall(entry.spec->args, cpu, impl_->mem, nullptr).call<double>(entry.host_fn);
        uint64_t bits;
        std::memcpy(&bits, &result, sizeof(bits));
        cpu.v[0].lo = entry.spec->ret == thunk::RetKind::FLOAT ? static_cast<uint32_t>(bits) : bits;
        cpu.v[0].hi = 0;
        return 0;
    }
    // SDL's mixed FP APIs also have pointer-width and return-value contracts
    // that cannot be represented by the legacy int32/void GL setter casts.
    if (entry.sym == Sym::SDL_CalculateGammaRamp) {
        float gamma; std::memcpy(&gamma, &cpu.v[0].lo, 4);
        uint16_t ramp[256];
        reinterpret_cast<void (*)(float, uint16_t*)>(entry.host_fn)(gamma, ramp);
        if (cpu.regs[0]) impl_->mem->write(cpu.regs[0], ramp, sizeof(ramp));
        cpu.regs[0] = 0;
        return 0;
    }
    if (entry.sym == Sym::SDL_RenderSetScale) {
        float x, y;
        std::memcpy(&x, &cpu.v[0].lo, 4); std::memcpy(&y, &cpu.v[1].lo, 4);
        int rc = reinterpret_cast<int (*)(void*, float, float)>(entry.host_fn)(
            reinterpret_cast<void*>(cpu.regs[0]), x, y);
        cpu.regs[0] = static_cast<int64_t>(rc);
        return 0;
    }
    if (entry.sym == Sym::SDL_RenderCopyEx) {
        int32_t src[4], dst[4], center[2];
        if (cpu.regs[2]) impl_->mem->read(cpu.regs[2], src, sizeof(src));
        if (cpu.regs[3]) impl_->mem->read(cpu.regs[3], dst, sizeof(dst));
        if (cpu.regs[4]) impl_->mem->read(cpu.regs[4], center, sizeof(center));
        double angle; std::memcpy(&angle, &cpu.v[0].lo, 8);
        using Fn = int (*)(void*, void*, const void*, const void*, double, const void*, int);
        int rc = reinterpret_cast<Fn>(entry.host_fn)(
            reinterpret_cast<void*>(cpu.regs[0]), reinterpret_cast<void*>(cpu.regs[1]),
            cpu.regs[2] ? src : nullptr, cpu.regs[3] ? dst : nullptr, angle,
            cpu.regs[4] ? center : nullptr, static_cast<int>(cpu.regs[5]));
        cpu.regs[0] = static_cast<int64_t>(rc);
        return 0;
    }

    if (entry.sym == Sym::glBitmap) {  // width, height, four floats, and a picture whose size follows from the first two
        const uint64_t width = static_cast<uint32_t>(cpu.regs[0]), height = static_cast<uint32_t>(cpu.regs[1]);
        const uint64_t row = (width + 7) / 8, stride = (row + 3) & ~uint64_t{3}, size = height ? (height - 1) * stride + row : 0;
        uint64_t args[3] = {width, height, 0};
        std::vector<uint8_t> bounce;
        if (impl_->mem && cpu.regs[2]) {
            if (uint8_t* host = impl_->mem->guest_to_host_ptr(cpu.regs[2])) {
                args[2] = reinterpret_cast<uint64_t>(host);
            } else if (size > 0 && size < (1ull << 20)) {
                try {
                    bounce.resize(size);
                    impl_->mem->read(cpu.regs[2], bounce.data(), size);
                    args[2] = reinterpret_cast<uint64_t>(bounce.data());
                } catch (...) {}
            }
        }
        call_with_floats_(cpu, entry, args);
        cpu.regs[0] = 0;
        return 0;
    }

    // Floats and no pointer to translate. With a pointer the generic path goes on and makes the call.
    if (entry.n_float > 0 && !entry.pointer_args && entry.spec) {
        if (sys_dbg().thunk_trace) {
            float floats[4];
            for (int i = 0; i < 4; i++) std::memcpy(&floats[i], &cpu.v[i].lo, sizeof(float));
            fprintf(stderr, "[thunk] dispatch: %s (%s) x0=0x%llx s0=%g s1=%g s2=%g s3=%g\n", entry.name.c_str(), entry.spec->args,
                    static_cast<unsigned long long>(cpu.regs[0]), floats[0], floats[1], floats[2], floats[3]);
        }
        cpu.regs[0] = call_with_floats_(cpu, entry, nullptr);
        return 0;
    }

    return std::nullopt;
}
}  // namespace arm64emu

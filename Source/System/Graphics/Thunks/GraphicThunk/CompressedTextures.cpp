// CompressedTextures.cpp — see CompressedTextures.hpp.
#include "System/Graphics/Thunks/GraphicThunk/CompressedTextures.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Graphics/TextureCodec/AstcDecode.hpp"
#include "System/Graphics/TextureCodec/EtcDecode.hpp"
#include "System/Graphics/Thunks/ThunkCommon.hpp"
#include "System/Memory/Memory.hpp"
#include "Bifrost/Types.hpp"
#include "Generated/ThunkTable.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <vector>
namespace arm64emu {
namespace {
using texcodec::EtcFormat;
constexpr unsigned kTexture2D = 0x0DE1, kCubeFaceFirst = 0x8515, kCubeFaceLast = 0x851A, kCubeMap = 0x8513,
                   kTexture2DArray = 0x8C1A, kCubeMapArray = 0x9009, kRgba = 0x1908, kUnsignedByte = 0x1401,
                   kRgba8 = 0x8058, kSrgb8Alpha8 = 0x8C43, kRenderer = 0x1F01, kVersion = 0x1F02, kMajorVersion = 0x821B,
                   kMinorVersion = 0x821C, kLevelWidth = 0x1000, kLevelHeight = 0x1001, kLevelFormat = 0x1003;
constexpr unsigned kUnpackAlignment = 0x0CF5, kUnpackRowLength = 0x0CF2, kUnpackSkipRows = 0x0CF3,
                   kUnpackSkipPixels = 0x0CF4, kUnpackSkipImages = 0x806D, kUnpackImageHeight = 0x806E,
                   kUnpackBuffer = 0x88EC, kUnpackBufferBinding = 0x88EF;
constexpr unsigned kCurrentProgram = 0x8B8D, kDeleteStatus = 0x8B80, kLinkStatus = 0x8B82, kComputeShader = 0x91B9,
                   kFeedbackActive = 0x8E24, kStorageBuffer = 0x90D2, kStorageBinding = 0x90D3, kStorageStart = 0x90D4,
                   kStorageSize = 0x90D5, kCopyReadBuffer = 0x8F36, kCopyReadBinding = 0x8F36, kStreamDraw = 0x88E0,
                   kStreamCopy = 0x88E2, kStaticDraw = 0x88E4, kMapRead = 1, kUpdateBarrier = 0x200, kPixelBufferBarrier = 0x80;
constexpr int kStripTexels = 8 << 20;     // decoded at a time: 32 MiB of RGBA8
constexpr int kSmallTexels[] = {128 * 128, 32 * 32};  // ETC2 and ASTC: up to this the CPU decoder costs less than a dispatch

#define BIFROST_TEXTURE_HOST_FNS(X) \
    X(void*, eglGetCurrentContext, ()) \
    X(const unsigned char*, glGetString, (unsigned)) \
    X(void, glGetIntegerv, (unsigned, int*)) \
    X(void, glGetIntegeri_v, (unsigned, unsigned, int*)) \
    X(void, glGetInteger64i_v, (unsigned, unsigned, int64_t*)) \
    X(void, glGetTexLevelParameteriv, (unsigned, int, unsigned, int*)) \
    X(void, glTexStorage2D, (unsigned, int, unsigned, int, int)) \
    X(void, glTexStorage3D, (unsigned, int, unsigned, int, int, int)) \
    X(void, glTexImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void*)) \
    X(void, glTexImage3D, (unsigned, int, int, int, int, int, int, unsigned, unsigned, const void*)) \
    X(void, glTexSubImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void*)) \
    X(void, glTexSubImage3D, (unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void*)) \
    X(void, glPixelStorei, (unsigned, int)) \
    X(void, glGenBuffers, (int, uint32_t*)) \
    X(void, glDeleteBuffers, (int, const uint32_t*)) \
    X(void, glBindBuffer, (unsigned, uint32_t)) \
    X(void, glBindBufferBase, (unsigned, unsigned, uint32_t)) \
    X(void, glBindBufferRange, (unsigned, unsigned, uint32_t, intptr_t, intptr_t)) \
    X(void, glBufferData, (unsigned, intptr_t, const void*, unsigned)) \
    X(void, glCopyBufferSubData, (unsigned, unsigned, intptr_t, intptr_t, intptr_t)) \
    X(void*, glMapBufferRange, (unsigned, intptr_t, intptr_t, unsigned)) \
    X(unsigned char, glUnmapBuffer, (unsigned)) \
    X(uint32_t, glCreateShader, (unsigned)) \
    X(void, glShaderSource, (uint32_t, int, const char* const*, const int*)) \
    X(void, glCompileShader, (uint32_t)) \
    X(void, glDeleteShader, (uint32_t)) \
    X(uint32_t, glCreateProgram, ()) \
    X(void, glAttachShader, (uint32_t, uint32_t)) \
    X(void, glLinkProgram, (uint32_t)) \
    X(void, glDeleteProgram, (uint32_t)) \
    X(void, glGetProgramiv, (uint32_t, unsigned, int*)) \
    X(void, glUseProgram, (uint32_t)) \
    X(void, glUniform4i, (int, int, int, int, int)) \
    X(void, glDispatchCompute, (unsigned, unsigned, unsigned)) \
    X(void, glMemoryBarrier, (unsigned))
struct HostFns {
#define X(ret, name, args) ret (*name) args = nullptr;
    BIFROST_TEXTURE_HOST_FNS(X)
#undef X
    bool usable = false;
};
const HostFns& host() {
    static const HostFns fns = [] {
        HostFns f;
        using Proc = void* (*)(const char*);
        const auto proc = reinterpret_cast<Proc>(dlsym(RTLD_DEFAULT, "eglGetProcAddress"));
        f.usable = true;
        const auto find = [&](const char* name) {
            void* fn = dlsym(RTLD_DEFAULT, name);
            if (!fn && proc) fn = proc(name);
            f.usable = f.usable && fn;
            return fn;
        };
#define X(ret, name, args) f.name = reinterpret_cast<decltype(f.name)>(find(#name));
        BIFROST_TEXTURE_HOST_FNS(X)
#undef X
        return f;
    }();
    return fns;
}
int get(unsigned name) {
    int value = 0;
    host().glGetIntegerv(name, &value);
    return value;
}

enum Codec { kEtc, kAstc };
struct Format {
    Codec codec;
    EtcFormat etc;
    unsigned storage;
    int block_w = 4, block_h = 4;
    bool srgb() const { return storage == kSrgb8Alpha8; }
    size_t bytes(int width, int height) const {
        return codec == kAstc ? texcodec::astc_image_bytes(block_w, block_h, width, height)
                              : texcodec::etc_image_bytes(etc, width, height);
    }
    void decode(const uint8_t* blocks, int width, int height, uint32_t* rgba) const {
        if (codec == kAstc) texcodec::astc_decode_image(blocks, block_w, block_h, srgb(), width, height, rgba);
        else texcodec::etc_decode_image(blocks, width, height, etc, rgba);
    }
};
std::optional<Format> replaced_format(uint64_t value) {
    const auto format = static_cast<uint32_t>(value);
    // COMPRESSED_RGBA_ASTC_4x4_KHR to 12x12 from 0x93B0, COMPRESSED_SRGB8_ALPHA8_ASTC_* from 0x93D0.
    static constexpr int kFootprints[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                               {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    const bool srgb = format >= 0x93D0;
    if (const uint32_t index = format - (srgb ? 0x93D0 : 0x93B0); index < 14)
        return Format{kAstc, {}, srgb ? kSrgb8Alpha8 : kRgba8, kFootprints[index][0], kFootprints[index][1]};
    switch (format) {
    case 0x8D64:                                                         // ETC1_RGB8_OES
    case 0x9274: return Format{kEtc, EtcFormat::Rgb, kRgba8};            // COMPRESSED_RGB8_ETC2
    case 0x9275: return Format{kEtc, EtcFormat::Rgb, kSrgb8Alpha8};      // COMPRESSED_SRGB8_ETC2
    case 0x9276: return Format{kEtc, EtcFormat::RgbA1, kRgba8};          // COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2
    case 0x9277: return Format{kEtc, EtcFormat::RgbA1, kSrgb8Alpha8};
    case 0x9278: return Format{kEtc, EtcFormat::RgbaEac, kRgba8};        // COMPRESSED_RGBA8_ETC2_EAC
    case 0x9279: return Format{kEtc, EtcFormat::RgbaEac, kSrgb8Alpha8};
    default: return std::nullopt;
    }
}
bool is_amd(const char* name) { return !std::strncmp(name, "AMD ", 4) || !std::strncmp(name, "ATI ", 4); }
// The AMD GPUs whose texture units read ETC2 (Mesa's radeonsi: Stoney, Vega 10, Raven and Raven 2).
bool amd_with_etc2(const char* name) {
    return std::strstr(name, "stoney") || std::strstr(name, "vega10") || std::strstr(name, "raven");
}

// Tightly packed rows from client memory or our own buffer, and the guest's unpack state back afterwards.
struct UnpackState {
    static constexpr unsigned kNames[6] = {kUnpackAlignment, kUnpackRowLength, kUnpackSkipRows,
                                           kUnpackSkipPixels, kUnpackSkipImages, kUnpackImageHeight};
    int saved[6], buffer = get(kUnpackBufferBinding);
    UnpackState() {
        for (int i = 0; i < 6; i++) {
            saved[i] = get(kNames[i]);
            if (saved[i] != wanted(i)) host().glPixelStorei(kNames[i], wanted(i));
        }
    }
    ~UnpackState() {
        for (int i = 0; i < 6; i++)
            if (saved[i] != wanted(i)) host().glPixelStorei(kNames[i], saved[i]);
        host().glBindBuffer(kUnpackBuffer, static_cast<uint32_t>(buffer));
    }
    static int wanted(int i) { return i == 0 ? 4 : 0; }
};
// The program and storage-buffer bindings a dispatch replaces.
struct ComputeState {
    int program = get(kCurrentProgram), generic = get(kStorageBinding), copy_read = get(kCopyReadBinding);
    int buffer[3];
    int64_t start[3], size[3];
    ComputeState() {
        for (unsigned i = 0; i < 3; i++) {
            host().glGetIntegeri_v(kStorageBinding, i, &buffer[i]);
            host().glGetInteger64i_v(kStorageStart, i, &start[i]);
            host().glGetInteger64i_v(kStorageSize, i, &size[i]);
        }
    }
    ~ComputeState() {
        host().glUseProgram(static_cast<uint32_t>(program));
        for (unsigned i = 0; i < 3; i++) {
            const auto name = static_cast<uint32_t>(buffer[i]);
            if (name && size[i]) host().glBindBufferRange(kStorageBuffer, i, name, start[i], size[i]);
            else host().glBindBufferBase(kStorageBuffer, i, name);
        }
        host().glBindBuffer(kStorageBuffer, static_cast<uint32_t>(generic));
        host().glBindBuffer(kCopyReadBuffer, static_cast<uint32_t>(copy_read));
    }
};
// Whether the guest's program survives being replaced: one it has already deleted dies when it stops being current,
// and none may change while transform feedback runs.
bool may_dispatch() {
    if (get(kFeedbackActive)) return false;
    int deleted = 0;
    if (const int program = get(kCurrentProgram))
        host().glGetProgramiv(static_cast<uint32_t>(program), kDeleteStatus, &deleted);
    return !deleted;
}

uint32_t build_program(Codec codec) {
    const HostFns& f = host();
    const std::string source = codec == kAstc ? texcodec::astc_compute_source() : texcodec::etc_compute_source();
    const char* text = source.c_str();
    const uint32_t shader = f.glCreateShader(kComputeShader), program = f.glCreateProgram();
    f.glShaderSource(shader, 1, &text, nullptr);
    f.glCompileShader(shader);
    f.glAttachShader(program, shader);
    f.glLinkProgram(program);
    f.glDeleteShader(shader);
    int linked = 0;
    f.glGetProgramiv(program, kLinkStatus, &linked);
    if (linked) return program;
    f.glDeleteProgram(program);
    return 0;
}
// A storage buffer with the ASTC shader's tables.
uint32_t build_astc_tables() {
    const HostFns& f = host();
    std::vector<uint32_t> words(texcodec::ASTC_COLOR_TABLE + texcodec::ASTC_WEIGHT_TABLE);
    texcodec::astc_unquantization_tables(words.data(), words.data() + texcodec::ASTC_COLOR_TABLE);
    const int bound = get(kStorageBinding);
    uint32_t buffer = 0;
    f.glGenBuffers(1, &buffer);
    f.glBindBuffer(kStorageBuffer, buffer);
    f.glBufferData(kStorageBuffer, static_cast<intptr_t>(words.size() * 4), words.data(), kStaticDraw);
    f.glBindBuffer(kStorageBuffer, static_cast<uint32_t>(bound));
    return buffer;
}
}  // namespace

// `layers` images of width x height at (x, y, z) of a level that already has RGBA8 storage. `blocks` is host memory, or
// an offset into the guest's unpack buffer when `from_buffer`.
struct CompressedTextures::Upload {
    unsigned target;
    int level, x, y, z, width, height, layers;
    Format format;
    uint64_t blocks;
    bool layered, from_buffer;
};

bool CompressedTextures::enabled() const { return sys_dbg().amd_etc2 < 0 ? automatic_ : sys_dbg().amd_etc2 != 0; }

const char* CompressedTextures::renderer(const char* name, const char* version) const {
    if (!enabled() || !name || !version || std::strncmp(version, "OpenGL ES 3.", 12) || !is_amd(name) || !name[4])
        return name;
    return name + 4;
}

CompressedTextures::Decoder CompressedTextures::decoder(int codec) {
    const HostFns& f = host();
    if (!f.usable) return {};
    const auto current = reinterpret_cast<uint64_t>(f.eglGetCurrentContext());
    if (!current) return {};
    std::lock_guard<std::mutex> lock(mu_);
    Decoder& d = contexts_[current][static_cast<size_t>(codec)];
    if (d.known) return d;
    d.known = true;
    const auto* name = reinterpret_cast<const char*>(f.glGetString(kRenderer));
    const auto* version = reinterpret_cast<const char*>(f.glGetString(kVersion));
    if (!version || std::strncmp(version, "OpenGL ES ", 10)) return d;
    const bool wanted = sys_dbg().amd_etc2 > 0 || (name && is_amd(name) && (codec == kAstc || !amd_with_etc2(name)));
    d.replaces = wanted && (get(kMajorVersion) > 3 || (get(kMajorVersion) == 3 && get(kMinorVersion) >= 1));
    if (d.replaces) {
        d.program = build_program(static_cast<Codec>(codec));
        if (d.program && codec == kAstc) d.tables = build_astc_tables();
        static std::once_flag once[2];
        std::call_once(once[codec], [&] {
            fprintf(stderr, "[gles-textures] %s textures are decoded to RGBA8 %s\n", codec == kAstc ? "ASTC" : "ETC2",
                    d.program ? "by a compute shader" : "on the CPU: the driver refused the compute shader");
        });
    }
    return d;
}

void CompressedTextures::decode_on_cpu(uint64_t context) {
    std::lock_guard<std::mutex> lock(mu_);
    contexts_[context][kEtc] = {.known = true, .replaces = true};
}

void CompressedTextures::forget_context(uint64_t context) {
    std::lock_guard<std::mutex> lock(mu_);
    contexts_.erase(context);
}

void CompressedTextures::forget_all_contexts() {
    std::lock_guard<std::mutex> lock(mu_);
    contexts_.clear();
}

void CompressedTextures::upload(const Decoder& decoder, const Upload& image) {
    const HostFns& f = host();
    const UnpackState unpack;
    const auto store = [&](int layer, int row, int rows, const void* texels) {
        if (image.layered)
            f.glTexSubImage3D(image.target, image.level, image.x, image.y + row, image.z + layer, image.width, rows, 1,
                              kRgba, kUnsignedByte, texels);
        else
            f.glTexSubImage2D(image.target, image.level, image.x, image.y + row, image.width, rows, kRgba, kUnsignedByte,
                              texels);
    };
    const Format& format = image.format;
    const size_t layer_bytes = format.bytes(image.width, image.height);
    const int strip = std::max(1, kStripTexels / image.width / format.block_h) * format.block_h;
    const bool large = static_cast<int64_t>(image.width) * image.height > kSmallTexels[format.codec];
    if (decoder.program && (large || image.from_buffer) && may_dispatch()) {
        const ComputeState compute;
        f.glUseProgram(decoder.program);
        const unsigned output = format.codec == kAstc ? 2 : 1;
        if (format.codec == kAstc) f.glBindBufferBase(kStorageBuffer, 1, decoder.tables);
        const int row_words = static_cast<int>(format.bytes(image.width, format.block_h) / 4);
        for (int layer = 0; layer < image.layers; layer++)
            for (int row = 0; row < image.height; row += strip) {
                const int rows = std::min(strip, image.height - row);
                const uint64_t from = image.blocks + layer * layer_bytes + format.bytes(image.width, row);
                const auto bytes = static_cast<intptr_t>(format.bytes(image.width, rows));
                uint32_t buffers[2];
                f.glGenBuffers(2, buffers);
                f.glBindBufferBase(kStorageBuffer, 0, buffers[0]);
                f.glBufferData(kStorageBuffer, bytes, image.from_buffer ? nullptr : reinterpret_cast<const void*>(from),
                               kStreamDraw);
                if (image.from_buffer) {
                    f.glMemoryBarrier(kUpdateBarrier);
                    f.glBindBuffer(kCopyReadBuffer, static_cast<uint32_t>(unpack.buffer));
                    f.glCopyBufferSubData(kCopyReadBuffer, kStorageBuffer, static_cast<intptr_t>(from), 0, bytes);
                }
                f.glBindBufferBase(kStorageBuffer, output, buffers[1]);
                f.glBufferData(kStorageBuffer, static_cast<intptr_t>(image.width) * rows * 4, nullptr, kStreamCopy);
                if (format.codec == kAstc) {
                    f.glUniform4i(0, image.width, rows, format.block_w, format.block_h);
                    f.glUniform4i(1, format.srgb(), 0, row_words, 0);
                } else {
                    f.glUniform4i(0, image.width, rows, static_cast<int>(format.etc), 0);
                    f.glUniform4i(1, 0, row_words, 0, 0);
                }
                f.glDispatchCompute(static_cast<unsigned>(image.width + 7) / 8, static_cast<unsigned>(rows + 7) / 8, 1);
                f.glMemoryBarrier(kPixelBufferBarrier);
                f.glBindBuffer(kUnpackBuffer, buffers[1]);
                store(layer, row, rows, nullptr);
                f.glDeleteBuffers(2, buffers);  // the driver keeps them until the GPU is done
            }
        return;
    }
    const auto* blocks = reinterpret_cast<const uint8_t*>(image.blocks);
    if (image.from_buffer) {
        // A range or mapping error here is the one the guest's own call would have raised.
        blocks = static_cast<const uint8_t*>(f.glMapBufferRange(kUnpackBuffer, static_cast<intptr_t>(image.blocks),
                                                                static_cast<intptr_t>(layer_bytes * image.layers), kMapRead));
        if (!blocks) return;
    }
    std::vector<uint32_t> texels(static_cast<size_t>(image.width) * image.height * image.layers);
    const size_t layer_texels = static_cast<size_t>(image.width) * image.height;
    for (int layer = 0; layer < image.layers; layer++)
        format.decode(blocks + layer * layer_bytes, image.width, image.height, texels.data() + layer * layer_texels);
    if (image.from_buffer) f.glUnmapBuffer(kUnpackBuffer);
    f.glBindBuffer(kUnpackBuffer, 0);
    for (int layer = 0; layer < image.layers; layer++)
        store(layer, 0, image.height, texels.data() + layer * layer_texels);
}

std::optional<int64_t> CompressedTextures::dispatch(CPU& cpu, const SymbolEntry& entry, Memory& mem) {
    const bool storage3 = entry.sym == Sym::glTexStorage3D || entry.sym == Sym::glTexStorage3DEXT;
    const bool storage = storage3 || entry.sym == Sym::glTexStorage2D || entry.sym == Sym::glTexStorage2DEXT;
    const bool whole3 = entry.sym == Sym::glCompressedTexImage3D, sub3 = entry.sym == Sym::glCompressedTexSubImage3D;
    const bool whole = whole3 || entry.sym == Sym::glCompressedTexImage2D;
    const bool sub = sub3 || entry.sym == Sym::glCompressedTexSubImage2D;
    if (!storage && !whole && !sub) return std::nullopt;
    // Either library's entry: eglGetProcAddress gives an OpenGL ES program the desktop one of the same name. The context decides.
    if (!enabled()) return std::nullopt;
    const auto arg = [&](int i) -> uint64_t {
        return i < 8 ? cpu.regs[i] : mem.load<uint64_t>(cpu.sp + static_cast<uint64_t>(i - 8) * 8);
    };
    const auto number = [&](int i) { return static_cast<int>(static_cast<uint32_t>(arg(i))); };
    const auto format = replaced_format(arg(sub3 ? 8 : sub ? 6 : 2));
    if (!format) return std::nullopt;
    const HostFns& f = host();
    const Decoder current = decoder(format->codec);
    if (!current.replaces) return std::nullopt;
    const auto target = static_cast<unsigned>(arg(0));
    const bool layered = target == kTexture2DArray || target == kCubeMapArray;
    const auto done = [&]() -> std::optional<int64_t> { cpu.regs[0] = 0; return 0; };

    if (storage) {
        if (static_cast<uint32_t>(arg(2)) == 0x8D64) return std::nullopt;  // ETC1 has no immutable storage
        if (storage3 ? !layered : target != kTexture2D && target != kCubeMap) return std::nullopt;
        if (storage3) f.glTexStorage3D(target, number(1), format->storage, number(3), number(4), number(5));
        else f.glTexStorage2D(target, number(1), format->storage, number(3), number(4));
        return done();
    }
    // The driver gets every call it would reject, so the guest sees the driver's own error.
    const bool image2 = target == kTexture2D || (target >= kCubeFaceFirst && target <= kCubeFaceLast);
    const bool three = whole3 || sub3;
    if (three ? !layered : !image2) return std::nullopt;
    Upload image{};
    image.target = target;
    image.level = number(1);
    image.layered = three;
    image.format = *format;
    image.x = sub ? number(2) : 0;
    image.y = sub ? number(3) : 0;
    image.z = sub3 ? number(4) : 0;
    const int size_at = sub3 ? 5 : sub ? 4 : 3;
    image.width = number(size_at);
    image.height = number(size_at + 1);
    image.layers = three ? number(size_at + 2) : 1;
    const int bytes_at = sub3 ? 9 : sub ? 7 : whole3 ? 7 : 6;
    const uint64_t bytes = static_cast<uint32_t>(arg(bytes_at)), data = arg(bytes_at + 1);
    constexpr int kLimit = 1 << 15;  // beyond any texture size a driver offers
    if (image.level < 0 || image.width <= 0 || image.height <= 0 || image.layers <= 0 || image.width > kLimit ||
        image.height > kLimit || image.layers > kLimit)
        return std::nullopt;
    if (bytes != format->bytes(image.width, image.height) * static_cast<uint64_t>(image.layers))
        return std::nullopt;
    if (sub) {
        int width = 0, height = 0, stored = 0;
        f.glGetTexLevelParameteriv(target, image.level, kLevelFormat, &stored);
        if (static_cast<unsigned>(stored) != format->storage) return std::nullopt;
        f.glGetTexLevelParameteriv(target, image.level, kLevelWidth, &width);
        f.glGetTexLevelParameteriv(target, image.level, kLevelHeight, &height);
        const auto aligned = [](int at, int count, int extent, int block) {
            return at >= 0 && at % block == 0 && at + count <= extent && (count % block == 0 || at + count == extent);
        };
        if (!aligned(image.x, image.width, width, format->block_w) || !aligned(image.y, image.height, height, format->block_h))
            return std::nullopt;
    } else if (number(size_at + (three ? 3 : 2)) != 0) {
        return std::nullopt;  // border
    }
    const int bound = get(kUnpackBufferBinding);
    std::vector<uint8_t> copy;
    if (bound) {
        image.from_buffer = true;
        image.blocks = data;
    } else if (data) {
        if (const uint8_t* direct = mem.guest_to_host_ptr(data)) {
            image.blocks = reinterpret_cast<uint64_t>(direct);
        } else {
            copy.resize(bytes);
            try {
                mem.read(data, copy.data(), copy.size());
            } catch (const EmuError&) {
                return std::nullopt;
            }
            image.blocks = reinterpret_cast<uint64_t>(copy.data());
        }
    }
    if (whole) {
        if (bound) f.glBindBuffer(kUnpackBuffer, 0);
        const int internal = static_cast<int>(format->storage);
        if (three)
            f.glTexImage3D(target, image.level, internal, image.width, image.height, image.layers, 0, kRgba, kUnsignedByte,
                           nullptr);
        else
            f.glTexImage2D(target, image.level, internal, image.width, image.height, 0, kRgba, kUnsignedByte, nullptr);
        if (bound) f.glBindBuffer(kUnpackBuffer, static_cast<uint32_t>(bound));
    }
    if (image.blocks || image.from_buffer) upload(current, image);
    return done();
}
}  // namespace arm64emu

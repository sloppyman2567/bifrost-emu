// EtcTextures.hpp — ETC1/ETC2 textures for OpenGL ES guests on a host GPU that cannot sample them.
//
// Mesa accepts ETC2 on such a GPU but decodes each upload on the calling thread (about 50 ms for a 2048x2048 RGBA
// texture), so a game that streams textures drops frames. This keeps those textures as RGBA8, which is also what the
// driver stores, and decodes uploads with a compute shader in the guest's own context, or on the CPU for small ones and
// where a dispatch could disturb the guest's state (TextureCodec/EtcDecode.hpp).
//
// A replaced texture needs no record: its level's internal format is RGBA8, which an ETC2 upload could not target
// otherwise. Not covered: single- and two-channel EAC (the driver's), compressed 3D targets, copies between an ETC2
// texture and an uncompressed one of the same block size, and level queries, which answer RGBA8.
#pragma once
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
namespace arm64emu {
class CPU;
class Memory;
struct SymbolEntry;

class EtcTextures {
public:
    // `automatic` applies when BIFROST_ANDROID_AMD_ETC2 is unset: Android apps on an AMD GPU without ETC2.
    void set_automatic(bool on) { automatic_ = on; }
    // glTexStorage*, glCompressedTexImage* and glCompressedTexSubImage*; nothing when the driver should have the call.
    std::optional<int64_t> dispatch(CPU& cpu, const SymbolEntry& entry, Memory& mem);
    // GL_RENDERER for the guest. Unity's OpenGL ES player refuses ETC2 when the name contains AMD or ATI and decodes it
    // on the (emulated) CPU, so the vendor prefix is left out. The model stays.
    const char* renderer(const char* name, const char* version) const;
    // A desktop context for an ES 1 app: no desktop driver takes ETC1, whatever the GPU.
    void decode_on_cpu(uint64_t context);
    void forget_context(uint64_t context);
    // eglTerminate destroys contexts without naming them, and a later one can get the same handle.
    void forget_all_contexts();

private:
    struct Context {
        bool replaces = false;
        uint32_t program = 0;  // 0: no compute, decode on the CPU
    };
    struct Upload;
    bool enabled() const;
    Context context();
    void upload(const Context& context, const Upload& image);

    bool automatic_ = false;
    std::mutex mu_;
    std::unordered_map<uint64_t, Context> contexts_;
};
}  // namespace arm64emu

// VulkanTextures.hpp — ASTC LDR and ETC2 textures for Vulkan guests on a host GPU without them.
//
// Android engines upload ASTC and ETC2 when the device reports textureCompressionASTC_LDR and textureCompressionETC2, which
// Android's Vulkan profiles require; desktop AMD and NVIDIA drivers report neither. This layer tells the guest they work and
// keeps the image in a format the host has: ASTC as BC7, and ETC2 and EAC uncompressed (RGBA8 or RG16, so nothing is lost).
// Image and view creation use that format, a buffer-to-image copy is redirected to a scratch buffer, and the guest's
// blocks are converted into it when the command buffer is submitted, when the guest's staging memory is final: by compute
// shaders in a command buffer submitted to the same queue just before the guest's (ASTC to BC7 mode 6), or on the CPU
// (TextureCodec) when the GPU path is off or unavailable. Everything else about the image is the host driver's. RADV
// decodes ETC2 itself when Mesa's vk_require_etc2 is set (Main.cpp); then only ASTC is this layer's.
//
// Not covered: reading an ASTC image back, copying or blitting one, ASTC as a render target, 3D and HDR ASTC, copying an ETC2
// image to a buffer or to or from an image of another format (dropped), and host image copies
// (none is offered or used by engines for streamed textures).
#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace arm64emu {

struct DisplayThunkImpl;

class VulkanTextures {
public:
    // Which commands the dispatcher hands to before()/after(); assigned once per symbol at registration.
    enum Hook : uint8_t {
        kNone = 0, kCreateDevice, kDestroyDevice, kFeatures, kFormatProperties, kFormatProperties2,
        kImageFormatProperties, kImageFormatProperties2, kCreateImage, kDestroyImage, kCreateImageView,
        kBindBufferMemory, kBindBufferMemory2, kDestroyBuffer, kCopyBufferToImage, kCopyBufferToImage2,
        kQueueSubmit, kQueueSubmit2, kAllocateCommandBuffers, kFreeCommandBuffers, kResetCommandBuffer,
        kResetCommandPool, kDestroyCommandPool, kExecuteCommands, kGetDeviceQueue, kGetDeviceQueue2,
        kDeviceImageRequirements, kCopyImage, kCopyImage2, kCopyImageToBuffer, kCopyImageToBuffer2,
    };
    static uint8_t hook_for(const std::string& name);
    // Whether before() changes the arguments' structs, which must then be copies of the guest's.
    static constexpr bool rewrites(uint8_t hook) {
        return hook == kCreateDevice || hook == kImageFormatProperties2 || hook == kCreateImage || hook == kCreateImageView ||
               hook == kCopyBufferToImage || hook == kCopyBufferToImage2 || hook == kDeviceImageRequirements;
    }

    // Which formats a physical device gets from this layer.
    struct Emulated {
        bool astc = false, etc2 = false;
        explicit operator bool() const { return astc || etc2; }
    };
    // The image a vkCreateImage call is making in a replaced format, carried from before() to after().
    struct ImageInfo {
        bool valid = false;
        bool srgb = false;
        int8_t etc = -1;  // texcodec::EtcFormat, or -1 for ASTC
        uint64_t device = 0;
        uint8_t block_w = 0, block_h = 0;
        uint32_t width = 0, height = 0, mips = 1, layers = 1;
    };
    // Per-call state the dispatcher owns for one thunk call. Made on every call, so it stays small.
    struct Call {
        ImageInfo image;
        bool etc2_query = false;   // the format or image format asked about is an ETC2 one
        uint64_t result = 0;       // returned to the guest when before() asks to skip the host call
    };

    explicit VulkanTextures(DisplayThunkImpl& impl);
    ~VulkanTextures();

    // Runs before the host call, on host-memory arguments. False: do not call the host; reply with
    // call.result.
    bool before(uint8_t hook, uint64_t* args, Call& call);
    // Runs after the host call.
    void after(uint8_t hook, const uint64_t* args, uint64_t ret, Call& call);

    // A chain node the host just filled for vkGetPhysicalDeviceFeatures2: sets the emulated formats' bits.
    void patch_features2(uint64_t physical, uint8_t* node);
    // vkBeginCommandBuffer resets the buffer: its pending uploads are over.
    void begin_command_buffer(uint64_t cmd);
    // The family of a queue the guest fetched; false for any other handle.
    bool queue_family(uint64_t queue, uint32_t& family) const;

private:
    struct State;
    std::unique_ptr<State> s_;
};

}  // namespace arm64emu

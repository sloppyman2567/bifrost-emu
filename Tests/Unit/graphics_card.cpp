// The choice of a graphics card on a PC with two (GraphicsCard.hpp). Built twice: as the test, and with
// BIFROST_SECOND_CARD as a Vulkan driver that is the host's own and calls its card an integrated one, so that a PC with one
// dedicated card looks like it has both (test_graphics_card.sh).
#ifdef BIFROST_SECOND_CARD
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include "vulkan/vulkan_core.h"
using GetProc = PFN_vkVoidFunction (*)(VkInstance, const char *);
static GetProc driver(const char *name) {
  static void *library = dlopen(getenv("BIFROST_TEST_VULKAN_DRIVER"), RTLD_NOW | RTLD_LOCAL);
  return library ? reinterpret_cast<GetProc>(dlsym(library, name)) : nullptr;
}
static PFN_vkGetPhysicalDeviceProperties plain;
static PFN_vkGetPhysicalDeviceProperties2 chained;
static void change(VkPhysicalDeviceProperties &properties) {
  properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
  strcpy(properties.deviceName, "Second card");
}
static void VKAPI_CALL get(VkPhysicalDevice device, VkPhysicalDeviceProperties *out) { plain(device, out); change(*out); }
static void VKAPI_CALL get2(VkPhysicalDevice device, VkPhysicalDeviceProperties2 *out) { chained(device, out); change(out->properties); }
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) {
  const GetProc host = driver("vk_icdGetInstanceProcAddr");
  const PFN_vkVoidFunction found = host ? host(instance, name) : nullptr;
  if (found && !strcmp(name, "vkGetPhysicalDeviceProperties")) {
    plain = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(found);
    return reinterpret_cast<PFN_vkVoidFunction>(get);
  }
  if (found && !strncmp(name, "vkGetPhysicalDeviceProperties2", 30)) {
    chained = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(found);
    return reinterpret_cast<PFN_vkVoidFunction>(get2);
  }
  return found;
}
extern "C" PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name) {
  const GetProc host = driver("vk_icdGetPhysicalDeviceProcAddr");
  return !strncmp(name, "vkGetPhysicalDeviceProperties", 29) ? vk_icdGetInstanceProcAddr(instance, name)
                                                              : host ? host(instance, name) : nullptr;
}
extern "C" VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version) {
  const auto host = reinterpret_cast<VkResult (*)(uint32_t *)>(driver("vk_icdNegotiateLoaderICDInterfaceVersion"));
  return host ? host(version) : VK_SUCCESS;
}
#else
#include "System/Graphics/Display/GraphicsCard.hpp"
#include <cstdio>
using namespace arm64emu::graphics_card;
static int failures;
static void check(bool passed, const char *what) {
  if (!passed) printf("FAIL: %s\n", what);
  failures += !passed;
}
using Environment = std::vector<std::pair<const char *, std::string>>;
static bool same(const Environment &got, const std::vector<std::pair<std::string, std::string>> &wanted) {
  return std::vector<std::pair<std::string, std::string>>(got.begin(), got.end()) == wanted;
}
int main(int argc, char **) {
  if (argc > 1) {  // what the host's drivers report
    for (const Card &card : host_cards())
      printf("%s|%s|%s\n", card.dedicated ? "dedicated" : card.integrated ? "integrated" : "other", card.pci.c_str(), card.name.c_str());
    return 0;
  }
  const Card intel{"Intel", "0000:00:02.0", false, true, false}, radeon{"Radeon", "0000:03:00.0", true, false, false},
      nvidia{"GeForce", "0000:01:00.0", true, false, true}, software{"llvmpipe", "", false, false, false};
  Choice choice = Choice::Integrated;
  check(parse("auto", choice) && choice == Choice::Automatic && parse("dedicated", choice) && choice == Choice::Dedicated &&
        parse("integrated", choice) && choice == Choice::Integrated && !parse("fast", choice), "the three names");
  check(pick({intel, radeon}, Choice::Dedicated) == 1 && pick({intel, radeon}, Choice::Integrated) == 0 &&
        pick({intel, radeon}, Choice::Automatic) == -1, "the card of the chosen kind");
  check(pick({software, intel}, Choice::Dedicated) == -1 && pick({}, Choice::Integrated) == -1, "none of that kind");
  check(same(opengl_environment({intel, radeon}, Choice::Dedicated), {{"DRI_PRIME", "pci-0000_03_00_0"}}), "Mesa, dedicated");
  check(same(opengl_environment({intel, radeon}, Choice::Integrated), {{"DRI_PRIME", "pci-0000_00_02_0"}}), "Mesa, integrated");
  check(same(opengl_environment({intel, nvidia}, Choice::Dedicated),
             {{"__NV_PRIME_RENDER_OFFLOAD", "1"}, {"__GLX_VENDOR_LIBRARY_NAME", "nvidia"}}), "NVIDIA, dedicated");
  check(same(opengl_environment({nvidia, intel}, Choice::Integrated),
             {{"DRI_PRIME", "pci-0000_00_02_0"}, {"__GLX_VENDOR_LIBRARY_NAME", "mesa"}}), "beside NVIDIA, integrated");
  check(opengl_environment({intel}, Choice::Dedicated).empty() && opengl_environment({intel, radeon}, Choice::Automatic).empty(),
        "nothing to set");
  if (!failures) puts("graphics card choice: PASS");
  return failures != 0;
}
#endif

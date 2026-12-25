#include "System/Graphics/Display/GraphicsCard.hpp"
#include "System/Core/DebugFlags.hpp"
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include "../../../../ThirdParty/VulkanHeaders/include/vulkan/vulkan_core.h"

namespace arm64emu::graphics_card {
bool parse(const std::string &text, Choice &choice) {
  if (text == "auto") choice = Choice::Automatic;
  else if (text == "dedicated") choice = Choice::Dedicated;
  else if (text == "integrated") choice = Choice::Integrated;
  else return false;
  return true;
}

Choice chosen() {
  static const Choice choice = [] {
    Choice value = Choice::Automatic;
    parse(sys_dbg().graphics_card, value);
    return value;
  }();
  return choice;
}

int pick(const std::vector<Card> &cards, Choice choice) {
  if (choice == Choice::Automatic) return -1;
  const auto found = std::find_if(cards.begin(), cards.end(), [&](const Card &card) {
    return choice == Choice::Dedicated ? card.dedicated : card.integrated;
  });
  return found == cards.end() ? -1 : int(found - cards.begin());
}

std::vector<std::pair<const char *, std::string>> opengl_environment(const std::vector<Card> &cards, Choice choice) {
  const int index = pick(cards, choice);
  if (index < 0) return {};
  // NVIDIA's README, "PRIME Render Offload".
  if (cards[index].nvidia_driver) return {{"__NV_PRIME_RENDER_OFFLOAD", "1"}, {"__GLX_VENDOR_LIBRARY_NAME", "nvidia"}};
  std::vector<std::pair<const char *, std::string>> result;
  // Mesa's id of a PCI card: pci-0000_09_00_0. The card the desktop already uses is a valid answer too.
  if (!cards[index].pci.empty()) {
    std::string tag = "pci-" + cards[index].pci;
    std::replace_if(tag.begin() + 4, tag.end(), [](char c) { return c == ':' || c == '.'; }, '_');
    result.emplace_back("DRI_PRIME", tag);
  }
  if (std::any_of(cards.begin(), cards.end(), [](const Card &card) { return card.nvidia_driver; }))
    result.emplace_back("__GLX_VENDOR_LIBRARY_NAME", "mesa");
  return result;
}

std::vector<Card> host_cards() {
  void *vk = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
  if (!vk) return {};
  auto create = reinterpret_cast<PFN_vkCreateInstance>(dlsym(vk, "vkCreateInstance"));
  auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(dlsym(vk, "vkDestroyInstance"));
  auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(dlsym(vk, "vkEnumeratePhysicalDevices"));
  auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(dlsym(vk, "vkGetPhysicalDeviceProperties"));
  auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(dlsym(vk, "vkGetPhysicalDeviceProperties2"));
  auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(dlsym(vk, "vkEnumerateDeviceExtensionProperties"));
  std::vector<Card> cards;
  VkInstance instance{};
  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO; app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; info.pApplicationInfo = &app;
  if (create && destroy && enumerate && properties && create(&info, nullptr, &instance) == VK_SUCCESS) {
    uint32_t count = 0;
    std::vector<VkPhysicalDevice> devices;
    if (enumerate(instance, &count, nullptr) == VK_SUCCESS && count && count <= 64) {
      devices.resize(count);
      if (enumerate(instance, &count, devices.data()) != VK_SUCCESS) count = 0;
      devices.resize(count);
    }
    for (VkPhysicalDevice device : devices) {
      VkPhysicalDeviceProperties plain{};
      properties(device, &plain);
      Card &card = cards.emplace_back();
      card.name = plain.deviceName;
      card.dedicated = plain.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
      card.integrated = plain.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
      card.nvidia_driver = plain.vendorID == 0x10de && access("/proc/driver/nvidia/version", F_OK) == 0;
      uint32_t n = 0;
      if (!properties2 || !extensions || plain.apiVersion < VK_API_VERSION_1_1 ||
          extensions(device, nullptr, &n, nullptr) != VK_SUCCESS || n > 4096) continue;
      std::vector<VkExtensionProperties> names(n);
      if (extensions(device, nullptr, &n, names.data()) != VK_SUCCESS ||
          std::none_of(names.begin(), names.end(),
                       [](const auto &name) { return !strcmp(name.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME); })) continue;
      VkPhysicalDevicePCIBusInfoPropertiesEXT bus{};
      bus.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
      VkPhysicalDeviceProperties2 all{};
      all.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; all.pNext = &bus;
      properties2(device, &all);
      char text[32];
      snprintf(text, sizeof(text), "%04x:%02x:%02x.%x", bus.pciDomain, bus.pciBus, bus.pciDevice, bus.pciFunction);
      card.pci = text;
    }
    destroy(instance, nullptr);
  }
  dlclose(vk);
  return cards;
}

// PCI display controllers (class 03), whether or not a driver runs them.
static int display_controllers() {
  const std::string root = "/sys/bus/pci/devices/";
  int count = 0;
  if (DIR *folder = opendir(root.c_str())) {
    while (const dirent *entry = readdir(folder)) {
      std::string type;
      std::ifstream(root + entry->d_name + "/class") >> type;
      count += type.compare(0, 4, "0x03") == 0;
    }
    closedir(folder);
  }
  return count;
}

// host_cards() asked in a child process: the emulator must not start with a driver's threads and memory in it.
static std::vector<Card> cards_from_child() {
  int ends[2];
  if (pipe2(ends, O_CLOEXEC)) return {};
  const pid_t child = fork();
  if (child == 0) {
    signal(SIGALRM, SIG_DFL); alarm(5);  // a driver that hangs ends here
    std::string text;
    for (const Card &card : host_cards())
      text += (card.dedicated ? "d " : card.integrated ? "i " : "- ") + std::string(card.nvidia_driver ? "nvidia " : "- ") +
              (card.pci.empty() ? "-" : card.pci) + " " + card.name + "\n";
    for (size_t at = 0; at < text.size();) {
      const ssize_t n = write(ends[1], text.data() + at, text.size() - at);
      if (n <= 0) break;
      at += size_t(n);
    }
    _exit(0);
  }
  close(ends[1]);
  std::string text;
  char part[1024];
  for (ssize_t n; child > 0 && ((n = read(ends[0], part, sizeof(part))) > 0 || (n < 0 && errno == EINTR));)
    if (n > 0) text.append(part, size_t(n));
  close(ends[0]);
  while (child > 0 && waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
  std::vector<Card> cards;
  std::istringstream lines(text);
  for (std::string line, kind, driver; std::getline(lines, line);) {
    std::istringstream words(line);
    Card card;
    words >> kind >> driver >> card.pci >> std::ws;
    std::getline(words, card.name);
    card.dedicated = kind == "d"; card.integrated = kind == "i"; card.nvidia_driver = driver == "nvidia";
    if (card.pci == "-") card.pci.clear();
    cards.push_back(card);
  }
  return cards;
}

void steer_opengl(Choice choice) {
  if (choice == Choice::Automatic || display_controllers() < 2) return;
  const std::vector<Card> cards = cards_from_child();
  if (pick(cards, choice) < 0)
    fprintf(stderr, "bifrost-emu: no %s graphics card found, using the default one\n",
            choice == Choice::Dedicated ? "dedicated" : "integrated");
  for (const auto &[name, value] : opengl_environment(cards, choice)) setenv(name, value.c_str(), 0);
}
}  // namespace arm64emu::graphics_card

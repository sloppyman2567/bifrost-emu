#pragma once
#include <string>
#include <utility>
#include <vector>

namespace arm64emu::graphics_card {
// Which card of a PC with two draws the guest's picture (BIFROST_GRAPHICS_CARD, --graphics-card, app setting graphics_card).
// Vulkan guests are shown the chosen card alone (DisplayThunk/VulkanCall.cpp); for OpenGL the drivers' own switches are set.
enum class Choice { Automatic, Dedicated, Integrated };
struct Card {
  std::string name, pci;  // "AMD Radeon RX 7600 (RADV NAVI33)", "0000:09:00.0" (empty: not said)
  bool dedicated = false, integrated = false;
  bool nvidia_driver = false;  // NVIDIA's own driver, which has switches of its own
};
bool parse(const std::string &text, Choice &choice);  // "auto", "dedicated" or "integrated"; false for any other
Choice chosen();                                      // from sys_dbg()
// The first card of the chosen kind; -1 when the PC has none, or with Automatic.
int pick(const std::vector<Card> &cards, Choice choice);
// The variables that make OpenGL drivers draw on that card.
std::vector<std::pair<const char *, std::string>> opengl_environment(const std::vector<Card> &cards, Choice choice);
// The cards the host's Vulkan drivers report, in their order. Loads the drivers, and unloads them again.
std::vector<Card> host_cards();
// Set opengl_environment() for this process; a variable the user set stays. Call it before anything starts a thread or
// loads a graphics driver. Does nothing on a PC with one card.
void steer_opengl(Choice choice);
}  // namespace arm64emu::graphics_card

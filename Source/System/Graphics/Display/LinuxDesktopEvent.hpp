#pragma once

#include <string_view>

namespace arm64emu {

void prepare_linux_desktop_event(int executable_fd, std::string_view launch_path) noexcept;
void linux_desktop_window_opened(const char* video_backend);

} // namespace arm64emu

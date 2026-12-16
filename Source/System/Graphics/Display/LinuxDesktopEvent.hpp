#pragma once

#include <string_view>

namespace arm64emu {

void prepare_linux_desktop_event(std::string_view executable);
void linux_desktop_window_opened(const char* video_backend);

} // namespace arm64emu

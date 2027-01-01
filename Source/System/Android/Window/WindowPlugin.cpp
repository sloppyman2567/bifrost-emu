#include "System/Android/Window/WindowBackend.hpp"
#include "Bifrost/AndroidWindowPlugin.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <utility>

namespace frost {
namespace {
struct CloseModule {
  void operator()(void *module) const noexcept { if (module) dlclose(module); }
};
using Module = std::unique_ptr<void, CloseModule>;

int status(int32_t result) {
  return result > 0 || result < -4095 ? -EPROTO : result;
}

class PluginWindowBackend final : public AndroidWindowBackend {
public:
  // Copies only the bytes the plugin declared; absent optional callbacks stay null.
  PluginWindowBackend(Module module, const bifrost_android_window_plugin_v2 &api)
      : module_(std::move(module)), name_(api.name) {
    std::memcpy(&api_, &api, std::min<size_t>(api.struct_size, sizeof(api_)));
    if (!api_.show_popup || !api_.remove_popup) {
      api_.show_popup = nullptr;
      api_.remove_popup = nullptr;
    }
    if (!api_.set_text_input || !api_.poll_text) {
      api_.set_text_input = nullptr;
      api_.poll_text = nullptr;
    }
    if (!api_.poll_clipboard || !api_.set_clipboard) {
      api_.poll_clipboard = nullptr;
      api_.set_clipboard = nullptr;
    }
    if (!api_.clipboard_image_offered || !api_.read_clipboard_image || !api_.set_clipboard_image) {
      api_.clipboard_image_offered = nullptr;
      api_.read_clipboard_image = nullptr;
      api_.set_clipboard_image = nullptr;
    }
  }
  ~PluginWindowBackend() override {
    if (instance_) {
      if (created_) api_.close(instance_);
      api_.destroy(instance_);
    }
    // module_ is closed after the plugin's last callback returns.
  }
  int set_task_visible(bool visible, const std::string &) override {
    if (api_.struct_size < offsetof(bifrost_android_window_plugin_v2, set_task_visible)
                              + sizeof(api_.set_task_visible) || !api_.set_task_visible)
      return -ENOTSUP;
    return status(api_.set_task_visible(instance_, visible ? 1u : 0u));
  }
  int set_cursor(int cursor) override {
    if (cursor < 0 || cursor >= BIFROST_WINDOW_CURSOR_COUNT) return -EINVAL;
    if (api_.struct_size < offsetof(bifrost_android_window_plugin_v2, set_cursor)
                              + sizeof(api_.set_cursor) || !api_.set_cursor)
      return -ENOTSUP;
    return status(api_.set_cursor(instance_, cursor));
  }
  int set_awake(int reason) override {
    if (reason < 0 || reason >= BIFROST_WINDOW_AWAKE_COUNT) return -EINVAL;
    if (api_.struct_size < offsetof(bifrost_android_window_plugin_v2, set_awake)
                              + sizeof(api_.set_awake) || !api_.set_awake)
      return -ENOTSUP;
    return status(api_.set_awake(instance_, reason));
  }
  int poll_clipboard(std::string &text) override {
    if (!api_.poll_clipboard) return -ENOTSUP;
    const char *utf8 = nullptr;
    uint32_t length = 0;
    const int32_t result = api_.poll_clipboard(instance_, &utf8, &length);
    if (result != 1) return status(result);
    if (!utf8 || !length || length > BIFROST_WINDOW_CLIPBOARD_MAX || std::memchr(utf8, '\0', length)) return -EPROTO;
    text.assign(utf8, length);
    return 1;
  }
  int set_clipboard(const std::string &text) override {
    if (!api_.set_clipboard) return -ENOTSUP;
    if (text.size() > BIFROST_WINDOW_CLIPBOARD_MAX || text.find('\0') != std::string::npos) return -EINVAL;
    return status(api_.set_clipboard(instance_, text.c_str(), static_cast<uint32_t>(text.size())));
  }
  bool clipboard_image_offered() override {
    return api_.clipboard_image_offered && api_.clipboard_image_offered(instance_) == 1;
  }
  int read_clipboard_image(std::string &png) override {
    if (!api_.read_clipboard_image) return -ENOTSUP;
    const void *bytes = nullptr;
    uint32_t length = 0;
    const int32_t result = api_.read_clipboard_image(instance_, &bytes, &length);
    if (result) return status(result);
    if (!bytes || !length || length > BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX) return -EPROTO;
    png.assign(static_cast<const char *>(bytes), length);
    return 0;
  }
  int set_clipboard_image(std::string png) override {
    if (!api_.set_clipboard_image) return -ENOTSUP;
    if (png.empty() || png.size() > BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX) return -EINVAL;
    return status(api_.set_clipboard_image(instance_, png.data(), static_cast<uint32_t>(png.size())));
  }
  int create() {
    int result = status(api_.create(&instance_));
    created_ = result == 0 && instance_ != nullptr;
    return result;
  }
  bool has_instance() const { return instance_ != nullptr; }
  const char *name() const noexcept override { return name_.c_str(); }
  int open(const char *title, int32_t width, int32_t height) override {
    if (!title || width <= 0 || height <= 0) return -EINVAL;
    return status(api_.open(instance_, title, width, height));
  }
  void close() noexcept override { api_.close(instance_); }
  int resize(int32_t width, int32_t height, bool resize_host) override {
    if (width <= 0 || height <= 0) return -EINVAL;
    return status(api_.resize(instance_, width, height, resize_host ? 1u : 0u));
  }
  AndroidWindowBinding binding() override {
    bifrost_android_window_binding_v2 out{};
    if (status(api_.binding(instance_, &out)) || !out.window) return {};
    return {out.window, out.display};
  }

  int show_popup(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                 const uint32_t *argb) override {
    if (!api_.show_popup) return -ENOTSUP;
    if (w <= 0 || h <= 0 || !argb) return -EINVAL;
    return status(api_.show_popup(instance_, id, x, y, w, h, argb));
  }
  void remove_popup(uint32_t id) override {
    if (api_.remove_popup) api_.remove_popup(instance_, id);
  }

  int set_text_input(bool active, int32_t x, int32_t y, int32_t w, int32_t h) override {
    if (!api_.set_text_input) return -ENOTSUP;
    const int result = status(api_.set_text_input(instance_, active ? 1u : 0u, x, y, w, h));
    if (result == 0) text_input_ = active;
    return result;
  }
  int poll_text(AndroidWindowText &text) override {
    text = {};
    if (!api_.poll_text) return 0;
    int32_t result = api_.poll_text(instance_, &text);
    if (result != 1) { text = {}; return status(result); }
    // Bounded, terminated, and a kind the guest understands.
    if ((text.kind != BIFROST_WINDOW_TEXT_COMMIT && text.kind != BIFROST_WINDOW_TEXT_COMPOSING) ||
        text.length > BIFROST_WINDOW_TEXT_MAX || text.utf8[text.length] != '\0' ||
        std::strlen(text.utf8) != text.length) {
      text = {};
      return -EPROTO;
    }
    return 1;
  }

  int poll_gamepad(AndroidWindowGamepad &pad) override {
    pad = {};
    if (!api_.poll_gamepad) return 0;
    int32_t result = api_.poll_gamepad(instance_, &pad);
    if (result != 1) { pad = {}; return status(result); }
    bool bad = pad.device == 0 || pad.kind < BIFROST_GAMEPAD_ADDED || pad.kind > BIFROST_GAMEPAD_AXES;
    if (pad.kind == BIFROST_GAMEPAD_ADDED)
      bad |= std::memchr(pad.name, '\0', sizeof(pad.name)) == nullptr;
    if (pad.kind == BIFROST_GAMEPAD_BUTTON)
      bad |= pad.key_code <= 0 || (pad.action != 0 && pad.action != 1);
    if (pad.kind == BIFROST_GAMEPAD_AXES)
      for (float value : pad.axes) bad |= !std::isfinite(value) || value < -1.0f || value > 1.0f;
    if (bad) { pad = {}; return -EPROTO; }
    return 1;
  }

  int rumble_gamepad(uint32_t device, uint8_t strong, uint8_t weak, uint32_t duration_ms) override {
    if (!api_.rumble_gamepad) return -ENOTSUP;
    return status(api_.rumble_gamepad(instance_, device, strong, weak, duration_ms));
  }

  int poll(AndroidWindowEvent &event) override {
    event = {};
    int32_t result = api_.poll(instance_, &event);
    if (result == 1) {
      const bool bad_key = event.type == BIFROST_WINDOW_KEY &&
          (event.action < 0 || event.action > 1 || event.key_code <= 0 || event.repeat_count < 0);
      const bool bad_pointer = event.type == BIFROST_WINDOW_POINTER &&
          ((event.action != 0 && event.action != 1 && event.action != 2 && event.action != 7) ||
           event.pointer_id < 0 || !std::isfinite(event.x) || !std::isfinite(event.y) ||
           !std::isfinite(event.pressure) || event.pressure < 0);
      // TEXT is only legal after the host started text input on a plugin that
      // can hand over the payload.
      const bool bad_text = event.type == BIFROST_WINDOW_TEXT && (!text_input_ || !api_.poll_text);
      const bool bad_gamepad = event.type == BIFROST_WINDOW_GAMEPAD && !api_.poll_gamepad;
      const bool bad_visibility = event.type == BIFROST_WINDOW_VISIBILITY && (event.action < 0 || event.action > 1);
      const bool bad_theme = event.type == BIFROST_WINDOW_THEME && (event.action < 0 || event.action > 1);
      const bool bad_scroll = event.type == BIFROST_WINDOW_SCROLL && (!std::isfinite(event.x) || !std::isfinite(event.y) ||
          !std::isfinite(event.scroll_x) || !std::isfinite(event.scroll_y));
      if (event.type < BIFROST_WINDOW_CLOSE || event.type > BIFROST_WINDOW_SCROLL || bad_scroll ||
          event.time_ms < 0 || bad_key || bad_pointer || bad_text || bad_gamepad || bad_visibility || bad_theme ||
          (event.type == BIFROST_WINDOW_RESIZE && (event.width <= 0 || event.height <= 0))) {
        event = {};
        return -EPROTO;
      }
      return 1;
    }
    event = {};
    return status(result);
  }

private:
  Module module_;
  // Copy the validated v2 prefix: callbacks cannot change under the host.
  bifrost_android_window_plugin_v2 api_{};
  std::string name_;
  void *instance_ = nullptr;
  bool created_ = false;
  bool text_input_ = false;
};
} // namespace

std::unique_ptr<AndroidWindowBackend>
load_android_window_backend(const std::string &path, std::string &error) {
  error.clear();
  if (path.empty() || path.find('/') == std::string::npos) {
    error = "window plugin requires an explicit host path containing '/'";
    return nullptr;
  }
  Module module(dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL));
  if (!module) {
    const char *detail = dlerror();
    error = "cannot load window plugin: " + std::string(detail ? detail : path.c_str());
    return nullptr;
  }
  dlerror();
  auto entry = reinterpret_cast<bifrost_android_window_plugin_get_api_fn>(
      dlsym(module.get(), BIFROST_ANDROID_WINDOW_PLUGIN_ENTRY));
  const char *detail = dlerror();
  if (detail || !entry) {
    error = "window plugin has no " BIFROST_ANDROID_WINDOW_PLUGIN_ENTRY " entry point";
    return nullptr;
  }
  const auto *api = entry(BIFROST_ANDROID_WINDOW_ABI_V2);
  if (!api || api->abi_version != BIFROST_ANDROID_WINDOW_ABI_V2 ||
      api->struct_size < BIFROST_ANDROID_WINDOW_PLUGIN_V2_MIN_SIZE) {
    error = "window plugin has an incompatible ABI version or descriptor size";
    return nullptr;
  }
  if (!api->name || !api->name[0] || strnlen(api->name, 129) > 128 ||
      !api->create || !api->destroy || !api->open || !api->close ||
      !api->resize || !api->binding || !api->poll) {
    error = "window plugin descriptor has an invalid name or missing callback";
    return nullptr;
  }
  auto backend = std::make_unique<PluginWindowBackend>(std::move(module), *api);
  int result = backend->create();
  if (result || !backend->has_instance()) {
    error = "window plugin instance creation failed: " +
            std::string(result ? strerror(-result) : "NULL instance");
    return nullptr;
  }
  return backend;
}
} // namespace frost

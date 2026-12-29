// Optional shared-object packaging of the default SDL/EGL window backend.
// Only the versioned C entry point is exported; no libbifrost dependency.
#include "Bifrost/AndroidWindowPlugin.h"
#include "System/Android/Window/WindowBackend.hpp"
#include <cerrno>
#include <new>

namespace {
using frost::AndroidWindowBackend;
int32_t create(void **out) {
  *out = nullptr;
  try {
    *out = frost::make_sdl_android_window_backend().release();
    return *out ? 0 : -ENOMEM;
  } catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
void destroy(void *instance) { delete static_cast<AndroidWindowBackend *>(instance); }
int32_t open(void *instance, const char *title, int32_t w, int32_t h) {
  try { return static_cast<AndroidWindowBackend *>(instance)->open(title, w, h); }
  catch (...) { return -EIO; }
}
void close(void *instance) { static_cast<AndroidWindowBackend *>(instance)->close(); }
int32_t resize(void *instance, int32_t w, int32_t h, uint32_t host) {
  try { return static_cast<AndroidWindowBackend *>(instance)->resize(w, h, host != 0); }
  catch (...) { return -EIO; }
}
int32_t binding(void *instance, bifrost_android_window_binding_v2 *out) {
  *out = {};
  try {
    auto value = static_cast<AndroidWindowBackend *>(instance)->binding();
    if (!value.window) return -ENODEV;
    *out = {value.window, value.display};
    return 0;
  } catch (...) { return -EIO; }
}
int32_t poll(void *instance, bifrost_android_window_event_v2 *out) {
  *out = {};
  try { return static_cast<AndroidWindowBackend *>(instance)->poll(*out); }
  catch (...) { *out = {}; return -EIO; }
}
int32_t show_popup(void *instance, uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                   const uint32_t *argb) {
  try { return static_cast<AndroidWindowBackend *>(instance)->show_popup(id, x, y, w, h, argb); }
  catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
void remove_popup(void *instance, uint32_t id) {
  try { static_cast<AndroidWindowBackend *>(instance)->remove_popup(id); }
  catch (...) {}
}
int32_t set_text_input(void *instance, uint32_t active, int32_t x, int32_t y, int32_t w, int32_t h) {
  try { return static_cast<AndroidWindowBackend *>(instance)->set_text_input(active != 0, x, y, w, h); }
  catch (...) { return -EIO; }
}
int32_t poll_text(void *instance, bifrost_android_window_text_v2 *out) {
  *out = {};
  try { return static_cast<AndroidWindowBackend *>(instance)->poll_text(*out); }
  catch (...) { *out = {}; return -EIO; }
}
int32_t set_task_visible(void *instance, uint32_t visible) {
  if (visible > 1) return -EINVAL;
  try { return static_cast<AndroidWindowBackend *>(instance)->set_task_visible(visible != 0); }
  catch (...) { return -EIO; }
}
int32_t set_cursor(void *instance, int32_t cursor) {
  try { return static_cast<AndroidWindowBackend *>(instance)->set_cursor(cursor); }
  catch (...) { return -EIO; }
}
int32_t set_awake(void *instance, int32_t reason) {
  try { return static_cast<AndroidWindowBackend *>(instance)->set_awake(reason); }
  catch (...) { return -EIO; }
}
int32_t poll_clipboard(void *instance, const char **utf8, uint32_t *length) {
  static std::string text;  // valid until the next call, as the ABI allows
  try {
    const int result = static_cast<AndroidWindowBackend *>(instance)->poll_clipboard(text);
    if (result == 1) { *utf8 = text.c_str(); *length = static_cast<uint32_t>(text.size()); }
    return result;
  } catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
int32_t set_clipboard(void *instance, const char *utf8, uint32_t length) {
  if (!utf8 || length > BIFROST_WINDOW_CLIPBOARD_MAX) return -EINVAL;
  try { return static_cast<AndroidWindowBackend *>(instance)->set_clipboard(std::string(utf8, length)); }
  catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
int32_t clipboard_image_offered(void *instance) {
  return static_cast<AndroidWindowBackend *>(instance)->clipboard_image_offered() ? 1 : 0;
}
int32_t read_clipboard_image(void *instance, const void **png, uint32_t *length) {
  static std::string picture;  // valid until the next call, as the ABI allows
  try {
    const int result = static_cast<AndroidWindowBackend *>(instance)->read_clipboard_image(picture);
    if (result) return result;
    if (picture.size() > BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX) return -EFBIG;
    *png = picture.data(); *length = static_cast<uint32_t>(picture.size());
    return 0;
  } catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
int32_t set_clipboard_image(void *instance, const void *png, uint32_t length) {
  if (!png || length > BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX) return -EINVAL;
  try {
    return static_cast<AndroidWindowBackend *>(instance)->set_clipboard_image(std::string(static_cast<const char *>(png), length));
  } catch (const std::bad_alloc &) { return -ENOMEM; }
  catch (...) { return -EIO; }
}
const bifrost_android_window_plugin_v2 api = {
    BIFROST_ANDROID_WINDOW_ABI_V2, sizeof(api), "sdl3-egl-plugin",
    create, destroy, open, close, resize, binding, poll, show_popup, remove_popup,
    set_text_input, poll_text, set_task_visible, set_cursor, nullptr,
    poll_clipboard, set_clipboard, clipboard_image_offered, read_clipboard_image, set_clipboard_image,
    nullptr, set_awake};
}
extern "C" __attribute__((visibility("default")))
const bifrost_android_window_plugin_v2 *bifrost_android_window_plugin_get_api(uint32_t host_abi) {
  return host_abi == BIFROST_ANDROID_WINDOW_ABI_V2 ? &api : nullptr;
}

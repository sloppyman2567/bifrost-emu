# Android window plugins

## Current interface (2026-10-14)

`AndroidWindowBackend` owns its host window, native EGL binding and input source.
The default `sdl3-egl` backend uses SDL3. Guest SDL2 thunks, SDL2 surface conversion,
Linux DisplayProxy and framebuffer/audio paths retain their existing SDL2 ABI.
AndroidSurfaceManager retains guest handles, reference bookkeeping, activity
callbacks and input delivery; the backend receives no guest Memory or CPU.
There is no borrowed `SDL_Window*` in the plugin interface.

Install before opening a window or issuing any guest surface handle. Live backend
replacement is rejected because it would invalidate existing EGL objects. Calls
belong to the display thread. Each emulator process wires one Android runtime
and primary display window, with additional managed surfaces and popup layers.
Multiple runtimes inside one emulator and SDL event demultiplexing between
independent embedded contexts are not implemented.

The SDL3 backend opens a window without an extra SDL renderer. On Wayland it owns
its `wl_egl_window` and keeps the helper DSO loaded until wrapper destruction;
on X11 it returns the window ID and its actual `Display*`. The native display
and window belong to the same connection. Failed binding resolution returns
an empty pair and can recover later. Close releases the wrapper before destroying
the host window, balances its SDL video-subsystem reference and is idempotent.
It uses `SDL_QuitSubSystem`, never process-global `SDL_Quit`.

SDL3 functions are resolved explicitly from `libSDL3.so.0` with `dlopen`/`dlsym`.
This avoids mixing SDL2 and SDL3 functions with overlapping symbol names; the
[upstream SDL2 compatibility implementation](https://github.com/libsdl-org/sdl2-compat/blob/main/src/sdl2_compat.c)
uses the same explicit SDL3 lookup approach. No SDL3 symbols are linked globally.
The [SDL3 window-properties API](https://wiki.libsdl.org/SDL3/SDL_GetWindowProperties)
supplies the native handles. SDL3 development headers >=3.2 are optional at
build time (`pkg-config sdl3`); a build without them, or a missing runtime DSO,
returns `-ENOSYS` when opening the default Android window. Other guest SDL2
paths continue to work. `USE_SDL3` defaults to `USE_SDL2` and can be selected
independently. `make USE_SDL2=0 USE_SDL3=0 USE_THUNK_GL=0` disables both.

Resize operations commit reported dimensions only after backend success,
including host resize notifications. Failed notifications are logged and preserve
the manager's previous geometry; the backend must likewise preserve its buffer
geometry. SDL3 resize failure is checked before modifying its EGL wrapper. Pixel geometry
is converted to SDL logical window dimensions on scaled displays.

The SDL3 window is created with `SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN`.
`open()` takes the window's desktop (logical) size; on a scaled display its
buffer has more pixels, and `pixel_size()`/`pixel_density()` report them. The
surface manager adopts that pixel size as the Android display, so the game
renders at the monitor's native resolution instead of being upsampled by the
compositor. SDL scales its own surface; Bifrost's Wayland subsurfaces (extra
SurfaceViews and popup layers) map their pixel buffers to desktop coordinates
with `wp_viewporter.set_destination`, or the core integer buffer scale when the
compositor lacks the viewporter. Client glue is `wayland-scanner` output from
the vendored `ThirdParty/WaylandXML/viewporter.xml` and `xdg-activation-v1.xml` (wayland-protocols
1.36 and 1.45; `make wlclient`), committed under `Include/Generated/` and checked by `make generated-check`.
Loadable plugins keep the default (one pixel per desktop unit).
Negative geometry is rejected; both dimensions must be zero or both positive.
Zeros restore the window's own pixel size, as Android's default buffer size
follows its window: 800×600 before a window opens, then the native size it
opened at, updated by host resizes. The adapter supports only
RGBA8888: other positive formats now return `-ENOTSUP` instead of reporting
an unsupported format as successful. This host window interface does not expose
general Android buffer-queue or format negotiation. The managed framework's
real ImageReader/Surface path is described in the
[host media checkpoint](ANDROID_RUNTIME_REFERENCE.md#host-media-decoding-2026-10-14).
Aliased native-window width/height queries follow the host surface's resized
geometry rather than the ImageReader's fixed creation dimensions. Focused
backend checks and the user's visual resize check cover that change; full
SurfaceView recreation remains unverified.

## Loadable host modules

[AndroidWindowPlugin.h](../../../Include/Bifrost/AndroidWindowPlugin.h) defines
**host ABI version 2**. Plugins export
`bifrost_android_window_plugin_get_api(uint32_t host_abi)` and return an immutable
version/size/name descriptor with create, destroy, open, close, resize, binding
and poll callbacks. Open owns or internally borrows a window; ownership never
crosses as an SDL object. Binding returns only native EGL handles. V1 binaries
are incompatible and rejected explicitly; rebuild plugins for V2. The old
SDL-pointer callbacks are not silently reinterpreted.

Status callbacks return zero or negative errno. Poll is nonblocking and returns
1 for an event, 0 for an empty queue, or negative errno. Events carry Android
keycodes/actions/meta bits, monotonic milliseconds and surface-pixel pointer
coordinates, without SDL enums or structs. Each event carries one pointer;
concurrent touches use distinct `pointer_id` keys with their own down, move
and up. The host builds Android multitouch from them as InputReader does:
every active pointer in each event, ascending ids (lowest free id for a new
touch), `ACTION_POINTER_DOWN/UP` with the pointer index, hover dropped while
touched, and moves/ups for an unknown key dropped. A move or hover the app
hasn't taken yet takes the next one's position when it has the same pointers,
as Android's InputConsumer batches them, so a fast mouse adds one event per
poll rather than one per sample. The SDL3 adapter filters
by its own window ID, converts mouse coordinates to pixels and preserves
modifier state. The left mouse button is a finger that follows the cursor;
the right button is a second finger held where it was pressed (steer and
boost at once). Touchscreen fingers keep separate keys, and SDL's synthetic
mouse events for touches are ignored. The SDL3 adapter also turns desktop
scrolling into the two-finger gestures a touch app expects (`WheelGestures`):
the mouse wheel and a trackpad pinch zoom around the cursor, Shift+wheel or a
horizontal scroll pans, and a held middle button drags both fingers with the
cursor. These are two synthetic fingers (keys `0x7ffffff0`/`0x7ffffff1`) that
go down together, move and lift together once the wheel has been quiet for
160 ms, so nothing stays pressed; a zoom that runs out of room on the surface
lifts and starts again at the middle spacing, so a long scroll keeps zooming.
They stay off while the left or right button is held, and a button press, focus
loss or closing the window lifts them. Event work
is bounded per pump. Invalid statuses, types, geometry, actions and nonfinite
pointer values become `-EPROTO`; error/empty outputs discard poisoned data.
Mouse back/forward buttons become `KEYCODE_BACK`/`KEYCODE_FORWARD` key events,
as Android's InputReader synthesizes them.
The SDL backend ignores wheel steps outside the fitted app panel. This does
not move, cancel or delay the release of an existing gesture.

V2 descriptors may append optional `show_popup`/`remove_popup` callbacks.
The required size is `BIFROST_ANDROID_WINDOW_PLUGIN_V2_MIN_SIZE`, the original
v2 layout, so existing plugins keep loading; the host copies only the declared
`struct_size` bytes and uses the popup pair only when both are present. A popup
is a software-drawn framework window (dialog, menu, dim layer): width × height
unpremultiplied `0xAARRGGBB` words at window-pixel x/y, stacked above every
surface in creation order, valid only during the call. Popups never take
input; the guest routes events from the primary window. Without the
callbacks, framework dialogs still function but are not displayed. The SDL3
backend implements them as a Wayland subsurface with `wl_shm` buffers and an
empty input region, or on X11 as a 32-bit pixmap that `X11Layers` blends into
the window.

The loader validates the descriptor before instance creation. Plugins must
preserve geometry on failed resize, leave a failed open closed, avoid reentry
and never throw across the C boundary. Partial create failures are destroyed.
Close/destroy finish before module unload; workers must stop/join during destroy.
Host module paths contain `/`, with no guest soname search or rootfs remapping.
Modules load with `RTLD_NOW | RTLD_LOCAL`. These are trusted native modules,
not a security sandbox.

```bash
make android-window-plugin
./bifrost-emu --android-window-plugin ./build/release-sdl1-gl1/plugins/android-window-sdl.so \
  Tests/Apps/test_android_surface.elf
```

The optional module shares the built-in SDL3 implementation, exports only the
C entry point and links neither libbifrost nor SDL2/SDL3. Place the option before
`--android` or the ELF. Help/config-only host requests do not load the module.
Presentation remains in the EGL thunk (`eglSwapBuffers`); input comes from the
backend's normalized event stream. This is a window interface, not a general
Binder/media/ART plugin ABI or framework Surface/BufferQueue implementation.
See [APK launch and limits](ANDROID_APK_REFERENCE.md#compatibility-boundaries).

### Text input (2026-10-20)

V2 descriptors may also append `set_text_input` and `poll_text` (both or
neither; the host uses the pair only when both are present). `set_text_input`
starts or stops the host's input method for the focused editor and anchors its
composition in window pixels. While it is on, `poll` may return
`BIFROST_WINDOW_TEXT` in order with key and pointer events, and the host then
calls `poll_text` once for its payload: a committed text (it replaces any
composition) or the composition in progress (empty clears it), valid UTF-8 of at
most 255 bytes in `BIFROST_WINDOW_TEXT_MAX + 1` bytes with a terminator. A
plugin without the pair keeps loading and reports `-ENOTSUP`. The host treats a
`TEXT` event outside an active text input, an unknown kind, or an unterminated or
overlong payload as `-EPROTO`. Key events keep arriving either way.

The SDL3 backend calls `SDL_StartTextInput` with the composition area and turns
`SDL_EVENT_TEXT_INPUT` and `SDL_EVENT_TEXT_EDITING` into text events (long
commits are cut between characters). A key press that SDL immediately follows
with text is the key that produced it: both it and its release are dropped, so a
character is not typed twice, while keys that produce no text (Backspace, arrows,
Ctrl shortcuts) stay key events. The decision uses the next queued event, not the
key's code, so AltGr, dead keys and the keypad follow what SDL actually produced.
Only the built-in backend runs managed apps: the plugin interface has no surface
layers (`create_surface`), so a managed Activity's window cannot be created
through a loadable module. `BIFROST_TEXT_SCRIPT` pushes scripted key and text
events into the built-in backend's SDL queue for tests.

### Pointer shapes (2026-10-28)

V2 descriptors may append `set_cursor(instance, cursor)` after the text input pair. `cursor` is a
`bifrost_android_window_cursor` value: the default arrow, hidden, text, pointer (hand), wait, crosshair, move,
not-allowed, and the four resize directions. Any other value is `-EINVAL` before it reaches a plugin, and a plugin
without the callback reports `-ENOTSUP` and keeps loading. The host sends a shape only when it changes. The
SDL3 backend maps each shape to the nearest SDL system cursor (`SDL_CreateSystemCursor`, made on first use and
reused), hides the pointer with `SDL_HideCursor` and shows it again for the next shape; closing the window shows
a hidden pointer again and frees its cursors before SDL quits. An app's own bitmap cursor is not part of the
interface. The managed launcher's side is in
[pointer icons](ANDROID_RUNTIME_REFERENCE.md#pointer-icons-2026-10-28).

### Gamepads (2026-11-06)

V2 descriptors may append `poll_gamepad(instance, out)` after `set_cursor`. A plugin reports a
`BIFROST_WINDOW_GAMEPAD` event, in order with its other events, and the host then takes exactly one
`bifrost_android_window_gamepad_v2` payload: `ADDED` (USB vendor/product and a NUL-terminated name), `REMOVED`,
`BUTTON` (an Android `KEYCODE_BUTTON_*`, action 0 down or 1 up) or `AXES` (the device's whole axis state). The
`device` key is opaque, nonzero and stable while the pad is connected. Payloads use Android's terms for an Xbox 360
pad (`Vendor_045e_Product_028e.kl`, `android-15.0.0_r1`): the axis slots are X/Y (left stick), Z/RZ (right stick),
the two triggers (0..1) and HAT_X/HAT_Y (the d-pad, -1, 0 or 1); sticks are -1..1 with up and left negative. Report a trigger only as an
axis: the host adds the `BUTTON_L2`/`BUTTON_R2` presses and the BRAKE and GAS axes that Android would. The host
answers a `GAMEPAD` event from a plugin without the callback, a zero device, an unknown kind, a bad button action or
key, an axis outside -1..1 and an unterminated name with `-EPROTO`.

The SDL3 backend initializes `SDL_INIT_GAMEPAD` after the window (optional: without it the window still works),
opens each pad on `SDL_EVENT_GAMEPAD_ADDED` (SDL sends one for every pad already connected) and maps SDL's positional
buttons to the Xbox key codes: south A, east B, west X, north Y, shoulders L1/R1, stick clicks THUMBL/THUMBR,
Start, Back as SELECT and Guide as MODE. The d-pad becomes the hat axes (the last press of a direction wins, its
release recenters); paddles, touchpads and misc buttons have no Xbox 360 counterpart and are dropped. SDL reports
pads only while the window has focus (`SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS` defaults to off), so losing focus
releases held buttons and centers the axes. Using a pad hides the pointer like Steam does (a button, a d-pad
press, or a stick or trigger past half way, so a resting stick's drift does not, and the touch cursor turning on,
moving or tapping); mouse motion over the window shows it again, and a pointer the app hid through `set_cursor` stays
hidden. The guest side is in
[gamepads](ANDROID_RUNTIME_REFERENCE.md#gamepads-2026-11-06).

### Rumble (2026-12-24)

V2 descriptors may append `rumble_gamepad(instance, device, strong, weak, duration_ms)` after `set_clipboard_image`. It runs the
motors of the pad with that `device` key, `strong` the low-frequency (left) and `weak` the high-frequency (right) one, each 0
to 255, for `duration_ms` or until the next call. Both 0 stops them. The host also asks that way, right after `ADDED`, whether
the pad can vibrate: 0 means yes, `-ENOTSUP` no. A pad that is not connected is `-ENODEV`, and a motor turned on while the
window has no focus is `-EACCES`. Unlike the other callbacks it comes from any thread, also while another call runs, so a
plugin needs a lock around its list of pads. The plugin stops the motors itself when the window closes or loses focus. Old
plugins keep loading, and their pads do not vibrate.

The SDL3 backend asks `SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN` when it opens a pad and calls `SDL_RumbleGamepad` (strengths times
257). SDL ends a rumble by itself when its time is up, at the next event poll and after 65.5 seconds at most, and when the pad is
closed. The guest side is in [rumble](ANDROID_RUNTIME_REFERENCE.md#rumble-2026-12-24).

### Staying awake (2026-12-29)

V2 descriptors may append `set_awake(instance, reason)` after `rumble_gamepad`. `reason` is a `bifrost_android_window_awake` value:
no, a game runs, or the app asked to keep the screen on. Any other value is `-EINVAL` before it reaches a plugin, and a plugin
without the callback reports `-ENOTSUP`. A window opens with "no", and the host sends changes only. The SDL3 backend turns off
SDL's own request at the start (`SDL_HINT_VIDEO_ALLOW_SCREENSAVER`) and calls `SDL_DisableScreenSaver` with the reason as its text
(`SDL_HINT_SCREENSAVER_INHIBIT_ACTIVITY_NAME`). The managed launcher decides (`syncAwake`, op 43), and says "no" while the app is
in the background; a native app without it counts as a game.

### Visibility (2026-11-07)

A plugin may report `BIFROST_WINDOW_VISIBILITY` (no payload, no new callback): `action` 1 when the window became visible
and 0 when it stopped being (minimised, hidden or fully covered, whatever the host calls it). It is sent when the state
changes, so a window that opens visible sends nothing; any other action is `-EPROTO`. Old plugins keep loading and never
send it.

The SDL3 backend reads the window's flags (`SDL_WINDOW_HIDDEN`, `_MINIMIZED`, `_OCCLUDED`) after each shown, hidden,
minimised, restored, occluded or exposed event for its own window and reports the result when it differs from the last
one. Reading the flags, not the event, keeps a burst such as hide-then-show consistent. X11 sends minimised (with
occluded, from the unmap or `_NET_WM_STATE`) and restored, and never reports a window merely covered by another one
(SDL's X11 driver does not use `VisibilityNotify`); xdg-shell never tells a client about minimising, so on Wayland the signal is a compositor suspending the window (SDL's
occluded, then exposed), which a compositor may or may not do when a window is minimised or on another workspace
([SDL's Wayland driver](https://github.com/libsdl-org/SDL/blob/main/src/video/wayland/SDL_waylandwindow.c): "we do not get
minimize events from xdg-shell"; `XDG_TOPLEVEL_STATE_SUSPENDED` becomes `SDL_EVENT_WINDOW_OCCLUDED`). The guest side is in
[window visibility](ANDROID_RUNTIME_REFERENCE.md#window-visibility-2026-11-07).

### Colour scheme (2026-11-08)

A plugin may report `BIFROST_WINDOW_THEME` (value 8, no payload, no new callback): `action` 1 when the desktop's colour
scheme became dark and 0 when it became light; any other action is `-EPROTO`. It is sent when the scheme changes. The
scheme at open comes from the backend's `system_theme()` (`WindowBackend.hpp`: 2 dark, 1 light, 0 unknown, the default for a
backend that cannot tell), which the managed launcher reads through host call 27. Old plugins keep loading and never send it,
and the app then stays in the scheme it started in.

The SDL3 backend reads `SDL_GetSystemTheme()` when the window opens and on each `SDL_EVENT_SYSTEM_THEME_CHANGED`, and reports
the result only when it differs from the last one reported; SDL's unknown changes nothing. Whether SDL can read a given
desktop's setting depends on the platform and is not checked here. The guest side
is in [colour scheme](ANDROID_RUNTIME_REFERENCE.md#colour-scheme-2026-11-08).

### Clipboard (2026-12-04)

V2 descriptors may append `poll_clipboard(instance, utf8, length)` and `set_clipboard(instance, utf8, length)` after
`poll_gamepad` (both or neither; the host uses the pair only when `struct_size` covers both and both are non-null). The
text is plain UTF-8, at most `BIFROST_WINDOW_CLIPBOARD_MAX` (256 KiB). `poll_clipboard` answers 1 with the text when the
clipboard may have changed (the window gained focus, or another program set it), valid until the next call into the
plugin; 0 for nothing to report; or a negative errno. A 1 with no text, a NUL or too much text is `-EPROTO`.
`set_clipboard` replaces the text (length 0 clears it; the host's string is NUL-terminated and has no other NUL) and
answers 0, `-EACCES` without keyboard focus, or another negative errno. Old plugins keep loading, and an app's clipboard
then stays its own.

After those, V2 descriptors may append the clipboard's picture, a PNG of at most `BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX` (64 MiB),
as three callbacks (all or none): `clipboard_image_offered(instance)` answers 1 once after a `poll_clipboard` call that found
another program's picture and no text, `read_clipboard_image(instance, png, length)` reads the one there now (`-ENOENT` for
none), and `set_clipboard_image(instance, png, length)` replaces the clipboard with a copy of the bytes.

The SDL3 backend reads `SDL_GetClipboardText` after the window gains focus or on an `SDL_EVENT_CLIPBOARD_UPDATE` that is
not its own (the event's `owner` flag), only while the window has focus, and does not report empty or oversized text. The
guest side is in [desktop clipboard](ANDROID_RUNTIME_REFERENCE.md#desktop-clipboard-2026-12-04).

## Validation and reproduction

Completed checks:

- Host backend and C plugin contracts in SDL-enabled and headless builds,
  including open failure, geometry rollback, unsupported formats, legacy ABI
  rejection, invalid event rejection, partial-create cleanup and
  close/destroy-before-unload. Twelve CLI cases pass in each build.
- SDL3/helper DSO lifetime oracle, including failed creation, failed resize,
  binding recovery, modifier/pixel conversion and 256 teardown cycles. Its
  synthetic display has 2× pixel density and exercises logical/pixel sizing.
- Focused Android/SDL/EGL/Wayland regressions: 21/21 JIT and 21/21 interpreter
  with desktop/GPU access, after rebuilding the changed ARM64 surface fixture.
- Final signed APK suite: six unittest cases in 67.182 seconds. Real Bionic and
  Media NDK plus built-in/plugin × JIT/interpreter native Wayland graphics
  pass with SDL3's `SDL_VIDEO_DRIVER=wayland` set explicitly.

The initial sandbox run blocked the cross compiler and reported the stale surface
fixture; restricted GPU access also produced Mesa errors in the framebuffer test.
The subsequent provisioned focused reruns passed. Concurrent Doom 3/Neverball/
Minecraft Weekend smoke attempts used software rendering inside that sandbox;
they do not establish hardware performance or a gameplay stability checkpoint.
After testing was authorized again, a separate bounded Neverball run initialized
OpenGL on the Radeon GPU with no logged fatal error. It was forcibly stopped
at the smoke-check deadline; this is startup/rendering evidence, not a clean
shutdown or sustained gameplay result.
Testing was stopped at the user's request and resumed only after authorization.
Final X11 Android rendering and a full-suite rerun are not claimed for this V2
checkpoint. Earlier full-suite numbers below describe older commits.

These commands open windows; run them only when desktop testing is wanted:

```bash
make -j6
make test-android-window-backend test-android-wheel-gestures test-android-window-plugin-cli
make test-android-sdl-backend test-android-x11-layers
make cross SRC=Tests/Apps/test_android_surface.c OUT=Tests/Apps/test_android_surface.elf
SDL_VIDEO_DRIVER=wayland ./bifrost-emu Tests/Apps/test_android_surface.elf
SDL_VIDEO_DRIVER=wayland ./bifrost-emu --android-window-plugin \
  ./build/release-sdl1-gl1/plugins/android-window-sdl.so Tests/Apps/test_android_surface.elf
```

## Independent downloaded programs

`bash Tools/Fetch/fetch-graphics-smoke.sh` downloads Debian's
`mesa-utils-bin_9.0.0-2+b3_arm64.deb` from the official Debian mirror, verifies
SHA-256 `0027480ef4dca9b70d004aad29005c0a89872196c39ccbeb4ae4946b9064b24e`, and
extracts its ARM64 EGL/GLES/X11 examples under ignored `Tools/graphics-smoke`.
The package includes its copyright/license information. It uses glibc rather
than Bionic. Example invocation:

```bash
BIFROST_ROOT="$PWD/rootfs" ./bifrost-emu \
  Tools/graphics-smoke/mesa/usr/bin/es2tri.aarch64-linux-gnu
```

Initial runs of `es2tri` and `glxgears` both exited with an X connection error.
That investigation exposed BFM mask corruption and unsafe cross-block NZCV
elision in the JIT; both are fixed with regressions. The real guest libX11
fixture `Tests/Apps/xwayland_wire.c` opens an XWayland window, draws through the
socket protocol, completes 100 round-trips and checks server pixel readback.
It passes JIT, interpreter and QEMU against the same guest libraries.

The Mesa demos still do not render: `es2tri` now fails at `eglGetDisplay`, while
`glxgears` reaches a null-PC crash. Those remaining graphics integration failures
are separate from the repaired X11 protocol path. The Android surface fixture
remains the native Wayland rendering acceptance check.

Build the wire test with the ARM64 glibc toolchain and guest libX11 (host X11
development headers supply the architecture-independent public declarations):

```bash
Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc -O2 \
  -idirafter /usr/include Tests/Apps/xwayland_wire.c -Lrootfs/usr/lib \
  -Wl,-rpath-link,rootfs/usr/lib -l:libX11.so.6 -o Tests/Apps/xwayland_wire.elf
./Scripts/Testing/run_tests.sh --filter xwayland_wire
```

The socket investigation also corrected `recvmsg`'s LP64 control-length/flags
offsets and bounded copyback to bytes received. `socket_msg_layout` checks
truncation flags and untouched tails after a short scatter receive. Descriptor
translation for ancillary `SCM_RIGHTS` messages remains outside this repair.

At the XWayland repair checkpoint, the complete suites pass 272/272 in JIT
mode and 265/265 in interpreter mode (seven JIT-only tests skipped). BFM and
flag-passthrough oracles also pass with Tier-2 enabled; BFM passes differential
verification. The native Wayland Android surface test still passes 25/25.

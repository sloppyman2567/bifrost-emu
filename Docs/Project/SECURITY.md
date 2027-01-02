# Security model

## What `BIFROST_ROOT` does

`BIFROST_ROOT` remaps and confines supported guest filesystem operations to
a selected root directory. The sandbox regression suite checks representative
read, write, `openat`, directory-fd, symlink, cwd, procfs, and namespace
operations. Use it to provide a controlled guest filesystem for tests.
A guest whose executable lives inside the root starts with its working
directory inside it, so its relative paths stay there too. An executable
loaded from outside the root keeps the host working directory.

`/proc` and `/dev` are not in the root. The emulator answers for most of `/proc` itself. What it leaves to the host is reached under a
name without `..`, links to folders and other processes, and a link in `/dev/shm` can't lead out of `/dev`.

It is a VFS path boundary inside the emulator. It is not an operating-system
security boundary and does not create Linux mount, PID, user, or network
namespaces. With `BIFROST_ROOT` unset, some guest paths intentionally pass
through to the host filesystem.

## What an Android app reaches

An app has its own root, and beyond its files:

- **Devices:** `null`, `zero`, `full`, `random`, `urandom`, `tty`, and the pseudo-terminals it made itself. Sound, pictures and
  gamepads go through Bifrost.
- **Sockets:** those in its root, and abstract names, which are kept apart from the desktop's. It can't connect to the desktop's message bus,
  sound server or X server.
- **Processes:** signals go to processes of the same app only.
- **Host libraries:** OpenGL, EGL, Vulkan and Bifrost's own Android and sound functions. Calls to SDL, X11, ALSA and the like are refused.
- **Network:** everything you reach, including other devices at home and programs on your PC that listen on localhost. `asgard config APP
  network offline` leaves localhost only.

A Linux program in a root still connects to the desktop's sockets and opens `/dev`, because it needs them for its windows and sound.

`Scripts/Testing/test_guest_confinement.sh` tries to get out of a root in both ways, in the JIT and the interpreter.

## Guest trust

Do not run hostile guest binaries on the assumption that `BIFROST_ROOT`
alone contains them. Guest code exercises the emulator's syscall, ELF loader,
JIT, and dynamic-linker implementations in the same host process. SDL, audio,
graphics thunks, and host drivers can expose additional host APIs. Emulator
bugs in any of these areas can cross the intended guest boundary.

For untrusted guests, run bifrost-emu under an independent host isolation
layer controlled by the operator: an unprivileged account, a container or
namespace sandbox, a restrictive syscall policy, resource limits, and a
sanitized environment. Do not pass through host devices, sockets, credentials,
or directories that the guest does not need. Treat GPU and audio passthrough
as additional trusted host interfaces.

An Android app shares copied text and pictures with the desktop clipboard while its window has focus, so it can read what you copied
last, passwords included. For an app you don't trust, turn that off before starting it:
`asgard config APP clipboard off`.

An Android app asks before it may post notifications, and your answer is saved with its settings. While the setting is still
Ask, the app's own code can save "Allow" for itself without a click, because it talks to the same supervisor. Once you
have chosen Allow or Block, in the question or with `asgard config APP notifications block`, the app can't change it.
An allowed app's notifications show on your desktop under the app's name, so the app decides what they say: a game can post a
fake alert. The text is cleaned (no markup or links, no control or direction-changing characters) and limited, but not
checked for meaning. Set Block to stop them: `asgard config APP notifications block`.

Texture data is guest-controlled input to host code. On a host without ASTC the Vulkan thunk decodes the guest's ASTC
blocks and re-encodes them as BC7, by default in compute shaders on the host GPU and otherwise in the emulator process
(`Source/System/Graphics/TextureCodec`). The CPU decoder is bounds-checked and was fuzzed with 200,000 random blocks under
ASan and UBSan. The GPU decoder reads only the region's own blocks, copied into a buffer of the emulator's, and indexes
its tables with values that cannot leave them. Regions the thunk cannot honour are dropped. Neither has had an
independent security review. The scratch buffers and the cache of finished transcodes are bounded (32 MiB blocks,
256 MiB cache by default). On AMD cards, compute shaders also decode the ETC2 and ASTC textures of OpenGL ES apps.

## Regression coverage

`Tests/Unit/test_sandbox.c` validates selected BIFROST_ROOT path operations and
must remain in the strict integration suite. These checks are regression
coverage for the VFS behavior, not a proof that the emulator is safe against
malicious input. Security reports should include the guest ELF, host/kernel,
rootfs setup, relevant environment variables, and whether host thunks were
enabled.

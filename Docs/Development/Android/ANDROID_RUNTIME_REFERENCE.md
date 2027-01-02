# Asgard runtime reference

How each part of the Android layer works, for people who change that code. The [runtime guide](ANDROID_RUNTIME.md) is the overview and has
the commands. The rules to keep while editing are in [`Source/System/Android/AGENTS.md`](../../../Source/System/Android/AGENTS.md).
Measurements, old bugs and how each part was tested are in the [archived long version](../../archive/ANDROID_RUNTIME_REFERENCE-2027-01-02.md).

Unless a section says otherwise, behaviour follows the Android 15 source (`android-15.0.0_r1`).

## Processes and packages

### Per-process compatibility defaults

`FrameworkCompatibility` sets ART's target SDK and the disabled compatibility changes, and installs `AppCompatCallbacks`, before the
Application is created. Each process uses its own `ApplicationInfo`, so a service child doesn't inherit the game's target SDK. The defaults
come from the image's `etc/compatconfig/*.xml` files. A change that isn't listed stays enabled, as on Android. Missing or conflicting
metadata ends the start with an error.

`platform_compat` answers for the bound app's own uid only. There are no per-package overrides and no attestation.

### microG Play services packages

Every app root carries microG's `com.google.android.gms` and `com.android.vending` as privileged system apps in `/system/priv-app`.
`Tools/Android/android_microg.py` downloads and pins them ([provenance](../../Project/THIRD_PARTY.md)). Their uids are 19998 and 19999, which
`android_sessions.app_id` gives to no other app.

- `ManagedLauncher.installMicroG` registers both, and an archive is parsed on the first lookup that needs it. Service children get the
  parsed snapshots from their parent.
- `FrameworkPackages` reports the certificate in a package's `fake-signature` meta-data, under the conditions of microG's
  [framework patch](https://github.com/microg/patches): a target above API 22 and `FAKE_PACKAGE_SIGNATURE`, which only these packages hold.

### microG processes, remote providers and service resolution

microG runs in processes of its own, under its own uids.

- **Providers.** `getContentProvider` checks the caller's permission, returns a local holder if the provider can run here, and otherwise
  starts its process and waits for publication, up to Android's timeout. It returns null when that process dies. Each connection counts its
  stable and unstable users. A child whose providers have clients runs until the session ends.
- **Duplicate declarations.** The first provider that declares an authority owns it. A class declared again is ignored.
- **Binding a process** follows `handleBindApplication`: network security config, providers, then `Application.onCreate`. A child sends only
  the class names and Binders of its providers, because whole `ProviderInfo` copies are too big for Binder.
- **Children can't start processes.** Their provider requests go through the session, which checks the permission for the child's uid again.
- **Implicit Intents** to services, receivers and Activities resolve through the manifests' filters, by package and priority.
- **Permissions.** A system package holds the normal permissions it asks for, and signature permissions of a package with the same signer.
  Privileged allowlists and run-time grants aren't modelled.

Limits: microG's cold start takes seconds, so an app's first request with a 10-second timeout can fail.

## Windows and drawing

### Windows owned by other threads

As on Android, a window's traversals, drawing and input run on the Looper of the thread that made its `ViewRootImpl`. For a window that isn't
the main thread's, `FrameworkWindows` posts the software draw (`drawForeign`), touches, keys and relayouts there.

- `updateSurfaces` posts each window's `FrameworkSurfaces.update` to its owner, one at a time, so `SurfaceHolder` callbacks run on the
  window's own thread.
- `FrameworkSurfaces` has one lock for its entries and for host calls on them. App callbacks never run under it. Frames are consumed on the
  main Looper.
- A window's surfaces are destroyed from `onWindowDetached`, while `surfaceDestroyed` still sees a valid Surface.
- `FrameworkActivities.removeWindow` closes the windows an Activity leaked, as `handleDestroyActivity` does.

An owner thread that never runs its Looper never draws its window, and closing the window waits for it.

### GPU-rendered Activity windows

**Software windows** draw on their own Looper into an `ImageReader` Surface. The main Looper lends the image to the host for one synchronous
call (op 34), which reads premultiplied RGBA. Only the damaged part is copied. A blank window has no layer. If the host is busy, the
image stays pending, and a newer draw replaces it and takes over its damage.

**GPU windows** are those whose `ViewRootImpl` made a `ThreadedRenderer`: Activity windows, dialogs and popups of hardware-accelerated apps.
They draw through an `ImageReader`-backed Surface bound to a host layer of their own.

- `ViewRootImpl`'s own Surface stays invalid, so its traversal never touches the renderer. The compositor calls the renderer's `draw`.
- Host layers are stacked with op 19. A window's SurfaceViews sit directly below it.
- A layer's opacity is fixed when it's made. When a window gets its first SurfaceView, `drawHardware` makes the layer again, now translucent.
- Both ways set `AttachInfo.mDrawingTime` before drawing. Old view animations read it.
- A window with `FLAG_DIM_BEHIND` has its dim in a layer of its own below it (`FrameworkDim`). It appears with the dialog's first frame.

**What HWUI needs:** `libGLESv1_CM` adapted to the GLES thunks (`Guest/Android/Adapters/gles1_oes.c` has the remaining names), the display
queries of `ISurfaceComposer` (answered by `FrameworkDisplay`), and `eglBeginFrame`.

**Native fences:** `eglDupNativeFenceFDANDROID` returns the driver's `sync_file`, and importing one consumes the guest's descriptor
(`AndroidNativeFences`). The extension isn't advertised. WebView calls it anyway.

## Google accounts

### Google accounts and sign-in

Experimental: some apps and Google services may not work with it.

`FrameworkAccounts` is the account service for one user. Authenticators are the services that declare
`android.accounts.AccountAuthenticator`. Callers see an account by signature, permission or stored visibility. Adding, removing,
confirming, `getAuthToken` and the feature queries bind the authenticator and return its `Bundle`. A `KEY_INTENT` result must name an
Activity of the authenticator's package, or one with its signature.

- **Store.** Accounts, tokens and grants are in `/data/system/users/0/bifrost-accounts.json` (`FrameworkAccountStore`), under a file lock and
  replaced as a whole. Other processes notice a change within about 1.5 s and send `LOGIN_ACCOUNTS_CHANGED`.
- **Who can read it.** The file isn't encrypted. It's mode 0600 and the folders are closed to other users of the PC. An app that was given the
  sign-in can read its own copy, the account's long-lived token included, because the account service runs in the app's process.
- **Binding an authenticator** uses the system's identity (`FrameworkServiceRuntime.SYSTEM_BIND`), since microG's service isn't exported.
- **Sign-in window.** `asgard google sign-in` (also `settings`, `accounts`, `remove`) starts microG as an ordinary background session
  (`Scripts/Android/android_google.py`). microG shows Google's page in a WebView and stores the account.
- **One sign-in, per app by switch.** `<state>/.google/` keeps the Google accounts and microG's registration of the device.
  `android_google.prepare_session` copies it into an app's root before a session if the app's `google_account` setting allows it, and
  publishes a changed sign-in afterwards. Without a saved choice, only a root that already holds a Google account gets it. Every other root has
  those files removed, and `ActivityRelay` refuses its Google windows. Play Games gets a cancelled result then, also through its
  `resultReceiver`. Only `com.google` accounts are ever copied.

**Google windows that an app opens** run in a window of the system app, through `FrameworkRemoteActivities`:

- `FrameworkActivities.start` sends there an Intent for a `com.google.android.gms` component, or one whose action starts with that name.
- The Intent and the app's `PackageInfo` go through `<cache>/google-activity/<id>/` and the supervisor (operation `activity`).
  `android_google.ActivityRelay` starts the system app with that Activity and waits.
- The Activity reports its result with `activity_finished` as soon as it's destroyed. The host passes accounts and result on at once and
  only once. The end of the process counts only after a crash. Don't wait for microG's services to go idle: the game would stay paused.
- After an account change the app's Play services processes restart, because they cache the accounts.
- An `AccountAuthenticatorResponse` can't cross, so a stand-in records the answer and the real one gets it afterwards. An Intent with other
  Binders or file descriptors fails with `START_CANCELED`.
- There is one Google window at a time. A second request is answered as cancelled.

**Broadcasts to another process.** A manifest receiver of another process is scheduled there without waiting for its result, and the session
starts the process if needed (`FrameworkProcessRuntime.receiver`). A child with no service, provider user or receiver for 60 seconds stops
(`idleLater`, `ASGARD_PROCESS_IDLE_STOP`).

Not modelled: other users, shared and restricted accounts, device policy, `startAddAccountSession`, the credential-grant and account-chooser
Activities, and sign-in notifications. When two sessions sign in at once, the last one to end wins.

#### Play Games sign-in answers 404

Google answers 404 for an account without a Play Games profile, and microG then reports `SIGN_IN_REQUIRED`. microG can create a profile, but
that changes the user's real Google account, so Bifrost never turns it on unasked. `asgard google games-profile on|off|status` records the
choice, and `android_google.apply_games_profile` writes it into each root before a session. Guests can write that file, so it's read without
following symlinks.

## Sessions and startup

### Shared guest processes

Emulator processes join one Binder realm with `--android-binder-broker SOCKET`. The broker owns `/dev/binder`, `/dev/hwbinder` and
`/dev/vndbinder`. Payloads are copied through it, and no process follows another's pointers. Descriptors travel with `SCM_RIGHTS`.

- Each Android process has its own host pid and its `--android-app-id`. When its connection closes, its registrations go and the others get
  their death notices.
- A fork child must open Binder again. An inherited connection answers `EBADF`.
- Limits: 128 Binder opens, 1,024 threads per open, 16 MiB per RPC, 256 memory chunks, 64 descriptors, 512 connections.
- Only the session process publishes `sensorservice` and `SurfaceFlingerAIDL`. Service children use the session's objects.

This keeps apps compatible. It doesn't isolate them: virtual uids give no file permissions or SELinux on the host. See [Binder](ANDROID_BINDER.md).
`python3 Scripts/Android/test_asgard.py` tests it.

### Session Zygote

A session's `ProcessHost` starts one Zygote beside the app, which forks the service children. They are ready in under a second instead of three
or four.

- `bifrost-zygote` (`Guest/Android/Launchers/zygote_launcher.c`) is `app_process` without Binder before the fork. libbinder ends a fork child
  that uses its parent's Binder.
- `ManagedZygote` preloads fonts, resources and the `Framework*` classes, but never `ManagedLauncher`, whose statics ask for the caller's
  identity.
- For each child, `ProcessHost` sends the request and the log's descriptor. The child takes its uid, opens Binder and runs
  `ManagedLauncher --service-child`. `ProcessHost` follows it through a pidfd.
- While the Zygote loads, with APK tracing, without pidfds (Linux 5.3) or after it failed, children start as emulators of their own.
- `/proc/<pid>/task/<pid>/stat` must count the guest's threads, or ART ends the fork after 4 seconds.
- `microg_dexopt` compiles microG's packages once, so its processes don't unpack 48 MB of dex each time.

## Android syscall gaps

No documented differences from Linux are left. Android uses the shared handlers. `execve` loads Bionic's `linker64`, passes the caller's
environment, and checks the program and its interpreter before it gives up the running one (`ENOEXEC`, `ENOENT`, `ELIBBAD`). Data
tags stay on, because `linker64` uses tagged pointers. The [syscall audit](../../archive/ANDROID_RUNTIME-history.md#android-syscall-audit-2026-12-18) has the history.

## Android native runtime bootstrap

Bifrost runs the image's own ARM64 linker, Bionic and ART. An APK starts as a NativeActivity or through `ManagedLauncher`; see
[launch paths](ANDROID_APK_REFERENCE.md#launch-paths). An [optional bundle](ANDROID_APK_REFERENCE.md#optional-real-media-ndk-bundle) has the real Media NDK library.

### Bionic compatibility paths

`/system/lib64/{libc,libm,libdl}.so` are relative links to `/apex/com.android.runtime/lib64/bionic/`, as
[Android promises](https://developer.android.com/about/versions/10/behavior-changes-all#bionic-libraries). Some apps' own loaders find libc only
there. The provisioners check a root before they add the links and refuse one with other files in the way.

### Android HOME and Asgard

An Intent for `ACTION_MAIN` with `CATEGORY_HOME` opens Asgard and puts the app in the background. Its Activities pause and stop, its window hides,
and its services go on. **Return to app** or `asgard resume PACKAGE` brings it back.

**Commands in an app.** `/system/bin/sh` is the image's shell. `am` and `pm` are Bifrost's own client, which talks to the supervisor:

- `am start` and `start-activity` only for HOME, with `--user 0` or `current` and `-f`.
- `pm list packages` (`-f`, `-s`, `-3`, `-U`, a name filter) and `pm path PACKAGE`.
- Everything else fails with an error.

The image's `toybox`, `toolbox`, `awk`, `bc`, `bzip2`, `curl`, `ping`, `cmd`, `dumpsys` and `service` are there too (`COMMANDS` and
`COMMAND_LINKS` in `Tools/Android/android_framework.py`). Left out: `logcat`, `settings`, `wm`, `strace` and `sqlite3`. `setprop` can't set a
property.

**Before app code runs,** the app's process and its children take the steps of `ActivityThread` in its order:

- `bindApplicationMetadata`: package name, data folder and the Java memory limit (192 MB, or 512 MB with `largeHeap`). Without the data folder
  ART writes its start-up image to the top of the root.
- `setupGraphicsSupport`: the temporary folder is the app's cache folder, except in an isolated process.
- `applyDisplay`: size and density for resources and new bitmaps.
- `startApplication`: `Application.onCreate`, then the context for `FontsContract`.
- A child gets the display and the night mode as they are when it starts. Later changes don't reach it.
- Left out: HWUI's shader folder, process start times, `registerSensitiveThread`, preloaded fonts and some StrictMode defaults.

**Process details that apps check:** `/proc/self/environ` shows the original environment block. Every way to ask for the identity of a file in
`/proc` gives the same inode. Terminal ioctls use the kernel's 36-byte `termios`. A vfork runs as a fork. `BIFROST_GUEST_ENV` replaces a
default of the same name, because `Runtime.exec` needs exactly one `PATH`.

## Device services

### App audio, notification, Wi-Fi and power services

Every Java service is a stand-in with a list of the calls it answers (`Framework*.java`). Any other call throws, and the session log names it once
as `SERVICE_CALL_UNSUPPORTED <service> <call>`. `ManagedLauncher --service-inventory` prints each service's calls as `implemented`,
`unsupported` or `unclassified`. A declared call that the image's interface doesn't have is refused at registration. Where the LineageOS
image's interfaces differ from Android 15 r1, the stand-ins follow the image.

- **Audio focus** follows `MediaFocusControl`: losses, restoration, abandoning and a client's death. It's focus within one app, not with other
  programs on the PC. The native `media.audio_policy` and `media.audio_flinger` come from the session's process only.
- **Notification channels and groups** are saved in the app's `.asgard-notifications/channels`, under a file lock. A store the framework can't
  read moves to `channels.unreadable`, and the app starts without channels. Limits: 5,000 channels, 6,000 groups, 8 MiB. See
  [notification permission](#notification-permission-question) and [desktop notifications](#desktop-notifications).
- **Wi-Fi** shows the host's route. Connection details are redacted, scans are empty, and calls that change the radio return false. Wi-Fi and
  multicast locks follow Android's ownership rules and change nothing on the host.
- **Power** has wake locks with owners, counts and callbacks. They don't keep the PC awake.

**Testing the services.** `Tests/Host/ManagedServiceBatch.java` drives them through Android's real managers. No test suite runs it, so do it after a
change to the `Framework*` classes. It takes about 90 seconds and 150 in the interpreter, 60 of them waiting for a repeating alarm:

```bash
python3 - <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, 'Scripts/Android')
from android_managed import build_launcher
build_launcher(Path('/tmp/bifrost-service-probe'), (Path('Tests/Host/ManagedServiceBatch.java'),))
PY
python3 Scripts/Android/test_android_framework.py --services --managed-graphics \
  --probe /tmp/bifrost-service-probe/classes.dex --main-class ManagedServiceBatch \
  --timeout 180 --output /tmp/bifrost-service-jit
python3 Scripts/Android/test_android_framework.py --services --managed-graphics \
  --probe /tmp/bifrost-service-probe/classes.dex --main-class ManagedServiceBatch \
  --mode interp --timeout 300 --output /tmp/bifrost-service-interp
python3 Scripts/Android/test_android_framework.py --services \
  --probe /tmp/bifrost-service-probe/classes.dex --main-class ManagedLauncher \
  --probe-arg=--service-inventory --output /tmp/bifrost-service-inventory
```

`--binder-mode local` keeps Binder in one process. `--probe-arg=no-audio-adapter` without `--managed-graphics` checks the case without
Bifrost's audio adapter.

### Common device services

Many Android managers can't be built without their service, and apps then crash on a null. These answer for one app, user 0 and one fixed device:

| Service | What it answers |
|---|---|
| `uimode` | Normal mode; night mode follows the desktop ([colour scheme](#colour-scheme)). An app can't set its own. |
| `permissionmgr`, `permission_checker` | Normal permissions are granted, run-time ones denied, except `POST_NOTIFICATIONS`, which follows the Notifications setting. |
| `batteryproperties`, `batterystats` | The PC's [battery](#battery), or a full one on mains. No usage measurements. |
| `media_metrics` | Random session ids. Reports are dropped. |
| `locale` | The app's own locales are empty, the system's come from the configuration. Setting another app locale is unsupported. |
| `legacy_permission` | Device identifiers and phone numbers are denied. |
| `auth` | No biometric sensor and no screen lock. |
| `usagestats` | Every app is active, and there is no history. Calls that change tracking need a system permission. |
| `netstats` | No counters for each app: summaries are empty and `TrafficStats` says `UNSUPPORTED`. |
| `vibrator_manager` | One vibrator: the PC's gamepads ([rumble](#rumble)). |
| `trust`, keyguard calls of `window` | No lock screen, never locked. |
| `clipboard` | Shared with the desktop ([desktop clipboard](#desktop-clipboard)). Reading needs the window's focus, and it clears after an hour. |
| `alarm` | At least 5 s ahead, repeats at least 60 s apart. Exact ones follow the target SDK's permission rule. An alarm never starts a stopped app. |
| `account` | See [Google accounts](#google-accounts-and-sign-in). |
| `media_session` | The app's own sessions, with their controllers, up to 100. Other apps' sessions and media keys aren't modelled. |
| `location` | Only the passive provider, which has no source. |
| `appwidget` | No home screen: no widgets, and pinning isn't supported. |
| `role` | No roles are defined. |
| `shortcut` | No launcher: reads are empty and publishing is unsupported. |
| `uri_grants` | Keeps no grants. Taking a persistable one is a `SecurityException`. |
| Do Not Disturb | Always off. Policy changes are unsupported. |
| Running services | `getRunningServices` lists the app's own, from the main process only. |
| Camera | None (`config.disable_cameraservice=true`), and no camera feature is declared. |
| `servicediscovery` | A network where nothing answers: no service is found, and registering fails. |
| `telephony.registry` | No modem. Listeners are kept and never called. |

**Toasts** (`FrameworkToasts`) show one at a time for 2 or 3.5 seconds. A custom toast draws itself; a text toast is a window with the framework's
layout. `cancelToast` and `finishToken` are answered. Limits for background toasts aren't modelled.

**Settings screens** don't exist. An `android.settings.*` Intent ends with `START_ABORTED` instead of an exception, because every phone has them.

### The realm's service root

A realm's media services run from a root of their own in `~/.cache/bifrost/media-roots/`. It links the read-only partitions' files and copies the
rest. `BIFROST_ROOT_READONLY` keeps the services from changing a linked file. Stopping the realm ends them with SIGKILL and removes the root,
and each start removes roots whose broker is gone.

### RenderScript and audio effects

RenderScript runs on its CPU driver. Intrinsics such as blur work. Script kernels need the compiler `bcc`, which isn't provided. Audio effects load but
none exist, so `new Equalizer` throws, which apps expect on some phones.

### Time zone

`load_android_properties` sets `persist.sys.timezone` from the host at each start (`Properties/HostTimeZone.cpp`). A saved
`property.persist.sys.timezone` wins. It takes the first of: `TZ` if it names a zone, the `/etc/localtime` link, `/etc/timezone`,
`/etc/sysconfig/clock`, and a zoneinfo file identical to a copied `/etc/localtime`. Otherwise it's GMT. The property area's serial must not
be 0, or every cached property in Bionic reads as empty. `make test-host-timezone` checks it.

### Managed time conversion

**Settings → Compatibility → Time conversion** applies at the next launch. Only the apps that
[compatibility.json](../../../Scripts/Android/compatibility.json) names (Melon Sandbox, Solar Smash and Subway Surfers) use **Fast**
(`inverse-v1`) by default. Others use **Stock**, and a saved choice wins. Native Activities don't use it.

~~~sh
asgard config com.studio27.MelonPlayground bionic_time stock    # opt out
asgard config com.studio27.MelonPlayground bionic_time --reset  # follow the app default
asgard status com.studio27.MelonPlayground                     # last session, not next launch
~~~

Fast changes how Bionic's `mktime` searches, not the clock or the time zone. It helps apps that convert times again and again. If the part is
missing, damaged or built for another `libc.so`, `linker64` or time zone data, the app gets Stock; the log and `asgard status` say so.
Staging replaces the app's private link, never the shared image, and keeps its data.

It isn't downloaded or in Git. To build it from a trusted Android 15 `aosp_arm64` tree (Soong graph, host tools and Clang r536225):

~~~sh
python3 Tools/Android/android_bionic_time.py --build /absolute/path/to/aosp
python3 Tools/Android/android_bionic_time.py --check
~~~

The [builder](../../../Tools/Android/android_bionic_time.py) patches a copy of
[Bionic 8d67ca89](https://android.googlesource.com/platform/bionic/+/8d67ca893c1523eb926b9080dbe4e2ffd2a27ba1/) with
[this patch](../../../Tools/Android/BionicTime/Bionic-inverse-prefix.patch) and checks it against an unpatched control. `--copy-from` reuses a
verified build. The result is `build/android-bionic-time/{libc.so,NOTICE}`, which the installer and the AppImage take along.

### The image's build fingerprint

The image's fingerprint is 96 characters, over Bionic's limit of 92, so the old way to read it returns an error, as on a phone with this image.
Bifrost leaves it and replaces only the `ro.product.*` identity.

## Files and media

### Saved pictures and downloads (MediaStore)

`FrameworkMediaStore` serves the `media` authority for two collections, `images` and `downloads`, in every app process.

- **Names and folders** follow MediaProvider. Pictures go under `DCIM/` or `Pictures/`, downloads under `Download/`. A taken name becomes
  `name (1).ext`.
- **Queries.** An app sees what this process inserted or found. The one search that works is by `_display_name`; it also finds files of earlier
  launches. An item's id is its file's inode number.
- **Publishing.** A finished item goes to the supervisor (`publish_media`), which hard-links it into `~/Bifrost/Pictures/<app>/` or
  `~/Bifrost/Downloads/<app>/`, or copies it if a link isn't possible. Deleting the item removes that same file there too. Removing the app
  doesn't.
- **The app is untrusted.** Only regular files below those folders are published, opened without following symlinks, up to 256 MiB (16 GiB for a
  download). No host file is ever replaced. Never use a symlink for this.
- **The rest** (video, audio, files, other searches, renames, batches) is answered as if no provider existed and logged.

`MANAGED_MEDIA_STORE_OK` in the service batch and `test_media_publish.py` check it.

### Picking photos and files

Android's pickers open the desktop's file window: `ACTION_PICK_IMAGES`, `ACTION_GET_CONTENT`, `ACTION_OPEN_DOCUMENT` and a gallery's
`ACTION_PICK`, also inside a chooser.

- `FrameworkActivities` takes a request only within 5 seconds of an input to the app, one window at a time. Otherwise the app gets
  `RESULT_CANCELED`.
- The supervisor (`android_document_import.py`) runs the window in its own process and copies each file. The app gets descriptors of the copies, never
  of the originals, because `/proc/self/fd` can reopen one for writing. It sees the name, size and type, not the path.
- `FrameworkDesktopFiles` serves them read-only as `content://org.bifrost.desktop/file/<id>`.
- Limits: 100 files at once, 16 GiB each, for as long as the app runs. Choosing a folder, taking a photo and writing back aren't supported.

### MediaPlayer and SoundPool

The broker runs `bifrost-media-resource`, which starts `MediaPlayerService` and the resource manager from the image's libraries, or the image's own
`mediaserver` if it has one. `MediaPlayer`, `MediaMetadataRetriever` and `SoundPool` then use Android's real player and codecs.

### Host media decoding

Apps use Android's real MediaCodec and Codec2. The LineageOS image has no vendor partition, so its own software decoders (`c2.android.*`) run in the
emulator. An image with the Goldfish codecs can decode on the host instead.

- **Provisioning.** `Tools/Android/android_codecs.py` takes the codec APEX and its libraries from the image. The daemon has linker namespaces of its
  own. In one flat namespace two copies of some libraries would load.
- **Who runs it.** The Binder broker owns the services (`Media/CodecServices.cpp`): resource manager, extractor and the codec stores, each under its
  Android uid. One that doesn't register in 30 s is ended. After four failures in a row it's given up. A realm from an older emulator is
  `incompatible`: stop its apps, then `realm stop` and `realm start`.
- **Host decoders.** `bifrost-emu --media-capabilities` tries VP8, VP9, AVC and HEVC with FFmpeg on the CPU and the graphics card. Only what passes is
  offered, and only to an image with a codec catalog. `BIFROST_MEDIA_BACKEND=auto|cpu|gpu` chooses, `BIFROST_MEDIA_TRACE=1` logs, and
  `USE_MEDIA=0` builds without FFmpeg.
- **Goldfish transport** (`GoldfishMedia.cpp`): a sealed memory arena with a bounds check on every offset. The guest's work address is returned and never
  followed. VP8 and VP9 use slice threads only, because the guest module releases each frame's work at once. Their planes are in YV12 order.

**From a decoder to the window.** `FrameworkSurfaces` gives each SurfaceView an opaque `ImageReader` queue that takes any producer: a codec's YUV, a
GPU's RGBA or `lockCanvas`.

- The frame thread takes the newest image, waits for its fence, locks the buffer and passes the planes to the host: op 26 for RGBA, op 25 for YUV. Only
  the visible part is converted. The buffer's transform and a video's rotation are applied.
- HDR and other formats are logged once as `APP_SURFACE_UNREADABLE`, and that surface stops. A region over 64 million pixels or 16384 on an edge is
  skipped (`APP_SURFACE_TOO_LARGE`).
- `-EAGAIN` means that the compositor holds both buffers. The frame or the new position is offered again.
- A Vulkan app's frame is normally on the layer already ([HAL module](#guest-vulkan-hal-module)).
- `FrameworkSurfaces` owns the SurfaceView's life. It removes the view's pre-draw listener and keeps `mHaveFrame` false, or Android would think that the
  surface is lost and destroy it.

**Native windows.** `bifrost_surface_prepare` binds a window to a host surface in the process that owns it. Its size is the holder's size or what the app
set on the window, stretched to the view. Crop and scaling mode don't reach the host.

**EGL on a queue from another process,** such as Firefox's GPU process, or on an ImageReader: `egl_queue.c` gives it a hidden host window
(`OffscreenWindow.cpp`, op 35). Each swap copies the frame through the CPU into the queue (op 36, `SurfaceReadback.cpp`). When frames arrive at
another size than the view's, the surface is made again.

**The window behind.** On Wayland each layer is a subsurface, which shows only if the window itself has a picture. `WaylandBackdrop` gives it one. While the
app starts, that's the app's icon on a dark colour (`android_desktop.start_picture`); after its first frame, or 20 seconds for an app of plain Android
views, it's black. X11 paints black where no layer is ([X11 layers](#x11-layers)).

Not checked: HDR profiles, adaptive streams and reading back what Wayland shows.

## Framework services in detail

### Android Keystore

`FrameworkKeystore` installs the `AndroidKeyStore` provider in every managed process and serves `IKeystoreService` with a KeyMint in software, so
Android's own client classes run unchanged.

- **Keys:** AES (ECB, CBC, CTR, GCM) and HMAC (MD5, SHA-1, SHA-2), generated or imported. Conscrypt does the work.
- **Checks and error codes** follow the reference [KeyMint](https://android.googlesource.com/platform/system/keymint/+/refs/heads/android15-release/common/src/tag.rs)
  and Keystore2: purpose, mode, padding, digest, tag length, nonces, validity dates and usage limits. StrongBox is unavailable.
- **Storage:** `/data/misc/keystore/bifrost-<uid>.json`, replaced as a whole under a lock between processes. It survives a new runtime, and
  `clear-data` removes it.

Keys lie unencrypted in the app's root, and `isInsideSecureHardware()` is false. Not implemented: RSA, EC and 3DES keys, attestation, grants,
wrapped keys and keys tied to a user's unlock. Unsupported calls are logged as `SERVICE_CALL_UNSUPPORTED keystore2`.

### User and idle-policy queries

There is one user: 0, running, unlocked and an administrator (`FrameworkUsers`). Queries follow `UserManagerService`'s permission checks. Creating, removing
or switching users and restriction listeners are unsupported. Doze is off and no app is exempt from it (`FrameworkDeviceIdle`). Battery saver and
low-power standby answer as unsupported or off (`FrameworkPower`). None of this changes how the PC sleeps.

### Settings, PendingIntents and broadcasts

**Settings.** `FrameworkSettings` answers with the defaults of a new phone. `Tools/Android/generate-settings-defaults.py` makes
`FrameworkSettingsDefaults.java` from pinned Android sources; `--check` verifies it. Apps can't write secure or global settings. Writing system
settings needs `WRITE_SETTINGS` and a target below API 23, and only Android's public ones. Values are saved per app in
`/data/system/users/0/bifrost-system-settings.xml`, and a write tells the observers.

**PendingIntents.** `FrameworkPendingIntents` follows `PendingIntentController`. Two are the same if the type, package, Activity, request code, Intent filter,
resolved type, flags and user match; extras don't count. It supports all the flags, mutable sends and cancel listeners.

- They reach Activities, Activity results, services and broadcasts.
- A result for an Activity that isn't resumed waits until it is.
- They live in the process and end with it.

**Broadcasts** go to dynamic receivers and the manifest's. Ordered ones wait for each receiver and pass the result on. Apps can't send protected actions.
Unsupported: broadcast options, sticky broadcasts of apps, and other apps as targets. There is no timeout.

### Android app credentials

An app's uid and gid start at 10000, whatever the PC's user is, and every way to ask agrees: system calls, auxiliary vector, `/proc/self/status` and
Binder. Apps have no capabilities and can't change their ids. This is an identity inside the app's runtime. It gives no file permissions on the host.
ART wants code files that an app loads to be read-only, so the launcher's DEX has mode 0444.

### Software Gralloc5

Graphics buffers come from an allocator service in the realm (`GraphicsAllocator.cpp`) and a mapper in each process (`mapper.bifrost.so`, in
`/vendor/lib64/hw`). `Include/Bifrost/AndroidGralloc.h` is their shared layout.

- A buffer is one sealed memfd with metadata, pixels in rows and an optional reserved part. Each import maps it anew and checks the layout first.
- Formats: RGBA, RGBX and BGRA 8888, RGB 888 and 565, RGBA FP16, RGBA 1010102, R8, BLOB, YUV420 and YV12. `IMPLEMENTATION_DEFINED` means RGBA 8888.
  YUV420 may have an odd size. The EGL import uses the same `bf_gralloc_yuv420_planes`.
- Refused: protected buffers, front-buffer rendering, several layers and vendor usages.
- The mapper waits for fences that come in and returns none, since the memory is coherent. A metadata writer that died gives `NO_RESOURCES`, not a
  hang.

The allocator belongs to the realm, so a cached connection survives another app's exit. After an emulator update, close the apps and restart the realm
(`asgard.py realm stop`, then `realm start`). `GrallocProbe` tests it:

```bash
python3 Tools/Android/build-android-adapters.py
make android-managed-launcher
python3 Scripts/Android/test_android_framework.py --services --managed-graphics \
  --probe build/android-managed-launcher/classes.dex \
  --main-class 'ActivityProbe$GrallocProbe' --output /tmp/gralloc-jit
```

### Provisioned framework

`Tools/Android/android_framework.py` takes `app_process64`, the boot jars, the APEX libraries, resources, fonts and properties from the pinned image and
checks each by digest. Every boot APEX gets a linker namespace that leads to the same libraries, so there is only one ART. That isn't the isolation of a real
phone.

### Optional URI boot image

An optional framework whose `UriCodec` decodes single ASCII bytes directly. Other input still uses Android's code. It needs the image archive and a JDK:

```sh
python3 Tools/Android/android_framework.py --build-uri
BIFROST_ANDROID_URI=1 python3 Scripts/Android/asgard.py run com.example.game
```

For the installed library, close the game first and add `--state-root "${XDG_DATA_HOME:-$HOME/.local/share}/bifrost/android"`. Without the variable the next
launch goes back to stock. The app's data stays. The [history](../../archive/ANDROID_RUNTIME-history.md#integrated-uri-boot-image) has measurements.

### Shared libraries and the device configuration

Five jars that the image declares as shared libraries are provided (`org.apache.http.legacy`, `android.test.*`, `javax.obex`).
`FrameworkSharedLibraries` resolves an app's `<uses-library>` entries, and adds `org.apache.http.legacy` for a target below API 28. A missing one is
logged (`APP_SHARED_LIBRARY_MISSING`) and the app still starts. Not done: libraries for system packages, and `uses-native-library`.

The device has a finger touchscreen, no hardware keyboard, no navigation device and OpenGL ES 3.0 (`FrameworkDisplay.globalConfiguration`).

## Input

### Input reaches windows through their input channels

Each window has Android's own input channel, and the launcher is the sender. Events go to the channel of the window under the pointer or with the focus, and
the window answers when it's done. That order matters: fallback keys, the next event of a gesture and Back wait for the answer.

- `FrameworkWindows` chooses the window, and `ViewRootImpl` runs its own stages on the window's thread. A slow window drops nothing: its events wait in `Channel`.
- A key waits until every earlier event is done, since one of them may move the focus.
- A key leaves touch mode and a touch enters it. Outside touch mode Android tints the focused view, which in a game is the whole picture, so
  `ManagedLauncher.hideFocusHighlight` turns that off in games.
- An event that no window takes goes to the Activity, where Android would drop it.
- `Guest/Android/Managed/Stubs/` declares the two hidden classes that this needs, for the compiler only.

### Host text input

An editor with a live `InputConnection` gets a session with the host's text input (op 20).

- The desktop's own input method makes the text, so layouts, dead keys and CJK composition work. Text arrives in order with the keys and goes through
  `commitText` and `setComposingText`. A command for a text field that has changed since is dropped.
- A key that made text isn't sent as a key too. Backspace, Delete, arrows, shortcuts and Enter stay keys.
- Enter in an editor that names an action calls `performEditorAction` once, on the press. Multi-line editors, `IME_ACTION_NONE` and Enter with a
  modifier keep the key.
- The composition window sits at the bottom of the app's window. There is no on-screen keyboard.

The virtual keyboard uses Android's `Virtual.kcm`, and gamepads `Generic.kcm`. `Tools/Android/generate-key-layout.py` makes `FrameworkKeyLayout.java` from
them; don't edit it by hand. `BIFROST_TEXT_SCRIPT` feeds keys and text to tests. See
[plugins](ANDROID_WINDOW_PLUGINS.md#text-input-2026-10-20) for the host's side.

### Pointer icons

The mouse reaches apps as a touchscreen, so Android wouldn't ask views for a pointer icon. After each hover, `FrameworkCursors` asks the window's views on
its own thread, and the nearest desktop cursor shows (op 24, [`set_cursor`](ANDROID_WINDOW_PLUGINS.md#pointer-shapes-2026-10-28)). An app's own
bitmap shows the arrow. A drag keeps the shape from before. The first failure turns the feature off (`APP_CURSOR_UNAVAILABLE`).

### Gamepads

A pad looks to apps like an Xbox 360 pad on Android 15. The [plugin page](ANDROID_WINDOW_PLUGINS.md#gamepads-2026-11-06) has the host's side.

- **Ids.** Device ids count up from 2 and aren't used again. 1 is the window's keyboard and touchscreen. Controller numbers start at 1.
- **Buttons** are keys with the source `KEYBOARD|GAMEPAD`. **Axes** are `SOURCE_JOYSTICK` moves. A resting stick's wobble is dropped, because some
  games read any motion as a touch. A motion that isn't delivered yet takes the newer state.
- **Triggers** are on `LTRIGGER`/`RTRIGGER` and also on `BRAKE`/`GAS`, which Unity reads. Pads that aren't Microsoft's get the keys `BUTTON_L2` and
  `BUTTON_R2` as well.
- **Device list.** `FrameworkGamepads` lists the pads beside the virtual keyboard and the touchscreen. Pads that are connected at the start are in the first
  list; an early "added" message crashes Godot. A new display size renews the touchscreen's entry.
- **Fallbacks.** A button that the app leaves unhandled becomes another key: B is Back, A, Start and the stick clicks are the D-pad's centre, X is Delete, Y
  is Space, Select is Menu. Home isn't sent. Held buttons repeat.
- Motion goes to the focused window. Android turns what nobody handles into D-pad keys.

Not implemented: back paddles, remapping, joystick motion for popup windows, and pads in an app that opens no window.

#### Touch cursor

For apps that only take touch, `Window/PadCursor.hpp` turns a pad into a pointer. The `controller` setting chooses `auto` (Start and Select together switch
it on and off), `gamepad` (never) or `cursor` (on from the start).

- The left stick moves the pointer. The left trigger slows it to a quarter, the right one doubles it. A is the finger, and X a second one that stays in place.
- The events are those of a mouse, so the app sees normal touch. The pointer stays inside the app's picture, goes after four seconds without movement and hides
  the desktop's own.
- B, Y, the D-pad, the shoulders and the right stick still reach the game. When the chord starts, the game gets a release for the button that it has already seen.
- Select and a click of the right stick start and end a [benchmark](ANDROID_APK_REFERENCE.md#benchmarks), except with `gamepad`.

`make test-android-pad-cursor` and `make test-android-sdl-backend` test it.

#### Rumble

A pad that can vibrate has two vibrators: 0 is the strong motor and 1 the weak one (`FrameworkGamepadVibrators`). The newest vibration replaces the one that plays.
Each step is one host call (op 42, [backend](ANDROID_WINDOW_PLUGINS.md#rumble-2026-12-24)).

The phone's own vibrator plays on every pad that can vibrate. It differs from Android on purpose in two ways: `cancel` stops the pads, and effects such as
`EFFECT_CLICK` play the image's patterns. It's there without a pad too, because apps ask only once.

Not implemented: haptic feedback of views, compositions, vibration from an app's other processes, and trigger motors.

### Input methods

`FrameworkInputMethod` is the `input_method` service. No Android keyboard is installed: lists are empty, showing the keyboard returns false, and its height is 0.
Clients, displays, users and packages are checked as on Android. Text comes from the [host session](#host-text-input). `ActivityProbe$InputMethodProbe` tests it
with `test_android_framework.py --services`.

## The Java framework and its services

### Android 15 framework probe

A small program checks that the framework itself starts, in both engines:

```bash
python3 Tools/Android/android_framework.py
mkdir -p build/framework-probe/classes
javac --release 8 -d build/framework-probe/classes Guest/Android/Probes/FrameworkProbe.java
java -cp Tools/android-tools/d8.jar com.android.tools.r8.D8 --min-api 26 \
  --output build/framework-probe build/framework-probe/classes/FrameworkProbe.class
python3 Scripts/Android/test_android_framework.py --mode jit --timeout 150
python3 Scripts/Android/test_android_framework.py --mode interp --timeout 150
```

`--services` adds the Binder service registry, `--library` a JNI library for the probe, and `BIFROST_BINDER_TRACE=1` logs Binder calls. Logs are in
`build/android-framework-results/`.

**What ART needs from the emulator:**

- **Page 0 stays unmapped.** ART turns the fault into a `NullPointerException`.
- **Shared and private file mappings** have real host mappings behind them, so all aliases of a file agree, and `MADV_DONTNEED` loads its bytes again.
- **`/proc/self/maps`** lists every mapping with its real permissions, without overlaps. Bionic finds the main stack there.
- **`madvise` errors** are the kernel's. ART clears its memory itself only after `MADV_REMOVE` fails with `EINVAL`.
- **The garbage collector** moves pages with `mremap(DONTUNMAP)` and fills them from a userfaultfd, in SIGBUS mode, while other threads run. Every range it
  registers is registered with the host's userfaultfd too (`HostUserfault.cpp`), and no thread sees a moved page before its data has arrived. Without a host
  userfaultfd every access keeps its check, and a thread can still lose a write to the move. ART picks this collector from
  `ro.dalvik.vm.enable_uffd_gc`.
- **Native threads and Java Binders.** The services are Java objects in the app's process, so a native thread can reach one directly.
  `libbifrost-binder-attach.so` attaches such a thread to ART for the call, and `AChoreographer_getInstance` does it for its owner.
- **`ANativeWindow` handles are Bifrost's.** Every function that takes one needs an adapter; the platform's own would follow it as a pointer.

### Managed framework service modules

`FrameworkServices.java` registers the services, `FrameworkPackages.java` has the packages, and `FrameworkConnectivity.java` the network.
`ManagedLauncher` keeps the Activity's life, windows, input and native services. `make android-managed-launcher` or `make android-provision` rebuilds the
launcher after a change. An app launch never compiles: if the launcher doesn't match its sources, the launch stops and names the command.

**Packages.** An app sees itself, the system packages and what its queries' flags ask for. Replies are copies, so an app can't change the service's state.
Switching a component on or off lasts until the process ends. `android` is the framework's own package with the image's certificate.

**Features this device doesn't have** answer as Android does on such a device:

- There is no lock screen, and the screen never turns off. The volume is fixed, and the desktop sets the loudness.
- No sensors in input devices, stylus, GNSS, geocoder, sync, picture-in-picture (`IllegalStateException`) or second display.
- `finishActivityAffinity`, `isTopOfTask` and `shouldUpRecreateTask` follow the app's one task.
- Notification importance follows `POST_NOTIFICATIONS`. The network is always active.
- Free space is the data volume's, less Android's reserve. Nothing is set aside.

`FrameworkPackageContractTests` in `test_android_package.py` and `absentFeatures` in the service batch test this.

### Managed Android Service execution

`FrameworkServiceRuntime` runs started and bound services through Android's real `ActivityThread`, in the app's main process or in another one.

- Starting, binding, rebinding and stopping follow `ActiveServices`: one instance, start ids that go up, and bindings that differ by Intent filter. A bound service
  lives until its last client is gone.
- When the Activity ends, the process stays until its started services have stopped. Closing the window ends them, with up to 10 seconds to finish
  (`SERVICE_SHUTDOWN_TIMEOUT`).
- **Other processes** come from the host's supervisor (`FrameworkProcessRuntime`). Isolated ones get a uid from 99000 to 99999. That's no sandbox on the host.
- A child's calls go through the session's process, which checks its key, pid, uid and permissions. Isolated callers can't start or bind anything.
- The app learns of a child's end only from the death notice of its lifetime Binder. Keep that `BinderProxy`.

Not modelled: restarting a sticky service after its process died, limits for background work, and services of other apps outside the provisioned packages.
`PackageTests.test_managed_service_execution` tests it.

### Managed JobScheduler

`FrameworkJobs` runs an app's jobs while its process lives: constraints, deadlines, backoff, periodic jobs, work items, content triggers and jobs that are
saved for the next launch. Limits: 150 jobs, four at once. The device counts as plugged in, and as idle when the window is closed. Work items aren't saved.
Quotas, Doze and scheduling across apps aren't modelled.

### APK call and stall tracing

`--trace-apk` records what an app asks of the framework. It's off in normal launches:

```bash
python3 Scripts/Android/android_package.py run com.example.game --timeout 240 --trace-apk
python3 Scripts/Android/android_package.py run com.example.game --trace-apk activity
```

| Mode | Records |
|---|---|
| `calls` (default) | Every framework call with its thread, time, result and caller, and the threads' stacks every ten seconds |
| `activity` | Only the three Activity interfaces, with a report of failed and unfinished calls (`activity-api-report.txt`) |
| `methods`, `sample` | Java and JNI methods for a while, all of them or every 10 ms (`--trace-after 45 --trace-duration 15`) |

Each session has a folder in `managed/traces/apk-trace-*` with `calls.jsonl` (up to 64 MiB) and `summary.json`. Start with `calls`; method tracing changes the timing.
No trace sees native code inside the game. A call in the catalogue isn't proof that the app uses it.

## Display

### Managed display enumeration and listeners

There is one display, 0, with one mode at the display clock's rate: the rate of the monitor that the window opened on. Moving the window or asking for another
mode doesn't change it. `FrameworkDisplay` tells listeners about a new size before the window uses it, once for each change. The natural size is the first
one and stays. HDR is unsupported. Brightness, mirroring and virtual displays need privileges and throw. `FrameworkDisplayContractTests` tests it.

### Framework display events

`SurfaceFlingerAIDL` gives each `DisplayEventReceiver` its vsync events over a socket pair, so Android's own libgui and Choreographer run unchanged. The same
clock drives the NDK's `AChoreographer` and the pace of frames.

- **Rate.** The host reads the monitor's refresh rate when the window opens, and the launcher takes it over before the app starts. It's at most 240 Hz; a faster
  monitor runs at a whole fraction (360 Hz gives 180). It's 60 Hz if the rate isn't known. The Frame rate setting can fix it at 60 Hz
  (`BIFROST_ANDROID_REFRESH`, `Window/DisplayRefresh.hpp`), which is exact for games capped at 60 or 30.
- **Events** have the image's size of 224 bytes; libgui ends the process on a shorter one. Times are estimates of a virtual display, not the compositor's.
- Connections for single layers, compositor transactions and mode changes are unsupported.

## Windows, layers and surfaces

### Framework windows and SurfaceViews

Every window of an app goes through `FrameworkWindows`: Activities, dialogs, popups and toasts.

- **Size and place** follow `WindowLayout.computeFrames`, without insets. A sub-window counts from its parent's frame and moves with it.
- **Order** is by type, then by Activity, with the Activity's own window lowest and sub-windows by sub-layer, whatever the order they came in.
- **Touches** go to the topmost window under the first finger, or to a modal one, and the whole gesture stays there. Keys go to the focused window. There's
  exactly one, chosen again when windows come, go, change or stop.
- **Stopped Activities:** their windows have no layer, no focus and no touches.
- **Host layers** are stacked with op 19. Op 9 makes a solid dim layer, op 10 removes a popup, and op 34 shows a software window's picture. See
  [window plugins](ANDROID_WINDOW_PLUGINS.md).
- The log has `APP_POPUP_ADDED`, `_SHOWN`, `_HIDDEN` and `_REMOVED` for every window. Window animations aren't played.

**SurfaceViews.** There is no SurfaceFlinger surface behind the window, so `FrameworkSurfaces` does what `SurfaceView.updateSurface` would. A view has a host
surface while it's attached, shown, not empty, and its window is visible.

- After each layout pass, new views get `surfaceCreated` and `surfaceChanged`, a new size `surfaceChanged`, a new format a new surface, and hidden or
  removed ones `surfaceDestroyed`.
- Surfaces lie below their window, which has a hole there. `setZOrderMediaOverlay` puts one above the others, and `setZOrderOnTop` above the window.
- libgui also sends empty transactions to the old `SurfaceFlinger` service. It's there only to accept those.

**Resizing.** The Activity's configuration has the window's bounds; without them new dialogs measure 0 by 0. Each resize also clears the cache of
`ViewConfiguration`, which assumes that a display never grows.

### OpenGL ES 1

An app that asks for version 1, or for no version, gets a desktop OpenGL compatibility context (`GraphicThunk/Gles1Contexts`), because Mesa can refuse ES 1.

- `gles1_fixed_function.c` converts what desktop OpenGL doesn't have: fixed-point calls and arrays, byte positions, and `GL_OES_draw_texture`.
- ETC1 textures are decoded on the processor.
- Outside such a context the host drops these calls and says so once.
- Not provided: matrix palettes, point-size arrays, generated cube-map coordinates and `GL_OES_query_matrix`. Such a context can't share objects with an ES 2 one.

Checked on AMD with Mesa only.

### X11 layers

X can't blend or scale windows over each other, so `Window/X11Layers` keeps every layer off screen and draws them into the SDL window itself, on a connection and
thread of its own.

- EGL surfaces are redirected child windows, and XDamage reports new frames. Every change is drawn bottom to top into a back picture and copied at once.
- libXrender, libXcomposite and libXdamage are opened at run time. Without them there are no layers, and a line says so.
- **Resizing** waits for the app's picture through the Sync counter (`_NET_WM_SYNC_REQUEST`), for 100 ms the first time. An app that is too slow isn't waited for
  again until it has caught up. Without libXext the picture follows the window's edge late.
- A buffer's transform isn't applied.

`make test-android-x11-layers` tests it on a real X server. NVIDIA and a plain Xorg session haven't been tried.

### SurfaceView layers are clipped to what shows

`FrameworkSurfaces` asks each view for its visible rectangle and, for video, converts and shows only that part. A view scrolled out shows a transparent pixel.
`APP_SURFACE` has `clip=` then, and `APP_SURFACE_FRAMES` reports frames and times every 10 seconds. Frames are handled on the `SurfaceFrames` thread. A view
that a game draws into with OpenGL is placed whole, not cropped.

### YUV conversion kernel

`Surface/Yuv420.cpp` converts video frames to RGB for SurfaceViews (op 25) and for TextureViews, when an image is bound to a texture. It reads the planes in place, with
BT.601, 709 and 2020 in limited or full range, and scales to the nearest sample. The AVX2 version gives the same bits as the scalar one, which is the definition.
`make test-android-yuv420` tests both.

### Taken window surfaces and input queues

An Activity that calls `takeSurface()` and `takeInputQueue()`, as every `NativeActivity` does, draws its window itself.

- `FrameworkSurfaces.updateTaken` gives it a host surface of the window's size and calls its callbacks in Android's order. Bifrost draws nothing for that window.
- Its input queue gets keys before the keyboard and everything after it. Views get what the native code leaves.
- The managed `libandroid.so` adapter passes `AInputQueue_*`, `AInputEvent_*`, `AKeyEvent_*` and `AMotionEvent_*` to the image's library, because these are
  the framework's own objects. Only the native-only path uses the host's versions.

### Default bitmap density

The launcher calls `Bitmap.setDefaultDensity` with the window's density. Without it, icons draw at half size.

### View dump on demand

`touch <state>/<package>/managed/rootfs/data/local/tmp/bifrost-dump-views` while the app runs writes an `APP_VIEW_DUMP` line for each visible `ImageView`: size, place,
drawable, scale type and density.

### Colour scheme

The app's night mode is the desktop's colour scheme. The launcher reads it before it builds any configuration (host call 27) and prints `APP_THEME dark|light`. A
change while the app runs comes as an event and is a configuration change, so Activities that don't handle `uiMode` start again.
`BIFROST_ANDROID_THEME=light|dark` fixes it. Apps can't set the opposite mode for themselves.

## The desktop and the app

### Desktop clipboard

Plain text and pictures go both ways while the app's window has the focus. The `clipboard` setting turns it off (`BIFROST_ANDROID_CLIPBOARD=0`).

- **Desktop to app.** New text arrives as an event, and the launcher takes it with host call 31. A picture isn't read until the app opens its Uri (call 37).
- **App to desktop.** `setPrimaryClip` in the process with the window (calls 32 and 38). Clearing the app's clip clears the desktop's only if it still holds the
  app's.
- **Order.** A copy in the app wins over desktop text that it hasn't taken yet. A copy without focus is dropped.
- **Limits.** Text up to 256 KiB without a NUL, pictures as PNG up to 64 MiB. No HTML or files. Text beside a picture wins.

### Notification permission question

`POST_NOTIFICATIONS` is the one permission that the user answers. The `notifications` setting is `ask` (the default), `allow` or `block`, and every permission
service goes through `FrameworkPackages.checkPermission`.

- **State.** `FrameworkNotificationConsent` starts from `BIFROST_ANDROID_NOTIFICATIONS`. At `ask`, the session's process looks at the saved answer every five
  seconds at most. A child process keeps what it started with.
- **The question** shows over the Activity that asks for the permission. An app for Android 12 or older is asked once, after it makes a channel. Back denies without
  saving.
- **The host decides.** It saves only `allow` or `block`, and only while the setting is `ask`. Until then the app's own code could answer for itself, because it
  runs in the process that holds the supervisor's token.

### Desktop notifications

`FrameworkNotifications.post` hands an allowed notification to `FrameworkNotificationRelay`, which sends it to the supervisor from a thread of its own.
`android_notify.Notifier` shows it through `org.freedesktop.Notifications`, over one connection that lasts for the session.

- **What is sent:** title, text, importance, time limit and up to three buttons. Buttons that need typed text are left out. Ongoing, no-clear,
  foreground-service and group-summary notifications stay off the desktop. Long tags end in a digest. Of several waiting requests for one notification only the latest
  is sent.
- **What goes by itself,** as on Android: a channel's notifications with the channel or its group, a group's with its summary, and one with a time limit when it's
  over. An app has at most 50.
- **Answers** come back with the app's next `poll_task` (every 100 ms) to `FrameworkNotifications.fromDesktop`. A click brings the window forward and opens the
  notification. A button sends its own Intent. Dismissing sends the delete Intent; running out on the desktop sends nothing.
- **Coming forward** uses the desktop's activation token on Wayland. Without one, a hidden window is hidden and shown again.
- **The host decides.** It checks every field, removes control and direction characters, and escapes markup. It shows one update a second for each notification, ten at
  a time and thirty a minute, and only while the setting is `allow`.
- **Failures** are logged once (`ASGARD_NOTIFY_UNAVAILABLE`). Three in a row turn notifications off for the session.

Not done: typed replies, pictures in notifications, notifications from child processes, and reminders for after the app has closed. GNOME, dunst and X11 haven't been
tried.

### Window visibility

When the window can't be seen ([plugin](ANDROID_WINDOW_PLUGINS.md#visibility-2026-11-07)), the Activities pause and stop, and they resume when it's visible again.
Input is dropped meanwhile.

- `run_in_background` keeps the app running when its window is minimised or covered. Its frames must not wait for a window that nobody sees, so Vulkan drops a
  frame after 100 ms without an image.
- The Activities stop before the window is hidden, as on Android.
- On Wayland the host's swap interval is 0 (`paces_without_host`), because Mesa waits forever for a hidden window. `present_deadline` paces the frames.
- KWin reports a minimised window only after its animation. `APP_WINDOW_VISIBILITY` logs our part of the time.

### Fullscreen and remembered size

**F11** toggles borderless fullscreen and never reaches the app.

The window's size, and whether it was maximised, are saved for each app in `launcher-window.txt` beside its settings (`BIFROST_ANDROID_WINDOW_STATE`,
`Window/RememberedSize.hpp`). It's written when the user closes the window and again when it closes. Position and fullscreen aren't saved.

- A window that closed maximised opens maximised before the app starts, so the app's first size is the one it keeps. Some games lay out their first screen only
  once.
- Any other size is applied after the window is open, as if the user had dragged it. A fixed panel keeps its size and is fitted in.
- Google's windows have no saved size and open light.
- On Wayland the backdrop is committed on every window event. Otherwise a new state of the same size never takes effect.

`make test-android-window-size` and `make test-android-sdl-backend` test it.

### Window shape

An Activity opens portrait only if its manifest asks for it, otherwise landscape. The window is fitted to the work area once, after the compositor's first answer.

- **Fixed-size apps** have a panel that is scaled and centred in any window, with black bars beside it. Touch goes back through the same fit. The window isn't
  locked to the panel's shape, so it can be tiled.
- When such an app turns, the panel turns inside the window. The `rotation` setting (`BIFROST_ANDROID_ROTATION=reshape`) reshapes the window instead.
- The manifest's maximum aspect ratio limits the panel (`APP_MAX_ASPECT`).
- **Resizable apps** that ask for an orientation are locked to that shape, since their display follows the window.

#### The Window setting and resizing

Most games don't say whether they can be resized, which Android reads as yes. The `window_mode` setting is `resizable` (the default) or `keep`
(`BIFROST_ANDROID_WINDOW_MODE=keep`), which gives any app a fixed panel. `compatibility.json` sets `keep` for games that draw wrongly after a resize, such as
Doki Doki Literature Club, Geometry Dash Lite and Family Island.

#### The Resolution setting

Many games take their drawing size from the display at the start. The `resolution` setting gives an app a fixed panel with that short side, in the window's shape, and
scales the density with it, so layouts keep their size. It doesn't sharpen an app that draws smaller inside.

#### Activity relaunch

After a resize the launcher computes the configuration again and gives it to every Activity. As on Android, one whose manifest doesn't handle a changed field is made
again with its state, retained instance and Intent. Others get `onConfigurationChanged`. Small size changes that no resource of the app cares about don't count. A
stopped Activity takes the change when it comes back. Not done: `PersistableBundle`, and keeping the window over the relaunch.
`Tests/Host/ManagedRelaunch.java` tests it.

### Native-density play windows

The window opens at 1280x720 desktop units, and the app's display has the real pixels: density is 160 times the desktop's scale. `DisplayInfo`, resources and every
configuration get the same numbers before the app starts.

- Moving to a monitor with another scale changes the pixels but not the app's density.
- Max bounds are the monitor's size (op 12), not the window's. Android derives a drawing limit from them, and with smaller ones big web views don't draw.
- `BIFROST_ANDROID_LOGICAL_PIXELS=1` opens at the desktop's size and 160 dpi, for comparison. Loadable window plugins always do.
- `ANativeWindow_setBuffersGeometry` never resizes the window. On a SurfaceView the buffer is stretched to the view.

## Activities, services and the system

### Activity stack

`FrameworkActivities` runs the app's Activities in one task, in the order of Android's `ActivityThread`.

- **Starting:** the top one pauses, the new one is created and resumed, and then those it covers stop and lose their windows. One under a see-through or floating
  Activity is only paused and stays visible.
- **Finishing:** the result goes to the caller, the Activity below is resumed, and then the finished one is destroyed. An Activity that isn't resumed gets its
  results when it is.
- **Going back to one that's there** (`reuse`): `singleTop`, `singleTask`, `singleInstance` and the flags `SINGLE_TOP`, `CLEAR_TOP` and `REORDER_TO_FRONT`. Task
  affinities and `CLEAR_TASK` aren't modelled.
- **Back** goes to the app's own handling. On the first Activity nothing else happens, because there's no home screen.
- The log has `APP_ACTIVITY_*` lines for each change.

**What an Intent can open:**

| Target | Result |
|---|---|
| The app's own Activities | Open in the app |
| Google Play services | A window of their own ([Google accounts](#google-accounts-and-sign-in)) |
| Web and Play Store links | The desktop's browser ([web links](#web-links-and-play-store-links)) |
| A picture, video, sound, PDF or text that the app saved | The desktop's program for it, or else its folder (`open_media`) |
| Anything else | `ActivityNotFoundException`, as on a phone without such an app |

A PendingIntent of another process works only if it opens Play services. Everything else returns `START_CANCELED`.

**Permissions.** `requestPermissions` gets its answer at once: normal permissions as granted at installation, `POST_NOTIFICATIONS` from the
[setting](#notification-permission-question), the rest denied.

**Keys.** The mouse's side buttons are Back and Forward. `back_key` names the key for Back (Escape by default). `enter_key` can send Enter as `dpad_center` or
`button_a`, for games with a cursor of their own; text fields still get Enter.

**Other answers:** an app sees only its own task and its own memory use. There is one built-in speaker. `/storage/emulated/0` is the only volume.
`PackageTests.test_managed_activity_stack` tests this section.

### Foreground services and notification posting

`FrameworkServiceRuntime` keeps each service's foreground state as `ActiveServices` does: the type has to be in the manifest, and Android's own policy checks its
permissions. `stopForeground` on a service that isn't in the foreground does nothing. Calls from a child process go to the session's.

A notification is dropped if its channel doesn't exist or is switched off, or if the app may not post. Only a foreground service's own notification carries
`FLAG_FOREGROUND_SERVICE`, and the app can't cancel it or delete its channel.

Not modelled: the deadline for `startForeground`, limits for starts in the background, time limits for services, and a list of notifications across processes.

### Battery

`FrameworkBattery` reads the PC's battery and chargers from `/sys/class/power_supply` every 30 seconds and sends Android's broadcasts when something changes, such as low
at 15%. The batteries of mice and headsets don't count. A PC without a battery is a full phone on mains. There are no time estimates.

### App ops and missing content providers

`FrameworkAppOps` is the app-ops service. `checkPackage` compares a package with its uid as Android does.

## Sound

#### AudioTrack playback

`media.audio_flinger` makes tracks for Android's own `AudioTrack`, and `Guest/Android/Adapters/audio_track.c` plays them, each through one AAudio stream.

- **Streaming tracks** share a control block and a ring buffer with the app in one memfd. The server ports AudioFlinger's `ServerProxy`: start threshold, flush, stop, pause
  and underruns. Missing frames are silence. Fast, offload, direct and non-PCM tracks are refused.
- **Static tracks** (`MODE_STATIC`, and SoundPool) bring their own buffer, which is mapped read-only after its size is checked. Loops and positions work as in Android.
- **Changing the rate** later resamples in the server. The host's stream keeps its rate.
- The app waits on a futex in the shared pages, so shared file mappings use host futexes.
- An AAudio stream without a format is float. The callback's buffer has room for 32-bit samples even for a 16-bit stream, because some apps write those.

Not implemented: timestamps from the hardware, changes of speed or pitch, volume shapers and effects. `audioTracks` and `staticAudioTracks` in the service batch test it.

#### Managed OpenSL ES

`Guest/Android/Adapters/opensles.c` replaces the image's `libOpenSLES.so`. It has the engine, the output mix and audio players that take PCM from a buffer queue (8 to 32 bits
or float, 1 to 8 channels, 8 to 192 kHz), with play events, volume, pan and the Android configuration. Validation and results follow AOSP's wilhelm. Sound goes
through the managed `libaaudio.so`.

Not implemented: playing files or URLs, recording, MIDI, 3D sound, reverb and other effects. Sound that is already in the host's stream isn't flushed by `Clear`.
`Tests/Unit/android_opensles_player.c` tests it.

## The runtime

### Experimental same-image ART bootstrap

ART, Bionic, libcore and the rest come from the [LineageOS 22.2 arm64 GSI](https://sourceforge.net/projects/andyyan-gsi/files/lineage-22-light/) (Android 15, without
Google apps, built by AndyYan). Its gzip image has the SHA-256 `f13a0caafa4c936ffd79a361402c83591b25fc772bd22e57f44a11a5d706b855`. LineageOS is Apache-2.0 and may be
passed on. Google's own system images may not.

- **Download.** Setup takes the files it needs as [one pack](ANDROID_APK_REFERENCE.md#the-android-pack) from our GitHub. Without it, it takes the whole image (1.42 GiB) in parallel from
  SourceForge's mirrors, fastest first. The archive stays in `build/android-media-source` or `BIFROST_MEDIA_CACHE`.
- **Checks.** The provisioner verifies the archive and every file it takes out, and records them in `bifrost-art.json`. Each boot APEX gets a linker namespace, so no
  JNI library brings a second ART.

To build ART's small test root and run a JNI program in it (needs Python 3.11, `debugfs`, `readelf`, Clang, LLD, a JDK 17 and several GiB):

```bash
python3 Tools/Android/android_art.py
python3 Tools/Android/build-android-jni.py --javac /path/to/javac
BIFROST_NO_ASLR=1 python3 Scripts/Android/test_android_jni.py --timeout 60
python3 Scripts/Android/test_android_jni.py --mode qemu   # qemu-aarch64 reference run
```

It needs the markers `ART_LOAD_OK` and `ART_VM_OK` and exit code 0. Results are in `build/android-jni-results/`.

### Pointer tags and page sizes

- Android ignores the top byte of a data address, and so does Bifrost: in loads, stores, atomics, thunks and system calls. Instruction addresses keep theirs. This isn't memory
  tagging (MTE), and no checks are claimed.
- Android apps can't switch on tagged pointers (`PR_SET_TAGGED_ADDR_CTRL` gives `EINVAL`), so Bionic doesn't tag the heap. Linux programs can.
- `munmap`, `mprotect`, `madvise` and the like strip the tag. A private futex keeps it, as on Linux. A fault's `si_addr` has none.
- FrostJIT checks the address first and strips a tag only if that fails. `BIFROST_LAZY_TAG=0` strips first, for comparison.
- Pages are 4 KiB. Files aligned to 16 KiB load fine.

### Startup: parsed-package cache

`FrameworkParseCache` keeps what was read from manifests in `/data/local/tmp/package-cache` of the app's root, which saves several seconds of each start. An entry belongs to the
archive's path, size and time, the query's flags and the image. A rebuilt root takes the old cache along if the sources that make the entries (`PARSE_CACHE_SOURCES`) are the
same. The guest may rewrite it, so it isn't checked like the runtime's own files.

### Main-thread stall reports

`FrameworkStallWatch` prints where the app's main thread is when it hasn't moved for 1.5 seconds:

- `APP_MAIN_STALL <ms>ms at ...` once a second with the Java stack, then `APP_MAIN_STALL_END`.
- After 4 seconds, once, `APP_STALL_THREAD` for each other busy thread. Often the main thread waits for one of them.

It shows Java only. A stall in native code ends in the JNI method that called it. `grep APP_MAIN_STALL` in the session log finds them.

### Web links and Play Store links

An `ACTION_VIEW` with a web address opens the desktop's browser through the supervisor (`open_url`, `xdg-open`). `market://` links and links for the Play Store open the store's web
page. An ad's `/d?id=` link is changed to the public page, because browsers can't open it (`FrameworkLinks.webLink`).

- **Only after input.** A link opens within 5 seconds of a key, touch or text. Otherwise it's unresolved, as on a phone without a browser.
- **The host doesn't trust the app.** It takes only `http` and `https` addresses up to 2,000 characters, one a second, and the same one only once in 30 seconds.
- An Intent that names another app stays unresolved.

**The way back.** After a sign-in the browser opens a link of the app's own scheme. `android_links.register` keeps a hidden desktop entry with the schemes of all installed apps, without
well-known ones (`RESERVED`) and those of other programs. `asgard open-link` gives the link to the running app that has the scheme; of several, the one that opened the browser last. An app that
isn't running gets nothing, and links are never printed. `asgard desktop --remove` takes the entry away.

### Managed APK launcher

`ManagedLauncher` starts an installed app with Android's real `ActivityThread`, `LoadedApk` and `Instrumentation`:

```bash
make android-managed-launcher
python3 Scripts/Android/android_package.py --state-root android-state run PACKAGE
```

The build needs a JDK (`JAVAC=/path/to/javac`) and the provisioned framework. A launch never compiles; stale files stop it with an error.

**Logs.** Each package has `managed/last-run.log` and `managed/last-logd.log`, and a folder for each session. Files keep their newest part: 16 MiB for the app, 4 MiB for logd, 2 MiB each
for Binder and the Zygote, 1 MiB for each child. Sessions older than seven days go at the next start, except the last three and the newest failed one.

**The app's root** is `managed/rootfs`.

- **Shared image.** `runtime_image` builds Android's read-only partitions once in `<state>/.runtime-images`, and every root links its files. `BIFROST_ROOT_READONLY` makes a write there
  fail with `EROFS`, so no app can change what others share. `/data/app` is protected too, with `EACCES` or `EPERM`. `dex2oat` runs without that.
- **Rebuilding** after an update happens in place (`replace_runtime`). `KEPT_DATA` (user data, profiles, keystore, storage, settings and accounts) is never moved. `runtime.json` is
  written last, so an interrupted rebuild starts again. ART's valid files are kept.
- **Checks.** Only the runtime's own files are hashed before reuse. Linking changes a file's times, so `file_digests.relinking` keeps the digests across it. Without it every rebuild
  hashes the whole image.
- Every launch makes the app's data folders if they're missing, as Android's `installd` does.

**The session.** A lock for each package covers the whole session. The supervisor ends its children, returns 124 after a timeout and 130 after an interruption. It moves into a systemd scope of its
own (`app-asgard\x2d<package>-<session>.scope`), so that system monitors list the app by name.

**Names on the network.** `dnsproxyd` answers Bionic's lookups with the host's resolver. The guest's own name is loopback. A lookup of a second or more is logged in `launcher.log`.

**The network** looks like one Wi-Fi network, unmetered, whatever the PC uses, because apps expect Wi-Fi or mobile data. It counts as validated if `https://www.google.com/generate_204`
answers 204. Changes of the PC's network during a session aren't followed.

| Switch | Effect |
|---|---|
| `BIFROST_ANDROID_HOST_NETWORK=0` or `1` | What apps are told about a route |
| `BIFROST_ANDROID_NETWORK_VALIDATED=0` or `1` | Skips the check with Google |
| `BIFROST_ANDROID_OFFLINE=1` | Really offline: only loopback works, lookups fail, and apps are told so. Other machines can still reach a port that the app opens |

**Identity.** The package service returns the APK's real certificates. `ANDROID_ID` is made as on Android from the certificates and a random key in `<state-root>/.settings/user-0.key`. Apps with the
same certificate share it. Another state root, or a deleted key, is another device.

**Permissions.** Only normal permissions are granted, with their levels from the image. Others are denied, except notifications.

**Splits.** Installed files are named in the order of the sorted split names. Launch arguments use the same order, or an app finds the wrong asset pack.

**The window** has the app's own name and icon. [Window statistics](../window-stats.md) are optional.

### Guest Vulkan HAL module

Android's real Vulkan loader looks for a driver at `/vendor/lib64/hw/vulkan.bifrost.so`. `Guest/Android/Adapters/vulkan_hal.c` is that driver.

- **Handles.** The loader writes into every dispatchable object, so the module returns guest objects of two words: the loader's slot and the host's handle. `vulkan_handles.c` owns the commands
  that create, destroy or carry them. The others are generated from `vk.xml` and go straight to the host's thunks. `vkGetDeviceProcAddr` answers NULL for what the host doesn't have.
- It offers interface version 4. Extensions that the host doesn't have are dropped from an instance. Device groups that list their members are refused.
- `graphics_api=opengl` takes the module away.

`vulkan_native_buffer.c` implements `VK_ANDROID_native_buffer`, which the loader's swapchain needs. A frame gets to the screen in one of two ways.

**Drawn on the window.** This is the normal way:

1. Each buffer that the window hands out is stamped with the host's surface. The module reads the stamp in `vkCreateImage`.
2. At the release it waits for the display clock (op 39) and hands the image to the host (op 40).
3. `VulkanWindow` copies it on the app's own queue into a swapchain on the layer and presents it, with up to three frames at once.
4. The buffer is marked as drawn, so `FrameworkSurfaces` only returns it.

If the host refuses a frame, it says why once, and that image is copied from then on. The swapchain goes before the layer and before the device. The buffer holds no pixels, so `PixelCopy` of such a
view is empty. Android runs with `DISABLE_GAMESCOPE_WSI=1`, because gamescope's own layer would hide dialogs.

**Copied.** An `ImageReader` or a surface of another process needs the pixels. The image is read back through the processor at each release. Formats: RGBA, RGBX and BGRA 8888, RGB 565, R8 and RGBA
FP16. `BIFROST_VK_COPY_FRAMES=1` forces this way.

**Compressed textures** that the graphics card can't read:

| Textures | App | What happens |
|---|---|---|
| ASTC | Vulkan | Kept as BC7, converted by compute shaders on the card (`DisplayThunk/VulkanTextures.cpp`) |
| ETC2 | Vulkan | AMD's driver decodes them (`vk_require_etc2`, set for Android). Without that, the same shaders make RGBA8 |
| ETC2, ASTC | OpenGL ES on AMD | Decoded to RGBA8 by compute shaders (`GraphicThunk/CompressedTextures.cpp`). Apps don't see AMD in the renderer's name, because Unity would then decode ETC2 itself |

The switches are in [host integration](../HOST_INTEGRATION.md): `BIFROST_VK_NO_ASTC`, `BIFROST_VK_ASTC_GPU`, `BIFROST_ASTC_THREADS`, `BIFROST_ASTC_CACHE_MB`, `BIFROST_ASTC_STATS` and
`BIFROST_ANDROID_AMD_ETC2`. The rules are in the graphics [`AGENTS.md`](../../../Source/System/Graphics/AGENTS.md). None of this has run on an NVIDIA card.

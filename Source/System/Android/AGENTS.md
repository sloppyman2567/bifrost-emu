# Android host integration

Read the [runtime reference](../../../Docs/Development/Android/ANDROID_RUNTIME_REFERENCE.md) and
[Binder](../../../Docs/Development/Android/ANDROID_BINDER.md) guides for service/ABI contracts (the
[runtime guide](../../../Docs/Development/Android/ANDROID_RUNTIME.md) is the overview).
Guest-side code lives in `Guest/Android/`: native adapters in `Adapters/`,
launchers in `Launchers/`, the managed launcher and Java services in `Managed/`
(services in `Managed/Framework/`). JNI natives bind by class name
(`Java_ManagedLauncher_*`), so keep native methods declared in `ManagedLauncher`.

- Binder receive arenas use a free low-window hole after ART's high reservations.
  Preserve process/realm identity, fd ownership and registry transaction flags;
  host pointers never stand in for cross-process guest pointers.
- Loopers are per guest thread, keyed by CPU tid. Choreographer callbacks run
  through the owner's poll and monotonic frame ticks. Managed Java/native
  consumers must share the image's actual Looper where required.
- The pinned image defines the wire formats. Stand-ins that answer by transaction number (`IAudioFlingerService`,
  `android.gui.ISurfaceComposer`, `IAudioPolicyService`, `IDisplayEventConnection`, `IAudioTrack`, the registry's
  `IServiceManager` in `Services.cpp`) and the byte layouts the host or a stand-in writes (`DisplayEventReceiver::Event`)
  follow LineageOS 22.2, not Android 15 r1. Where the image ships a Java stub, resolve codes from it by name, as
  `AudioService.code` does; otherwise read each method's code from the image's C++ proxy (`Bp*` in its `.so`, the
  constant passed to `transact`) when the image pin changes, and check layouts against the image's `static_assert`s.
  Java stand-ins match the image's AIDL methods by name and read arguments by position. When the pin changes, compare
  the old and new image's dex: every registered interface's signatures (fix handlers whose arguments or return type
  moved, drop ones for removed methods), run `test_android_native_mutex.sh` and `test_android_native_sincosf.sh` (they know Bionic's code by its hash), and compare the
  framework methods that newly reach a method no stand-in answers
  (LineageOS calls `getEnabledConnectivityManagerFeatures` before network requests; the interface is unchanged).
- Device identity: `load_android_properties` sets `ro.product.{brand,manufacturer,model,device,name}` and every
  partition's copy to Bifrost's own (Bifrost, Bifrost Emulator, bifrost), over the image, because nothing here runs
  init's derivation of the plain keys. Keep it the same as `Scripts/Setup/setup-rootfs.sh`. Never report a real
  vendor's device; `ro.build.fingerprint` and the build's type and tags stay the image's, but `ro.debuggable` is 0. Only the user changes it: `debug_ramdisk/adb_debug.prop`
  (saved `property.*` settings, over those of a picked `phone`, `PHONE_DEVICES` in `android_settings.py`) is merged last,
  over the identity, the defaults and the host's time zone, and a plain `ro.product.<field>` there also sets each partition's
  copy the file does not name. `make test-android-properties` covers it. Google's ad SDK serves its test ads when
  `Build.FINGERPRINT` contains `generic` or `emulator` (or `Build.HARDWARE` contains `ranchu`), so on the LineageOS image it does.
- One display clock: the managed `DisplayClock` (`FrameworkNativeServices.displayPeriodNs()`), the NDK
  AChoreographer and present pacing all use boundaries at multiples of
  `AndroidSurfaceManager::vsync_period_ns()` of `CLOCK_MONOTONIC`; a different period on one side puts its grid at
  an unrelated phase. The host sets the period when the window opens (`display_refresh::period_ns`: the backend's
  `display_refresh_hz` up to 240 Hz, or `BIFROST_ANDROID_REFRESH`; `kDefaultVsyncPeriodNs`, 60 Hz rounded, otherwise)
  and Java reads it with window op 30 right after `openWindow`, before any app code. Every `openWindow` call must
  be followed by `setDisplayPeriod(displayPeriod())`, and reported refresh rates come from the period, never a
  literal. `eglSwapBuffers` on an Android window's EGL surface (and a Vulkan present, `vulkan_deadline`) waits
  for `present_deadline` (`PresentPacer::tick_slot`: one frame per boundary, every *n* for `eglSwapInterval(n)`, unpaced
  for 0), as SurfaceFlinger shows a buffer at the next vsync: on-time frames stay on the grid, at up to a frame
  more latency than presenting at once. A frame that missed its boundary by more than `kSlackNs` goes at
  once and takes the next one; never hold it a period, since queueBuffer does not block and timer-paced games
  (Battle Cats sleeps to 1/30 s after each frame starts) lose that time on every late frame.
  `PresentPacer::slot` holds late frames only for a game that draws every second boundary or less often and whose frames are ready at a steady point between
  two boundaries: at most `kLongestHoldNs`, to a point behind most of them. It must give up by itself for a game that moves against the clock or
  misses one boundary when held (a longer freeze is the game's own, such as loading, and must not count), and its goal moves 0.1 ms a frame at most. It works on the boundaries of `vsync_period_ns()`, so the game has to run on the same clock.
  On Wayland the host's own swap interval stays 0 (`paces_without_host`): with one, a swap to a hidden window never returns.
  `test-android-window-backend` covers the deadlines and `android_looper` the shared period.
- Framework service stubs are strict: add the exact observed method contract,
  not a blanket default. Preserve package query filtering/copy isolation and
  per-Activity manifest/requested orientation.
- Device services model one fixed device (see the runtime guide's common
  device services): their answers, the install-time permission grants and the
  configurations must agree. Process, Activity and bind configurations take
  `uiMode` from `FrameworkUiMode.configurationUiMode()`. New `Framework*.java`
  modules go in `LAUNCHER_SOURCES` (`Scripts/Android/android_managed.py`).
- microG (`Tools/Android/android_microg.py`, pinned) is a privileged system
  package set in every managed root: GmsCore UID 19998, Play Store companion
  UID 19999, reserved in `android_sessions.app_id`. `FrameworkPackages` applies
  microG's `fake-signature` rule to both `signatures` and `signingInfo`; keep
  it limited to packages declaring the meta-data and permission. Their
  archives load lazily (`installSystemLazily`): app startup must not pay
  the GmsCore parse. Children get the parent's already parsed snapshots
  (`FrameworkProcessRuntime.SHARED_SYSTEM_PACKAGES`) and the session app as
  a peer package. microG runs in managed children: providers in other
  processes go through `FrameworkContent.acquireRemote` (only the session
  starts processes; children forward), and children install their process's
  providers before `Application.onCreate`. The session links to a child's death at
  `BOOTSTRAP` (`Remote.lifetime`), never later: a child can die before `READY`, and a
  provider waiter may hold a lock the main thread needs, so the death must reach it on a
  Binder thread (`Managed`'s `DyingProvider` case covers it). Keep provider publication to
  names and Binders: holders are rebuilt from the session's manifest records.
  `test_managed_play_services_available` runs Google's own basement check,
  a microG service bind, a GServices query and the chimera lookup. microG's
  `AdRequestService` stub is never bound (`FrameworkServiceRuntime`), so
  Google Mobile Ads uses its local request path; see the runtime guide.
  `FrameworkPackages` parses them under its lock, and the parser asks `permissionmgr`: a service asked during a parse must not hold a
  lock of its own while it asks `FrameworkPackages`. `FrameworkPermissions.manager` takes none (it deadlocked first starts until
  2026-12-31; `test_managed_first_questions_about_play_services_from_several_threads`).
- Provisioning currency: `Scripts/Android/android_provisioning.py` is the one list of what a checkout needs, and a
  finished step counts as missing when its result no longer matches its sources (`launcher_current` in `android_managed.py`
  hashes every Java source and stub, `current`/`input_digest` in `build-android-adapters.py` digest every file the build reads,
  `missing_additions` covers the framework tree). Checkouts only: an installed copy has no sources. A new input to the adapter
  build goes into `INPUTS`, a new launcher source into `LAUNCHER_SOURCES`; the builders skip when current and take `--force`.
  `install-asgard.py` runs that module (as the checkout's owner when root) before it copies, so an update needs no separate
  build command. A framework or ART tree whose manifest is from another image, format or set of codec adapters is deleted and
  provisioned again by `--replace-obsolete` (`android_art.obsolete_reason` / `android_framework.obsolete_reason` judge it from
  the manifest alone; never a current, modified, linked or installed tree), so no update needs a manual `rm -rf`. An app launch never compiles; a stale launcher stops it and names the fix.
- Emulator pairing: an install's marker records the SHA-256 of the emulator build it belongs with (`emulator` in
  `.asgard-install`, from `BIFROST_BUILT_EMULATOR`: the Makefile's `$(TARGET)`, or `/usr/bin/bifrost-emu` in
  `debian/asgard-setup`), and `asgard.py` calls `android_pairing.warn` with its `--emu` before any command but `setup`. It only
  warns. Anything that changes how `bifrost-emu` finds or starts Asgard keeps passing `--emu`; a new way to install the
  emulator must name its binary there.
- Launch path cost (`Scripts/Android`): every SHA-256 goes through `Tools/Android/file_digests.py` (a digest is
  reused while device, inode, size, mtime and ctime are unchanged; never call `hashlib` on installed files
  directly; queue its writes and commit them in short transactions, never hold one open, or every launch beside a
  running app waits out the SQLite busy timeout). Profile merges and the recompiles they ask for run after the session (`optimize_after_session`),
  never before a launch; it stages the profile, sets old artifacts aside and commits only after a successful
  compile, and a launch cancels it through `managed/optimizing.pid` (SIGUSR1) instead of failing on the package
  lock. `launcher.log` records each phase's duration. `DexoptCacheTests` and `test_file_digests.py` cover it.
  microG's packages get a verify compile once per framework, microG version and property set
  (`microg_dexopt`, cached in `<state>/.microg-dexopt`, copied into each root's `system/priv-app/*/oat/arm64`):
  GmsCore's dex is compressed in its APK, and without the vdex every process loading it inflates 48 MB.
  `MicrogDexoptTests` cover it.
- Accounts: `FrameworkAccounts` is Android 15's AccountManagerService for one
  user, one instance per guest process over `FrameworkAccountStore`'s shared
  JSON file (`/data/system/users/0/bifrost-accounts.json`; lock, atomic replace,
  kept across root replacement). The file holds tokens unencrypted: every writer
  keeps it owner-only (guest `fchmod` before the data, host temporary files), and
  `android_package.close_state_to_others` (each install and launch) closes
  `<state>/.google` and app directories to other host users. App code can still
  read its root's copy, because the service is in-process; that is open. Identity is `Process.myUid()`, never
  `Binder.getCallingUid()`: these services are in-process and an authenticator
  serves transactions under the session's uid. Authenticator binds go through
  `FrameworkServiceRuntime.SYSTEM_BIND`; keep it set only around that
  `bindService` call. The session app's uid holds `ACCOUNT_MANAGER` for
  authenticator-side checks. Keep unsupported operations throwing
  (`UnsupportedOperationException`) or answering `ERROR_CODE_UNSUPPORTED_OPERATION`,
  never succeeding silently. `Scripts/Android/android_google.py` runs microG's
  sign-in UI as a session of the provisioned system app (`metadata.system`,
  UID 19998, no dexopt, `runApp` uses the lazily parsed system `PackageInfo`) and
  shares the sign-in through `<state>/.google` (import before a managed launch,
  publish after; microG settings stay per root). Only microG's own app and apps
  allowed by `google_account` (`android_google.allowed`; unset means only a root
  that already held an account) may import, publish or open a Google window, and
  only `com.google` accounts are shared; every other path that would give a root
  or its app the account needs the same check, and a root switched off is cleared
  (`withdraw`, which refuses guest-redirected directories). Host writes to an
  account file take its `.lock` (`set_google_accounts`). Run
  `test_managed_accounts_service`, `test_managed_google_activity_window` and
  `GoogleAccountStateTests`. Activities of
  `com.google.android.gms` that an app starts never load into the app:
  `FrameworkRemoteActivities` hands the marshalled Intent to the supervisor
  (`ProcessHost` operation `activity`, `android_google.ActivityRelay`), which
  runs it as that system app's session in its own window and returns the
  result. That window defaults to `BIFROST_ANDROID_THEME=light`: microG's
  consent card is hard-coded white while its text follows night mode. The
  session's root reports the app as its caller and finishes on Back; the app's
  `AccountAuthenticatorResponse` never crosses (a stand-in is relayed). A manifest receiver declared for another process runs there through
  `FrameworkProcessRuntime.receiver` (oneway, the process stays cached); keep it
  unordered and keep the component on the delivered Intent. Keep the request path validation and the always-written
  `result.json` (the guest polls for it). Host code reads and copies
  guest-writable files only through `android_google.open_regular` (no symlinks,
  regular files, bounded size) and writes into an app's request directory by
  replacing, never through, what is there: an app is untrusted. Run `test_managed_google_activity_window`.
- The window-stats overlay (`pump_host_events`) is the window backend popup `0xFFFF0001` (guest popup ids count up
  from 1), drawn through the locked `show_popup`: translucent, never an input target, at most four updates a second,
  and asked once of a backend that returns `-ENOTSUP`. Test with the recording backend in
  `Tests/Unit/android_window_backend_host.cpp`.
  Its size changes. A Wayland layer's two buffers can differ in size, so what one misses goes through `PixelBox::missed`.
- The SDL window declares its own bounds (`declare_window_geometry`, from an SDL event watch so a new size shares the
  commit that acknowledges it). SDL declares none on a compositor with `wp_viewporter`, and then the window is its
  surface plus every subsurface: a video or popup layer reaching past the edge grew or moved it (KWin pushed a maximised
  window down after a video was closed). Never declare them on libdecor's `xdg_surface`, which declares its own round the
  title bar. The fake SDL3 tests have no `xdg_surface`; check a change with `WAYLAND_DEBUG=client` on a real compositor.
- Only `WaylandPixels::show` commits a layer it drew, so `surface_geometry` and `resize` commit held pixels themselves
  (`apply_to_held`) when the new frame has their shape: a paused video made full screen otherwise moved there and kept its
  old size. Never commit a native window's surface there (EGL's), and never stretch another cut of the frame: a paused
  layer whose visible part changes keeps its old size until the next frame.
- Window visibility (`BIFROST_WINDOW_VISIBILITY`, private queue event `0x102`) is taken only by the managed launcher and
  filtered from native queues. The backend reports a change of the window's flags, never one event per SDL event, and
  `FrameworkActivities.windowVisible` stops or resumes the Activities without asking the window to hide or show again
  (a minimised window must stay in the taskbar). Wayland cannot tell minimised from covered (both are SDL's occluded), so
  never drop occluded for everyone: `run_in_background` (`BIFROST_ANDROID_RUN_IN_BACKGROUND=1`) is the per-app way out. It must work with no supervisor: `task_state` is reported only when
  `ASGARD_PROCESS_TOKEN` is set, because an exception in the launcher's loop ends the app.
- The desktop's colour scheme (`BIFROST_WINDOW_THEME`, private queue event `0x103`, host call 27) is the system's night mode:
  every uiMode comes from `FrameworkUiMode.configurationUiMode()`, never a constant. The backend reports a change of light or
  dark, never unknown, and a backend that cannot tell leaves the app light. Native queues drop the event, like `0x102`.
- The desktop clipboard (`FrameworkClipboard`, private queue event `0x104`, host calls 31, 32, 37 and 38, plugin
  `poll_clipboard`/`set_clipboard` and the `*_clipboard_image` callbacks) carries plain text and PNG pictures only while the
  window has focus. A desktop picture is announced, never read before the app opens it. The app is untrusted: keep the
  focus checks in the backend and the size check, the NUL check and the off switch (`BIFROST_ANDROID_CLIPBOARD=0`) in the
  host, where a guest cannot change them. `ManagedLauncher.CLIPBOARD_MAX` repeats `BIFROST_WINDOW_CLIPBOARD_MAX`.
  `AndroidSurfaceManager::pump_clipboard_` reads before it writes; a clear takes back only what the app put there, and a
  copy without focus is dropped, never retried. Native queues drop the event. `ManagedServiceBatch`
  (`clipboard`) and `test-android-window-backend`, `-window-plugin` and `-sdl-backend` cover it; no test crosses the
  launcher's JNI natives and the host calls.
- `POST_NOTIFICATIONS` is the one runtime permission a user answers (`FrameworkNotificationConsent`, the per-app
  `notifications` setting, `BIFROST_ANDROID_NOTIFICATIONS`, `ProcessHost` operation `notification_consent`): `ask` (the
  default) and `block` keep it denied, `allow` grants it to an app that declares it or targets below Android 13. The app is
  untrusted: the supervisor saves only `allow` or `block`, and only while the saved setting is still `ask`, so an app can
  never change a choice the user made. Keep that rule in `ProcessHost.notification_consent`, not in Java.
  `FrameworkPackages.checkPermission` never waits for the supervisor: the session's process, still at `ask`, looks at the
  saved answer from a thread of its own, at most every five seconds (a child process has no supervisor token and keeps its launch value). The question is an ordinary `AlertDialog` over the caller, which
  stays resumed; one shows at a time, its result follows the answer, and Back denies once and saves nothing. A new
  launch variable the Java side reads goes through `android_managed.notifications_environment`.
  `test_the_notifications_setting_asks_by_default_and_allow_or_block_reach_the_guest`,
  `test_the_process_host_reads_and_saves_the_notifications_answer_for_its_app_only` and `MANAGED_NOTIFICATION_CONSENT_OK`
  (`ManagedServiceBatch`) cover it; no test shows the dialog in a window.
- Desktop notifications (`FrameworkNotificationRelay`, `ProcessHost` operations `notify` and `notify_cancel`,
  `Scripts/Android/android_notify.py`): the guest only queues, from a daemon thread (never under `FrameworkNotifications`'
  store lock or on a binder thread), and `ProcessHost.serve` handles one client at a time, so `notify` validates and queues and
  never waits for the desktop. The app is untrusted: `Notifier` is the only code that talks to the desktop's service, and it owns the cleaning
  (control, format and surrogate characters, markup, lengths), the flood limits and the check that the saved Notifications
  setting is `allow`; keep those in the host, never in Java. Its connection (`desktop_bus.Bus`) lasts for the session:
  GNOME drops an app's notifications with it, and answers go only to it. Answers reach the app with `poll_task` and are handled as
  Android's notification manager does (`FrameworkNotifications.fromDesktop`), which must never throw: `pollTask` runs in the UI loop. A notification leaves the app's
  store only through `FrameworkNotifications.take`, which also takes it off the desktop and stops its time limit. The relay's queue keeps
  one request per notification, the latest, so a flood never drops a cancel; a long tag is shortened with a digest (`tag`). A request stays under the supervisor's 8192 bytes (the relay's caps). Ongoing, no-clear, foreground-service and
  group-summary notifications stay off the desktop, and a child process (no supervisor token) sends none. `test_android_notify.py`,
  `test_managed_notification_answers_reach_the_app`, `HOST_NOTIFICATIONS_RELAYED`
  (`test_android_framework.py`, `ManagedServiceBatch`) and `android_stress.py --notes` cover it; no test reaches a real desktop notification service.
- The emulator passes no `BIFROST_*` variable on to a guest: a switch the Java launcher reads is added to the guest
  environment in `android_managed.launch_managed`.
- F10 is the host's too (`take_overlay_key`): it shows or hides the performance figures (`window_stats::toggle_overlay`).
- F11 in a game window is the host's fullscreen key: the SDL3 backend takes the press, repeat and release, so it never
  reaches an app. A window that closed maximised is created maximised (landscape only; a portrait one is maximised on the first
  poll), so the app never sees a second size. Any other remembered size (`BIFROST_ANDROID_WINDOW_STATE`,
  `Window/RememberedSize.hpp`) is applied as a resize after the app has set up its window, never as the opening size (a
  fixed-size app's panel comes from the opening size). Saved at the close request and at close, not for a fullscreen, minimised
  or hidden window. Keep position and fullscreen out of it. Every window event commits the window's own Wayland surface
  (`commit_window_state`): SDL leaves that commit to the client, and the app draws only in child surfaces. A window of another app that a session starts must not inherit
  `android_settings.WINDOW_ENVIRONMENT`.
- A host window resize reaches Activities through `FrameworkActivities.configurationChanged`: relaunch exactly when Android
  would (`ActivityRecord`: the diff from `Record.reported`, size buckets, no window bounds, `& ~getRealConfigChanged()`), else
  `onConfigurationChanged`; a stopped Activity waits for its restart. A relaunch replaces `Record.activity` and keeps the
  token, results and caller, so never hold an `Activity` across a resize (`activities.root()`, `ManagedLauncher.activityReplaced`).
  `Tests/Host/ManagedRelaunch.java` covers both outcomes.
- `FrameworkActivities` keeps Android 15's order, checked against `ActivityThread`, `ActivityRecord` and `TaskFragment`: a stop is followed
  by `onSaveInstanceState`; a result waits in `Record.results` until its Activity is resumed; only the topmost Activity that is not
  finishing is resumed; a see-through Activity that asks for no orientation leaves it to the one below. Windows stack by their
  Activity's place in the task (`FrameworkWindows.activityOrder`, called by `reordered()` after every change of `stack`), not by age, and a
  window takes its own popups with it. `SurfaceHolder.lockCanvas` works only between `FrameworkSurfaces.letDraw(view, true)` and `false`.
- `Scripts/Android/android_stress.py` runs random steps of an app's screens and windows (`Tests/Stress/Android`) and compares them with its
  `Model` of these rules. Run it with other seeds (`--seed N --seeds 40`) after a change to Activities, windows, surfaces or input, and
  add a step there for a new kind of bug before starting a game for it. `--files` does the same for what an app saves (after a change to the VFS,
  MediaStore or the app's folders): its `Tree` and `Files` parts run at once from threads and share no state (`Parts`). `--media`
  does it for sound and video (`Sounds`, `Media`; after a change to audio, codecs or Binder, which they use harder than anything else here), and `--notes` for notifications and what the desktop shows of them (`Notes`, with a
  stand-in desktop). Known and left out: an Activity to reuse is looked for a
  moment after `startActivity` returns, so one that finishes in the same tick is not reused as on Android.
- `SDL_VIDEODRIVER=offscreen` runs a managed app without a window on the desktop (`UnseenSurfaceBackend`, `UnseenPixels`): layers are accepted
  and not shown. GPU windows still need a display server for EGL. It proves nothing about what a compositor shows.
- The Resolution setting (`BIFROST_ANDROID_RESOLUTION`, `Window/PanelResolution.hpp`) is a fixed panel scaled to a short side:
  `ManagedLauncher` takes the `fixWindow` path, and the backend scales the panel in `set_fixed_size` and again when
  `set_orientation` turns it, so the panel keeps its resolution when an app rotates. `AndroidSurfaceManager::set_fixed_window`
  refreshes the display size from the backend. The guest and the host both read the variable and reject the same values.
  `make test-android-panel-resolution` covers the scaling.
- The `media` provider (`FrameworkMediaStore`, in every app process) models MediaStore's images and downloads collections
  only (`Collection`): an inserted, finished item goes to the supervisor (`publish_media`), which hard-links it into
  `~/Bifrost/Pictures/<app>/` or `~/Bifrost/Downloads/<app>/` (`MEDIA_DIRECTORIES`), or copies it to another disk, on a
  worker: the supervisor's request loop starts processes and must never wait for a copy. When the app deletes the item,
  `remove_media` unlinks that same inode there, and nothing else. `open_media` shows a saved file on the desktop: never add a kind
  to `OPENED_FILES` that a desktop runs or that can hold scripts (`.desktop`, `.html`, `.svg`). Never a symlink: the app owns its
  target. Treat the file as untrusted as the app: below `DCIM/`, `Pictures/` or `Download/` of its shared storage, every folder opened with
  `O_NOFOLLOW` from the root, regular files only, bounded size, linked to a free name so no host file is ever replaced.
  Anything it does not model must keep answering as a missing provider does (null query and type, "Unknown URL",
  "No content provider"), never an exception apps did not get before: ad SDKs ask it for other collections.
  `MANAGED_MEDIA_STORE_OK` (`ManagedServiceBatch`, both engines) and `test_media_publish.py` cover it.
- Android's photo and file pickers open the desktop's file window (`FrameworkDesktopFiles`, `android_document_import.py`).
  Never pass the app a descriptor of a host file: a guest reopens it through `/proc/self/fd` for writing. It gets copies.
  A refused pick is `RESULT_CANCELED`, never a missing Activity, which apps do not catch.
- `media_session` (`FrameworkMediaSessions`) has no sessions and accepts only
  `dispatchMediaKeyEvent`; WebView forwards unhandled keys to it.
- App processes register their code and profile paths with ART
  (`registerProfiles`) and run from `dexopt`'s install-time odex. Keep the
  odex accepted: `PCL[]` context, the image's boot classpath and ISA props.
  `MANAGED_FIXTURE_ODEX`/`_PROFILE_SAVER` in `test_android_package.py` check it.
- Manifest parses of immutable archives go through `FrameworkParseCache`
  (`/data/local/tmp/package-cache` in the root): `getPackageArchiveInfo`
  results, filters and the platform's protected broadcasts. Add a new
  archive parse there; never cache an archive that can change under the same
  path, size and modification time. A rebuilt runtime keeps the cache while
  `android_managed.PARSE_CACHE_SOURCES` are unchanged, so a source that starts
  deriving cached data joins that list. Run
  `test_managed_parse_cache_skips_manifest_parsing` and
  `test_a_rebuilt_runtime_keeps_the_parse_cache_while_its_sources_are_unchanged`.
- `FrameworkStallWatch` reads the main thread's stack from a daemon thread
  (no process-wide suspension) and stays bounded; keep any new diagnostic of
  that kind cheap and rate-limited rather than spamming the log.
- Web links an app starts open in the host browser only through
  `FrameworkActivities.browserLink` and `android_processes.open_url`: http(s)
  only, within 5 s of a press, key or typed text (a hovering pointer is not one), one per second, never a shell. The file
  pickers follow the same 5 s. Anything else
  stays `START_INTENT_NOT_RESOLVED`; keep apps' fallbacks working. Another app's
  package in the Intent is never mapped to the browser.
- Shared storage has Android's other names, `/sdcard`, `/mnt/sdcard` and `/storage/self/primary` (`android_managed.link_shared_storage`, at every
  launch). They are absolute links as on a phone, so host code must not follow links in an app's root.
- Compiled shaders: `android_settings.apply_to_launch` sets `MESA_SHADER_CACHE_DIR` and `__GL_SHADER_DISK_CACHE_PATH` to `shaders` in the app's folder (OpenGL and Vulkan, Mesa's
  1 GB limit each), unless the user set one. Uninstalling removes it, clearing an app's data keeps it. Not run on NVIDIA's driver: its variable is from the README of 580.95.05,
  which names it for OpenGL only.
- Packages in the file manager (`android_file_type.py`): `install-asgard.py` writes the icon, the file types and a hidden desktop entry under
  `<prefix>/share`, and removes them. The entry runs `asgard launcher FILE...`; `offer_install` asks first, also in a library that is already
  open (`install [paths]` on its socket). It never sets a default program. The library test and `test_asgard_install.py` cover it.
- Links back from the browser (`android_links.py`, `FrameworkActivities.openLink`): one hidden desktop entry names the schemes of
  every installed app, and only a running app gets a link. Never take a scheme of `RESERVED` or one that another program's desktop
  entry names, never change the user's defaults, and never print or log a link: it can carry a sign-in code.
  `test_android_links.py` and `test_managed_link_reaches_the_running_app` cover it.
- Settings defaults are generated from pinned AOSP inputs with
  `Tools/Android/generate-settings-defaults.py`; regenerate rather than edit
  `FrameworkSettingsDefaults.java`. Preserve System overrides through runtime
  replacement and keep write grants, validators, cache generations and
  observer notifications consistent. PendingIntent identity excludes extras;
  broadcasts must use the image's ActivityThread receiver signatures and
  protected-action declarations. Keep unsupported cross-process and
  cross-process behavior explicit: another process's IntentSender is
  `START_CANCELED` (callers handle `SendIntentException`), never a silent
  success or an unsupported-call crash.
- Once the launcher shuts `FrameworkServiceRuntime` down (window closed; it waits up to `SHUTDOWN_GRACE_MS` for its
  services, prints `SERVICE_SHUTDOWN_TIMEOUT` for any left, then exits), start,
  bind, stop and peek answer as if nothing were there (null, 0, `bindService` false) and never throw: SDK threads keep
  calling, and an exception on one ends the process as a crash. `MANAGED_SERVICES_AFTER_SHUTDOWN_OK` covers it.
- Foreground services are `FrameworkServiceRuntime` state (`setForeground`, with child processes over
  `SERVICE_FOREGROUND*`); their notification lives in `FrameworkNotifications`' in-memory store, which only the
  session's foreground services share across processes. Keep `ActiveServices` order (permission, type, policy, then
  state), and `stopForeground` on a non-foreground service a no-op. `ManagedServices` `foreground` checks both
  processes; the runtime guide lists what is not modelled.
- Battery state is the host's: `FrameworkBattery` reads `/sys/class/power_supply` (served read-only by the VFS) like
  healthd and broadcasts changes like BatteryService; a host without a battery is a full one on AC. `usagestats` and
  `netstats` (`FrameworkUsageStats`, `FrameworkNetworkStats`) keep no history or traffic: empty results, the services'
  permission gates, never invented counters. `batteryFromSupplies` and `usageAndNetworkStats` in `ManagedServiceBatch`
  cover them.
- A video SurfaceView layer is clipped to its view's visible rectangle (`FrameworkSurfaces.visibleClip`): convert and
  present only that part, show a transparent pixel when none shows, and keep host limits on the visible region, never on
  the view's full size. `test_managed_view_window_and_surface_lifecycle` checks the clip.
- A SurfaceView's buffer size follows AOSP: the holder's fixed size (`setFixedSize`, `mRequestedWidth`) or the view's,
  reported to `surfaceChanged` and `mSurfaceFrame` (op 28 carries frame and buffer, op 18 stays for equal ones).
  `ANativeWindow_getWidth/Height` stay that holder size (the queue's default), which Unreal divides touches by.
- A framework Surface's own buffer state reaches its host surface through one hook (`window_perform.c`): when
  `bifrost_surface_prepare` binds a host surface it wraps the window's `ANativeWindow::perform` (libgui's
  `hook_perform`, the one entry every `native_window_*` setter uses), and each successful user size (15), requested
  size (8), transform (6) or disconnect (14) goes to `native_window_perform` (op 29). Add a mirrored state as a case
  there and a field in the layer record (`AndroidSurfaceManager::Surface`, applied by `apply_frame_locked` as one
  `AndroidLayerGeometry`), never as a new NDK interception. The wrapper forwards every other operation by tail
  branch, registers and stack untouched; mirrored operations take at most two integers. `dequeueBuffer` and
  `setSwapInterval` are wrapped with it, for Vulkan. Crop and scaling mode are not
  mirrored (no NDK setter for crop; without one the mode changes nothing shown). The host draws requested, else user,
  else holder size, stretched to the frame (`wp_viewport` destination) and turned (`wl_surface.set_buffer_transform`,
  `BufferTransform.hpp`); it never resizes a window for a buffer, and the launcher's own sizing stays
  `set_buffers_geometry`. Goat Simulator Free (UE4) drew in a corner without the stretch. `make
  test-android-window-backend` (state rules, transform table), `SurfaceIdentityTests` (the wrapper on a fake window,
  JIT and interpreter) and `test_managed_view_window_and_surface_lifecycle` cover it.
- Video frames are converted by the host (`Surface/Yuv420.cpp`, op 25), never per pixel in Java, and handled off the main
  Looper; a new frame path keeps `APP_SURFACE_FRAMES` honest. `Yuv420.cpp` is the one YUV converter (SurfaceView layers
  and the EGL buffer images of `Graphics/`): its AVX2 kernel is runtime-gated, must stay bit-identical to the scalar
  `pixel()` and never load past a plane's `size`. `make test-android-yuv420` covers all three (guard-page planes).
  Ops 25 and 26 turn the region by the image's buffer transform (`TurnedRegion` in `Window/BufferTransform.hpp`): a frame
  path that leaves it out shows an upright phone video on its side.
- A SurfaceView's queue reader is opaque (`FrameworkSurfaces.newReader`), never one configured for a format, and is never
  replaced: it takes whatever connects (a codec's YUV, a GPU producer's RGBA, `lockCanvas`'s default), and replacing it
  abandons the queue a codec holds. Frames are read from the Image's `HardwareBuffer` (`lockBuffer` in `surface_buffers.c`,
  after the acquire fence and only when `Image.getFence()` is valid) and go to op 25 (YUV) or 26 (RGBA,
  `AndroidSurfaceManager::present_rgba`, which ignores alpha on an opaque layer; `test-android-window-backend`). RGBA is premultiplied
  and goes into the desktop's buffer in one pass (`RgbaRow.hpp`): never through a second whole-frame copy. A new producer
  format is a case there, not a new reader. `FrameworkSurfaceBuffersProbe` and
  `test_managed_surface_view_takes_every_producer_format` cover it (the second fails on a reader that is rebuilt).
  The one exception to never replacing it: an RGBA frame at the size of a queue the view has outgrown (`queueSized`)
  destroys and recreates the surface, with the holder's callbacks. A frame answered with `-EAGAIN` is held and retried, never
  dropped: a producer that draws only on changes sends no other.
- A Vulkan app's frames are drawn on the layer by `Window/VulkanWindow` (a host swapchain, the image copied on the graphics card),
  never read back for it. `window_perform.c` stamps each dequeued buffer with its host surface and process
  (`bf_gralloc_header`), the driver module hands the frame over (op 40, `present_vulkan`) and marks the buffer `drawn`, and
  `FrameworkSurfaces` only returns it. Rules: a refused frame has submitted nothing and is copied instead; a layer takes
  buffers from one source at a time, so pixels, EGL, the layer's end and `vkDestroyDevice` close the swapchain first
  (explicit sync makes another commit a fatal Wayland error); a present holds the target's `commits` lock; a slot's fence is
  submitted after the present, because nothing else says when the present is over. The frame waits for `vulkan_deadline`
  before any lock is taken. Run it with the Khronos validation layer after a change. `make test-android-vulkan-window` (pixels
  read back on X11) and `test_managed_vulkan_frames_are_drawn_on_the_window` cover it; `BIFROST_VK_COPY_FRAMES=1` compares.
- Until the app has drawn, the window shows its start picture (`Window/StartPicture.hpp`, made by `android_desktop.start_picture`, named in
  `BIFROST_ANDROID_START_PICTURE`), painted below every layer: in the backdrop on Wayland, in a bottom layer on X11. Never put it above
  one, or it can hide a dialog or a login page. Whatever presents a picture of the app calls `note_app_drew`; the window thread then goes back to black.
- On X11 every layer is drawn by `Window/X11Layers` (Composite, Damage and Render), never by mapping a child window over the game: X
  neither scales nor blends one. Give a new kind of layer an `X11Layers::add()` and `place()` in app pixels, so it follows the fit as
  input does. Its lock comes after `g_layer_geometry_mu`; close it before SDL destroys the window. An EGL attribute a display does
  not advertise is left out, not passed on (`EGL_EXT_present_opaque` on X11 kept Unity games black). A layer nothing has drawn into
  is left out (`Layer::used`), and a new window's first damage report is not a frame: it showed as a black box before a dialog. The window manager holds each
  new size back until `X11Layers::answer` sets the sync counter: every request must be answered, by the app's first whole picture at
  that size or by the deadline, or the window freezes for seconds. Pass `fit()` the window size it is for. `test-android-x11-layers`
  covers it; run an app with `SDL_VIDEO_DRIVER=x11` to use it on a Wayland desktop.
- An `ANativeWindow` without a host surface (another process's Surface, an ImageReader's) never reaches host EGL: the
  adapter's `egl_queue.c` renders into a hidden window (`Window/OffscreenWindow.cpp`, op 35) and each swap copies the frame
  into a queue buffer (op 36). Never swap the hidden window, never put it in `native_windows_` (the app's window queries must
  keep the queue's answer), and give the queue back on `eglDestroySurface` and the last `eglTerminate`. Everything a hidden
  window holds on the display connection is freed in `close()`, since the owner of the connection may close first.
  `test_managed_surface_takes_egl_frames_from_another_process` covers it; run it with `WAYLAND_DISPLAY` unset for X11.
  A visible region that `FrameworkSurfaces.presentable` refuses (over 64 million pixels, or 16384 on an edge) is never presented: `consume` skips the frame
  and logs `APP_SURFACE_TOO_LARGE` once, because `present` throws for it and an exception on the frame thread closes the
  app. Any new caller of `present` checks `presentable` first; the probe checks the rule, not the 5K path.
  Placing a layer goes through `placeLayer`: `-EAGAIN` (both of its buffers held by the compositor) is never thrown. It marks the
  entry `unplaced`, which `update` and `updateTaken` honour before they skip an unchanged layer, and posts up to 8 retries to the
  window's thread; any other failure throws. No test induces `-EAGAIN`.
- A window whose `ViewRootImpl` took its surface (`NativeActivity`) is never drawn by `FrameworkWindows`.
  `FrameworkSurfaces.updateTaken` gives the taken holder a host surface in `performTraversals` order, on the window's
  thread. The managed `libandroid.so` forwards `AInputQueue_`/`AInputEvent_`/`AKeyEvent_`/`AMotionEvent_` to the real
  library (the thunks take only native-only shim handles); the native-only adapter keeps the thunks.
- Input is `InputDispatcher`'s job here: `FrameworkWindows` picks the window and publishes the event into its input
  channel (`Channel`, an `InputEventSender` on the main Looper); `ViewRootImpl`'s own stages do the rest (taken
  `InputQueue`, IME, views, synthetic joystick keys). Never call `View.dispatch*` for host input, and decide anything
  that depends on "handled" (gamepad fallbacks) on the finished signal. Keys wait for the window's earlier events;
  fallbacks do not. Hidden classes the launcher names go in `Managed/Stubs/` (a javac source path, never dexed).
  `AndroidSurfaceManager`'s queue merges a still undelivered pointer `MOVE`/`HOVER_MOVE` (same device, source and
  pointer ids, InputConsumer's batch rule) and a pad's joystick motion into the next one: one event per host sample
  backs up a slow window's `Channel` (`WOULD_BLOCK`) and overflows the 256-event queue, which drops its oldest event.
  Run `test_managed_native_activity_gets_its_window_and_input` and `test_managed_dialog_and_popup_windows`.
- Gralloc5 uses the realm-owned native allocator in `Services/GraphicsAllocator.cpp`
  and `Guest/Android/Adapters/gralloc_mapper.c`. Never publish it from an app:
  libui caches its Binder, which must survive other apps exiting. Preserve the
  sealed-size memfd ABI, independent imports, bounded metadata snapshots and fd
  ownership. YUV plane offsets come only from `bf_gralloc_yuv420_planes`
  (`AndroidGralloc.h`; chroma rounded up for odd sizes); never recompute them.
  Run `ActivityProbe$GrallocProbe` in both engines and with distinct
  UIDs sharing a broker; this does not establish EGL image import or decoding.
- Media decoding (`Media/`) uses the real Codec2 stack. The Binder broker
  owns the codec services, never an app. Treat Goldfish `user_priv` as
  opaque and never dereference it. Match the provisioned binaries'
  contract: VPX needs immediate output and packed YV12 at the decoded size.
  Change `HostDecoder`/`GoldfishMedia` together with
  `make test-android-goldfish-media`. Keep `--media-capabilities` limited to
  what it decodes. Do not report codec, Surface or playback readiness from
  64x64 probes.
- `media.player` and `media.resource_manager` are the image's real `mediaserver`, run by the broker as UID 1013 (`CodecServices`);
  without one in the image, `bifrost-media-resource` (`Guest/Android/Launchers/media_resource.c`) takes the slot and
  starts both services from the image's libraries, or `MediaPlayer` fails on every file. The host Codec2 store
  starts only for a nonzero routing mask, which `configure_media` makes 0 when the root has no host codec catalog.
- `media.extractor` is the image's real `mediaextractor`, run by the broker as UID 1040 (`CodecServices`), its files
  pinned in `MEDIA_EXTRACTOR` (`android_framework.py`) and added in place. It aborts without its seccomp policy, which is
  installed; `prctl(PR_SET_SECCOMP)` accepts and ignores the filter, so it never reaches the host. It is not `required`:
  without it only video fails, and realm status reports it.
- Java-hosted native services run on the caller's thread, unlike a device's Binder pool, so a native thread reaching one
  would abort in `JavaBBinder::onTransact`. `libbifrost-binder-attach.so`, preloaded into app processes and hidden from
  their environment, interposes `BBinder::transact` to attach such a thread. It does not cover
  `JavaBBinder::getInterfaceDescriptor` on an unattached thread. `ActivityProbe$NativeChoreographerProbe` covers it.
- Input events keep `System.nanoTime()` (CLOCK_MONOTONIC) nanoseconds, as
  the NDK `AKeyEvent`/`AMotionEvent` time getters return them; the managed
  launcher converts to framework milliseconds. Window plugins report
  monotonic milliseconds; backends rebase their own clocks onto it.
- Window backends report one pointer per event under an opaque `pointer_id`
  key. `AndroidSurfaceManager` alone owns gesture state and assigns Android
  pointer ids and `POINTER_DOWN/UP` actions. The 55-word op-3 record is
  shared by `HostCalls/Android.cpp`, `activity_window.c`, `ManagedLauncher`
  and `FrameworkGamepads` (joystick axes in words 20..27, device records);
  change them together.
- Gamepads: backends report Android terms (`poll_gamepad`, an append-only plugin field; Xbox 360 key codes, the d-pad
  as hat axes); `AndroidSurfaceManager` owns device ids and controller numbers; `FrameworkGamepads` owns the
  `InputDevice`s, InputManager's listener and `Generic.kcm` fallbacks (the synthetic d-pad is `ViewRootImpl`'s). Keep the ABI enums, the
  SDL mapping, the op-3 words and `FrameworkGamepads` together. Pads connected before app code runs go into the first
  device list (op 33, `take_gamepad_connection`), never reported as added. Regenerate `FrameworkKeyLayout.java` (both tables)
  with `generate-key-layout.py`. Nothing in `ManagedLauncher`'s static initialization may need the main Looper. Run
  `make test-android-sdl-backend`, `make test-android-window-plugin` and `MANAGED_GAMEPADS_OK`
  (`ManagedServiceBatch`).
- Rumble: `FrameworkGamepadVibrators` plays the patterns (both the pads' own vibrators and the phone's, `FrameworkVibrator`), and host
  op 42 runs one step through `AndroidSurfaceManager::rumble_gamepad` to the backend. It arrives on another thread than the
  window's: a backend changes its pad list and focus only under its own lock, and the manager calls it without `mu_`, except to
  ask about a new pad. Stopping on lost focus or a closing window is the backend's job. Its check is `MANAGED_VIBRATION_OK`.
- The pad cursor (`Window/PadCursor.hpp`, SDL-free) takes the left stick, triggers, A and X while it is on, and Start+Select
  switch it. Whatever it takes it must give back: a chord sends the game the release of the Start or Select it already saw,
  and Select held with a click of the right stick is the benchmark key (`take_benchmark_key`, as F9). Turning the cursor on releases A and X and centres the stick and triggers for the game. Its events are a mouse's
  (`kMouseFinger`, `kMouseSecondFinger`) in app pixels, and they hide the desktop pointer like any pad use
  (`pad_hides_pointer`). Run `make test-android-pad-cursor` and `make test-android-sdl-backend`.
- Android tints the focused view once a typing or navigation key has ended touch mode (`View.switchDefaultFocusHighlight`), and only a focus
  change takes the tint off. `ManagedLauncher.hideFocusHighlight` turns it off in games, whose one view keeps the focus; other apps keep it.
- The mouse wheel scrolls, zooms or drags (`wheel_now` in the SDL3 backend; `ManagedLauncher.isGame` picks for `auto` through op 44). A scroll is
  `BIFROST_WINDOW_SCROLL`, op 3's words 28 and 29, and never a touch. A zooming wheel, trackpad pinch and middle-drag input become synthetic two-finger gestures in `Window/WheelGestures`
  (SDL-free; the SDL3 backend queues its events ahead of newer ones). Fingers never stay down: they lift on idle,
  button press, focus loss and close. Test with `make test-android-wheel-gestures` and
  `make test-android-sdl-backend` (the fake SDL3 in `Tests/Host/android_sdl3_fixture.c`).
- Host text input: an editor with a live `InputConnection` is bound to a host
  `IInputMethodSession` (`FrameworkInputMethod`; no input channel, so keys keep
  reaching views). Enter is the exception: in an editor that names an action the
  launcher performs it once instead (`FrameworkInputMethod.enterAsAction`),
  because `TextView` runs the app's action listener on both halves of a hardware
  Enter. Editors that name no action, multi-line ones and a modified Enter keep
  the key (the first unlike LatinIME). The launcher starts the host's text input
  from its poll loop (op 20, on the window thread only) and delivers text events
  (op-3 record: kind in word 4, length in 13, bytes from 14) with
  `commitText`/`setComposingText` under the connection's current session id.
  Backends report text as an ordered
  `BIFROST_WINDOW_TEXT` event plus `poll_text` (append-only plugin fields); the
  SDL backend drops a key press that SDL followed with text, so nothing types
  twice. Keep the virtual keyboard's `Virtual.kcm` (type `FULL`) from
  `Tools/Android/generate-key-layout.py`; regenerate `FrameworkKeyLayout.java`,
  never edit it, or text fields stop honoring Backspace. Run
  `ActivityProbe$InputMethodProbe` (opens no window) and `test_managed_text_input`
  (in a real Wayland or X11 window).
- Pointer icons: host pointer events are touchscreen events, which `ViewRootImpl` resolves no icon for, so after each
  hover `FrameworkWindows` asks the hovered window's view tree on that window's thread (`View.onResolvePointerIcon`, as
  `ViewRootImpl.updatePointerIcon` does; the Activity's decor for a hover no window takes) and `FrameworkCursors`
  sends the nearest `BIFROST_WINDOW_CURSOR_*` shape (op 24) only when it changes. Hover is the trigger because a
  touchscreen never hovers; a button-held drag keeps the last shape. `set_cursor` is an append-only optional plugin
  field (`-ENOTSUP` without it); the SDL3 backend maps shapes to SDL system cursors, frees them before SDL quits and
  shows a hidden pointer again on close. A failure stops the feature and logs `APP_CURSOR_UNAVAILABLE` once; it must
  never break input delivery. An app's own bitmap cursor is not carried. Keep `FrameworkCursors`, the C enum and
  the SDL mapping together; `MANAGED_CURSORS_OK` (`ManagedServiceBatch`), `test_managed_dialog_and_popup_windows`,
  `make test-android-sdl-backend` and `make test-android-window-plugin` cover it.
- Window ops (`0x100E`) share one number space across the launcher, EGL and Vulkan adapters: before adding one, list the numbers
  taken in `HostCalls/Android.cpp`. The first branch wins, so a taken number is answered by the other command, often with 0.
- Staying awake: only a game (`CATEGORY_GAME` or `FLAG_IS_GAME`) keeps the desktop's screen on by itself, since a gamepad does not
  count as activity there. Other apps follow Android: `FrameworkWindows.keepScreenOn` or `FrameworkPower.screenOn`. No app does in the
  background (Return to app, a minimised window).
  `ManagedLauncher.syncAwake` sends changes (op 43, `APP_AWAKE` in the log). That line only says the call returned 0: the tests
  read the desktop's message bus for the request itself. Covered by
  `test_managed_view_window_and_surface_lifecycle`, `test_managed_home_and_resume`,
  `test_managed_surface_view_takes_every_producer_format` and
  `make test-android-sdl-backend`.
- Shared libraries: the jars come from the pinned image (`SHARED_LIBRARIES` digests in `android_framework.py`, added in
  place to an existing runtime like the shell) and must stay read-only in every managed root, or ART refuses them. An
  app's `<uses-library>` is resolved in `FrameworkSharedLibraries` into `sharedLibraryInfos`; setting `sharedLibraryFiles`
  alone does nothing for a jar in Android 15. When a class "cannot be found" though it is in the APK, load it in the live
  class loader before theorizing: its real missing dependency is in the exception (`Class.forName(name, true, loader)`).
- Framework stub gaps: rank the `SERVICE_CALL_UNSUPPORTED <service> <call>` lines (once per process; sessions before
  2026-10-25 show an `UnsupportedOperationException` instead) across every app's `managed/sessions/*/stdout*.log`
  and implement the most common small call from its AOSP source, with a check in `ManagedServiceBatch` (both engines).
  A service declared by a `Contract` enum lists its methods in `methods()`, so grepping for a quoted name misses
  it. A call that needs a model, not a stub, is `ISurfaceComposer.createConnection` (the SurfaceControl layers); do not
  answer it with an empty success. The text magnifier is such a layer, so `FrameworkMagnifier` makes `Magnifier.show` do
  nothing in every app process (`APP_MAGNIFIER_UNCHANGED` in a log: the image's `ArtMethod` is not the one it knows).
- A new host window is fitted once at `open` (`fit_new_window`: the compositor clamps it to the work area and changes
  its shape; the clamp is the work area limit). A fixed-size app's rotation takes its opening panel, or the phone panel of the other shape
  within that limit, inside the host window as it is (only the first request, or `BIFROST_ANDROID_ROTATION=reshape`, reshapes it)
  and keeps its pixel dimensions whatever the user does to the window; never derive them from the window. A
  fixed-size app's window is never aspect-locked (a locked window cannot be tiled to a half or a corner): the fit
  centres the panel in any shape; only a resizable app that requests an orientation is locked. Apps
  declaring no orientation open landscape. `make test-android-sdl-backend` covers it.
- Play windows open in desktop units; the Android display is the window's
  native pixel buffer and density (op 11); windowConfiguration max bounds are
  the pixel size of the host display holding it (op 12), never smaller than
  the window, in both the process and Activity configurations. Layers created by Bifrost on Wayland
  must scale their pixel buffers to the parent's desktop coordinates
  (`SurfaceScale`, generated `wp_viewporter` glue; regenerate, don't hand-edit).
- Every window, the launcher Activity's included (dialogs, popups, stacked
  Activities from `FrameworkActivities`), goes through WindowManager and
  `FrameworkWindows`; SurfaceViews in any window get host surfaces from
  `FrameworkSurfaces` following SurfaceView's visibility contract;
  `FrameworkSurfaces`, not SurfaceView's own `updateSurface`, owns their
  surface lifecycle (see the runtime guide). Keep
  ActivityThread's lifecycle order. The task ends with its last Activity: a
  root that finishes after starting another (a splash screen) is destroyed
  and the next becomes root; launches posted by `startActivity` count as
  present. Hardware-accelerated Activity windows
  draw through their ViewRootImpl's own ThreadedRenderer into a host layer
  (`FrameworkWindows.drawHardware`); each window's SurfaceViews are restacked
  directly below it (host op 19). A layer's opacity is fixed when it is made: compare `opaque` before keeping one, since a
  window's first SurfaceView makes it translucent, and an opaque layer hides that view. A host surface is owned only by its
  preparation (released with `bifrost_surface_release`) and its host EGL
  surfaces. Never mirror app `ANativeWindow` references to it, because HWUI
  releases its windows through libnativewindow. A window that has a renderer (dialogs and popup menus
  included) draws on the GPU, never in software: a software canvas refuses hardware bitmaps. A GPU window's dim is a layer of its own (`FrameworkDim`), never the software
  dim layer. It is in the stacking order (`FrameworkWindows.restack`; left out, the next restack puts the game above it), shows
  only once its window has a frame, and fades on the frame thread, since the main thread is often busy when a dialog closes. A window's
  old layer stays until the new one has a frame (`drawHardware`). Unaccelerated windows are software popup layers. The host makes a new
  one on top of everything, so it has to be in the stacking order too (`PICTURE`, op 19 with `kPopupLayer`) and sorted at once: Unity's
  Activity window shows a solid picture from the moment it comes back until the game draws, and it hid the login window above it.
  A toast can have its own renderer. Software windows use Surface.lockCanvas on the owner and present
  the acquired premultiplied RGBA plane on main (op 34). Keep row padding, damage expansion, EAGAIN retries and
  the straight-ARGB plugin contract covered. Op 9 still handles software dim layers and older launchers.
  A software window draws only for `mDirty` or `mFullRedrawNeeded` (`takeDirty`, `takeFullRedraw`), as
  `ViewRootImpl.draw` does, never for `View.isDirty()` alone: Unity's activity window is unaccelerated and window-sized. Only a window's
  `ViewRootImpl.mThread` may touch its views: windows owned by other threads
  (Unity's `UnityMain` dialogs) draw, take input and get SurfaceHolder
  callbacks on that Looper (`drawForeign`, `onOwner`, `updateSurfaces`);
  window layers stay on `main`. `FrameworkSurfaces` guards its entries and
  their host calls with one lock, never held across app callbacks. Deliver
  `surfaceDestroyed` while the Surface is valid (window detach, `stop`). An Activity covered by an
  opaque one must still stop and hide its window
  (`EnsureActivitiesVisibleHelper`); only translucent/floating themes leave it
  visible. Session processes publish the device
  services (`sensorservice`, `SurfaceFlingerAIDL`, `SurfaceFlinger`), their
  service children do not. Sessions in one realm all publish them, so the
  registry keeps the registration an owner replaced and restores it when that
  owner goes away (`BinderDomain::shadowed`).
- Managed connectivity presents the host route as Wi-Fi. VALIDATED requires
  the launcher's HTTPS probe returning 204 or its explicit diagnostic override.
- Keep Android's unmapped null page, real shared/private file mappings and
  userfaultfd CMC GC behavior; see the memory guide. Managed AAudio requires
  Bionic thread callbacks; see the audio guide.
- Run framework contracts and Bionic probes in both engines after boundary
  changes. Installed-app creation, surface startup and rendering checkpoints
  cover different behavior; report the checkpoint actually reached.

- `Package/PackageLauncher` is the only place `bifrost-emu app.apk` is
  recognized: it execs Asgard (it never installs or runs a package itself) and
  must drop `BIFROST_ROOT`. `Scripts/Testing/test_apk_launch.sh` checks it with
  a stub Asgard; keep its argument order and its search list (`asgard_candidates`)
  in step with `asgard.py` and `Scripts/Setup/install-asgard.py`.
- App runtimes share one read-only image per input set (`runtime_image`: framework, microG, adapters, the media mask in
  effect, never the requested one: `media_mask_in_effect`) under
  `<state>/.runtime-images`: `prepare_root` hardlinks the files of `READONLY_PARTITIONS` from it (a copy where the
  filesystem refuses a link) and copies everything else; image files and directories have no write permission and every
  managed emulator runs with `READONLY_ENVIRONMENT`, so the guest gets EROFS there. Host code never writes into a file
  below those partitions in a root: a per-app change replaces the file (unlink, then write) or belongs in the image's
  build. The same holds in the image's build (a new image links the last one's files) and in a realm's media root (it links the
  installed framework's). Wrap a step that links or unlinks such files in `file_digests.relinking`, and don't `chmod` one that has
  its mode already, or the next launches hash 1 GB again. The app's code in a root is links as
  well (`link_code`): start every process of an app with `APP_ENVIRONMENT`, which protects it, and only the image's own tools with
  `READONLY_ENVIRONMENT`. A rebuild leaves `KEPT_DATA` in place (`replace_runtime`): a new
  place where the guest keeps data belongs in that list, or an update deletes it. Per-app settings stay outside the partitions
  (`debug_ramdisk/adb_debug.prop`, `/data`). An image no `runtime.json` names is pruned after a rebuild. `test_app_runtimes_link_one_read_only_image_and_keep_their_own_settings` covers it,
  `test_a_framework_without_host_codecs_keeps_its_runtime_whatever_mask_is_requested` the mask key.
- `Scripts/Setup/install-asgard.py` copies exactly what Asgard reads under its root
  (its `FILES` list); when a script or module starts reading a new root-relative
  path at run time, add it there. An installed tree is not writable at run time:
  nothing may write below `ROOT`, and state defaults come from
  `Scripts/Android/android_paths.py`. A runtime tool that upgrades a tree in place must refuse, naming the fix, in an
  installed tree, and the installer must refuse a checkout tree that the tool would upgrade
  (`android_framework.missing_additions`: a new in-place file goes into `in_place_inventory`). `test_asgard_install.py`
  covers both.

- The realm broker ends itself after `--asgard-idle SECONDS` without an app (`asgard_broker_main`; Asgard passes
  `ASGARD_REALM_IDLE_SECONDS`, default 600, 0 never). No connection of the broker's own children counts
  (`child_of_broker`: the codec services keep their channels and `RemoteBinder`'s pooled request connections open as long as
  they run); any other open connection does, and a control request restarts the clock. `Broker::gate` orders every accept
  against the decision to retire, so keep a new accept path under it, and `unlink_if_ours` compares the socket's inode so a
  retiring or stopping broker never removes a successor's socket. `RealmIdleTests` in `test_asgard_stale_broker.py` cover it
  with the real emulator and a stand-in for a codec service; no automated test runs the real services.
- `ProcessHost` starts every service child with `--asgard-service-parent <its pid>` from its single long-lived thread (the parent-death signal follows the spawning thread); keep both, or a killed supervisor leaves orphaned service processes. `asgard.broker_clients` treats `--service-child` processes as clients and other parent-bound helpers as not.
- `FrameworkProcessRuntime` holds each child's lifetime binder (`Child.lifetime`) while it tracks the child: a collected
  `BinderProxy` drops its death recipients, and a child that exits in `onDestroy` (the WebView renderer) would never be
  seen, so the app could not exit. `test_managed_service_execution` (`ExitingRemote`, after a forced GC) covers it.
- An app session forks service children from its Zygote (`ManagedZygote`, `bifrost-zygote`; see the runtime guide's
  session Zygote). Preload there only what carries no process identity: anything that reads `Process.myUid()`, opens
  Binder or starts a thread belongs in the child. The Zygote initializes every `Framework*` class, so their static
  initializers stay constants and reflection handles; `ManagedLauncher` is initialized only in children. A fork child dies with its Zygote, so the Zygote must survive signals
  (EINTR) and request errors; any failure retires it and children start as their own emulators again.
  `test_managed_play_services_available` checks that microG's process was forked (no runtime start in its log).
- Managed HOME activates Asgard through ProcessHost, then changes task visibility on the guest main thread. Preserve Activity instances and pause/stop/restart/resume order; old window plugins must return ENOTSUP for missing visibility callbacks.

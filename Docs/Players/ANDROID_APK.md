# Use Android games and apps with Asgard

<a name="setup-and-use"></a>
<a name="installing-asgard"></a>

This page says "game", but it all works the same for other apps, such as Firefox.

Already installed Bifrost with Asgard? Open a terminal and run:

```bash
asgard launcher
```

1. Drop your APK into the library or choose **Install APK…**. You can also open the file with **Asgard** from your file manager. On a gamepad, press **Start** for the **Library menu**.
2. Select the game and choose **Open**.
3. Next time, open the library and choose **Open** again. You don't need the original file.

Need Asgard? [Install Bifrost with Android support](INSTALL.md#install). You don't need a Linux rootfs.

Use files you trust. Bifrost [isn't a sandbox](../Project/SECURITY.md). By default, a focused game can read the last
text or picture you copied, even a password. To prevent that, turn off **Share the clipboard with the desktop** in
**Settings** before you play.

[Files and updates](#which-file-do-i-need) · [Settings](#per-app-settings) · [Troubleshooting](#if-a-game-wont-start) · [Developer reference](../Development/Android/ANDROID_APK_REFERENCE.md)

<a name="the-asgard-command"></a>

<a name="play-from-the-terminal"></a>

## Start a game from the terminal

Replace the path with yours. Keep the quotes if the name contains spaces.

```bash
bifrost-emu "$HOME/Downloads/My Game.apk"
```

This installs **and starts** the game. To install without starting it, use `asgard install "$HOME/Downloads/My Game.apk"`.
Run `asgard list` to see installed games and what each is doing (`idle` is one that waits in the background), then `asgard run "My Game"` with the game's title or package name.
`asgard stats` shows how long you have played, in total and in each game; `asgard stats "My Game"` shows more about one.

## Which file do I need?

With Asgard installed, these files show a blue box in the file manager. Open one with Asgard, and it asks before it installs.

- A signed **.apk**, or a complete **.apkm**, **.apks** or **.xapk**. Drop the whole bundle into Asgard.
- If the game comes in pieces, get one matching set: the base APK and its required splits.
  Asgard doesn't choose between multiple device variants.
- **Does the game have data files (`.obb`)?** An `.xapk` brings them along. If they came separately, drop them on the library together with the
  APK, or add them later the same way while the game is closed. Keep their names: they say which game they belong to. Each is copied, so you can delete the download.

  ```sh
  asgard install game.apk main.123.com.example.game.obb
  ```
- **If the game includes native libraries**, choose the `arm64-v8a` version. Builds with only 32-bit ARM or x86 native libraries won't run.

**Updating a game?** Stop it and install the newer file over it. The package and signer must match.
Asgard shows **Updating [game name]** once it identifies the package. Updates keep app data and settings.
Don't uninstall first.

<a name="desktop-library"></a>
<a name="gamepad"></a>
<a name="menu-entries-2026-11-04"></a>
<a name="frames-on-a-fast-monitor-2026-12-01"></a>

## Per-app settings

Select a game, open **Settings**, save your changes and restart the game. **F11** toggles fullscreen.

- **Game looks stretched?** Set **Window** to **Keep the app's shape**. Try a lower **Resolution** if it's slow.
- **3D picture blurry while the menus are sharp?** The game may only know phones. Try **Compatibility → Appear as → Galaxy S24
  Ultra**, or only **Graphics card name → Adreno (TM) 750**. Online games may have rules against this, so use it at your own risk.
- **Game looks wrong or crashes with Vulkan?** Try **Compatibility → Graphics → OpenGL only**. A game made only for Vulkan,
  such as Zenless Zone Zero, won't start that way.
- **Uneven motion on a fast monitor?** Try **Frame rate → 60 Hz**.
- **Touch-only game?** With **Controller** on **Auto**, press **Start + Select** in the game to toggle a touch
  cursor. Move with the left stick and tap with **A**.
- **Time or date problems?** Try **Compatibility → Time conversion → Stock**. Melon Sandbox, Solar Smash and
  Subway Surfers request the [optional faster version](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#managed-time-conversion) by default.
- **Want a game to go on while you do something else?** Turn on **Keep running in the background**. Otherwise a game pauses
  when its window is minimised, fully covered or on another virtual desktop. It uses as much power as when you see it, and
  your screen stays on.
- **Want a shortcut?** Enable the desktop application menu option.
- **Want to see FPS?** Turn on **Show FPS, load and temperatures** and choose a **Stats layout**.
- **Too many notifications, or none?** An app asks before it shows notifications on your desktop. To change your answer, use
  **Notifications**.

[All settings and defaults](../Development/Android/ANDROID_APK_REFERENCE.md#per-app-settings) · [Gamepad controls](../Development/Android/ANDROID_APK_REFERENCE.md#gamepad) · [Desktop shortcuts](../Development/Android/ANDROID_APK_REFERENCE.md#menu-entries-2026-11-04)

## Steam shortcuts

On SteamOS, open the **Library menu** and choose **Steam shortcut…** to add Asgard itself to Steam. To add one game,
choose it in that game's menu. Then press **Add to Steam**. Steam adds it to the account that is signed in, and you'll find it in
your Steam library and in Game Mode.

If there's no **Add to Steam** button, or nothing shows up in Steam, add the file yourself in Desktop mode:

1. Choose **Show the launch file** to see where it is.
2. In Steam, choose **Games → Add a Non-Steam Game to My Library** and browse to the file.

Don't use **Add to Steam** in the right-click menu of the file manager. On current SteamOS it says it doesn't support the file.

On other Linux systems, `asgard steam-target` or `asgard steam-target "Game name"` in a terminal makes the file and shows where it is.
See [Valve's instructions for adding a shortcut](https://help.steampowered.com/en/faqs/view/4B8B-9697-2338-40EC).

This doesn't install the APK through Steam. If you've already added a shortcut, keep using it.
Asgard only prepares targets in data directories without symlinks or shared writable parents.
Remove old shortcuts in Steam. If you move Asgard, prepare a new shortcut.
If you choose a different Bifrost executable, close any open Asgard library window before opening the shortcut.

## Google account

Sign-in is experimental. Choose **Google account… → Sign in with Google…**, then enable
**Let this app use your Google account** in each game you trust. New apps start without access.
If access is off, a Play Games sign-in request can be cancelled without opening a window or pausing the game.
Asgard stores the sign-in unencrypted. Keep your Android data folder private.

### Signing in through the browser

Some games open their sign-in page in your browser. When you finish, the browser asks whether to open a link with
**Android app on Bifrost**. Allow it, and keep the game running until it has the sign-in.
If nothing comes back, another program on your PC may handle that game's links. Bifrost leaves those to it.

## Compatibility status

[Find your game](COMPATIBILITY.md) or run `asgard compat`. The badge describes the version someone tried.

- **Playable** means someone played it. **Flaky** means it crashed often during play.
- **Starts** means it opens, but nobody has confirmed it as fully playable yet.
- **Blocked** means the app ended the session. **Unknown** means there's no report.

<a name="setting-up-from-the-library-and-asgard-setup"></a>

## If a game won't start

- **Asgard not found?** [Check your installation and PATH](INSTALL.md#if-something-goes-wrong).
- **Stuck on Starting?** Right-click the game or press **Y** and choose **Last session**. Preparing the game can take time,
  especially after an update. **Open full log** shows what happened.
- **It crashed?** The red line under the game says why, and clicking it shows more. **Copy report** copies the details
  so you can paste them into a GitHub issue, with the phone the game thought it ran on. Bifrost takes out your user name, mail address and web addresses, but look
  it over before you post it.
- **Looking for a file you saved?** Right-click the app, or open the **Library menu**, and choose **Open saved files**.
- **No window?** Start from a Linux desktop, not a text console. Android windows need SDL3.
- **Can't find a game?** Choose **Library menu → Desktop layout** and search by title or package name.
  To switch back, click **Library menu → Gamepad layout** or open the menu with **Alt+L**.

## Uninstall and reset

Stop the game first. **Clear data…** erases local saves and in-game settings but keeps the game installed.
**Uninstall…** removes the game and its local data. To undo a display or controller change, use
**Restore defaults** in Settings instead.

<a name="signed-apk-installation-and-native-launch"></a>
<a name="optional-real-media-ndk-bundle"></a>
<a name="package-and-runtime-ownership"></a>
<a name="compatibility-boundaries"></a>
<a name="verification"></a>
<a name="home-and-returning-to-a-running-app"></a>

## For developers

[Commands](../Development/Android/ANDROID_APK_REFERENCE.md#the-asgard-command) · [All settings](../Development/Android/ANDROID_APK_REFERENCE.md#per-app-settings) · [Media](../Development/Android/ANDROID_APK_REFERENCE.md#optional-real-media-ndk-bundle) · [Package internals](../Development/Android/ANDROID_APK_REFERENCE.md#package-and-runtime-ownership) · [Limits](../Development/Android/ANDROID_APK_REFERENCE.md#compatibility-boundaries) · [Tests](../Development/Android/ANDROID_APK_REFERENCE.md#verification) · [HOME and resume](../Development/Android/ANDROID_APK_REFERENCE.md#home-and-returning-to-a-running-app)

# Keep your saves

[All guides](../README.md) · [Install a game](ANDROID_APK.md) · [Controls and display](Controls.md)

**Don't uninstall a game to update it.** Stop it, then install the newer APK or complete bundle over it.
The package and signing certificate must match. If Asgard says the signer differs, keep the current
install and check where the update came from.

## Which reset do I need?

- **Wrong display or controller setting?** Change it back in **Settings**, or choose **Restore defaults**
  and save to reset the game's Asgard settings. This doesn't erase your progress.
- **Clear data…** keeps the game installed but deletes local saves and in-game settings.
- **Uninstall…** removes the game and its local data.
- [Removing Asgard itself](INSTALL.md#remove) with the source installer leaves the Android library in place.

## Before clearing data or uninstalling

1. If the game supports cloud saves, check that your progress has synced. In the app's
   **Settings**, choose **Open app folder** (in the gamepad layout it's on the **App** tab). Go up one folder to find the whole
   Android library.
   Stop your apps and close Asgard before copying anything.
2. Check the folder path. For a normal installation it's
   `~/.local/share/bifrost/android`. See below if yours is somewhere else.
3. Copy the **whole folder**, including hidden files, to a private location outside the original folder.
   Check the copy finished before making changes. An APK alone isn't a backup of your progress.

The copy can include unencrypted sign-in data. Don't upload it with a bug report.
Some games keep progress on their servers. A local copy can't recover a lost account.

## Export a document to Linux (experimental)

Start the app with `BIFROST_ANDROID_FILE_EXPORT=1 asgard run com.example.game`, replacing the package with your
app's package name. In the app, use its **Save As** or **Export** button if it opens Android's **Create Document**
picker. Choose a **new** local filename in Asgard's Linux dialog. Cancel leaves nothing on Linux, and Asgard will
not overwrite an existing file.

This exports one file up to 8 MiB, once, if the app successfully closes the write stream. Use a local filesystem
that supports unnamed temporary files; if it doesn't, the export fails without replacing anything. Asgard can cancel
before Asgard starts publishing the final filename. If Linux is still finishing that write, check the selected folder instead
of assuming it was canceled. This does not let the app browse or read your Linux files. It does not export private progress automatically, import anything, or change where
games keep their normal saves and screenshots. Apps that use their own picker or require a reusable handle may not work.

## My library looks empty

Check the search box in the desktop layout first. If you just switched between a source checkout
and an installed copy, they may be looking at different folders.

- An installed copy normally uses `~/.local/share/bifrost/android`. If you set an absolute
  `XDG_DATA_HOME`, look in `$XDG_DATA_HOME/bifrost/android`.
- Running Asgard directly from the source tree normally uses `android-state` in that tree.
- A custom `BIFROST_ANDROID_STATE` or a command-line `--state-root` can select a different location.

Try opening the library the same way you did before. Don't merge or overwrite the folders.

[What gets deleted](../Development/Android/ANDROID_APK_REFERENCE.md#uninstall-and-reset) · [Account access](ANDROID_APK.md#google-account)

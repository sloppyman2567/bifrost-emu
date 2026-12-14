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

1. If the game supports cloud saves, check that your progress has synced. In the desktop library,
   choose **Settings → Open app folder**. Go up one folder to find the whole Android library.
   Stop your apps and close Asgard before copying anything.
2. Check the folder path. For a normal installation it's
   `~/.local/share/bifrost/android`. See below if yours is somewhere else.
3. Copy the **whole folder**, including hidden files, to a private location outside the original folder.
   Check the copy finished before making changes. An APK alone isn't a backup of your progress.

The copy can include unencrypted sign-in data. Don't upload it with a bug report.
Some games keep progress on their servers. A local copy can't recover a lost account.

## My library looks empty

Check the search box in the desktop layout first. If you just switched between a source checkout
and an installed copy, they may be looking at different folders.

- An installed copy normally uses `~/.local/share/bifrost/android`. If you set an absolute
  `XDG_DATA_HOME`, look in `$XDG_DATA_HOME/bifrost/android`.
- Running Asgard directly from the source tree normally uses `android-state` in that tree.
- A custom `BIFROST_ANDROID_STATE` or a command-line `--state-root` can select a different location.

Try opening the library the same way you did before. Don't merge or overwrite the folders.

[What gets deleted](../Development/Android/ANDROID_APK_REFERENCE.md#uninstall-and-reset) · [Account access](ANDROID_APK.md#google-account)

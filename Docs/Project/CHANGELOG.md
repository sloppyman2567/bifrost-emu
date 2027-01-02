# Changelog

All notable changes to **bifrost-emu** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html)
with pre-release version labels (`-alpha.N`, `-beta.N`, `-rc.N`).

Older releases are in the archive, unchanged: [2.0.0-alpha.2](../archive/CHANGELOG-2.0.0-alpha.2.md), [2.0.0-alpha.1](../archive/CHANGELOG-2.0.0-alpha.1.md) and [1.x and earlier](../archive/CHANGELOG-1.x.md).

## [2.9.0] — Much faster starts after an update, gigabytes of disk space back, and faster code (2027-01-02)

Thank you again to **frostlinuxdev**, who makes the Nadare launcher. These are their work:

- **F10**, which shows or hides the performance figures during a game
- highlighting text or dragging the cursor in a text field no longer closes the app
- threads and debuggers in `/proc` as Linux shows them
- a program's memory can only run as code where it holds code
- scrolling apps with the mouse wheel, and dragging with it as one finger; we added the choice between scrolling and zooming by app, and Ctrl

### Starting games

- **The first start after an update is up to 30 times quicker to prepare.** Asgard used to link every file of a game again, one by one.
  Umamusume, with its hundreds of thousands of files, took 16.3 seconds to get ready. Now it takes 0.54. Honkai: Star Rail, Subway Surfers
  and Smash Hit now take about as long. Smaller games used to need 7 to 10 seconds.
- **A starting app shows its icon** instead of a black window, until it draws its first picture. Umamusume's window was black for over 5
  seconds. On Wayland the window also appears sooner.
- **Android's media services start in a third less time** and stop at once instead of after two seconds.

### Disk space and memory

- **Gigabytes of disk space come back.** Asgard kept several copies of the same files. On one PC with many games that was 58 GB.
  Android's own files there went from 12 to 3.4 GB, and two games we measured from 2.9 to 1.5 GB. Each app is cleaned up when you start it,
  and your saves stay.
- **Translated code takes less memory.** The records Bifrost keeps of it are a quarter smaller, and so is code that comes back from the disk
  cache. That should help most in big apps with many processes, such as Firefox.

### Smoother and faster

- **Less stutter in OpenGL ES games with ASTC textures on AMD cards.** The graphics card unpacks them now, not the driver on the processor. One
  2048x2048 texture held a test program up for 54 to 174 ms. Now it's under 1 ms. Vulkan games and ETC2 textures already had this.
- **Each Android app keeps its own compiled shaders.** Graphics drivers keep them in one folder for all programs, and AMD's and Intel's throw old
  ones out at 1 GB. A game could lose its shaders to another program and freeze while it made them again. Every game prepares its shaders
  once more after this update. We haven't tried it on an NVIDIA card.
- **Shorter freezes when a game loads new code.** If your PC's memory was in pieces, a game could stand still while Linux made room; in
  Umamusume we saw 164 ms in one frame. In a test program the longest wait went from as much as 336 ms to under 1 ms in four of five runs,
  and 27 ms in the fifth.
- **Games that run at 30 FPS look more even.** Replaying a recording of Umamusume's lobby, 78% of the frames came within 1 ms of an even
  pace, up from 58%.
- **A faster CPU core, FrostJIT 1.5.8.** New code is translated about a fifth faster. When four threads want the same counter, as in Unity's
  job queue, they get through three times as fast, and one thread alone takes a third less time. Small loops with decimal numbers are up to
  22% faster, and asking for memory is 5% faster. These figures come from test programs.

### New

- **The mouse wheel scrolls in apps.** In games it still zooms. Ctrl does the other one, Shift goes sideways, and **Mouse wheel** in an
  app's settings changes it.
- **Android packages have their own icon, and Asgard opens them.** In the file manager, `.apk`, `.apkm`, `.apks` and `.xapk` files show a
  blue box. Choose Asgard to open one, and it asks before it installs.
- **ARM64 Linux programs can start by themselves.** After `bifrost-emu --binfmt on` you type `./program` instead of `bifrost-emu ./program`, in
  scripts too.
- **F10 shows or hides the performance figures** during a game. The frame rate there now follows a change within half a second.
- **Profiles can begin with the start of an app,** with `asgard start --profile APP`. They also say what a slow frame was waiting for.

### Fixed

- **Apps stay in their own folder.** An app made for it could read and change your other files, and reach the desktop's services and devices. We found
  this ourselves and know of no app that did it, but please update. Bifrost still isn't a full sandbox, so only install files you trust.
- **OpenGL ES and Vulkan answer as your graphics driver does.** We now run thousands of random graphics calls through Bifrost and compare.
  2.8.2 got something wrong in all 40 of our OpenGL ES test runs, such as colours, answers and the contents of buffers. Now all 40 match.
  Vulkan had one fault, on graphics drivers without a recent extension: a program could lose what it had just written to graphics memory.
- **Videos and sounds no longer stop opening** in an app that opens and closes many of them. Once in a while, none opened anymore until a
  restart.
- **Sound and video no longer get mixed up** when an app decodes or records several at once. Parts could be missing or wrong, or the app
  stopped.
- **Apps can reach shared storage as `/sdcard`,** the old name that some games still use.
- **Old notifications no longer stay on your desktop** after the app took them back. When an app sent many at once, some could be left
  behind. Notifications with a time limit now go in the app too, as on a phone.
- **The library's message about an older Asgard broker goes away by itself** after 10 seconds.
- **Highlighting text or dragging the cursor in a text field no longer closes the app.**
- **A game no longer turns blue after a key press.** Android tinted the whole picture to show where the keyboard was.
- **Linux programs** see threads and debuggers in `/proc` as Linux shows them, and a program's memory can only run as code where it holds
  code.
- **A rare crash** when old translated code was thrown away is gone.

## [2.8.2] — Programs with several threads no longer get stuck in slow code (2027-01-01)

- **Random slowdowns in programs with several threads are fixed.** Bifrost first translates new code quickly, and again properly once it runs
  often. With bad timing between two threads the second step never came, and all threads kept running the slow version. In CoreMark with 8
  threads that hit 17 of 74 runs, and the worst ran at a ninth of its speed. With the fix it's 0 of 72. Games use many threads too, so they
  could be hit, but we haven't measured one. Every version since 2.0.0 had this. The CPU core is now **FrostJIT 1.5.7**.

## [2.8.1] — A crash with the statistics over a game (2027-01-01)

- **Games no longer crash when a picture over them changes its size.** On Wayland, the statistics over a game could end it when they grew and
  shrank again, as they can when you record a benchmark. So could the pointer that a gamepad moves, near the edge of the window. Every
  version since 2.0.0 had this.
- **The update window helps if you built Bifrost from source.** It only named the latest release. Now it says which version you have, whether
  a newer one is out, and the commands that update it.

## [2.8.0] — Signing in through the browser, games that keep running, and apps that start as on a phone (2026-12-31)

Thank you to **frostlinuxdev**, who makes the Nadare launcher and sent us fixes
([#21](https://github.com/sloppyman2567/bifrost-emu/issues/21)). These are their work:

- getting back to the game after signing in through the browser
- games that unpack themselves no longer crash at the start
- Android's video decoder no longer stops at random
- the larger memory limit for apps that ask for it
- what apps find out about the phone: the touchscreen, `pm`, `/etc` and the older certificate folder
- installing with the AppImage on a PC without `readelf` or `debugfs`
- OpenGL in a build without SDL2

Keeping a game running in the background, files that belong to their app, and Android's shell commands started from their ideas. We built those ourselves.

What's new:

- **Signing in through the browser gets back to the game.** A game that opens its sign-in page in your browser waited forever. Now the browser
  asks to open **Android app on Bifrost**; allow it, and keep the game running until then. Links that another program on your PC handles stay with it.
- **Honkai: Star Rail no longer drops to 4 FPS** a minute after it starts. Bifrost copied a piece of graphics memory back and forth many times a frame;
  now the game uses it directly. Other Vulkan games that ask for memory the same way gain too.
- **A game can keep running while you do something else.** By default a game pauses when its window is minimised, fully covered or on another
  virtual desktop. Turn on **Keep running in the background** in its settings, and the game and its sound go on. It uses as much power
  as in front, and your screen stays on.
- **Apps can make temporary files.** Bifrost pointed them to a folder that doesn't exist, so the usual way of making one failed.
- **Some games that unpack themselves no longer crash at the start.** Bifrost looked for the game's first screen before the game had unpacked it.
- **Apps that ask for more memory get it:** 512 MB for their Java code instead of 192 MB.
- **Games hear that a Google sign-in was cancelled.** With **Google account** off, a game that uses Google Play Games never got an answer, and one that
  waits for it would hang.
- **Android's video decoder no longer stops at random** when your PC is busy.
- **Parts of an app that run on their own see the same screen as the app.** Pictures they made could come out at half size.
- **An app's files belong to it, and other folders don't.** Before, every file seemed to belong to an Android system account, and an app could list the
  folder with every app's data and create files in it. Now it gets the answers a phone gives.
- **Android's own shell commands are there.** Apps and their scripts can run about 200 of them, such as `ls`, `ps`, `getprop` and `ping`. The Android
  files Asgard downloads grew by 0.4 MB for that. `ps` lists the app's own processes, as on a phone.
- **Apps find more of what a phone has:** a touchscreen in the list of features, the installed apps through `pm`, `/etc`, and the folder where older
  apps look for security certificates.
- **Installing works on a PC without `readelf` or `debugfs`** if you use the AppImage. It brought its own along, but didn't look there.
- **Copying memory and turning decimal numbers into whole ones is faster.** In our small tests, a loop that copies memory needs 26 to 37% less time
  a step. We haven't measured a game yet. The CPU core is now **FrostJIT 1.5.6**.
- **The Japanese Umamusume is blocked again.** The game brought its device check back, and the library now says so. The Global version is still listed as playable.
- **Games that debug themselves no longer crash or freeze at random.** Some games start a second process that watches them. When it ended, Bifrost could mix
  up two signals and end the game, as in Umamusume a few seconds after the start. While it ran, one of the game's threads could stay stopped for good,
  and each pause of the game's threads took much longer than it should.
- **Programs that share data between processes no longer trip over each other.** Two processes could hold the same lock at the same time, which can
  damage what they share. When a process was closed or crashed while it held a lock, the others waited for it forever. Now each lock has one
  owner, and the next one in line gets it when the owner is gone.
- **No more black screen after you come back from the browser.** In Honkai: Star Rail, closing the Facebook sign-in page left the game black: its
  login window was there, but hidden behind an empty picture.
- **Videos filmed upright on a phone stand upright.** Apps that leave the turning to Android's video decoder showed them lying on their side.
- **Alarm clock apps can set an alarm.** They got an error before. An alarm rings only while the app runs.
- **Video plays on windows wider than 4096 pixels,** such as a full screen on a 5K display. It stayed blank there.
- **Fewer programs that hang for no reason.** A program that waits for a signal now wakes up when it comes, and signals no longer get lost when many
  arrive at once. Both could leave a program waiting forever.
- **More programs behave as on Linux:** ones that save to a memory area that is partly missing, watch a copied connection, or start short commands in a
  chain, as a shell does. In apps, paths that go up with `..` from an open folder work.
- **Simple 2D games show their picture.** Games that draw with Android's basic drawing calls stayed blank.
- **A game stays visible under its login window** when the window turns. It could disappear for good, and a game in landscape could turn back by itself when
  a login window opened over it.
- **Apps save where you were** when you switch away or open another screen, as on a phone.
- **Apps get answers from their other screens at the right moment,** and closing several screens at once no longer upsets them.
- **Find out why a game stutters.** Press **Shift+F9**, play, press **F9**: **Benchmarks** in the game's settings names what held up the slow
  frames. `asgard benchmark` also shows which code took the time. **F9** alone is still a plain benchmark.
- **Apps no longer get stuck before their window shows anything.** It happened now and then on the first start after an install or update, mostly in
  games with Google's or Firebase's code, such as Honkai: Star Rail. Starting them again helped.
- **Apps talk to Android's services more reliably.** When something interrupted a request at a bad moment, Bifrost could send it twice or lose the
  answer.
- **When an app crashes, its log names the library it crashed in,** so a crash report tells us more.
- **Linux programs that use an empty pointer now get the error a real PC gives.** Bifrost let them read zeros and carry on with wrong data.
- **The statistics over a game write its name right.** Honkai: Star Rail showed up as `Honkai:?Star?Rail`.
- A build without SDL2 has OpenGL again.
- **Updating may download 342 MB of Android files once,** because of the shell commands. If the whole Android image that versions before 2.6
  downloaded is still on your PC, Bifrost uses that instead. Your games aren't downloaded again.

## [2.7.0] — Faster sound, picture and encryption code, games with data files, and time played (2026-12-30)

- **Code for sound and pictures runs faster.** Many of the Arm instructions (NEON) that work on several numbers at once took a detour
  through memory. In our made-up game test, the sound and pixel part now runs 2.5 times as fast, and a whole frame takes about 10% less
  time. Built for Android, the same test runs 53% faster than on Waydroid; with 2.6.0 it was 34%.
- **Encryption and checksums are much faster.** In Android's own crypto library, AES-GCM, which most secure connections use, went from 65
  to about 1,400 MB/s, SHA-256 from about 200 to 1,180 MB/s, and SHA-1 at least doubled. They now run on your processor's own AES and SHA
  instructions. Some older Intel processors have no SHA ones; SHA stays as fast as it was there.
- **Short search loops run faster.** Code that looks through a list one entry at a time takes 5 to 35% less time a step in our tests. Games do
  a lot of that, but we haven't measured one yet.
- **The JIT disk cache loads code in groups** instead of one piece at a time. If you use that cache, an app starts a little faster from the
  second time on: about 5% less processor time in our test with one of Android's own programs.
- The CPU core is now **FrostJIT 1.5.5**, with these speedups.
- **Umamusume gets its full 30 FPS on fast screens.** On a 165 Hz screen it only reached 27. Both versions of it, and The Battle Cats, now use the **60 Hz**
  frame rate setting by default. If you chose a frame rate yourself, it stays.
- **Games with separate data files (OBB) can be installed.** Some bigger games keep their levels and sound in such files, and without them
  they stop or ask for a download. An `.xapk` now brings its own along. For separate ones, drop the APK and the `.obb` files on the
  library together, or run `asgard install game.apk main.123.com.example.game.obb`. If you installed such an `.xapk` before, install it again.
- **`asgard stats` shows how long you have played**, in total, today, in the last 7 days and in each game. Only time with the game in front counts.
  Each game's card in the library shows its time too. It starts with the sessions Asgard still has a record of, and keeps the totals from now on, even for a game you remove.
- **The open library takes less of your processor while you play.** It read its whole list again every 1.5 seconds, about a tenth of one
  core. A running game now tells it when something changes, so it looks every 10 seconds unless you are using it.
- **Dialogs no longer flicker.** The dark shade behind a dialog could show for a moment and then vanish behind the game. It now stays, and
  fades in and out as on a phone. On X11, the dialog itself no longer starts as a black box. Dialogs that some games make on a thread of
  their own don't have the fade yet.
- **Hints and drop-downs behave as on a phone.** A tap beside a small hint only closed the hint; now it reaches what you tapped. A
  drop-down inside a dialog could open in the wrong place. Videos and effects that an app puts on top of each other now stack in the right order.
- **A game in the background lets the screen turn off and lock.** `asgard list` calls such a game **idle**.
- **Return to app** brings the window back on Wayland. A minimised one stayed in the taskbar, and one that a game had hidden to show the
  library could stay away for good. The button also appears as soon as a game goes to the background, not seconds later.
- **New in the list of games:** Hill Climb Racing, Bloons Monkey City and Chess (AI Factory) are playable. Coin Master and Earn to Die Lite start,
  but get no further than loading.
- The library now says why **Roblox** and **TrickCal** don't work: Roblox doesn't allow emulators, and TrickCal checks for root.

## [2.6.1] — The Japanese Umamusume is playable (2026-12-29)

- **The Japanese version of Umamusume is playable**, tried with version 2.34.0 and a new account. Older versions stopped at a device
  check when they connected, and this one doesn't ask for it. That's the game's doing, so an update to it could block it again.
- **Open no longer jumps to Settings.** After you clicked **Open** in the desktop layout, the settings button beside it looked selected.
  The app stays selected now.

## [2.6.0] — Firefox pages stay visible, and secure connections hold (2026-12-29)

- **Firefox works.** Pages, videos, downloads, uploads and signing in to a Google account have all been tried. It has the new label
  **Works**, for apps that aren't games. **Family Island** runs smoothly now, tried with a newer version
  of the game.
- **Smash Hit is playable**, with very good performance. It keeps the shape it opened at, because the game closes itself when its window
  changes size.
- **Firefox tabs no longer turn dark.** A page that opened after its window could stay hidden until you resized the window. Other apps
  that show a video or a web page in part of their window could have the same problem.
- **Firefox needs less processor time to show a page.** Putting a finished picture into the window takes about 1.3 ms instead of 3.1 ms
  on a wide screen. Other apps that draw the way Firefox does gain too.
- **Firefox no longer counts as playing a game.** Your PC may turn off its screen and go to sleep while Firefox or another app that isn't a
  game is just open. A video in it still keeps the screen on, and so does a game while it runs.
- **Notifications work both ways.** Click one to open the app at the right place, use its buttons, or dismiss it, and the app knows.
  You can pause a YouTube video in Firefox right from its notification.
- **Deleting a download in Firefox works.** The download left the list, but its file stayed. Now it goes from your Bifrost folder too,
  unless you moved or copied it somewhere else.
- **A finished download opens on your PC.** Click its notification, or the file in Firefox's list. Pictures, videos, music, PDFs and text open
  in your usual program; for anything else, its folder opens.
- See-through pictures from apps like Firefox have the right colors now. They came out too dark.
- An app that opens a page it already has open goes back to it, instead of opening a second copy. A maximized window stays
  maximized when its app comes to the front.
- **The library fits apps that aren't games.** It says **Open**, "Running" and "Recently opened" instead of **Play**, "Playing" and
  "Recently played".
- **Asgard has its own icon**, in the library window and the application menu. The menu entry is now called **Asgard** instead of
  "Bifrost Android apps".
- **You can use the whole desktop layout with a keyboard or a gamepad.** The arrow keys and the D-pad reach every app and button, an
  outline shows where you are, and Enter or **A** presses it. In a settings window, Up and Down go to the next
  setting instead of changing the one you're on. The outline only shows for a keyboard or gamepad, not for a mouse.
- **Dragging works properly with a gamepad connected.** A stick is never quite still, and some games took its tiny movements for touches.
  In Smash Hit, a drag in the menu got stuck.
- With a gamepad you can now read how an app runs and its tips: **Settings → Compatibility → How it runs**. **Open app folder** is on the
  **App** tab.
- **The statistics show each app on its own.** With Firefox open, a game's memory, GPU load and video memory used to include
  Firefox's too. They also just say **OpenGL ES** or **Vulkan** now, where it used to be "Android EGL (OpenGL ES)".
- **You can open the JIT disk cache from the library.** An app's **Settings → Performance** shows how much it stores and has a button for
  its folder. **Library menu → Disk cache limit** opens the folder of all apps. The cache starts empty after this
  update and fills again the first time you run each app.
- When an app crashes, the library says so in a few plain words. The details are in **Copy report** and the developer options.
- The last session button closes its panel when you press it again, and an app's **Open** button keeps its size.
- **Encrypted data no longer comes out wrong once in a while.** In a program with several threads, a short piece could be scrambled, and
  a game could lose its connection over it.
- **A rare freeze is gone.** In a program with several threads, two of them could each miss what the other had just done, and wait forever.
- **Newer Arm instructions work**, such as those for SHA-3, SHA-512 and half-precision math. Programs that use them without asking first
  used to crash.
- The CPU core is now **FrostJIT 1.5.4**. Translating new code takes a little less work, and programs that build it in can ask which Arm
  features it has and fork while other threads run.
- **34% faster than Waydroid in a new test** that plays frames of a small made-up game, and ahead in all six parts. It isn't a real game, so
  it doesn't promise a frame rate ([results](../Development/PERFORMANCE.md#a-made-up-game)).
- On systems with older graphics software, such as Ubuntu 24.04, Bifrost no longer tells a game that a Vulkan function is there when it
  isn't. The same goes for OpenGL functions in Linux programs.
- **Setting up Android games downloads about 350 MB instead of 1.1 GB.** Setup now gets only the Android files that Asgard uses, from
  our GitHub. If that doesn't work, it takes the whole image from SourceForge, as before.
- Two apps opened at the same moment both start. Right after an update, the second one could stop with "Media routing changed".
- After an update with `install.sh`, the **About** page shows the current license texts, also if you first installed Bifrost with the
  AppImage.

## [2.5.0] — games and programs start sooner (2026-12-26)

- **JIT quick start** is on by default, for games, their helpers and Linux programs. Subway Surfers loads about 13% sooner with it,
  microG and the Play Store stand-in are ready 27% sooner, and short Linux programs need about a quarter less CPU time. Once a game
  has loaded, it plays the same. To turn it off for an app, set **JIT quick start** to **Off** under **Settings → Performance**. For
  a Linux program, start it with `BIFROST_QUICK_START=0`.
- **Busy code is translated once, not two or three times.** Bifrost now notes which way a branch usually goes while the code is still new,
  so its better version is right the first time. Android's app compiler needs 10% to 14% less CPU time, and a test that imitates a game
  menu 5% less.
- **JIT regions** pick the code they join better. A small script engine, which regions used to slow down by 5%, now runs about 15% faster with
  them, and a test that imitates a game menu gains 9% instead of 1%. They also make less extra code, and most are ready without a
  separate count. In programs with several threads, regions no longer spoil the CPU's guesses about returns: a text parser that took 14%
  longer with them is now 4% faster. Regions are still off by default: turn
  them on for an app under **Settings → Performance → JIT regions**.
- **Vector math is faster.** Several operations in a row now share one check for invalid results. Moving points with a 4x4 matrix, as 3D
  games do, takes 14% to 26% less CPU time in a test loop. When a combined multiply and add meets an invalid result, which some games leave
  in unused parts of a vector, the loop now runs over 20 times as fast. Programs that mostly calculate one number at a time stay the same.
- The CPU core is now **FrostJIT 1.4.0**, with all of the speedups above.
- A program no longer crashes Bifrost when a file it runs code from gets shorter while it runs. It gets the same error as on Linux.
- **Calls through a tagged pointer work.** Arm ignores the top byte of an address, also when a program jumps to it; Bifrost crashed the
  program there. A jump to an address that isn't a multiple of 4 now gives the same error as on an Arm CPU.
- A program that jumps to an address without code and catches the error no longer gets closed by Bifrost once in a while.
- With the JIT disk cache on, code loaded from it now takes about half the memory it did. Bifrost fills the cache again the first
  time you run each app after this update.
- A benchmark is kept when the game crashes, closes itself or is stopped. Bifrost saves it every 5 seconds while it records, so at
  most the last few seconds are missing.
- In an app's **Benchmarks** settings, the outline around **Copy results** fits the button again once it says **Copied**.
- The library keeps showing which games are running while the **Bifrost updates** window is open. Before, the cards stood still until you
  closed it.
- With a keyboard or gamepad, the chosen button in a window has one outline, without a second box around its text. The **Google account**
  window and the yes or no questions have that outline now too.
- **New license: 0BSD** instead of the Unlicense, for Bifrost and for FrostJIT. You may still use the code for anything, without credit.
  Earlier releases stay under the Unlicense, and other projects' code in here keeps its own license.

## [2.4.1] — Plants vs. Zombies FREE is playable (2026-12-25)

- Plants vs. Zombies FREE no longer crashes at every start after an update from before 2.0.0-rc.3
  ([#20](https://github.com/sloppyman2567/bifrost-emu/issues/20)). Asgard couldn't read the notification channels it had saved on
  the older Android image. It now puts such a file aside, and the app makes its channels again. Other apps with a vibrating
  notification could crash the same way.
- On Wayland, a game no longer freezes when Back sends it to the background, or when you return to it. Plants vs. Zombies FREE did
  both.
- Plants vs. Zombies FREE takes clicks and touches. It looks for a touchscreen among Android's input devices, and Asgard didn't list one.
- `asgard --debug input` now shows mouse clicks and touches in Android games, and what the game was sent for them.

## [2.4.0] — faster code and much smoother big games (2026-12-25)

Games feel much smoother than on 2.3.0. Test programs run faster too: a physics test needs 23% less processor time, and Android's own
app compiler 15% to 22% less. You can now also record how a game runs, feel your controller vibrate, and get the libraries a Linux
program is missing with one command.

**Found a game or app that works?** Tell us in [the pinned issue on GitHub](https://github.com/sloppyman2567/bifrost-emu/issues/9). Say
in a few words how it runs, and add a picture or a video if you can.

### Smoother games

- **Zenless Zone Zero is far smoother in its city.** In 23 minutes of city, puzzles and battles, no frame in the city took longer than
  about 60 ms. Before, waiting for new textures alone could stop the game for half a second.
- Textures no longer hold up the game while they're converted for your graphics card, and small ones convert up to 17 times faster.
  We've only tried this on an AMD card.
- Writing to graphics memory is hundreds of times faster in some places. Fights in Zenless Zone Zero do this a lot.
- One thing that slowed big games down the longer you played is gone: after a while in Zenless Zone Zero, closing a file took 25 times
  longer.
- A game no longer stops while Bifrost makes room for new translated code.

### Faster code

These are results from test programs, compared with 2.3.0 unless a line says otherwise. How much a game gains depends on the game.

- **Against Waydroid:** with one thread, Android CoreMark runs at 68% of native speed on Bifrost, and at 72% with **JIT regions** on.
  Waydroid reaches 57%. With **JIT quick start** on as well, Bifrost also wins 17 of 27 smaller tests. [All
  results](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid).
- **Physics:** a pile of colliding shapes in the Box2D engine needs 23% less processor time.
- **Small functions:** programs that call many of them, like Android's app compiler, need 15% to 22% less.
- **Locks:** taking a free lock is more than three times as fast. A busy fight in Zenless Zone Zero does that about 750,000 times a
  second.
- **Sines and cosines:** almost twice as fast in Android games.
- **Short loops** that run for a long time take about a fifth less time in apps with several threads.
- Translated code is about a quarter smaller in the busiest parts of Unity, so more of it fits in your processor's cache.
- Programs run 3% to 8% faster on systems that only hand out large memory pages on request.
- The CPU core is now **FrostJIT 1.3.0**, one of the fastest ARM64 translators for PCs. With regions and quick start on, it has four
  tiers: quick translation for new code, and more thorough ones for code that runs a lot.

### New speed settings

You'll find these under **Settings → Performance**, for each app. All three are off by default, except the disk cache in Subway Surfers.

- **JIT quick start** (experimental) gets new code running about three times sooner, then improves it once it runs often. Subway Surfers
  loads about 13% sooner, a bit more than a second. Once a game has loaded, it plays the same. Only two games have run with it so far.
- **JIT regions** (experimental) translates busy code in longer pieces. Code made of many small functions gains the most, up to 1.6
  times the speed. If a game crashes or gets slower, turn it off again.
- **JIT disk cache** saves translated code for the next start. With a filled cache, Umamusume's main thread spent about 1.4 seconds less
  on translating while it loaded (one run each). It takes up to 1 GB for each app. It isn't new, but it's no longer experimental.

### Controllers

- **Vibration works.** Games can shake your controller, and when a game would make a phone vibrate, your controller does that instead.
  It works in Linux games that use SDL2, too.
- **Triggers work** in games that use Unity's newer input system, such as Zenless Zone Zero.

### Benchmarks

- Press **F9** in an Android game to record how it runs, and again to stop. On a controller, hold **Select** and click the **right
  stick**. You see the frame rate, the 1% and 0.1% lows as MangoHud counts them, the longest frame, and how busy your processor,
  graphics card and memory were.
- Every recording is kept. Open a game's settings and choose **Benchmarks** to look at them, copy the results or compare two versions of
  Bifrost. In a terminal, use `asgard benchmark`.

### App library

- Asgard tells you when a new version of Bifrost is out. It checks every two hours while it's open, and never downloads one by itself.
  You can turn the notice off in **Library menu → About Bifrost…**.
- You can choose how much disk space the saved code of all apps may use: **Library menu → Disk cache limit…**. The default is now 8 GiB
  instead of 4, and the most is 64 GiB.
- On a PC with two graphics cards, like many laptops, you can choose which one a game uses: **Settings → Performance → Graphics card**.
  Pick **Dedicated** for speed or **Integrated** to save battery. For Linux programs, use `--graphics-card dedicated`.
- App settings have a new **Performance** tab. In the gamepad layout, the settings are now on tabs instead of in one long list. Switch
  with **LB** and **RB**.
- With a controller in the desktop layout, going up past the first entry of a menu no longer jumps to the buttons at the top of the
  window.
- In the gamepad layout, the row of games no longer moves when you close a menu after scrolling with a mouse.
- **Copy report** now says which phone, chip and graphics card the game saw, and what you changed them to.

### Linux programs

- **Missing a library? Bifrost now helps.** When a program can't start without some libraries, Bifrost lists them all and shows the
  command that downloads them: `bifrost-emu --setup-rootfs --for ./program`. [The
  guide](../Development/ROOTFS.md#libraries-for-one-program) says what it can't add.
- Programs that use PulseAudio's simple library (`libpulse-simple`) no longer fail to start because it's missing.
- `--setup-rootfs` works a second time when Bifrost's own files are read-only.

### Fixes

- Games and programs that check how much memory they use now get a sensible answer.
- A program that waits for another one it started now reacts right away to a signal, such as a request to stop.
- Signals no longer get lost when many arrive at once.

## [2.3.0] — ray tracing, faster Vulkan and shorter freezes (2026-12-23)

### Graphics

- Games and programs that use Vulkan can now use ray tracing if your graphics card has it. We tested it with programs of our
  own, not with a game yet.
- Android games that use Vulkan draw straight into their window. Until now the processor copied every picture twice, and the
  game had to wait for it. With vertical sync on, these games now also keep to your screen's refresh rate. We ran
  Zenless Zone Zero this way on Wayland and a small app of our own on X11. We haven't tried an NVIDIA card yet.
- Bifrost spends 3 to 7 times less time on each Vulkan command. We haven't measured yet how much of that a game notices.
- Fixed several crashes in Vulkan. Long lists, big shaders and big shader caches are no longer cut off or refused.
- Games now get an honest answer when they ask whether a Vulkan function exists. If a game that used to start no longer does,
  please report it.
- Android games that load many textures at once, such as Zenless Zone Zero, now have all of them converted on the graphics
  card. Big loads were left to the processor, and in one session that took a third of its work.
- Fixed a crash when a game used texture memory while Bifrost was still reading it. It could also overwrite the game's own
  data.
- Fixed a crash in Zenless Zone Zero on AMD cards while it loads. The game unpacked some textures by itself and wrote past the end
  of its memory. Your graphics card does that work now, in every Android game that uses Vulkan. NVIDIA cards get this too, but we
  haven't tried it on one yet.
- On X11, the picture keeps up with the window when you drag its edge. We checked this with KDE's window manager only.
- An Android app that takes a picture of its own Vulkan screen gets an empty one for now, because the game draws straight into the
  window.

### Android games

- Umamusume freezes for less time while it starts. Bifrost has a fast way of converting times, and a mistake had
  switched it off in all apps that use it. One freeze went from about 1.05 to 0.75 seconds.
- Zenless Zone Zero is now listed as playable. It's stable and can run well, depending on your PC. Moving to another part of the
  city takes about 4 seconds instead of 8 or 9. We haven't tried battles yet.
- Honkai: Star Rail is now listed as playable too. Battles work, and it runs well on the PC we tried.
- Games unpack their compressed files about twice as fast.
- Large Unity games lose less time when the engine and the game's own code call each other. In Zenless Zone Zero that was up to a tenth
  of a slow frame. We haven't measured in the game yet how much this fix gains.
- The math that games use to normalize directions and count bits runs about 12 times faster. In Zenless Zone Zero it took about
  half a millisecond of each frame, and more in slow ones.
- Some CPU instructions that Umamusume's lobby uses a lot, and that Bifrost handled slowly, are now translated.

### App library and installer

- You can use the installer with a controller.
- The gamepad layout works with a mouse. Clicking most settings, **Save** or **Cancel** did nothing before, and a double-click could start
  the game next to the one you clicked.
- You can add device properties and type a graphics card name in the gamepad layout's settings. That needed the desktop layout.
- The blue outline around the selected setting moves with the page when you scroll.
- While a game keeps your PC awake, your desktop shows the game's name and icon instead of `bifrost-emu`. We checked this on KDE.
- An update tells you when the Android part hasn't changed, and skips copying it. This starts with the update after 2.3.0.
- You can choose the graphics card name a game sees: **Settings → Compatibility → Graphics card name**. Some games only know phone
  chips and draw a blurry picture on anything else. With a phone chip's name, Zenless Zone Zero looks notably sharper. It's off
  unless you set it, and online games may have rules against it. The stats show your real card and the name the game sees.
- A game can think it runs on a Galaxy S24 Ultra: **Settings → Compatibility → Appear as**. Some games only turn on higher
  resolution or quality for phones they know. It's off unless you pick it, and online games may have rules against it. With it,
  Zenless Zone Zero drew its title screen with about 1.8 times as many pixels. We haven't compared other games yet.
- You can keep a game away from Vulkan: **Settings → Compatibility → Graphics → OpenGL only**. Try it if a game looks wrong or
  crashes with Vulkan. A game made only for Vulkan won't start that way. We checked it with a small app of our own, not with a game yet.
- **Copy from another app**, also in the Compatibility settings, takes over the phone and the graphics card name you set for another
  app.
- The stats in the game window show how much of the graphics card and its memory the game uses, after its CPU and RAM. The window
  title shows the game's graphics memory in Vulkan games too. On NVIDIA cards, Vulkan games now also show the card's load, temperature
  and memory. We haven't tried that on an NVIDIA card yet.
- The stats also show how much of a game's memory your PC has moved to swap, for example `5.0 GB + 2.7 swap`. Until now that part
  just went missing, so a game could seem to use less memory the longer it ran.
- The stats in the game window name the Bifrost version on a line of its own.
- The card of a running app counts the seconds you've played. App settings start with the ones you're most likely to need:
  window, frame rate, resolution, rotation and controller.

### Fixes

- You can change the device name an app sees again. Bifrost ignored a saved `property.ro.product.model`, and the brand,
  manufacturer, device and name settings beside it.
- When an Android app crashes, the crash reporter in Android's WebView can now read the app's process information. It used
  to give up without a report, because Bifrost left the list of groups out.
- A program or game that has finished no longer stays open because one of its threads is stuck. It closes after a second.
- A timer or another signal can no longer make a file write fail, which could lose data. Interrupted reads, writes and waits now
  go on by themselves as on Linux.
- Programs that add up long lists of numbers run faster. The neural network test in CoreMark-Pro takes 12% less time.
- Updated the CPU core to FrostJIT 1.2.0.

## [2.2.5] — Add to Steam works on SteamOS (2026-12-23)

- **Add to Steam** in the app library no longer says that the file isn't supported. It used SteamOS's own command, which
  turns away launch files like ours on current versions. Asgard now hands the file to Steam directly.

## [2.2.4] — Add to Steam, a smaller cache and safer system calls (2026-12-23)

### Steam Deck

- The app library can add itself or a game to Steam. Choose **Steam shortcut…** in the Library menu or in a game's menu, then
  **Add to Steam**. You no longer have to look for a file in a hidden folder. We haven't tried the button on a Deck yet; if it
  doesn't work, **Show the launch file** takes you to the file.
- The library no longer shows a red message about `gameoverlayrenderer.so` when you open it from Steam. It was harmless.
- The Deck's controls are listed as "Controller" and no longer as `#SettingsController_SteamController`.
- Subway Surfers works in Game Mode.

### Android games

- The disk cache for translated code now cleans up after itself. All apps together keep to about 4 GB, and what an older version of
  Bifrost stored goes after a week without use. It used to keep everything. The cache is still off unless you turn it on in
  an app's settings.
- Games that keep checking how much memory they use, such as Subway Surfers, lose less time to it.
- Solar Smash no longer crashes, and Animal Revolt Battle Simulator starts. See [Compatibility](../Players/COMPATIBILITY.md).

### Fixes

- A program that asked for the full size of a network message could crash Bifrost, or have its own memory overwritten, when the
  message was longer than the room it had. The same went for asking how long a file's extra attributes are.
- Reading from a pipe or a connection into several buffers at once no longer waits forever or loses data.
- The interpreter (`--no-jit`) no longer crashes when a program reads past the end of a file that got shorter.
- We now run thousands of random system calls on Bifrost and on Linux and compare the answers. That turned up many small
  differences in files, memory and signals, and we fixed most of them.
- Updated the CPU core to FrostJIT 1.1.1.

## [2.2.3] — Subway Surfers runs smoothly again (2026-12-22)

- Fixed a slowdown that came with 2.2.0. Subway Surfers checks how much memory it uses about 60 times a second, and each check
  held it up for about 3 ms. It's smooth again on a 165 Hz PC and on a Steam Deck, where it had dropped to 30 to 40 FPS.
  Other games that do the same check were slowed down too.
- Some programs set aside a huge range of memory before they use any of it. That's now instant. Setting aside 1 TiB used to
  take about a second and 256 MB of real memory.

## [2.2.2] — OpenGL ES 1 games, and a picture on X11 (2026-12-22)

- Games that use OpenGL ES 1, the oldest kind of Android graphics, now draw. They used to close with `EGL_BAD_ALLOC` or
  show nothing. World of Tanks Blitz closed at its opening screen because of this, and is now playable.
- Android games no longer turn black after their opening screen on X11 while the sound keeps playing. They also sit in the middle of the
  window at the right size, so taps land where you see them. A Steam Deck in Game Mode showed the same black screen. We haven't
  tried this fix on one yet.
- On X11, a see-through dialog no longer turns the game behind it black.
- The text in the app library's menus no longer gets squashed on a small screen. The menu scrolls instead.

## [2.2.1] — the app library fits the Steam Deck's screen (2026-12-22)

- The app library no longer cuts off or squeezes its title and buttons on a small screen, such as a Steam Deck's in Desktop
  Mode. When there's no room, **Steam shortcut…** and **Updates…** move out of the way. You'll find them in **Library menu**.
- On a small screen, the library opens maximized the first time.
- App settings scroll when they're taller than the screen, so **Save** and **Cancel** are always there. Scrolling with the
  mouse wheel no longer changes a setting under the pointer.

## [2.2.0] — Firefox, files shared with your desktop and less stutter on AMD cards (2026-12-22)

### Highlights

- Firefox opens web pages. Downloads, uploads and copying pictures work too.
- Everything your Android apps save is in one folder on your PC, `~/Bifrost`.
- Android games that load ETC2 textures on AMD cards, such as Umamusume, stutter less.
- Asgard opens in a normal window on a desktop, and tells you more often why an app crashed.
- We compared Bifrost with real Linux and fixed over 100 wrong answers. Programs stop when you ask them to, and file locks work.

### Android apps

- Firefox opens web pages. It used to close itself soon after starting, because Bifrost couldn't show what an app's
  helper process draws, and Firefox draws every page that way.
- Fixed a crash when an app received several network packets in one call and the system had to cut off some of their details.
  Firefox hit this on sites that use HTTP/3. That call also no longer clears the unused end of the app's buffers.
- Everything Android apps save for you is now in one folder, `~/Bifrost`. Downloads work now and go to
  `~/Bifrost/Downloads/<app>/`. Pictures go to `~/Bifrost/Pictures/<app>/`; ones you already have stay in
  `~/Pictures/Bifrost`. Files don't take up space twice, and Bifrost never replaces a file you already have.
- Picking a photo or file in an app, for example to upload it, opens your desktop's file window. It used to close
  Firefox. The app only gets copies of the files you choose, so it can't change the originals.
- You can copy and paste pictures between Android apps and your desktop, not just text. It follows the same setting, now called
  **Share the clipboard with the desktop**. An app only gets a picture from your clipboard when you paste it.
- Selecting text on a page, or choosing a download from the long-press menu, no longer closes Firefox.
- When a picture drawn by a helper process or by the CPU changes size, it's drawn again at the new size. An app could close
  when you made its window bigger.
- An app can only open your browser or a file window right after you click, tap or type. Moving the mouse over its window used
  to be enough.
- The last picture before an app goes quiet is no longer dropped when the desktop is busy.
- Apps can read their files again when they open them with permission bits they don't need. Linux ignores those bits, but
  Bifrost refused to open the file. TrickCal does this. It gets further now, but still crashes.

### Installing and using Asgard

- When an app crashes, the library says why, such as "The app tried to pick a photo, and Bifrost can't do that yet." It
  used to say it knew no cause, even when the log had one. **Copy report** in **Last session** copies the details for a bug
  report, with your CPU and graphics card but without your user name, mail address or web addresses.
- **Stop** works right away on an app that's still starting. It used to finish getting the app ready first, which could take
  over ten seconds, while the button went back to **Stop** as if you hadn't pressed it.
- Asgard's background service now quits 10 minutes after your last app closes, as it was meant to. It used to stay for
  good once an app had started its video decoders, and kept about 80 MB of memory.
- **Open saved files** in an app's menu and in the Library menu opens what your apps saved to `~/Bifrost`.
- **About Bifrost** in the Library menu shows the version, the projects Bifrost relies on and their licenses. The AppImage now
  includes the full license texts of everything it brings, and installs them too.
- Long messages in the gamepad layout are no longer cut off at the top and bottom.
- On a desktop, the app library now opens in a normal window with the grid of games and the search box. In Steam's Game
  Mode it opens full screen in the gamepad layout. If you already picked a layout in the **Library menu**, it stays. To
  get the full-screen one back, choose **Library menu → Gamepad layout**.
- In the gamepad layout, the button hints, menus, settings and clock grow with the screen. The compatibility icons sit on a
  dark disc, so busy game art no longer hides them.
- Only one thing looks selected at a time: the game's ring fades while you're on **Play** or **Settings**. The mouse-only
  **Updates** button is gone from this layout; use **Check for updates** in the Library menu.
- The gamepad layout now starts with the game you played last. It remembers its own sort order, so the one you picked
  for the grid doesn't change. The row of games fades out where there's more to see.
- An empty library in that layout only shows the buttons that do something there.
- The AppImage installer lists what it's really doing. A plain update only says it's updating Bifrost and Asgard. The
  Android steps only show up on a first install or when the Android image changes.
- Setting up Android unpacks the big image once instead of twice or more, so it finishes sooner.
- An app that opens but isn't confirmed as playable is now marked **Starts** everywhere. The **Title screen** label is gone.
- The website and install guide start with the ready-made installer, and `sh install.sh` for building from source. The website's front page
  plays a Subway Surfers clip.
- The **Bifrost updates** window now fits its whole message. It used to cut off the top and bottom lines.

### Graphics

- Fixed stutter in Android games that load ETC2 textures through OpenGL ES on AMD cards, such as Umamusume.
  Bifrost now decodes these textures on the graphics card. A 2048x2048 one used to block the game for
  about 54 ms and now takes under 1 ms of the game's time.
- Some Unity games avoid ETC2 when the graphics card's name contains AMD, so Bifrost leaves AMD out of the name.
- Both are on by default for Android apps. To turn them off, use **Decode ETC2 textures on the GPU** in the
  app's settings.
- Common OpenGL binding calls do less CPU work. Android apps can map buffers
  independently in separate EGL contexts, even when the buffer numbers match.
- Fixed range mapping through `glMapBufferRangeEXT` and restored the GL error
  for unbinding an invalid texture target.
- Frame traces show how long Bifrost waited for the Android display deadline
  separately from the buffer swap.

### Linux programs

We compared Bifrost with Linux itself: 326 small questions, and part of the Linux Test Project, the kernel's own test
collection. Most of these fixes help Android apps too.

- A program that is waiting now stops when you ask it to. A normal `kill` or closing its terminal could do nothing, and only
  a forced kill worked. Signals that arrive just before a program goes to sleep are no longer lost.
- A program that waits with a time limit is no longer told that time ran out when another part of it woke it at the last
  moment. It could miss that wake-up and stall.
- File locks work between programs. Databases such as SQLite use them so that two programs can't write at once. A lock could
  vanish when a program stopped using shared memory on the file, stay after the file was closed, or not be supported at all.
- Shells can manage jobs: process groups are real, `kill` reaches a whole group, and Ctrl+C goes to the job in front.
- A program sees its real process number instead of 1, so it matches what its child processes see.
- Bifrost no longer says "done" for things it didn't do. It now does them (locking memory, wiping memory in a child process,
  priorities) or refuses as Linux does (setting the clock, changing the computer's name, sealing memory).
- Asking which parts of memory are loaded, with a size that was too big, no longer writes over the program's own memory.
- Changing a file's permissions with the newest call for it (`fchmodat2`) no longer reaches outside the app's own folder.
- Using a file or network connection after closing it is always an error. It could reach one that Bifrost itself had open.
- A program in its own root folder can create sockets there, which D-Bus and similar services need.
- A program that looks up its own memory use in `/proc` sees its own numbers. It saw Bifrost's memory, and a size of 65 TB.
- Removing `folder/.` no longer deletes the folder. Linux refuses it, and so does Bifrost now.
- Six less common file calls (`preadv2`, `pwritev2`, `copy_file_range`, `sync_file_range`, `readahead` and `fadvise64`) work
  on the program's own file. They used the wrong file number, so they failed, and could have hit a file Bifrost itself had open.
- A program and the child processes it starts now really share the memory they ask to share. Each used to get its own copy.
- `close_range`, which programs use to close leftover files before they start another program, now works. It closed nothing
  when asked for "everything from here up", and closed files at once that should only close later.
- Files in `/proc` look like they do on Linux: read-only, on the `proc` file system and with a size of 0. Bifrost said anyone
  could change them.

### FrostJIT

Most of these speedups come from small tests. Umamusume is the only game we've compared.

- Android apps skip the bounds check on most loads and stores, as Linux programs already did. A long Java test used about
  35% less CPU time. On systems that block `userfaultfd`, the checks stay on.
- The checks that remain cost less: FrostJIT strips a pointer's tag only when the check fails. Small Android test programs
  used about 4% to 11% fewer CPU cycles. Set `BIFROST_LAZY_TAG=0` to turn off both changes and compare.
- Translated code is smaller, so more of it fits in the CPU's code cache. On Umamusume's home screen the main thread used
  about 11% less CPU time per frame. The game still runs at 30 FPS there, and its short hitches haven't changed.
- The experimental JIT disk cache no longer slows down the run that fills it. A background thread saves the code while
  the program runs normally. A long Java test took 3% longer while filling, down from 52%, and 7% less time
  once the cache was full.
- Code loaded from the cache now speeds up like any other code once it runs often. The cache may use 1 GB per app,
  up from 512 MB. Old cache files are rebuilt on the next launch.
- Setting a bit that is already set, with ARM's older atomic instructions, no longer takes a lock. It is about twice as
  fast. Umamusume does this constantly.
- Setting one lane of a vector and adding neighbouring lanes, which Unity uses for 3D math, run directly instead of
  through a slower helper. They're 7 to 15 times faster.
- Loops in single-threaded programs run faster again. Since 2.1.0 every pass checked for signals such as Ctrl-C; now a signal
  stops the loop by itself. CoreMark uses about 3% fewer CPU cycles, as fast as in 2.0.1.
- Loops that use ARM's floating-point absolute difference (`fabd`) are compiled as one piece. They used to be split up.
  Two small test loops ran 1.2 and 1.6 times as fast.
- Code that compares something, does a little math and then branches needs less bookkeeping. Copies of one Umamusume loop ran
  1% to 17% faster.
- More values stay in registers around vector code, conversions, conditional selects, shifts, loop counters and short calls,
  so translated code copies less and goes to memory less.
- Loops over tagged Android pointers keep the tag-stripping count in a spare register, and a load
  and store to the same address strip the tag once. CoreMark's list-reversal loop runs 12 x86
  instructions per pass instead of 15. Timings didn't change measurably.
- Fixed a loop that could write to or read from the wrong address. It took a rare mix: a pointer that moves inside the loop, a
  vector instruction that needs a helper, and a 16-byte load or store after it. It could affect Android apps and Linux programs.
- Fixed memory that a program had never touched reading as zero, instead of raising a fault, after it was registered
  with `userfaultfd`.
- Fixed ARM instructions that ran without an error but gave wrong results:
  - Floating-point math now follows the rounding mode and flush-to-zero setting the program picks.
  - Programs that read the CPU's timer directly get the time instead of 0.
  - `dc zva` clears memory and the flag instructions (`cfinv`, `axflag`, `xaflag`) change the flags. Both did nothing before.
- Instructions and system registers that FrostJIT doesn't support now stop the program with an illegal instruction error, as on
  a real CPU, instead of being skipped. The same goes for invalid ones: FrostJIT used to run many of them as a similar
  instruction, and one kind of invalid atomic closed Bifrost itself.
- If another program shortens a file that the guest has mapped, the guest gets the error. Bifrost used to crash.

### Library

- The CPU core now lives in `External/frostjit/`, with its own docs, tests and build. Run `make check` there to
  build and test it without the rest of Bifrost.
- The CPU core, FrostJIT, is now version 1.1.0. It has its own version number, separate from Bifrost's.
- A program that uses the core can share a file of any size with the guest. The last part of a file that didn't fill a
  whole 4 KiB page used to be refused.

## [2.1.0] — faster loops, a standalone CPU library and Android program fixes (2026-12-18)

### Library

- Embed FrostJIT in a C or C++ program with `make lib-frost`. You can load ARM64 code at
  address zero, set guest thread pointers and handle SVC, BRK and HLT immediates yourself.
  See [Embedding](../Development/EMBEDDING.md#standalone-cpu-library-libfrostjit).
- Run multiple vCPUs on separate threads with shared memory and independent registers.
  Map a file or memfd directly into guest memory, or access guest RAM through checked host pointers.
  New mappings now reject overlaps. Unmap the old pages first to replace them.
- Use `run()` for JIT execution or `step()` and `run(budget)` for exact interpreter counts.
  Another thread can call `stop()` even when the guest spins in a loop.

### FrostJIT

- FrostJIT can pass register values straight into a loop, saving reloads on the way in.
- Fixed stale code when a guest writes through one shared mapping and executes through another.
- Fixed wrong results in loops that use a 64-bit `SSHR`, `SSRA` or `SRSRA` and update another
  vector register later in the loop. That update was lost on every repeat after the first.
- Fixed a scalar `FCVTZS` or `FCVTZU` into a vector register (`fcvtzs s0, s1`) sometimes leaving
  the general register with the same number (`x0`) at an old value.
- `mprotect` and `pkey_mprotect` now report host permission failures, including attempts to
  make a sealed shared mapping writable.
- Removed one redundant x86 instruction from 32-bit ARM `ADCS` and `SBCS` translations.
- Shortened the lookup used by indirect calls, jumps and returns. This saves two host
  instructions per lookup in Android's URI decoder and other code that uses the same path.
- Kept copied registers in their destination pins when later reads can safely reuse them.
  This removes two x86 instructions per repeated iteration in CoreMark's list-reversal loop.
  Memory access order and thread checks are unchanged.
- Removed an extra host jump from eligible multithreaded integer loops ending in
  `CBZ` or `CBNZ`. The epoch still gets checked on each repeat.
- Removed redundant register copies from eligible scalar S/D stores and FP-to-W moves.
  The mixed integer, NEON and floating-point benchmark loop emits two fewer x86 instructions.
- Kept indexed fused multiply-add and signed fixed-point conversion in their existing registers
  where possible. This removes three more x86 instructions from the mixed benchmark loop.
- Scalar fused multiply-adds can reuse an accumulator with clear upper lanes.
  This saves three lane clears per iteration in the mixed loop. Timings varied.
- On BMI2 hosts, immediate rotates can write a different register without a separate copy.
  This removes one x86 instruction from the mixed Android loop and four from zstd's checksum loop.
- Folded eligible unsigned 32-bit AND masks into the x86 instruction. This removes
  one host instruction from CoreMark's state parser without changing guest flags.
- Shortened the x86 masks for small bitfields. One CoreMark matrix loop emits six fewer bytes.
- Let BMI2 shifts read a pinned count directly in eligible loops, including an Android zlib path.
- Avoided a repeated block-table lookup when retiring translated code.
- Single-threaded programs now get signals such as `alarm` timers and Ctrl-C while the JIT runs one
  of their loops; before, a program that spun waiting for its handler hung. Each loop repeat now
  checks for them, which costs about 4% on CoreMark.

### Android

- Fixed Android helper programs losing environment changes when an app launched them with `execve`.
- Android guests now follow Linux signal rules: realtime signals queue separately, signals keep their sender and
  `SI_TKILL` or POSIX timer details, `rt_sigpending` includes queued signals, and `SIGCHLD` set to `SIG_IGN` or
  `SA_NOCLDWAIT` discards child exit statuses so `waitpid` returns `ECHILD`.
- `getresuid` and `getresgid` now return `EFAULT` for a NULL pointer, as Linux does.
- Android guests now keep the Linux `SA_RESTART` and `signalfd4` behavior: interrupted child waits, pipe reads and
  signalfd reads resume when the handler asks, and `signalfd4` reads the guest signal queues so `poll`, `select`
  and `epoll` see pending guest signals.
- Android `execve` now fails with `EACCES` for a file without execute permission and closes `FD_CLOEXEC`
  descriptors when the new image starts, matching Linux.
- Android `execve` now reports a missing or invalid ELF interpreter as an error instead of stopping the
  emulator, records `/proc/self/exe` from the real file, clears the old heap and restarts the JIT for the new
  program. Bionic's tagged pointers still work.
- Added an [optional Android 15 boot image](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#optional-uri-boot-image)
  for source checkouts. It decodes isolated ASCII percent escapes without calling ICU.
  Asgard still uses the stock framework by default.


## [2.0.1]

### Runtime fixes

- Fixed guests hanging on fatal exit while Linux collected a crash dump of Bifrost.
  Parent processes still receive the original signal, and emulator crashes still get host diagnostics.

### Installing and using Asgard

- The desktop layout has a **Library menu** button to switch back to the gamepad layout. **Alt+L** opens
  the same menu in either layout.

### Documentation

- Shortened the [FrostJIT guide](../../External/frostjit/Docs/JIT.md), mapped the [Asgard launch and runtime architecture](../Development/Android/ANDROID_RUNTIME.md),
  and clarified [how Linux programs start](../Development/ARCHITECTURE.md). Updated the [roadmap](roadmap.md)
  to mark shipped setup features and remove the old Azur Lane login item.
- Updated the [performance notes](../Development/PERFORMANCE.md) with multithreaded Linux CoreMark measurements
  and a rerun of the Android mixed workload against native x86-64. These are measurements, not new speedups in 2.0.1.

## [2.0.0] — a new app library, per-app Google accounts, GPU texture conversion and a faster JIT (2026-12-16)

### Installing and using Asgard

- The AppImage installer lets you choose Android games with Asgard or just ARM64 Linux apps.
  It checks free space, shows the current step and keeps the log under **Show details**.
  You can open Asgard directly after a first install.

- In Asgard’s desktop layout, starting a game with **Recently played** selected no longer scrolls
  the library to the bottom.

- On app launch, Asgard clears that app’s completed session logs that are at least seven days old.
  It keeps the three latest runs, the latest failure, and any logs still linked as the app’s latest logs.
  This does not touch saves or downloaded assets.

- Asgard limits the size of active game and helper logs and keeps the newest output in the same log files
  for troubleshooting. Deliberately captured profiling traces are unaffected.

- Asgard shows the app name and distinguishes updates from first-time installs in its progress panel.

- Scrolling over the black bars around a game no longer zooms or pans the game.

- `sh install.sh` and the `make` install targets no longer stop with "Permission denied" when a copy of the
  source has lost its executable bits.

- In `sh install.sh`, pressing Enter now installs plain `bifrost-emu`, and choosing Asgard from the menu also
  offers the Linux rootfs.

- `make install-local` and menu choice 3 now notice Android files that are out of date and offer to build them,
  instead of installing a copy where no game starts.

- Installing an app now saves its icon, so shortcuts and System Monitor can show it. If an app installed from the
  command line is still missing its icon, run `asgard refresh-icons`.

- Added an experimental one-file **Save As** option for Android apps that use Create Document. Asgard asks you for a
  new Linux filename, never overwrites an existing file, and does not expose other host files to the app. See
  [Export a document](../Players/Saves.md#export-a-document-to-linux-experimental).

- Asgard can check the official GitHub releases for updates. For per-user AppImage installs it can download
  and check the installer, then open it at the same prefix. System and source installs show manual steps
  instead.

- Already built Bifrost and set up the Android runtime? Choose **3** in `sh install.sh`, run
  `sh install.sh --reuse-build`, or use `make install-local`. This copies the existing build to `~/.local`
  by default. It doesn't rebuild the emulator, and asks before building or downloading any Android files.
  It warns before copying if the build doesn't match the checkout or can't be verified, even when the version is unchanged.
- Run `sudo make uninstall-global` from the checkout to remove the source-installed Bifrost, Asgard and
  default Linux rootfs under `/usr/local`. It leaves per-user installs, named rootfs profiles, game saves and
  unrelated files alone. An incomplete rootfs cannot replace a working one. If an update and its rollback
  both fail, the installer keeps the previous rootfs backup. Reinstalling or refreshing a rootfs reached through a symlink
  replaces the link and keeps its target intact. See [Install and update](../Players/INSTALL.md).
- On SteamOS, Asgard can prepare a shortcut for the library or a game. Add it yourself from Steam Desktop
  in the account you want. The shortcut does not fix Game Mode graphics.
- On KDE, running games use their app name and icon in System Monitor without adding a menu shortcut.
- Use `bifrost-app` to give a Linux SDL app its own desktop name and icon. For a separate group in
  KDE System Monitor, [launch it from its matching desktop shortcut](../Players/INSTALL.md#give-a-linux-app-its-own-desktop-identity).
  The raw Processes view can still show the underlying process name.
- Linux SDL apps can get separate taskbar entries without a menu shortcut, including apps run inside
  a selected rootfs. They use Asgard’s desktop record writer and keep the app’s window title and icon.
- microG settings and sign-in windows are resizable but open at the default size next time. Only the main
  app gets window stats; the game's own saved size and stats settings are unchanged.
- The installer reports recent download speed instead of the average since the start. It updates during
  slowdowns and fits the progress line to the terminal width.
- The source installer prints full commands for the copy it just installed and warns when a different
  Bifrost or Asgard comes first on PATH. It does not edit your shell settings.
- Wayland game layers update their scale when the desktop scale changes without changing the window's pixel size.
  The game keeps its current display size.
- With window stats on, Asgard can show temperature and whole-GPU VRAM for the verified NVIDIA GPU behind
  an Android EGL/OpenGL ES window. Readings come from the host's optional NVML library in the background;
  unavailable readings stay blank. Vulkan, software-presented windows and AMD use their existing paths.
- The bundled SDL3 build skips opening devices that its controller and sensor filters can already rule out.
  Hotplug and system SDL builds are unchanged.
- The AppImage build installs Git in its Ubuntu container so it can apply the bundled SDL3 patches.
  The installer itself does not need Git.
- The project site shows the Asgard app library, keeps content centered with the sidebar open or closed,
  and lets readers search and filter the game list. Solar Smash is listed as playable: the maintainer reports
  fewer early crashes, but maximizing the window while pressing Play can still freeze the game.
- The project site has short release notes for players, with a link back to this full changelog.

### Documentation

- [Start at the docs index](../README.md). Player guides, developer references and project notes now have separate
  folders. The short Asgard guide covers installing and playing an APK; the detailed commands and settings are
  in the [developer reference](../Development/Android/ANDROID_APK_REFERENCE.md).
- Added guides for [controller and display settings](../Players/Controls.md) and [keeping saves](../Players/Saves.md).
  Historical game reports and benchmark evidence are still available. The roadmap separates measured results
  from planned work.

### Startup and loading

- Linux SDL apps can find their executable directory through SDL_GetBasePath and use SDL_ceil.
- Linux SDL2 apps can read and seek custom streams without sending their guest callbacks to host SDL.
- Linux SDL2 games can use part of a sprite sheet as a surface without copying past its last row.

- Linux SDL apps can use SDL2's stateful text conversion functions. This removes one startup error in SuperTux.

- `bifrost-emu --setup-rootfs` installs [glibc 2.44 and musl](../Development/ROOTFS.md#installing-one)
  from about 4 MB of pinned archives. Source, Debian and newly built AppImage installs include the setup tools.
  Existing rootfs profiles and Android data stay unchanged unless you explicitly reinstall the chosen Linux rootfs.
- Dynamic Linux ELFs use their guest interpreter by default, including when a guest runs another dynamic program.
  Missing interpreters fail without silently choosing another linker. `--native-ld` keeps the old built-in startup
  path available for troubleshooting, and `--guest-ld` still selects the default. Static Linux and Android keep
  their own startup paths.
- Linux executables and interpreters no longer fail to load when GNU ld puts an empty file segment
  past the end of the file. Its uninitialized memory still starts at zero.

- Linux programs that explicitly ignore `SIGCHLD` or use `SA_NOCLDWAIT` no longer leave exited children
  behind. The default remains waitable. A `SA_NOCLDWAIT` handler still receives the child's PID and status.

- Linux programs can read blocked guest signals from `signalfd`, including child exit notifications.
  Reading a signal from the descriptor removes it from the guest's pending set.

- Bifrost no longer scans thousands of earlier graphics functions whenever it registers
  another one. [Short programs](../archive/perf/graphics-startup-2026-12-15.md) started
  and finished about 5 ms faster in tests, with or without the JIT disk cache.
- In offline tests, [Melon Sandbox](../Development/PERFORMANCE.md#melon-sandbox-startup) showed its first frame
  about 3.4 seconds sooner with a populated JIT disk cache than with an empty one.
  In [Android CoreMark](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid),
  recording and replay both ran slower than leaving the cache off. The experimental cache stays off by default.

### FrostJIT and the disk cache

- Fixed a JIT bug where some loops doing vector math never ended.

- Fixed a JIT bug where reversing the bytes of a known 32-bit number gave 0. It crashed Goat Simulator shortly
  after its intro.

- Linux SDL audio callbacks on the dedicated audio worker now use FrostJIT, so
  a slow audio decoder is less likely to hold up the game thread. Android audio,
  inline callbacks, and `--no-jit` keep their existing paths.

- The experimental disk cache can reuse eligible multithreaded loops after they move to a
  different guest address. Callback and preemption checks are unchanged.

- On multithreaded guests, FrostJIT groups the target addresses of direct jumps and calls so
  the CPU can read them without fetching each jump's bookkeeping. An
  [Android SQLite workload](../../External/frostjit/Docs/archive/JIT-history.md#group-static-branch-targets-in-multithreaded-code-2026-12-15)
  used less CPU time at the cost of extra metadata.
- FrostJIT keeps more JPEG and PNG filter calculations in vector registers and reuses shuffle masks when
  writing RGB pixels. RGB JPEG and Paeth-filtered PNG images used less CPU time to decode. Other filters
  and grayscale images saw little or inconsistent benefit.
- Integer rotates now use one host instruction. FrostJIT also combines a bitwise AND with its flag update
  and can reuse the flags across a load. Two DEFLATE workloads used less CPU time. Faster hashing made
  little difference to whole zstd runs. See the [image and compression results](../Development/PERFORMANCE.md#image-decoding-and-compression).
- The experimental disk cache skips saving flags that arithmetic overwrites before use.
  [CRC tests](../../External/frostjit/Docs/archive/JIT-history.md#skip-dead-flag-saves-in-recorded-arithmetic-2026-12-15)
  got smaller and faster; one fixed 9×9 matrix test slowed down about 1.5%.
- With the experimental disk cache on, some single-thread loops now branch directly on
  their countdown instead of saving and rereading flags each pass. See the
  [Android matrix results](../../External/frostjit/Docs/archive/JIT-history.md#reuse-the-pinned-countdown-in-disk-records-2026-12-15).
- Some tagged NEON loops reuse the address already in a host register instead of
  spilling and reloading it. Memory checks are unchanged. A
  [compiled Android kernel](../../External/frostjit/Docs/archive/JIT-history.md#reuse-a-pinned-address-across-tagged-neon-memory-operations-2026-12-15)
  used 8.6% less CPU; the separate affine workload did not show a clear change.
- Adjacent independent full-width NEON multiplications can share one NaN check. The
  [compiled Android mixed workload](../archive/perf/fp-mixed-2026-12-14.md#share-a-nan-check-across-packed-products-2026-12-15)
  took 1.6% less time across 30 paired runs. The matrix controls showed no clear change.
- Fixed atomic compare-and-swap sometimes skipping an update. FrostJIT now uses the current
  expected value in a retry loop and correctly reads zero when the instruction names XZR.
- Atomic fetch-add can keep the old value in a register instead of writing it to the stack and
  reading it back. In [compiled counter tests](../../External/frostjit/Docs/archive/JIT-history.md#keep-the-ldadd-result-in-a-register-2026-12-14),
  throughput was 8–22% higher when four or eight threads shared a counter. One tight single-thread
  test was 1.7% slower, or 0.2% slower across matched code placements. Game performance was not measured.
- Cold translation skips register scans for newly allocated registers, passes with no candidates, and
  vector planning in integer-only blocks. It also does less register-lifetime and scratch-stack bookkeeping.
  Frame and cache planning are separate from machine-code emission.
- Carry keeps registers live through selected hot loops and proven direct calls and returns. It skips
  intermediate writes when the next block replaces them, while retaining the state needed at faults and
  other exits. Some loop branches and vector selections no longer leave the compiled path.
- Short, hot Carry loops can pass registers on side branches without writing the same guest value twice.
  [One Android decompression workload](../../External/frostjit/Docs/archive/JIT-history.md#pass-registers-from-hot-carry-side-exits-2026-12-14)
  used 8–9% less CPU time. Literal-heavy inputs showed no clear gain; gameplay wasn't measured.
- Tagged scalar loads can mask a temporary address in place when it has no further uses.
  [Cached Android table lookups](../archive/perf/tagged-scalar-addresses-2026-12-14.md) took about
  1–2% less CPU time for long inputs across code placements. Short inputs were mixed.
- Loads and stores with constant offsets use fewer host instructions, and unchecked accesses no longer
  need a scratch register for the offset. Tagged memory loops keep the common path short. Eligible
  integer and vector pair accesses share checks, and adjacent 128-bit accesses can reuse the address
  with its tag stripped while still checking each access. Some BMI2 shifts and high-half multiplies use
  fewer register moves or spills.
- Some 32-bit shifts and bitwise NOT operations now clear the upper bits without a separate move.
  The [lookup example](../archive/perf/w-shift-extension-2026-12-14.md) saves two instructions per call.
- Eligible BMI2 left shifts keep ARM condition flags live instead of saving and reloading them around the shift.
  Immediate shifts that do save flags no longer evict host registers they don't use.
  [Android CoreMark tests](../../External/frostjit/Docs/archive/JIT-history.md#keep-allocated-registers-across-immediate-shifts-2026-12-14)
  saw gains in two matched pairs; the Linux control showed no clear change.
- Small integer bit tests no longer need a separate constant load. The
  [compiled CRC example](../../External/frostjit/Docs/archive/JIT-history.md#fold-single-use-immediate-tst-masks-2026-12-15)
  emits ten fewer x86 instructions, with no general speedup claimed.
- Some integer range checks now use one comparison instead of loading a constant, adding it
  and flipping the carry flag around the branch. [Android CoreMark](../../External/frostjit/Docs/archive/JIT-history.md#fold-positive-cmn-constants-into-a-compare-2026-12-14)
  retired 1.49% fewer host instructions in all four pairs; throughput varied.
- Some single-thread integer loops now branch on their countdown without saving and reloading ARM flags every pass.
  Memory checks stay in place. [Android CoreMark](../../External/frostjit/Docs/archive/JIT-history.md#keep-single-thread-countdown-flags-out-of-memory-2026-12-14)
  ran 2.6% faster across six matched pairs.
- Mixed scalar and vector arithmetic can now write a scalar FP32 result and clear the upper lanes in one instruction.
  Together, these changes cut the compiled Android mixed benchmark from 165.13 to 146.71 ms in 16 matched
  pairs. This is a benchmark result, not a measured improvement in game frame times.
- Plain NEON 32-to-16-bit narrowing no longer builds a redundant mask. The
  [Android narrowing kernel](../../External/frostjit/Docs/archive/JIT-history.md#drop-the-redundant-mask-before-neon-word-narrowing-2026-12-15)
  used 13% less CPU; the full RGB565 pipeline showed no clear change.
- Cached NEON byte and halfword unzip uses fewer host instructions without building shuffle masks.
  Broadcasting a cached 32- or 64-bit NEON lane also skips two register copies.
- Vector exits avoid duplicate writes. Adjacent fused multiply-adds can share NaN checks, including
  independent indexed pairs and eligible Carry blocks. Some FP32 countdown loops can skip register
  copies and repeated checks after a guarded first trip. Cases that fail the guard still use the checked path.
- A matching 32-bit load-exclusive/store-exclusive retry can reuse the address of its monitor bucket.
  The reservation, version and memory-ordering checks remain.
- ARM floating-point rounding now respects the guest's rounding mode in scalar and vector `FRINTI` and `FRINTX`.
  `FRINTX` also sets the inexact flag when rounding discards a fraction.
- Fixed cases where compiled code could lose ARM condition flags on a loop-header memory fault or
  a potentially trapping floating-point instruction. Flag lookahead now checks the successor code or
  loop instructions it relied on. A fault after a compare now also preserves the original flags when an
  intervening instruction overwrites one of the compare's inputs.
- The optional, experimental disk cache reads and verifies records with less work and retains more warm translations
  as it fills. Code with guest instruction counting no longer shares records with ordinary runs. Warm launches can read several adjacent
  records at once. Background merges also batch their writes.
- The first run with disk caching compiles more blocks just once, including eligible blocks that
  calculate a PC-relative address or end in a call. Other blocks still get a second emission to check relocation. When disk caching and Carry are both enabled, sustained
  hits can become Carry code in memory after 5,120 entries by default. A limited number of blocks that
  already earned Carry can promote earlier on the next launch. The disk copy stays Lean.
  Guarded loads and stores no longer prevent an otherwise eligible block from earning Carry just because
  the fault handler needs the address of the instruction that failed.
- The multithreaded JIT retires old code and rebuilds its tables in short slices on a worker, so the requesting
  thread can get back to guest execution. Shared caches of at least 128 MiB remember more retired addresses so
  a short delay is less likely to flush unrelated thread-local entries. A compiler starting during a table
  rebuild now uses the right register layouts when linking jumps. Targeted cache stress and differential tests
  passed; this has not been measured as a gameplay frame-time improvement.
- The cache recycler blocks asynchronous host signals from startup, so it cannot take a guest-directed signal
  that needs to interrupt a guest syscall. The creating thread's original signal mask is restored.
- Saving guest condition flags no longer evicts allocated registers when the next operation doesn't use fixed scratch registers.
- One Subway Surfers warm launch reached its first frame sooner than the cold launch. Repeated gameplay traces
  did not show a consistent improvement in tail frame times. Keep startup and gameplay comparisons separate.
- Tracy shows the phases of a code-cache recycling round. [Performance checks](../Development/PERFORMANCE.md)
  now compare FrostJIT, Dynarmic, ARMeilleure and, on Android, Waydroid's libndk against native controls.
  The page separates compiler-generated workloads from hand-written diagnostics. A faster replay
  or compiler pass does not establish smoother gameplay.
- In a [December 15 rerun](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid),
  FrostJIT scored about 3% above Waydroid's libndk on Android CoreMark and took 43 to 54% less time on
  three smaller loops. libndk was still faster on independent FP32 multiply-adds and 128×128 matrix products.
- In a [December 15 rerun](../Development/PERFORMANCE.md#linux-coremark-at--o2-one-thread), FrostJIT ran Linux
  CoreMark at 58.6% of native on the `-O2` build and 61.8% on the `-O3` build. The `-O2` build was 58.7% on December 14.

### Runtime, builds and tests

- Fixed a crash in Azur Lane’s asset downloader when the game was minimized. Asgard now supplies the Android
  compatibility defaults the downloader’s foreground service needs without bypassing service type or permission checks.
  On KDE, Azur Lane stayed running and continued writing asset files after minimization. Download completion was
  not verified.

- Videos that games play through Android's media player, such as Goat Simulator's intro, open again.

- A game that crashed no longer sits frozen forever when its crash reporter fails: the reporter's process now ends,
  so the game can close.

- Software Android windows draw into a Surface. The host reads its image directly,
  so each window no longer needs a separate bitmap and Java pixel array.
  Hardware-accelerated windows still use Android's GPU renderer. In Solar Smash, refreshing banner ads
  can still [keep old WebViews in memory](../archive/ANDROID_RUNTIME-history.md#solar-smash-banner-memory-2026-12-15).
- Linux programs can now seek within input or output redirected to a file, so a command like `grep -m 1` leaves
  the rest of the file for the next one. Pipes and terminals still can't be seeked.
- Programs such as `zstd` can now read piped or file-redirected standard input without mistaking it
  for a terminal. Real terminals and the existing stdout and stderr buffering behavior are unchanged.
- Play Games sign-in no longer pauses the game to open a screen that Asgard will deny. If the app’s Google account
  access is off, the Play Games sign-in screen returns a cancellation without opening.
- The shared Binder broker now releases its bookkeeping after a successful thread exit. This fixes
  `EFAULT` from accumulating slots for exited workers; it does not explain the separate Subway Surfers
  `BAD_VALUE` crash. The regression runs more than 1,024 sequential workers in both engines.
- Asgard can use an optional faster time-conversion library for supported managed Android apps.
  Melon Sandbox, Solar Smash and Subway Surfers request it by default. **Compatibility → Time conversion → Stock**
  overrides that choice. If the matching component is absent or unusable, the app runs with Stock. Stock
  and Fast matched in the local time-conversion checks; no game speedup or full AppImage test was established.
- Linux child waits and blocked pipe reads resume after a signal handler that requested `SA_RESTART`.
  Calls without that flag still report `EINTR`, and polling and Android behavior are unchanged.
- A private futex wake does less work and does not allocate a slot for an address that has never had a waiter.
- Moving a file-backed mapping batches adjacent pages with equal permissions. If the host rejects
  a batch, Bifrost retries page by page and keeps the source mapping if the move cannot finish.
- Android surfaces start in the default format, including after a caller resets the requested format to zero.
  The surface test now follows Android's window sizing rules.
- The emulator and host tools now build as C++20. Debian builds apply their selected hardening and
  no-LTO settings before compiler flags are expanded.
- Android smoke tests now report failures rather than hiding them in the test output.

### Other fixes and changes

- Some integer loops now load values that stay constant just once on entry.
- Fixed a race that could leave a thread using an old translation when another thread cleared a lot of code at once.
- The JIT clears old code faster when many blocks jump to the same place.
- When the JIT clears old code, it gives waiting threads time to publish new code between batches. Rebuilding the cache tables
  is faster too, though it can still cause a brief pause.
- A Vulkan command that the host driver has no entry for now gives the game an error instead of closing it. Bifrost asks
  the driver before it calls a newer command, rather than trusting version numbers alone.
- The Japanese Umamusume client no longer crashes in the Vulkan layer a few seconds after it starts. The game makes a
  second Vulkan instance that asks for a newer version, and that changed which commands the first instance's device
  could call, so its next `vkCreateRenderPass2` went to a null entry. Each device now keeps the version of its own
  instance. The client is still blocked later by the game's device check.
- `BIFROST_SYSCALL_TRACE` showed the wrong path for `execve`: it printed the bytes of the argument list's first pointer
  instead of the program's path. It now shows the path. With `BIFROST_SYSCALL_TRACE_ALL`, the extra calls now show their
  names instead of `(unknown)`. The `trace_syscalls` key in the config file's `[signal]` section never turned the trace on
  and is gone; use the environment variable.
- Android notifications now show on the desktop, through your desktop's notification service (it needs `busctl`, which comes
  with systemd). Apps ask first: there is a new Notifications setting for each app (Ask, Allow or Block), and when an app
  asks for the permission, Android's own question appears in its window and your answer is saved with the app's settings.
  Clicking a notification, or dismissing it on the desktop, doesn't reach the app yet.
- A video bigger than 4096 pixels wide or tall, as full screen on a 5K display, no longer closes the app. It isn't shown
  at that size yet, and it comes back when the window gets smaller.
- Moving or hiding a video layer at a moment when the compositor is busy no longer closes the app. The change is tried
  again a moment later.
- `fcvtzu` gave 0 instead of 4294967295 for a very large input when it wrote a 32-bit result into a vector register or had
  fraction bits. It now gives 4294967295, as the interpreter and QEMU do.
- A bit-field extract (`ubfx`) on a CPU with BMI2 is one instruction shorter when its source is still needed. CoreMark
  runs 0.9% fewer instructions and about 0.8% fewer cycles. `BIFROST_NO_RORX=1` turns it off.
- Loops of plain integer work can now keep six values in processor registers instead of four. CoreMark runs a
  little under 2% fewer instructions and about 1% fewer cycles. No game has been timed.
- Translated code can now use twelve processor registers instead of ten. In one run of Solar Smash this saved
  about 1% of the processor's instructions. No change in frame rate has been measured.
- A Linux program that calls a library function Bifrost can't find now names the function and stops, instead of
  crashing without saying why. Programs that never call it run as before. `--guest-ld` already did this.
- Some work on groups of whole numbers, as in audio mixing and collision code, now takes fewer steps. Two test programs
  ran 11 and 14% fewer processor instructions and took 5 and 8% less time; others were unchanged. No game has been timed.
- Android's video decoder is about 2.5 times faster on a 1080p test clip. Most of its time went into a kind of vector
  shift that now runs as native code. No app has been timed yet, NewPipe included.
- A paused video that you make full screen, or take out of it, should now change size right away. It used to move but
  keep its old size until you pressed play.
- With an app's window maximised, going into a video and back out no longer leaves the window pushed down past the
  bottom of the screen, as happened in NewPipe on KDE. Videos and pop-ups can't stretch or move the window now.
- Sound no longer takes its quality from whichever sound plays first. A mono or low-quality first sound used to affect
  everything after it, and could silence one side of a stereo sound. Output is now always 48 kHz stereo, and surround
  sound is mixed down instead of losing channels. Linux programs that wait for ALSA or PulseAudio to finish playing now
  really wait, and are told how much is still queued.
- Some Android apps no longer close: ones that ask to show over the lock screen, as Organic Maps does, ones that look up
  the `android` package, as NewPipe's player does, and ones that take a Wi-Fi lock while playing. About 70 more system
  calls that apps' libraries can make are now answered as a phone without that feature answers them.
- Apps are told what size class the screen is. They saw every window as a phone's, so some, such as NewPipe, could turn
  the window to portrait, for example when leaving full screen.
- A `SurfaceView` drawn with Vulkan or in software is shown solid, as on a phone. See-through pixels could leave it black.
- A game could crash at start when a controller was already plugged in, as a Godot game did. Connected controllers are
  now there from the start, as on a phone.
- NewPipe no longer closes at start on a later launch. Apps are also told the volume is fixed now, so your desktop's
  volume controls loudness, and changing volume inside an app no longer closes it.
- Programs doing a lot of floating-point math can run faster: test programs for culling and matrix math took 12 to 15%
  less time, and a particle one about 4% less. The JIT now uses values where they are instead of copying them first. No
  game has been timed.
- Apps no longer all get your Google account. Switch it on per app in its settings, or with
  `asgard config APP google_account on`. Apps that already had it keep it until you switch them off, which removes it
  from their folder. New apps start without it.
- The saved Google sign-in and every app's folder are now closed to other users of your computer. Some account files
  could be read by anyone with a login on it. This takes effect at the next install or launch of any app. The sign-in
  still isn't encrypted, and an app you allow to use it can probably read it.
- Pressing Enter in a one-line text box with an action such as Done or Send now does that action once, as a phone's
  keyboard does. Some apps ran it twice, which is why Azur Lane called an emailed login code wrong and then logged in
  anyway. Multi-line boxes and Shift+Enter work as before.
- Android apps share copied text with the desktop: copy on the desktop and paste in the app, or the other way round,
  while the app's window has focus. It carries plain text only. A focused app can read what you copied last, passwords
  included. To stop it for an app, switch off "Share copied text with the desktop" in its settings or run
  `asgard config APP clipboard off`.
- ASTC textures are converted to BC7 on the GPU now, in compute shaders, instead of on the CPU. In Zenless Zone Zero the
  CPU conversion had taken most of the CPU while textures streamed in, and it held up the game's render thread. The GPU
  version uses BC7's single-line mode only, so cartoon-style textures can look slightly softer. To go back to the CPU
  encoder, run with `BIFROST_VK_ASTC_GPU=0`.
- A fast mouse no longer makes a slow Android app fall behind the pointer, and moving it while the app hitches can no
  longer push a click out of the input queue. Mouse moves the app hasn't taken yet are merged, as Android merges them.
- The AppImage runs on glibc 2.38 too, so Fedora 39 works. Its build stops if anything it carries would need a newer
  glibc or C++ library, or if the emulator came out without SDL3.
- The JIT's scalar SSA pass is gone, and so are `BIFROST_LEAN_SSA` and `BIFROST_NO_SSA`. It had been off by default since
  rc.1, so nothing changes in how programs run.
- A full JIT code cache no longer throws away every translation. It now frees its oldest eighth once no thread can still be
  running that code, and keeps the rest, so a game that fills the cache doesn't have to translate everything again. If a thread
  holds on to old code for too long, the cache is replaced as a whole, as before. `[JIT] recycling:` in the `-v` stats
  shows how often it happened.
- A JIT that recycles its cache also forgets the bookkeeping for code it freed, so its memory stops growing with all the
  code it ever translated. With a 16 MiB cache and eight threads compiling new code, it used about 120 MB less memory.
- A single-threaded program no longer stalls for about a third of a second once the JIT holds a million blocks. Its index
  of which blocks jump to which was rebuilt from scratch at that size; it now stays exact as blocks come and go.
- A hot loop whose body is split by a branch now stays one piece of translated code that keeps its registers. The JIT used to
  undo the branch choice that joined it: it counted how often the loop was entered instead of how often it went round, and
  another block with the same branch could switch the choice back. CoreMark runs about half a percent faster.
- A short shared ending, such as a function's last store and `ret`, now runs inside each hot block that jumps to it instead of as
  a block of its own. CoreMark runs about one and a half percent faster, and Android start-up is unchanged.
- The in-window stats panel takes about a third of the CPU time it did. Its rounded background is drawn once for each
  panel size instead of at every refresh, and it looks exactly the same.
- The app library opens full screen in a new layout. The game you're on fills the screen: its name, one status line that
  counts the time a running game has been playing, its Play and Settings buttons, and its own art blurred behind it.
  All your games sit in one row along the bottom. B or Esc leaves full screen, and the buttons in the hint bar can be
  clicked. The focused game's tile has a white ring over a dark one, so it reads on a pale icon too. Each tile carries a
  small icon for what the compatibility list records, the same one its pill shows: a check for playable, a warning
  triangle for flaky, a struck-through circle for blocked, an i for a title screen, and an i for an app that only starts.
  Apps with no recorded status have no icon. For the old grid of cards, open the library menu (Start, or click
  "Library menu") and choose Desktop layout.
- The pad can press the focused app's own Play and Settings buttons in that layout. Up from the row of games moves to Play,
  Down to Settings and Down again back to the row; A presses whichever is chosen and the hint bar names it. The button the
  pad is on draws a ring in the desktop's accent colour, so you can see where a press will land. Before, those two buttons
  could only be clicked with a mouse.
- The hint bar draws Start as the three-line button and Select as the two-screen one, the symbols a pad prints on them,
  instead of the words "Start" and "Select".
- An app's settings in that layout open as the page inside the library window, not as a modal window of their own, so they
  come up straight away and the pad keeps steering them: A changes a row, Start saves, Y restores the defaults, B cancels.
  Opening them from the app's own Settings button now works like opening them from the card menu: the button acts after
  the press is delivered, instead of opening the page while it still holds the press.
- The settings page wears the console's header: the app's icon and its name at the console's size, over the app's art
  showing through a translucent panel. The rows are unchanged.
- Vector shuffles, single-element moves and single-element or 128-bit vector loads and stores are much cheaper. Test
  programs shaped like a game's collision and skinning code take about half as long.
- The Tracy timeline shows which translations are hot code being redone, and when threads wait for the translator's
  lock or old code is being cleared out.
- Many common audio, video and math instructions no longer drop out of the JIT: saturating and rounding vector math,
  pairwise sums, conversions with a fixed number of fraction bits, and rounding a float to an unsigned integer. Code
  that leans on them, such as an audio mixer, can run many times faster.
- The Google sign-in window a game opens is readable on a dark desktop. microG draws a white card there but takes the
  text colours from the system theme, so the text all but vanished. That window now opens light.
- `BIFROST_ANDROID_THEME=light|dark` works now. It never reached the app before. An installed Asgard needs its usual
  update to pick up both.
### Fixed (a toast hide no longer ends a game's sign-in)

- `notification.finishToken` is answered now. Android 15 calls it when a toast's views are taken down, and it came
  back unsupported, which ended Azur Lane's Yostar sign-in with exit status 1 on a fresh install ([#18](https://github.com/sloppyman2567/bifrost-emu/issues/18)).
  An installed Asgard needs `asgard realm stop` and `sudo make install-asgard` to pick the launcher up.
- An app opened while another one runs, such as microG when a game asks for Google sign-in, starts about 5 seconds
  sooner. The running app kept the file-hash cache locked, so the new launch waited 5 seconds for it and then checked
  every file without the cache. An installed Asgard needs `sudo make install-asgard` to pick this up.
- A thread waiting in `sigsuspend` or `sigtimedwait` no longer wakes up for a signal it ignores. It used to wake early and
  keep its temporary signal mask, and that could later leave crash signals blocked and end an app with a SIGSEGV in
  `boot.oat`, as Zenless Zone Zero now and then did. Whether this was ZZZ's cause hasn't been confirmed yet.
- The window stats read `/proc` with plain reads, so an entry that vanishes mid-read no longer throws out of a
  presented frame and ends an app when `window_stats` is on.
- Opening Asgard while its library was already running could fail with a timeout instead of bringing the library to
  the front.
- Android apps no longer start refusing Binder calls a few minutes in. Handles and objects an app had released were
  never freed, so once it had been given 1,024 of them every new call into it failed. In Subway Surfers, microG then
  kept failing to start and the game froze for about 16 seconds at a time. They're freed now, as on Android.
- Static programs built with the Android NDK now run; NDK r30's CoreMark builds work. Bionic's allocator uses tagged
  addresses (extra bits in the top byte), and a Linux program can now turn them on, including for `mprotect`, `munmap`,
  `mremap`, `msync` and `madvise`. Android apps behave as before.
- Android apps could crash while the garbage collector moved memory, because a running thread read an empty page.
  Bifrost now hands that job to your kernel's own fault handling. Zenless Zone Zero crashed this way once, though
  that isn't proven to be the same bug.
- Programs can resize pipes (`F_SETPIPE_SZ`). Zenless Zone Zero's own crash reporter needs it, and without it left a
  nearly empty report.
- A Linux program with a single thread now really waits on a futex with a timeout. It used to be told at once that it
  had been woken, so timed waits didn't sleep, and glibc's `sem_timedwait` could spin forever. A signal such as an
  alarm ends the wait, as on Linux.
- The window stats no longer call a Vulkan game OpenGL ES because the app also draws with GL, for example in its menus.
- A JIT bug could give a program the wrong value in a register after NEON code moved a vector element into a general
  register (`umov`). Zstandard crashed this way while compressing at level 12.

## [2.0.0-rc.3] — the LineageOS base image, and an installer you can watch and stop (2026-12-01)

This is the third release candidate. The Android runtime, framework and media libraries now come from the pinned LineageOS
22.2 arm64 image (Android 15). LineageOS is Apache-2.0, so its image can be downloaded and unpacked; Google's Android SDK
images cannot. Video is decoded by the image's own `c2.android.*` decoders, on the emulated CPU, because the image has no
vendor partition for the Goldfish host bridge. `media.player` needs `/system/bin/mediaserver`, which this runtime does not
have.

- The Android image comes in eight parallel ranges from SourceForge. Each mirror is timed first, and only the fast ones get
  a range, so one throttled mirror can no longer hold up the end of the download.
- The installer keeps the downloaded image in `~/.cache/bifrost/android-media`. An install that needs it again carries on
  instead of downloading 1.1 GB once more.
- Android apps open a window on a machine with no SDL3 of its own, such as a Steam Deck. The AppImage's emulator had been
  built before SDL3 was fetched, and make 4.3 (Ubuntu 24.04, Debian 12) ignored the makefile's pkg-config path, so it had
  no SDL3 code at all.
- `sh install.sh` asks what to install, the emulator alone (with or without a Linux rootfs) or with Asgard. Where the
  distribution has no SDL3 package it installs what building SDL3 needs.
- There is an installer AppImage: one file that carries its own Python, Qt, Java and SDL3, so it needs no administrator
  password and nothing to build. Build it with `Tools/AppImage/build-appimage.sh`.
- The installer window says what it is doing. Each step gets a line in plain words, the download fills the bar, and a clock
  shows how long it has been running. The steps also print as they go, so unpacking the image and copying Asgard no longer
  look like a hang.
- You can stop an install with the Stop button and start it again later; it carries on from what was already downloaded.
  Reinstalling and uninstalling ask first.
- The window title and the stats panel name your CPU, shortened to the model (`AMD Ryzen 7 5800X3D`, `Intel Core
  i7-12700K`), and the panel shows it on a line of its own.
- An Android window says which graphics API the app draws with: `Android EGL (OpenGL ES)`, or `(Vulkan)` for an app
  with a Vulkan device. The panel and the title agree.
- A 60 or 30 FPS game can't keep its frame rate on a monitor whose rate 60 doesn't divide into (144, 165, 200 Hz); at
  165 Hz it settles at 55 and 27.5 FPS. The Frame rate setting's text, and the new "Frames on a fast monitor" section in
  the Android guide, say to set it to 60 Hz there.

## [2.0.0-rc.2] — faster float and loop code, cheaper memory freeing in Android apps, and fixes for exit, Vulkan and memory use (2026-11-29)

This is the second release candidate. Translated code is faster again: CoreMark runs about 10% faster than rc.1 on the same machine, and
Linux programs skip the memory-bounds check. Android apps free memory much more cheaply, and a program no longer hangs on exit while a
thread waits ([numbers](../Development/PERFORMANCE.md)). No game has been timed against rc.1 yet; some fixes below were checked in one game only.

Speed:

- An animated ad banner costs much less CPU. Each step of its animation made the emulator check and resend the whole
  game window, about 19 MB at 3440x1440. Now only the part that changed is checked and sent. In Solar Smash that was
  nearly half of what the app's main thread did.
- Unity games waste much less time on counters that several threads share. When one thread was in the middle of a store,
  the others waited for it. Now their store fails at once and they try again, as on Arm hardware. In Solar Smash, Unity's
  job workers spent about half their time waiting while the energy beam fired; that waiting is gone.
- Android games hitch less when the runtime collects garbage. Each collection moved up to a gigabyte of heap by reading
  and copying it page by page, and every thread that needed memory waited, including the game's render thread: 25 to 30 ms,
  about every 3 seconds in Subway Surfers. The host kernel now moves the pages itself, in about 1.5 ms. Kernels older
  than 5.7 still copy. No game has been re-timed with the fix yet.
- Android games show their frames at an even 60 per second. A finished frame now waits for the next tick of the
  emulated display, the way a phone shows it at the next screen refresh, instead of going out the moment the game finishes
  it. In Subway Surfers 98% of frames now land within 15 to 18 ms of the one before, up from 85%. A frame reaches the
  screen up to one refresh later than before.
- Unity games that record Vulkan commands on several threads waste less time in the emulator. A Vulkan or GL call that
  copied data back to the game used to list every block of memory the game had mapped; now it looks up only the one it
  needs. While Zenless Zone Zero loaded, that listing took about a fifth of each job thread's time. It hasn't been timed
  in the game since.
- Mapping a GL buffer no longer allocates memory each time. Games map their buffers dozens of times a frame, and each map
  waited for the same memory lock as the garbage collector and as other threads reading the app's memory map. A buffer now
  keeps its scratch memory until it's deleted.
- Freeing memory in Android apps is much cheaper. While the Android runtime frees memory, the emulator used to look up every page in the list of
  mapped files while other threads waited; with a gigabyte of files mapped, freeing 512 MB took about 10 ms and now takes
  under 1 ms. In Solar Smash these calls lined up with freezes of a few tenths of a second; the game hasn't been re-run with
  the fix yet.
- A block now picks up a register at its start from the host register most of the blocks that jump to it agree on, instead of the first one seen, so fewer
  of those jumps load it again. CoreMark uses 0.06% fewer instructions; no game has been timed with it.
- Float math runs faster. Code that does only scalar float math now keeps its registers the way vector code does, and each
  operation no longer waits for the one before it. Game-style test loops take 8% to 25% fewer cycles; no game has been timed yet.
- More loops stay in one piece. A loop that another piece of code had already cut in two, or one that leaves early on a float
  compare, now runs as one block. That saves 4% to 10% more cycles on three of the test loops.
- Code that compares, then reads or writes memory, then compares again no longer saves the CPU flags in between: if the access faults,
  its exit works them out again. CoreMark uses about 1.3% fewer cycles.
- Linux programs no longer check every memory access against the end of guest memory: CoreMark runs about 7% faster. The catch: a
  program that follows a wild pointer far outside its memory may now overwrite the emulator's own memory instead of crashing cleanly. A
  pointer just below zero, such as a null pointer with a negative offset, still crashes cleanly. Android apps still check every access.
- New code gets the quick translation first, and only code that runs 2,048 times gets Carry's slower one. The Android runtime's start-up
  takes about 2% fewer cycles and 8% less translation time, and CoreMark runs about as fast as before. `BIFROST_CARRY_AFTER=0` gives every
  block Carry at once, as before.
- NEON `ld1` and `st1` that copy one lane of a register run inside the translated block now, instead of calling a helper and
  ending the block. A loop made only of those two instructions takes about a thirteenth of the host instructions it did.
  Game threads now reach their shared counters sooner, so the lock behind `ldxr`/`stxr`/`stlr` spins more in a busy
  scene; frame times stayed the same.
- Round-to-integer conversions (`fcvtns` and the other seven) and the reciprocal estimates no longer call libm to save
  and restore the host's floating-point environment. Each one costs about 140 host instructions less.
- `fcvtns`, `fcvtps` and `fcvtms` on 32-bit lanes are compiled directly instead of calling the emulator's
  conversion helper, at about 250 host instructions less each. Values that saturate, the `fcvta*` forms and the
  double-precision forms still take the slower path.
- The background helper that watches guest threads for the debugger no longer asks the kernel for the process
  id on every pass. It was about 8% of the CPU time in Solar Smash.
- Showing a window costs less CPU. The emulator no longer copies each frame out of the app's memory first, it
  prepares eight pixels at a time on a CPU with AVX2 (four without it), and it skips the work entirely when the
  window is fully opaque. In Solar Smash that work all but disappeared from the CPU profile.
- An address that scales a register a loop keeps in the CPU, like `[x1, x2, lsl #3]`, is built with one instruction
  instead of two. CoreMark runs 0.8% fewer host instructions for it.
- Unity games use less CPU on Android's main thread. The emulator repainted a game's whole invisible window in software
  whenever anything in it was marked as changed, even when nothing on screen changed. It now redraws only what Android
  would. In Solar Smash the main thread went from about half a core to under a third in one measurement.

Windows and games:

- The app library shows each app's compatibility on its card: Playable, Flaky, Blocked, Title screen, Starts, or Unknown
  for an app nobody has tested, each with its own color and icon. Hover it to read the notes.
- The compatibility notes are much shorter: one line on how each game plays, and its known problems with their fixes.
- Melon Sandbox is playable (slow to load), Hungry Shark World connects to Play Games, and Epic Battle Simulator (1.9.40) is
  playable at about 30 FPS. Goat Simulator Free is playable too. Zenless Zone Zero and Solar Smash (2.7.5) are marked flaky:
  both have been played, but a session can crash, and Solar Smash sometimes crashes in its first minute. 15 of 19 Android games
  and 4 of 5 Linux games are playable ([list](../Players/COMPATIBILITY.md)).
- Android games can run faster than 60 FPS. The app's screen now refreshes as fast as the monitor its window opens on, up to
  240 Hz, so a game that keeps up runs at 165 FPS on a 165 Hz monitor. If the monitor's rate can't be read, it stays at 60.
  A game that runs too fast or unevenly can be set back to 60 Hz under Frame rate in its settings. Games that cap
  themselves at 60 stay at 60.
- An app started from the library, or from a terminal, shows up in the system monitor as itself, with its own name and
  icon, instead of under the library window or the terminal. Its helper processes are listed with it. This needs systemd;
  elsewhere apps are grouped as before.
- Android apps now see the device as a "Bifrost Emulator" made by Bifrost, the same name the Linux rootfs uses,
  instead of whatever the Android image says about itself.

Fixed:

- Subway Surfers no longer closes a few seconds after it starts on the LineageOS image. That image's Android asks the
  network service one more question before it reports network changes, and Asgard didn't answer it. Asgard now also
  follows the image's other changed calls: reading an app's own network traffic, rebinding a service, and an app
  permission check. Reading network traffic counters failed on the old image as well.
- Updating Asgard to a new Android image could leave some old image files in place, and apps then failed with
  "Refusing modified framework runtime". The installer now compares the checksums the image records. If you already
  hit this, run the installer once with `--verify`:

  ```sh
  sudo ./Scripts/Setup/install-asgard.py --system --verify
  ```

- A crash signal that reached WebView's crash reporter in an Android app ended the app with status 191: the reporter
  hands the signal back to pass it on, and the emulator didn't support that call. Now it goes on to the app's other
  handlers as on a phone, so a signal Android recovers from no longer ends the app. Subway Surfers quit this way during
  play; it hasn't been replayed yet. Native `abort()` now ends with SIGABRT instead of exit status 127.
- An Android game no longer freezes for 20 seconds, ignoring taps, each time Google Play services (microG) fails to
  start in the background. The game waited the full timeout for microG to come up even after it had crashed. Now it
  carries on as soon as microG is gone. microG crashing in the first place is not fixed yet.
- Games that hold themselves to 30 FPS with a timer, such as Battle Cats, run at an even 30. With Frame rate at 60 Hz, a
  frame that finished just after a display tick waited for the next one, so Battle Cats mixed 33 and 50 ms frames. On a
  165 Hz monitor every frame waited, for 27.5 FPS. A frame that misses its tick now goes out at once, as on a phone; frames
  that are on time still wait for their tick.
- The app library no longer shrinks when a game ends. In the gamepad layout it comes back to the front after a game, and
  doing that also took a maximised window out of maximised. It now keeps its size.
- Games that draw at a lower resolution than their window, such as Goat Simulator Free (Unreal Engine), showed their
  picture in the bottom-left corner. They now fill the window, and taps land where you aim.
- `fcvtnu`, `fcvtpu` and `fcvtmu` of a negative number reported it as both invalid and inexact. It is invalid only.
- A program no longer hangs when it exits while another of its threads waits in `pause()`, `poll()` or `select()`.
- Solar Smash could quit with `terminate called without an active exception` while its ads started up. Two of its threads
  started a helper program at the same moment, and the emulator crashed setting up for both. Any app that runs commands
  from several threads at once could hit this.
- `ldrsb`, `ldrsh` and `ldrsw` in a loop could lose the sign of the value they loaded when the JIT ran without fault recovery
  (`BIFROST_JIT_SOFTWARE_GUARD=1`, or a host where the emulator couldn't install its fault handler).
- A Vulkan game that starts at version 1.1 and turns on an extension for a newer feature had those calls refused. Animal
  Revolt Battle Simulator could not create any render pass and stayed on a black screen. The calls now go to the
  extension, the way a phone's driver handles them.
- Animal Revolt Battle Simulator could take the emulator down when it came back from a paused window: it began drawing
  without a render pass, and the graphics driver crashed on that. The emulator now refuses that call with a warning
  and skips the frame's drawing instead.
- Sparse host tables no longer take transparent huge pages when the system is set to `always`. The JIT's fault-recovery table
  could keep hundreds of megabytes, sometimes gigabytes, resident for a few thousand used chunks. In the two games measured,
  peak memory fell by 2.5 to 4.5 GB. If you changed the system to `madvise` as a workaround, you can set it back. On a host
  that runs `always`, this is worth taking even if you only play one game.
- Closing an Android game's window could leave the game running in the background, with no window, until you killed it.
  It waited for the WebView process that shows ads, which had already quit without anyone noticing. Closed games now
  notice it and exit, and never wait more than 10 seconds for their services.
- With the LineageOS image, the first launch after Asgard started and the launch after it each rebuilt the game's
  runtime files, adding 2 to 5 seconds before the window opened. Launches now reuse them.
- With the LineageOS image, every Android game froze for about 4 seconds just as its window first drew, and Google Play
  services and ad pages took several seconds longer to start. Android's process starter now works again.

Other changes:

- The app library (`asgard launcher`) also runs with PySide6. It uses PySide6 when that is installed and PyQt6 otherwise, so
  either one is enough.
- Android apps now run on a vanilla LineageOS 22.2 image with no Google apps in it. Its download is smaller (about 1.3 GB in
  all), comes from several SourceForge mirrors at once and resumes where it stopped. After updating, run the Asgard
  install again so it fetches the new image.
- New installer AppImage, built with `Tools/AppImage/build-appimage.sh`: one file installs or updates the emulator and Asgard under
  `~/.local`, bringing its own Python, Qt (PySide6) and Java, so nothing has to be installed first. It needs glibc 2.39 or
  newer. It isn't published yet.
- New `install.sh` asks what to install (the emulator alone or with Asgard) and whether to add a Linux rootfs, then runs the
  same steps as `make bootstrap`. Where the distribution has no SDL3 package, it builds SDL3 from source. On an immutable
  system it stops and shows the Distrobox commands instead of trying to install packages on the host.

## [2.0.0-rc.1] — faster translation on several threads, faster code, and windows that keep their shape (2026-11-25)

This is a release candidate. Most games tried so far play well, but it isn't production grade yet; see [what's missing](../archive/roadmap-2026-12-29.md#whats-missing).
CoreMark now runs at about half of native speed, 28% faster than beta.3 ([numbers](../Development/PERFORMANCE.md)). No game has been timed with these changes yet.

Speed:

- Several threads can translate code at the same time. Before, one did it and the others waited. With eight threads a translation test takes 0.39 s instead of
  3.99 s. Short pauses while the JIT's tables grew are gone too. `BIFROST_JIT_COMPILERS=1` goes back to one at a time.
- The same change makes the Android runtime's start-up about 10% cheaper in CPU cycles. Carry (below) makes it heavier, and nobody has compared the two together
  with beta.3 yet.
- Carry is on by default. It lets translated code run past a branch, and into the next block, without putting registers back in memory. CoreMark uses about
  10% fewer CPU cycles. Translating takes longer with it, so big Android apps use more CPU and memory while they start. You can turn it off for an app with
  "JIT Carry" in its settings (`asgard config APP jit_carry off`), or everywhere with `BIFROST_CARRY=0`.
- Tight loops and loops that search for something run with fewer instructions.
- Code that reads and writes a lot of memory runs a bit faster, most of all in Android apps.
- `fmax(x, 0)` and `fmin` no longer fall back to the slow interpreter when the result is zero.
- NEON narrowing instructions are cheaper, and code with `ldar`, `stlr`, `ldxr` or `stxr` reloads fewer registers.

Windows and games:

- A game you close maximised opens maximised next time. The first start after this update still opens small, so maximise it and close it once. This was
  confirmed in Hungry Shark World only.
- Geometry Dash Lite and Family Island keep the shape they opened at and scale when you resize the window.
- A game that rotates now turns inside its window instead of resizing it off the screen. `asgard config APP rotation reshape` brings the old behaviour back.
- SpongeBob: Krusty Cook-Off gets past the age question with an adult age.
- Melon Sandbox is playable (slow to load), and Hungry Shark World connects to Play Games. 18 of 21 games are playable ([list](../Players/COMPATIBILITY.md)).
- The stats overlay has a new look, modelled on MangoHud.

Fixed:

- Maximising a window, or moving it to another display, could be ignored on Wayland.
- A game's Google sign-in window overwrote the size saved for the game.
- A loop left through `cbz`, `cbnz`, `tbz` or `tbnz` could pass on wrong condition flags.

Other changes:

- Profiling has its own page, [PROFILING.md](../Development/PROFILING.md), and the [JIT guide](../../External/frostjit/Docs/JIT.md) is much shorter. The old guide is
  [in the archive](../../External/frostjit/Docs/archive/JIT-guide-2.0.0-beta.3.md).
- `BIFROST_PROF` also shows how long each thread translated or waited for it and, with `BIFROST_PC_HIST=1`, the hottest loops.
- The JIT's "Tier-1" is now called Lean, and `BIFROST_TIER1_SSA` is now `BIFROST_LEAN_SSA`.
- Tier-2 regions are gone. They were off by default and gained little. `BIFROST_TIER2`, `BIFROST_TIER2_*`, `BIFROST_T2_REGIONDUMP` and their
  `BIFROST_NO_*` switches (`CALLREGION`, `DESTSRC`, `RDCE`, `LICM`, `KEEPRES`, `EXITCHAIN`) do nothing now.
- New switches for comparing: `BIFROST_NO_SIDE_EXIT`, `BIFROST_NO_REG_PASS`, `BIFROST_NO_CARRY_FOLLOW`, `BIFROST_NO_PIN_INPLACE`, and the experimental
  `BIFROST_REG_PASS_THROUGH`.

## [2.0.0-beta.3] — games spend much less CPU in graphics calls, the JIT translates twice as fast and runs cheaper float and multiply code, profile reports with a Tracy timeline, a Resolution setting, a launcher log and uninstall hints (2026-11-24)

A large release: more than 60 commits since 2.0.0-beta.2, mostly speed and diagnostics.

- `make uninstall`, `make uninstall-asgard` and `make uninstall-rootfs` look in `/usr/local` unless you pass `PREFIX`, so they found nothing
  for a `make bootstrap` install and said so without a hint. They now say where the install is and which command removes it (also under
  `sudo`), and the docs show how to remove the games libraries.
- The app launcher writes a log, `<state>/.asgard/launcher.log`: the commands it ran, the notices it showed, how it ended and, after a crash,
  where it died. Account names are not logged.
- The app launcher shows Asgard's warning (for example that Asgard and the emulator were installed from different builds) instead of
  "Couldn't read the app library: Expecting value".
- Translating code takes about half the time (the JIT no longer runs its SSA pass on every block, stops building a verification
  record nobody reads outside `BIFROST_JIT_VERIFY`, and keeps its per-block tables in flat arrays). Starting the real Android
  runtime went from 1.57 s to 1.02 s. Generated code is about 2% slower on CoreMark; `BIFROST_TIER1_SSA=1` brings the old pass back.
- A float compare followed by a branch (`fcmp` then `b.lt`, `b.mi`, `b.gt` and the rest) is one compare and one jump (two for equal
  and not-equal) instead of nine instructions, and the condition flags are no longer saved when the next instructions only do float
  arithmetic before another compare. A culling loop runs 12% fewer host instructions, a collision loop 6.5% and a particle loop
  4.5%. Checked against QEMU for every condition, outcome and precision.
- The widening multiplies (`umull`, `smull`, `umaddl`, `smaddl`, `umsubl`, `smsubl`, `umnegl`, `smnegl`) compile to a multiply and an
  add through the register allocator, not a fixed-register sequence that saved and reloaded values on the stack. A game-style
  collision loop runs 14% fewer host instructions; code without them is unchanged. Checked against QEMU and the differential suite.
- Saturating narrowing shifts (`sqrshrun`, `sqshrn` and the rest of that family, 16- and 32-bit lanes) run as native code instead of
  in the interpreter. Zenless Zone Zero spent about 7% of its CPU there, in its video decoder; a loop of them is about 47 times
  faster here. The results and the QC flag are checked against QEMU.
- "Preparing Android runtime" no longer copies or reads the app's saved data and downloaded resources when it has to rebuild its
  runtime (after an update, or when you switch between builds). It links them and checks only the runtime's own files. Zenless
  Zone Zero (38 GB of downloaded resources) went from 105 s to about 3 s at that step, measured on a copy of its real data.
- Hot loops that count or accumulate in a register (`add x0, x0, #1`, a running sum) update it in place instead of through a
  scratch copy: fewer instructions per iteration. About 1% on CoreMark and gzip on one machine, nothing on programs without
  such loops. `BIFROST_NO_PIN_INPLACE=1` switches it off.
- The README is now a short page for people: what Bifrost is, the quick start, a few screenshots and links. The game list stays in
  [COMPATIBILITY.md](../Players/COMPATIBILITY.md); the CoreMark tables, the screenshot gallery and the build, configuration and
  contributing notes moved to [PERFORMANCE.md](../Development/PERFORMANCE.md), [SCREENSHOTS.md](../Players/SCREENSHOTS.md) and [BUILDING.md](../Development/BUILDING.md).
  The project site reads them from there and looks the same.
- `[stall]` lines stop repeating: a call site prints its first five stalls and the report counts the rest (`repeated stalls:
  ... x179, 179.0 s in all`). A game's 1 s watchdog sleep used to fill the 200-line limit within minutes and hide later freezes.
- A `[stall]` line for a `read`, `write`, socket call or `ioctl` now says what the descriptor is: a file path, a pipe, a socket
  with its addresses, or the emulator's own device. When two stalls ended together, the second used to lose its thread name and
  caller; it now waits briefly for them.
- The Android DNS service logs a lookup that takes a second or more, with the hostname and how long it took, to the session's
  `launcher.log`. A slow lookup freezes the app thread that asked, and until now nothing said which name it was.
- Umamusume's connect freezes (about 4 s each, several in a row) were the app looking up its own hostname: on a host where
  `systemd-resolved` tries LLMNR and mDNS for single-label names, the answer took 3.7 s. The Android DNS service now answers the
  guest's own hostname with loopback itself. Other single-label names still go to the host.
- The README's performance tables are re-measured (2026-11-23, pinned to one core): CoreMark 16,880 iterations/s on the shipped
  build, 2.1 times QEMU 11.1.3 (8,024), and the `bench_*` speedups are 61x to 111x. The `wait_stall` test no longer depends on how
  many cores the machine has (it failed on CI).
- The README is shorter and easier to scan: Quick start comes right after the highlights, each game in "What runs" has one
  line, and the long notes moved to the new [Docs/Players/COMPATIBILITY.md](../Players/COMPATIBILITY.md). The other install routes and their notes
  are in [Install and update](../Players/INSTALL.md#other-ways-to-install). The project site shows the full notes as before.
- Review fixes for the stall and hostname work: the generic rootfs writes `/etc/hostname` as `bifrost-emu` too (it said `bifrost`);
  the DNS reply is sent before a slow lookup is logged, so a broken log cannot drop it; the guest's own name keeps itself as the
  canonical name; stall sites are keyed by thread record (a reused tid cannot hide a thread's first stalls), the retry is bounded
  by 50 ms of real time, and the report says how many repeated-stall sites it left out.
- The guest's hostname is `bifrost-emu` everywhere. It was `arm64-emu` (the project's old name) in `uname` and `bifrost` in
  `/proc/sys/kernel/hostname`; `uname` and the `/proc` files that repeat it now come from one definition.
- `BIFROST_PROF` prints its report at exit without `-v`, including for programs that end through `exit_group`; `-v` is
  still what adds the JIT's own counters.
- The `guest: N MIPS` line, the `-v` `executed N instructions` line and its MIPS rate now include chained blocks and
  self-loop iterations; the last two used the run loop's dispatch count, which a chained guest reaches once per chain.
  With `-v` or `BIFROST_STATS_PERIOD` the translator emits the counters (about 15 % slower on CoreMark), so the figure is
  exact for Tier-1 code instead of a small fraction of it; `BIFROST_PROF` alone does not emit them. Persistent-cache
  blocks and Tier-2 regions are not counted.

### Added (`BIFROST_PROF` names the call behind a freeze)

- With `BIFROST_PROF=1`, a call that takes a second or more on a busy thread now prints a `[stall]` line: the thread, the call, the time
  of day, the futex address and where it was called from. Use it with the game's own log to find what a freeze was waiting for.

### Fixed (wrong syscall names in statistics, crash lines and the syscall trace)

- The syscall name table was wrong for nine numbers: the statistics printed `rt_sigaction` for `getuid` (174), `gettid` for
  `getppid` (173), `gettimeofday_alt` for `gettid` (178) and `prctl` for `getrandom` (278), and crash lines used the same names.
  `BIFROST_SYSCALL_TRACE` used the numbers 40, 41, 43 and 45 for `sendto`, `sendmsg`, `recvmsg` and `recvfrom` (the real ones are 206,
  211, 212 and 207), so it never traced those four. The names now come from one table generated from the kernel's header.

### Added (an optional Tracy timeline, `BIFROST_PROF=tracy`)

- A Tracy timeline of the emulator: one row per guest thread, every guest syscall, every GL and EGL call by name, JIT
  translation and a frame at each buffer swap. Run `Tools/Fetch/fetch-tracy.sh` once, build with `make USE_TRACY=1`, and start
  with `BIFROST_PROF=tracy` (an Android app: `BIFROST_PROF=tracy:PACKAGE`). A normal build is unchanged. See `Docs/Development/JIT.md`.

### Added (`BIFROST_PROF` shows where threads wait)

- `BIFROST_PROF=1` now also prints, for each guest thread, how much of its life went to sleeping, waiting on futexes and
  polls, I/O, ioctls (Binder) and GL or EGL calls, next to its CPU share. Use it with `BIFROST_STATS_PERIOD=30` on a long run.
  It works with `--no-jit` too. It adds about 35 ns to each system call while it is on, and nothing when it is off.

### Changed (reading `/proc/self/maps` costs much less)

- Some apps read `/proc/self/maps` over and over, and every read rebuilt the whole list. In a 1000 s profile of Umamusume,
  two of its threads kept about 1.4 host CPU cores busy doing this. The list and its text are now built once and reused
  until the app's memory layout changes, and a file mapped in many pieces is looked up once. With 1,500 file mappings a read
  takes 112 µs instead of 5,290 µs (1,470 µs when a mapping changes before every read). The game's frame rate was not
  measured. An installed copy needs `sudo make install` to pick it up.

### Added (two more Android activity-manager calls)

- `ActivityManager.isUserAMonkey()` now answers `false` and `isBackgroundRestricted()` answers from the app's own
  background-run permission (allowed by default), so apps that ask no longer log `SERVICE_CALL_UNSUPPORTED`. Asking about
  another app's package raises `IllegalArgumentException`, as on a phone. An installed Asgard needs `asgard realm stop`
  and `sudo make install-asgard` to pick the launcher up.

### Fixed (`system()` and `popen()` in a glibc program with the rootfs)

- A glibc program's `system("cmd")` and `popen("cmd", ...)` ran the rootfs shell as `sh -c -- cmd`, and the shell (toybox)
  took `--` as the command, so every command failed with status 127. The shell now gets `-c cmd`. A command the shell
  cannot find (`uname`, `ls`: the rootfs has only `sh`) still returns 127; add applets to `rootfs/bin` to run them.

### Fixed (latent errors in the JIT's helper-call code)

- Three code-generation helpers had errors that no program reached: a call that saves the processor flags changed them
  first after an odd number of pushes, a store whose value sat in `rdx` stored the address, and a sign-extending load
  that took the slow path skipped the sign extension. No change in behaviour is expected; a new test covers all three.

### Changed (large memory copies and fills run faster)

- A program's `memcpy`, `memmove` and `memset` of 1 KiB or more now run the host's routine when every byte of the memory
  is valid, 2 to 11 times faster (a 64 KiB fill went from 6.9 to 0.5 microseconds). It applies to Linux programs the
  emulator links itself, to unstripped static programs and to Android's Bionic (checked with a test program on the real
  `libc.so`; no Android app was run). `BIFROST_NO_NATIVE_LIBC=1` turns it off.

### Changed (OpenGL, EGL and SDL calls from a game cost much less CPU)

- Every graphics call a game makes used to be matched against dozens of function names, as text, before it reached the
  driver. It now compares a number set when the program starts. In Minecraft Weekend the same minute of play drew 38% more
  frames (58,999 against 42,870) for the same CPU. Android games use the same path. Nothing to configure.

### Changed (a loop's back edge takes one jump, and a repeated access is checked once)

- A loop that ends in a conditional branch back to its own start now jumps there directly instead of through a second jump,
  and a store that follows a load of the same address in the same block skips its second bounds check. CoreMark runs 3.2%
  fewer host instructions and 10% fewer branches, and about 1% faster. Nothing to configure. An existing JIT disk cache is
  rebuilt once.

### Added (a Resolution setting for Android apps)

- Each app has a Resolution setting, in the library's settings and as `asgard config APP resolution 1080` (720, 1080, 1440 or
  2160). The app draws at that size and the window scales it, so a game that keeps its starting size, such as Umamusume, no longer
  looks soft after the window grows. It is off by default. Bigger is sharper and slower.

### Fixed (signing in to Google on a new Asgard folder)

- The first Google sign-in in an Asgard folder closed microG's window with no message, because Android's call for the system's
  shared libraries was not implemented. It is now, so a new folder can add an account.

### Added (Family Island in the list of games)

- Family Island is in the README's table and gallery as user-reported stable play, with three screenshots from 2026-11-14. One
  session was recorded, with some lag while other programs were running; the account ID in one capture is blurred.

### Fixed (an intermittent failure of `jit_dispatch_cache_growth`)

- About 1 run in 100 of `jit_dispatch_cache_growth` (also run by `jit_disk_cache`) failed with stale code or a segfault. The test was
  at fault, not the JIT: one thread freed a page and remapped it at the same address while another thread's `mmap` could be given
  that page. The test now keeps its page reserved. Nothing in the emulator changed.

### Fixed (stale code after one thread unmaps a page and another maps the same address)

- With two threads, `munmap` could free an address before the translations of the code there were dropped. A thread that mapped
  the address in that moment, such as a program loading a library, could run the old code. `mmap` now drops the translations of
  the range it returns. A new test, `jit_unmap_reuse_race`, failed on every run before and passes now.

## [2.0.0-beta.2] — installing and updating that rebuild what changed, a fresh-machine test run, Zygote, shared Android and a faster JIT (2026-11-14)

**2.0.0-beta.2** collects the changes made after 2.0.0-beta.1: installing and updating that rebuild what changed (the app
launcher, the adapters and the framework, with a warning when Asgard and the emulator are different builds), `make check-fresh`
to run the whole test suite on a fresh machine, instructions that now match a real ARM CPU, and graphics tests that skip
what a driver cannot do. It also adds game-window visibility, fullscreen and a remembered size, Activity relaunch on a
resize, setting up from the library, built-in per-app settings, 4 GiB packages, a realm idle timeout, the AAudio write fix,
NEON `LD2` to `LD4` and `ST2` to `ST4` in the block, the project site, ASTC textures through BC7 on hosts without ASTC (with a
lowest-priority, cached transcoder), a swapchain acquire that no longer re-uploads the frame, a faster `/proc/self/pagemap`,
a crash line that names the library, ASTC transcoding about four times faster in a real game, fewer host instructions per JIT
block, Tier-2 regions through calls and returns, fork children that keep the JIT, a session Zygote for an app's helper
processes, microG in under a second, faster launch preparation, a parse cache that survives updates, static AudioTracks and
SoundPool, one shared read-only copy of Android for every game, a JIT disk cache that no longer holds its files in every
process, NativeActivity games on the managed path that get their window and input, input delivered through each window's
input channel, a controller cursor that hides the desktop pointer, odd-sized YUV buffers and an app's pointer icons. It is
not a completed beta scope: the [v2.0 goals](roadmap.md) remain in progress.

- The version is 2.0.0-beta.2 in `Version.hpp`, the Makefile, README, the sample config, the Debian package and manual pages,
  the generated rootfs `os-release` and the C API comment. Measurements recorded on earlier versions keep their label.
- Oddmar is recorded as playable (2026-11-08): the maintainer reports the first level plays very well with no stutter noticed,
  and a frame from their screen recording shows level gameplay. Later levels are not confirmed and stutter was not measured.
- The project site has a sidebar and separate pages: Home, Install (one-command bootstrap, Debian/Ubuntu packages, Bazzite and
  updating), Games and Screenshots, replacing the home page's install and screenshot sections (`Tools/Site`). The sidebar closes with a
  button (animated, remembered in the browser, and folded to the brand row on a phone), and reopens from a button at the page's top left.
- The site's search and sharing metadata is rewritten: keyword-led page titles and descriptions of 130 to 160 characters, a
  "Common questions" section on the home page (what it is, Android games on Linux without a phone, Waydroid and qemu-user
  compared, requirements), structured data for the site, the software and each page's breadcrumb, social image size and alt
  text, descriptive screenshot alt text, and a sitemap date taken from the newest commit instead of the build day. The README
  games badge now says 17 playable of 20.
- The README's performance tables are re-measured (2026-11-08): CoreMark 14,874 iterations/s (shipped build) and 14,753
  (headless) against 12,711 for alpha.2 and 7,992 for QEMU 11.1.1, every CRC valid, and the `bench_*` speedups are 55x to 97x.
  Method, limits and the near-limit 160,000 iteration count are in [JIT.md](../../External/frostjit/Docs/archive/JIT-history.md#coremark-re-measurement-2026-11-08).
- The benchmark runner's CoreMark count is 200,000 iterations (`crcfinal` 0x4983, the value QEMU 11.1.1 prints): 160,000
  finished in 9.7 s on 2026-11-10, under CoreMark's ten-second minimum, so every run was reported invalid.
- The site's Screenshots page showed no images: its relative `images/...` paths resolved below `/screenshots/`, so every request was
  a 404. They are absolute now, a check over HTTP in a real browser finds all of them loading, and the gallery grew from 6 to 15
  captures (Oddmar, Arknights, Umamusume, Azur Lane, SpongeBob, Doom 3, Minecraft Weekend and Neverball were added to the README's
  table, which the site is built from). The home page says a gamepad can act as a touch cursor too.

### Fixed (graphics tests skip what the driver cannot do)

- `sdl_gl_mapbuffer` skips its persistent-mapping and immutable-storage checks, and passes the rest, when the driver has no
  `ARB_buffer_storage` (a virtual GPU, for one). `vulkan_texture` now asks SDL for a Vulkan window, as `SDL_Vulkan_CreateSurface`
  requires, and skips when SDL cannot make one. `xwayland_wire` is an optional fixture in `make check-fresh`, as it is in CI.

### Added (run the whole test suite on a fresh machine)

- `make check-fresh` builds the emulator, fetches the toolchains and fixtures the tests need, runs every test stage and prints
  a summary naming each skipped test. On a new machine: `Scripts/Setup/install-deps.sh --yes --no-asgard --tests`, then
  `make check-fresh`. `install-deps.sh --yes` answers the package manager's questions for scripts. See [the test guide](../Development/TESTS.md).
- With no display, the test runner now uses Mesa's display-less EGL, so six GL tests that skipped on a headless machine run
  (and pass). Five tests still need a window system or GPU and skip there, and `xwayland_wire` is optional (it needs X11 libraries in the rootfs).
- The apt package names for `--tests` are the ones in use; the dnf, zypper and pacman names are untried.

### Fixed (instructions that ran differently from a real ARM CPU)

- A new script, `Scripts/Testing/sequence_fuzz.py`, runs random instruction sequences under QEMU, the JIT and the interpreter
  and compares the results. It found these bugs (2026-11-13), all fixed and each covered by a test:
  - `ADDS`, `SUBS`, `CMP` and `CMN` with an immediate read the zero register instead of the stack pointer.
  - `CSEL`, `CSINC`, `CSINV` and `CSNEG` with the AL or NV condition picked the wrong value in the JIT.
  - `SCVTF` and `UCVTF` from `xzr` or `wzr` gave a wrong result in the JIT.
  - Instructions of CPU features Bifrost does not offer (MTE, FlagM, FP16, FP8) ran as other instructions. They now fault, as
    on hardware without those features.
  - After a signal handler left through `siglongjmp`, the alternate signal stack stayed marked as in use.
  - A program started with `execve` saw different CPU features than a first start.
- QEMU is a reference, not the Arm manual, and the sequences contain no memory accesses or branches, so a clean run proves
  little about other instructions.

### Added (a warning when Asgard and the emulator are different builds)

- An installed Asgard now prints one warning when it is started with a different `bifrost-emu` build than the one it was
  installed for, so a forgotten update is easy to see. Update both with `make && sudo make install && sudo make install-asgard`.
  It never blocks, and `BIFROST_NO_PAIRING_WARNING=1` silences it. If you rebuild the emulator often, expect it until you
  install Asgard again.

### Fixed (installing and updating)

- `sudo make install` no longer compiles as root. If the build is out of date it stops and asks you to run `make` first, so root
  never leaves files in `build/` that your next `make` cannot replace.
- An update that made the Android framework or runtime image unusable used to need a manual `rm -rf`. It is now deleted and
  rebuilt automatically, which downloads the Android image again (734 MiB).
- A built SDL3 from an older pinned release is now rebuilt instead of being reported as current.

### Changed (installing Asgard builds what changed)

- `sudo make install-asgard` now builds whatever is out of date (the app launcher, the adapters, the framework files) before it
  installs, as the checkout's owner. Updating is `git pull`, `make`, `sudo make install`, `sudo make install-asgard`; see
  [Install and update](../Players/INSTALL.md). Before, an update could leave a launcher that no longer matched its sources, and every app
  launch stopped with "run make android-managed-launcher".
- Tested with unit tests and a real install into a scratch directory; not tested as real root.

### Fixed (stale comments and a broken script)

- Comments that named files or functions that no longer exist now name the current ones. `check_doom3_gl.py` failed at start
  because of a wrong module path and works again.

### Fixed (an app's pointer icons show)

- The desktop pointer now takes the shape an app asks for over its windows (2026-11-12): the hand over a link or button
  that sets one, the text cursor over editable text, a crosshair, a hidden pointer. The shapes were mapped on 2026-10-28
  but were only looked up for hovers that no window took, and the Activity's own window always takes them, so they never
  showed. Each hovered window's own views now decide, on that window's thread. Checked with host hovers over two dialogs'
  buttons (one owned by an engine thread); not yet seen in a game.

### Fixed (odd-sized YUV buffers)

- Bifrost's buffer allocator now gives out flexible YUV 4:2:0 buffers with an odd width or height (2026-11-12), rounding
  the chroma planes up as Android's reference allocator (minigbm) does; it refused them before. YV12 stays even-only, as
  Android defines it. The allocator, the guest mapper and EGL import read one shared plane layout. The SurfaceView format
  test failed on a window 1845 pixels wide: its YUV writer was sized to the window, and Android's own `ImageWriter` only
  maps even-sized YUV planes, so the fixture now uses a fixed even size. Checked with the gralloc probe (a 33x19 buffer,
  both engines) and the SurfaceView tests.

### Changed (input reaches windows through their input channels)

- Host input now reaches an Android app's windows the way Android's InputDispatcher sends it (2026-11-12): Bifrost picks
  the window and publishes the event into that window's input channel, and the app's own `ViewRootImpl` runs its input
  stages (a NativeActivity's input queue before and after the IME, the views, focus navigation, and the synthetic d-pad
  keys for joystick motion nothing handled). Before, events went straight to the views. Gamepad sticks and the d-pad now
  reach a NativeActivity's native code too. A pad button an app leaves unhandled now falls back again (B acts as BACK):
  every key used to count as handled whenever a window had focus. A key now leaves touch mode, as on a device. Checked
  with the NativeActivity fixture (a pad's B and its BACK fallback, the d-pad's synthetic keys), host taps on dialog
  buttons (one owned by an engine thread) and the window, text-input and service tests in both engines. The maintainer
  reports input in Family Island works like in other games.

### Fixed (the controller cursor hides the desktop pointer)

- Moving or tapping with the controller cursor (Start and Select) now hides the desktop's mouse pointer, as any other pad
  use already did (2026-11-12). Everything the cursor takes (the left stick, the triggers, A and X) skipped that, so with a
  lone Joy-Con, whose only stick is the cursor's, the pointer stayed on top of the cursor's arrow. Checked with the fake
  SDL3 test; not tried with a Joy-Con.

### Fixed (NativeActivity games on the managed path get their window and input)

- A managed Activity built on `android.app.NativeActivity` now gets the surface and input queue it takes from its window
  (2026-11-11). Family Island (Defold) stayed blank before, because Bifrost drew the window itself and never handed the
  surface over. The taken surface is delivered in Android 15's `ViewRootImpl` order (created, changed, redraw needed;
  destroyed when the window goes). Touches, hover and keys go to the app's native input queue first and reach its views
  only when the native code leaves them unhandled. The managed `libandroid.so` now forwards the `AInputQueue`, `AInputEvent`,
  `AKeyEvent` and `AMotionEvent` functions to Android's own library: the host thunks it used misread real events,
  including those from `AMotionEvent_fromJava`. Checked with a
  NativeActivity fixture that draws and reads back a frame and logs its input. SpongeBob BfBB (UE4) still starts and
  reaches its game Activity, but Family Island itself has not been retried.

### Added (saved pictures reach the host)

- A picture an Android app saves to the gallery now appears in `~/Pictures/Bifrost/<app>/` (2026-11-11), for example
  Umamusume's photo save, which failed with "Unknown URL content://media/external_primary/images/media" before. Bifrost
  answers MediaStore's images collection as Android 15's MediaProvider does (folders, names, `IS_PENDING`) and copies
  each finished picture to the desktop's Pictures folder without ever replacing a file there or following a link the
  app could plant. Other MediaStore requests are answered as they were before, so ad SDKs that ask for them keep
  working. Checked with a fixture through the real `ContentResolver` in both engines and host-side tests; not yet in
  Umamusume itself.

### Added (a JIT page on the project site)

- The site has a JIT page (2026-11-11): how FrostJIT turns ARM64 code into x86_64 code, what makes it fast, how it is
  checked, and the CoreMark and `bench_*` figures, read from the README's Performance section when the site is built so
  they cannot drift (the build fails if it cannot read them). The home page links to it.
- `Docs/Development/JIT.md` describes the JIT as it works now, organised by mechanism; the dated write-ups it opened with moved to
  `Docs/archive/JIT-history.md`.

### Fixed (memory with the JIT disk cache on)

- With the experimental JIT disk cache on, every process of a game kept hundreds of MB of the cache files in memory
  (2026-11-11): the session's Zygote mapped them and each helper it forked inherited them, and every record read pulled
  64 KiB around it into memory. A Battle Cats session used about 4.2 GB instead of 2.5 GB with the cache off; Subway
  Surfers showed the same at 6.2 GB. Records are now read rather than mapped, and the cache files' share is about 0 MB
  in every process. Startup from the cache is unchanged (the game's surface 2.9 s after the runtime started, against
  4.7 s with the cache off).

### Changed (games share one copy of Android)

- Each game used to get a full private copy of Android's system files, about 750 MB (2026-11-11). Games now share one
  read-only copy per Asgard version, linked into each game's folder, as every app on a phone shares one system
  partition; per-game settings and data stay private. Subway Surfers' folder went from 1.6 GB to 677 MB of its own, the
  shared image is 904 MB once, and preparing a game after an update took 2.1 s instead of 2.9 to 3.8 s. The first launch
  after this update converts each game's folder. Checked with the runtime tests, the microG and parse-cache launches and
  Subway Surfers past Unity's splash in the checkout; not yet run from an installed Asgard.
- Android's system folders are now read-only inside the emulator for Android apps, as on a device: writing, changing
  permissions, owner, times or attributes there fails with "Read-only file system" (EROFS), and a hard link out of them
  with EXDEV. A guest can therefore never change a file other games share.
- Fixed: the extended-attribute calls (`setxattr` and the rest) ignored the sandbox, acting on the host path named by
  the guest and treating a guest descriptor number as a host one; `fchown` did the latter for unknown descriptors. They
  now resolve like every other file call.

### Fixed (a crash report after closing a game)

- Closing a game window could end it as a crash (2026-11-11): Geometry Dash Lite, closed five seconds after it opened, died
  with `IllegalStateException: Service runtime is not accepting requests` on Google Play services' `GoogleApiHandler`
  thread, and the session reported status 137. While the launcher waits for the app's services to end, an SDK may still
  bind or start one; those calls now fail quietly (`bindService` returns false), as apps expect, instead of throwing an
  exception their background threads do not catch. Checked in `ManagedServiceBatch`; Geometry Dash itself not rerun.

### Changed (the first launch after an update starts sooner)

- An app's parsed package cache now survives an update of Asgard (2026-11-11). Rebuilding an app's Android runtime emptied
  it, so the first launch after every update parsed WebView and the app again on the main thread: about 3.7 s of Subway
  Surfers' 14 s launch (7.5 s from runtime start to its parsed manifest against 3.2 s warm). The cache is kept unless the
  launcher code that fills it changed, and a split app's entries no longer go stale when the app is recompiled. The first
  rebuild after this change still starts empty; checked with tests and the real runtime preparation on a copy of a Subway
  Surfers install, not yet timed in a real launch.

### Added (static AudioTracks and SoundPool sounds)

- Android apps can play static AudioTracks (2026-11-11): `MODE_STATIC` tracks and SoundPool, which plays every sound through
  one. Track creation was refused before, so those sounds were silent. The server plays the app's own buffer and follows its
  loop points, position changes and end-of-buffer events like Android's AudioFlinger. Any AudioTrack whose sample rate the app
  changes after creating it (SoundPool does when it reuses a track at another rate) is now resampled to that rate instead of
  playing at the old one. Checked with real `MODE_STATIC` tracks (once, looped, at twice the rate) in both engines; SoundPool
  itself and a game using it were not run.

### Fixed (an install made from a stale framework tree)

- `install-asgard.py` no longer installs a framework tree that is older than the scripts copied with it (2026-11-11). A
  checkout updated without re-provisioning lacked the files newer scripts add to the framework in place (the media
  extractor set, for one); the install was marked complete, and the first launch tried to add them below the read-only
  install root and failed with "Permission denied". The installer now names the missing file and the command that adds it
  (`python3 Tools/Android/android_framework.py`), and installs nothing. An installed tree never upgrades itself: a launch
  stops with the same instructions instead of downloading the Android image under its root.

### Changed (fork children keep the JIT)

- A forked guest process now keeps its parent's JIT and translations instead of running interpreted until it execs
  (2026-11-11): the first step towards an Android Zygote, whose children never exec. A child ran a warmed loop at the
  parent's speed (0.0051 s against 0.0050 s) where it used to take 0.57 s.

### Changed (microG starts in under a second)

- microG's packages are compiled once (verify, about 4 s, shared by every app) and the session Zygote initializes the
  launcher's framework classes (2026-11-11). GmsCore keeps 48 MB of dex compressed in its APK, which every microG
  process inflated and verified again (about 0.7 s each); it now maps the compiled vdex. On Battle Cats microG's two
  processes were ready in 0.65 and 0.93 s (1.7 and 2.2 s before) and the Play Store companion in 0.67 s (1.27 s).

### Added (a Zygote for an app's helper processes)

- An app session now forks its helper processes (microG, the Play Store companion, WebView's service and renderers)
  from a session Zygote instead of starting a new emulator and Android runtime for each (2026-11-11). On Battle Cats,
  WebView's processes were ready about 0.8 s after the app asked for them instead of about 3.4 s, and the Play Store
  companion in 1.3 s instead of 3.9 s (same build, old path); microG's forked processes took 1.7-2.2 s (no old-path
  figure). Children start the old way while the Zygote is still preloading or after it fails.

### Fixed (poll and select around signals)

- `ppoll` and `pselect6` returned -1, which a guest reads as EPERM, when a host signal no guest handler takes (a
  child's SIGCHLD) interrupted the wait; `timerfd_settime` and `timerfd_gettime` did the same on any failure
  (2026-11-11). The waits now go on for the rest of their timeout, return EINTR only after a guest handler ran, and
  every failure returns its errno. `pselect6` read its timeout's nanoseconds as microseconds, so a 0.4 s timeout
  waited 400 s. Found when a session Zygote died of the EPERM in its own poll.

### Added (a Zygote identity for guest processes)

- `--android-zygote` starts an Android-runtime process as uid 0 that cannot open Binder; each fork child drops once to
  an app or isolated identity, group first, as Android's Zygote does, and then opens Binder under that UID (2026-11-11).
  A fork child's `PR_SET_PDEATHSIG` now reaches the host, so it ends with its parent. `num_threads` in `/proc/self/stat`
  and `Threads:` in `/proc/self/status` count the guest's threads: the first was the host's (the JIT's ticker kept it
  at 2 after the guest's worker ended, and ART's pre-fork wait gave up after 4 s) and the second was always 1.

### Fixed (/proc/self/task lists the guest's threads)

- `/proc/self/task` was the host's directory, so a guest saw the emulator's own thread ids (including the JIT's
  preemption ticker, which stays after the guest's threads end) instead of its guest thread ids (2026-11-11). It now lists
  the leader and the guest threads that are still running, as Linux does; an exited thread leaves at once. ART's
  `ZygoteHooks.preFork` waits for a single task there, so a Zygote under the JIT would have waited forever.

### Fixed (the library card after an update)

- Installing a new version over an installed app left its library card on the old version and install date (Battle Cats
  stayed "15.6.1 · Installed Oct 24" after 15.7.0 installed) until the library was reopened or resized: the card drew
  that line before rebuilding its text (2026-11-11).

### Changed (Android apps start sooner)

- Preparing a launch took about 5.5 s for Subway Surfers before the emulator even started: each launch re-hashed
  about 1.8 GiB of unchanged runtime and package files and ran `profman`, and some launches recompiled the app first
  (7 s). File hashes are now reused while a file's size, timestamps and inode are unchanged (any write or permission
  change still causes a full hash), and the profile merge and recompile run after the app exits, for the next launch,
  as Android's background dexopt does. Preparation is now 0.3-0.65 s, and Subway Surfers showed its game surface about
  6 s after launch in a test run (2026-11-11). Opening an app while that compile runs cancels it and keeps the
  previous code. `launcher.log` lists each launch phase's duration.

### Fixed (Tier-2 region exits, FMOV immediates and profiler statistics)

- A Tier-2 region's side exit whose target had no translation when the region was compiled went back to the dispatcher for
  the region's whole life. A particle-update loop made 283,220 dispatches with Tier-2 against 2,012 without it; every exit
  now gets a cell that is filled when its target is translated (8,946 dispatches), and that loop runs 7.7% fewer cycles per
  frame than Tier-1 instead of breaking even (2026-11-11). Tier-2 stays opt-in.
- A kept region is retired when its side exits outgrow, over windows of 32, the exit rate its trial measured (four times
  that, and at least one in 16 iterations), so a new trial judges the new phase. The old rule only counted exits with no
  completed iteration in between and never retired a loop that leaves on a steady fraction of its iterations.
- Vector `FMOV` immediates (`.2s`, `.4s`, `.2d`) are compiled instead of interpreted; they were 7.6% of the CPU time in a
  Unity game's profile. The unallocated `.2d` form without Q raises SIGILL, as in QEMU.
- The `BIFROST_STATS_PERIOD` line printed wrapped values such as `18446744073709... new blocks translated` after a full code
  cache was replaced: it counted only the newest JIT generation.
- `BIFROST_PROF` re-sorted its table of translated blocks every time a guest thread ended, about 5% of a game's run with
  `BIFROST_PC_HIST`; ended threads' samples are resolved at the next report, sorting only what is new.

### Added (Tier-2 through calls and returns)

- Tier-2 regions can end in a `ret`, leaving through the indirect-branch table, and can follow a `bl` into its callee and
  back: the matching `ret` becomes a guard on the link register, and a mismatch leaves through it (2026-11-11). Trace blocks
  end where Tier-1's blocks do, so their trials compare like with like.
- CoreMark keeps its two CRC regions (14% and 7% less time than Tier-1 in their trials) and runs 1.2% fewer host
  instructions than Tier-1; three alternating runs were 0.7-2.9% faster, inside run-to-run placement noise.
- `BIFROST_NO_CALLREGION=1` turns this reach off. New fixture: `jit_tier2_calls` (suite entry `tier2_calls`).

### Changed (Tier-2 no longer slows Tier-1 code)

- With `BIFROST_TIER2=1` every chained block edge stored the guest PC again, because the trial wrapper read it; CoreMark ran
  9.8% more host instructions with no region kept. The wrapper and region entries now store their own PC, and the edge
  skips it as without Tier-2: +0.6% instructions remain (2026-11-11).
- A compiled region whose trial never started left every block but its head instrumented for the rest of the run; all of
  them are settled now.
- Region code uses Tier-1's W-form fusion and one-instruction sign-extending loads, and `cbz`/`tbz` terminals test their
  register in place.
- A head whose traced block no longer translates to the same length (Tier-1 split it at a newer block) is retranslated and
  traced again instead of failing every time.
- Trials time with the vDSO clock in 100 µs pools and decide on twelve pairs: the old 10 µs pools timed with a system call
  pulled every ratio towards 1, so CoreMark's list region was kept or rejected at random. It is now kept in every run and
  CoreMark executes 1.1% fewer host instructions than Tier-1, with cycles within noise. Tier-2 stays opt-in.

### Changed (ASTC textures load faster)

- The ASTC-to-BC7 transcoder read the game's staging memory in place. That memory is usually a host-visible type without
  `HOST_CACHED` (write-combined system memory, or VRAM through the BAR), where ordinary loads are uncached: hashing a texture
  for the cache read 86 MB/s (7 MB/s from the BAR) on an RX 7600, and the decoder then read it all again. A live profile of
  Zenless Zone Zero's loading screen had 44% of the process stalled on those two loads. Each upload is now copied once into
  cached memory with streaming loads (SSE4.1 `MOVNTDQA` when the CPU has it), 5.1 GB/s from that memory (371 MB/s from the
  BAR), and hashed and decoded from the copy. The cache key's hash runs four independent lanes.
- The BC7 encoder runs 67% faster per thread (4.65 to 7.75 Mpix/s on six game screenshots) with output byte-identical to
  before: distances to four palette entries per SSE2 `PMADDWD`, integer partition sums without branches, partitions whose
  lower bound (trace minus the Frobenius norm) cannot place skipped, no libm rounding call and 64-bit block packing.
- Zenless Zone Zero's first 150 s (unattended, about 3,100 uploads and 37 MiB of ASTC each run) spent 2.5 s transcoding
  instead of 10.5 s. `BIFROST_ASTC_STATS` time now includes the copy.

### Changed (fewer host instructions per block in the JIT)

- A chained block edge no longer stores the guest PC: the store and its constant follow the chain slot, so only an exit
  that returns to the dispatcher runs them. Blocks that call a C++ helper set the PC at their chain entry instead.
- A `cmp; b.cond` loop no longer stores its pinned registers on every iteration.
- Sign-extending loads, `sxtb`/`sxth`/`sxtw`, a shifted index added to a base, and a compare against a register that is
  only in memory each take one host instruction fewer.
- Block translation no longer scans 4,096 register slots per block.
- The guest flags are stored the way the host leaves them (`lahf`), so saving them at a block exit takes three host
  instructions instead of seven and reloading them three instead of fifteen. CoreMark runs 6.5% fewer host instructions,
  `bench_fib` 6.1%, `bench_sort` 3.6% (counts, not run time). Signal frames, ptrace, the GDB stub and the C API still see
  the architectural NZCV.
- A floating-point compare feeding `fcsel` no longer reads the host flags through `pushfq`: an audio-mixing kernel runs 25%
  fewer cycles per frame.
- `ldr s`/`ldr d` load straight into the cached SSE register, and scalar FP results reach theirs in fewer instructions:
  the FP game kernels run 5-7% fewer host instructions (cycles -1% to -6%).
- Each SIMD register is stored as one 16-byte block, so the JIT moves a whole vector with one instruction: vector-heavy
  game kernels run 35-42% fewer cycles (skinning, animation blending).
- `ccmp`/`ccmn` keep their operands in place and leave the flags in the host for the next branch or select, instead of
  moving operands to fixed registers and storing the flags: a hash-map kernel runs 9.1% fewer host instructions. A `ccmp`
  with the AL or NV condition now always compares (it used the immediate flags whenever Z was clear).
- Host instructions executed fall by 11.9% on CoreMark, 12.2% on `bench_mips`, 5.8% on `bench_sort`, 5.2% on `bench_fib`
  and 3.5% on `bench_dispatch` (instruction counts, not run time; no game was measured). Details and what the sample
  still shows as waste are in [the JIT guide](../../External/frostjit/Docs/archive/JIT-history.md#pc-stores-behind-the-chain-slot-loop-pins-and-four-peepholes-2026-11-10).

### Fixed (a loop's first read of its counter)

- A JIT self-loop whose first instruction converted a loop-carried register (`scvtf s0, w1` on a counter) read the
  value the register had when the loop was entered. `cbz`/`tbz` loops of that shape computed wrong results; it
  surfaced in `jit_fp_ldst_cache` once `b.cond` loops kept their registers too. `jit_selfloop_pins` covers it.

### Added (Android apps follow the desktop's colour scheme)

- The system's night mode now follows the desktop's light or dark scheme, so YouTube and other apps that read
  `Configuration.uiMode` draw dark on a dark desktop (before, `UiModeManager` always answered light). The window plugin has a
  new `BIFROST_WINDOW_THEME` event (existing plugins are unaffected and the app then keeps the scheme it started in); the SDL3
  backend reports `SDL_GetSystemTheme()` at open and on each change. A change while the app runs reconfigures the process and
  relaunches or notifies its Activities, as a phone does. `BIFROST_ANDROID_THEME=light|dark` fixes the mode. Per-app night mode
  for the opposite scheme is still refused. The maintainer reports YouTube following the scheme after a restart; the new
  plugin, SDL-backend and `UiModeManager` tests were reviewed but not executed here, and a live change on a running app is
  unchecked.

### Added (what the other threads do during a long stall)

- A main-thread stall that lasts 4 s now also prints, once, an `APP_STALL_THREAD <name> <state> at <top 10 frames>` line for
  each other thread that is doing something (idle Loopers and pool threads are left out) and `APP_STALL_THREADS <count>`, at
  most 40 threads and 3 times per session. A main thread waiting for a game's render thread, such as a minimised Unity game's
  `onPause`, is only explained by what that thread does. Not run against a real stall; the Java builds with the managed
  launcher.

### Fixed (a video's first codec on a view failed)

- A SurfaceView's queue was an RGBA `ImageReader`, rebuilt when a producer turned out to write something else. A video app's
  decoder writes YUV, so YouTube's first codec on each new video view lost its queue (`BufferQueue has been abandoned`, C2
  status 14) and the player restarted it (7 times in 29 recorded sessions, in no other app). The queue's reader is now opaque
  and takes any producer: the frame is read from its `HardwareBuffer` (`AHardwareBuffer_lockPlanes`, after the acquire fence)
  and goes to the same host ops (25 for YUV, 26 for RGBA). Checked with a probe that reads known YUV and RGBA frames back pixel
  for pixel through a producer that switches, and a window fixture that decodes a real VP9 frame, then each producer, into a
  SurfaceView (it fails on the old code with the abandoned queue). Not run with a real Vulkan game or in YouTube itself.

### Fixed (YouTube ended when its window stopped)

- YouTube's `MainActivity.onStop` asks `PackageManager.isPackageSuspended`, which reached `IPackageManager.isPackageSuspendedForUser`
  and threw `UnsupportedOperationException: package.isPackageSuspendedForUser`; the exception ended the app with status 1 when its
  window was closed (seen 2026-11-07), and would now end it whenever a minimised window stops it. The call answers as
  `IPackageManagerBase` in android-15.0.0_r1 does: `false` for an installed package, `IllegalArgumentException("Unknown target
  package: …")` (a `NameNotFoundException` to the client) for another. `FrameworkPackagesProbe` checks both on the real runtime and
  fails on the old code. Not run in YouTube itself.

### Added (touch cursor for gamepads)

- Fixed: an app with a WebView (an ad in Geometry Dash Lite) died with `UnsupportedOperationException: input.hasKeys` while a
  gamepad was connected. On its first hover event Chromium's gamepad list asks every gamepad `InputDevice` which buttons it has,
  and the managed launcher's `input` service did not implement `hasKeys`. It now answers from the pad's real buttons (the
  Xbox-style set; the triggers are axes only), for the virtual keyboard every key but the gamepad buttons, and nothing for a device
  that does not exist, and answers `getVibratorIds` with an empty list for the rumble code that asks next. Found in the maintainer's
  Geometry Dash Lite log; the launcher and `ManagedServiceBatch` compile, and the batch test now checks `hasKeys`, but it needs the
  framework build to run and neither it nor a real ad was run.

- Fixed: at the right or bottom edge of the window the cursor's arrow hung out of it, a transparent bulge, because its layer
  extends from the pointer by its own size; the picture is now cropped to the part inside the panel.

- A gamepad can drive a touch pointer for apps that only take touch, for pads that have no trackpad (a Steam Controller's trackpads
  already act as a mouse). Start and Select pressed together turn it on and off; the left stick moves it (the triggers slow and
  speed it), A is a touch and X a second finger, and an arrow drawn in code follows it above the game. B, the d-pad, Y, the
  shoulders and the right stick still reach the game. The per-app `controller` setting (`auto`, the default; `gamepad`, never;
  `cursor`, on from the start) is in the settings dialog, the gamepad settings page and `asgard config`, and `[android]
  controller` / `BIFROST_ANDROID_CONTROLLER` set it for a run. The logic is SDL-free and has its own test
  (`make test-android-pad-cursor`); `make test-android-sdl-backend` plays the chord, A, X and the modes through the real handler
  with a fake SDL3. Not tried with a real pad or display; scrolling with the right stick is not done.

### Added (per-app Window setting)

- Fixed: a fixed-size Android app (SpongeBob, Roblox, Battle Cats: `resizeableActivity=false`) could not be snapped to the left or
  right half of the screen or to a corner, only maximized or left at its opening size, and a corner snap broke it. Its host window
  was locked to the panel's aspect ratio, which a compositor cannot tile. The window now takes any shape and the existing fit
  centres the panel in it. A resizable app that asks for an orientation is still locked to that shape. The backend host test
  checks both, with a fake SDL3; not tried on a real desktop.

- A per-app `window_mode` setting: `resizable` (the default, today's behaviour) or `keep`, which gives the app a fixed panel of
  the shape it opened at, scaled to the host window and pillarboxed, as Android does for `resizeableActivity=false` (the path
  Roblox and Battle Cats already take). It is for games that declare nothing and draw wrongly in a window of another shape.
  Set it in the settings dialog (the gamepad page has a Window row), with `asgard config APP window_mode keep`, or with
  `BIFROST_ANDROID_WINDOW_MODE`. The managed launcher reads the variable the launch passes into the guest. The launcher builds
  and the settings tests pass; no game was run with it.
- Known, not fixed: resizing the window does not make an app such as YouTube switch to its portrait layout. The launcher passes
  the new orientation and size to `onConfigurationChanged` but never relaunches an Activity, which Android does for an app that
  does not declare it handles the change. Written up in [the runtime notes](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#the-window-setting-and-resizing-2026-11-07).

### Added (library gamepad control)

- Fixed: moving past the end of a list in a window Qt itself made (the file dialog behind "Install APK…") raised
  `RuntimeError: no access to protected functions or signals for objects not created from Python`, and that switched gamepad
  control off for the whole session. Focus now moves along the public focus chain, and an error on one press is reported on
  stderr while the pad stays on. That file dialog is still a window of its own, so the pad only does what a keyboard would there
  (arrows, Return, Escape).

- In the gamepad layout, and from the keyboard's Menu key, the card menu, the Start menu, the Clear data and Uninstall
  confirmations and the settings page are drawn inside the library window (a dimmed backdrop and large rows, the cards
  underneath disabled), not as popup menus, message boxes and dialogs. Those are windows of their own, and on the maintainer's
  desktop the pad did not reach them (the Uninstall confirmation froze). The sheet's wait for an answer registers the sheet first,
  so the pad and the hint bar know it is open. Tested on Qt's offscreen platform, which has no real window system: the
  library is the only visible window while any of them is open, and the uninstall runs or is cancelled by the pad. Not tried on a
  real display.

- Ctrl-C in `asgard launcher` ended it with SIGABRT: the interrupt was raised inside a timer slot, and PyQt aborts on an exception
  in a slot. The library now handles SIGINT by asking its event loop to quit, also when it arrives before the loop has started,
  and shuts SDL3 down when the application quits. `BIFROST_GAMEPAD_DEBUG=1` traces what the library does with each press.
  The maintainer's Steam Controller, run through `android_gamepad.py`, produced the right action for every button and both
  sticks, so the reader is sound; why the running library did not react is still being traced.

- The pad's Select/View button opens the focused app's last session (the details drawer with what the log shows), which
  could only be reached with a mouse or touch in the gamepad layout, where the card's history button is hidden; the hint
  bar offers it when the app has a recorded session or an error, and a notice says when it has none.

- The desktop library (`asgard launcher`) can be driven with a gamepad. It reads pads through SDL3's gamepad API
  (`android_gamepad.py`, ctypes; Qt 6 has none) and turns them into key presses on the focused widget, so cards, menus and
  dialogs work: d-pad or stick to move, A to play, stop or press, B to close (never to quit), Y for the card menu, X to sort,
  LB/RB to page, Start for a library menu (install, Google account, sort, layout, full screen, quit). A press switches the library
  to a gamepad layout: 150 px icons on 300 to 380 px tiles, larger type, a bar of button hints, no controls that need a mouse
  (`layout` setting: auto, big or desktop). It also starts that way, full screen, in Steam's Game Mode or a gamescope session
  (recognised by `SteamGamepadUI` or `GAMESCOPE_WAYLAND_DISPLAY`, unverified), and `asgard launcher --fullscreen` asks for full
  screen. Only the window in front reacts, so a game reading the same pad does not also act on the library; a failing pad is
  switched off instead of aborting the library; `BIFROST_NO_GAMEPAD=1` turns it off. Built and tested with a fake pad on
  Qt's offscreen platform; not tried with a real pad, Game Mode or gamescope.
- An app's settings are a console-style page in the gamepad layout: a large panel over the library (not a screen of its own), one large row per setting, Left and Right
  change the value (no popup lists), A toggles, Y restores defaults, Start saves, B cancels, a hint bar names the buttons, and
  rows that do not apply are dimmed and skipped. It sits over the dialog's own widgets, so saving and validation are unchanged,
  and leaves out the device-property table, which needs a keyboard. The desktop dialog also takes the pad (Up and Down walk
  the controls, A toggles or opens a combo box's list, LB and RB switch tabs, the property table lets focus out at its
  first and last row) and draws a ring around the focused control, which check boxes and combo boxes did not show.
- The library shows which controller it sees ("6 apps · Steam Controller connected"), says on stderr why gamepad control is off
  when it is, and `python3 Scripts/Android/android_gamepad.py` prints what SDL3 reports and the action each press makes. It also
  counts an open popup menu or dialog as the application being in front. Written because gamepad control did not respond for the
  maintainer on a Steam Controller, the cause was not found (SDL3 lists the controller and its raw reports arrive, but no press
  was observed from here), and these show which step fails.
- Fixed: the library keeps the focused card focused when the grid is rebuilt (sorting dropped the focus), and `reflow` skips an
  order entry that has no card; a resize during the layout switch hit that and aborted the process with a `KeyError`.

### Added (setup without root)

- `make bootstrap` finds what is already installed instead of failing at a generic check. `Scripts/Setup/find-host-tools.sh`
  looks for each Android setup tool off `PATH` too: `debugfs` in `/usr/sbin` (what stopped a fresh Debian 13 install, where
  an ordinary user's `PATH` has no sbin), JDKs under `/usr/lib/jvm`, versioned `clang-N`, `~/.local/bin`, `/opt`, Nix,
  Homebrew, conda, SDKMAN and `BIFROST_TOOL_DIRS`. A tool found there is linked into `build/host-bin`, which the Makefile
  appends to `PATH`; one that cannot be found is named with the package that provides it. `install-deps.sh` likewise counts
  a tool, a `pkg-config` library or PyQt6 found without its package as present, so it asks for `sudo` only for what is
  really missing, and its dry run shows what a real run would install.
- Where the distribution has no SDL3 package, `make bootstrap` builds SDL 3.4.18 (`Tools/Fetch/fetch-sdl3.py`, pinned
  SHA-256) into `Tools/sdl3` after `install-deps.sh` has installed what building it needs on apt systems, and fails the
  build when it would have no X11 or Wayland support. The Makefile finds it through `PKG_CONFIG_PATH`, `make install`
  copies it to `PREFIX/lib/bifrost`, and the Android window loads `libSDL3.so.0` from there or from the checkout when the
  system has none.
- Downloads of the Android setup are resumable. `download_progress.fetch` keeps an interrupted download (Ctrl-C, a lost
  connection, a crash) as `NAME.part`, resumes it with an HTTP range request, restarts it where the server ignores ranges,
  retries a dropped connection by resuming, and replaces the destination only after the pinned SHA-256 matches (a resumed
  file that fails it is downloaded once more from the start). The Android 15 system image, microG, AAPT2, the Bionic
  runtime and the package tools use it; before, Ctrl-C deleted a 734 MB image download.

### Added (project page)

- A minimal project site for GitHub Pages, a home page and a games page with the full compatibility list,
  `Tools/Site/build-site.py`, generated from the README (highlights, the "What runs" summary and table,
  screenshots), `compatibility.json` and the version, and deployed by
  `.github/workflows/pages.yml` when one of them changes. It carries a description, canonical URL, link-preview tags,
  SoftwareApplication structured data and a sitemap, has light and dark themes and no JavaScript, and serves the
  screenshots as WebP (about 0.4 MB instead of 8.5 MB). The build refuses to publish when a playable or blocked app in
  `compatibility.json` disagrees with the README table. Search Console's verification file
  (`Tools/Site/google110aba91ba93c9ba.html`) is published beside the page. Pages has to be enabled with GitHub
  Actions as its source.
- The site speaks to players: it is named bifrost-emu (Bifrost, as Arm's Mali GPUs and their Mesa driver are also
  called, is the alternate name), the home page says what the emulator does in plain language and links to the
  architecture for the technical side, and each game on the games page shows its platform and status with the full
  notes behind a Details toggle. Both pages say plainly that the emulator is experimental.
- The project has an icon: three nested arcs in soft rainbow colours on teal, the rainbow bridge of the name
  (`Assets/Branding/bifrost-emu-icon.svg`), on the site's tab and header and above the README title. A 1280×640 social
  preview card (`Assets/Branding/social-preview.png`) is the site's link-preview image and is meant for the repository's
  social preview setting.

### Changed (larger packages)

- The installer takes packages up to 4 GiB (it was 2 GiB), and an APK set may expand to 8 GiB (it was 4 GiB). A single APK inside
  a bundle must stay below 4 GiB, the limit of a ZIP32 archive. Not exercised with a package that large; the existing limit
  tests pass.

### Fixed (closing the launcher aborted it)

- Closing the Asgard library window (or ending it with Ctrl-C) killed it with SIGABRT whenever a poll was in flight, which is most
  of the time while the window is active: the library lists its apps every 1.5 s through a `QProcess` owned by the window, and
  Python's teardown destroyed that process while it ran. Its `finished` slot then read a QProcess already being deleted
  (`RuntimeError: wrapped C/C++ object of type QProcess has been deleted`), and PyQt aborts on an exception inside a slot. Six
  such crashes are recorded in the system journal for 2026-11-07. The window now ends its commands before Qt destroys them,
  on close and on any quit: their signals are cut first, they get two seconds to finish, then they are killed. A new test runs
  the real launcher offscreen with a slow poll in flight and interrupts it (it fails on the old code with SIGABRT).
  An installed Asgard (`/usr/local/share/bifrost/asgard`) keeps the crash until it is reinstalled.

### Added (built-in per-app settings)

- An app's entry in `compatibility.json` may carry `settings`, defaults that a saved setting overrides. `asgard config APP`
  prints an unset one as `VALUE (default for this app)`, the launcher passes it at launch, and the library's settings page shows
  it and saves only a change (`android_settings.app_defaults`/`effective`; the data is validated by `test_android_package.py`).
  Doki Doki Literature Club now opens with `window_mode=keep`: on an Android resize Ren'Py deletes all of its GL textures and keeps
  drawing the old names, so images went black while text still drew; the game never sees the resize in that mode (user-confirmed
  2026-11-08).

### Fixed (AAudio write dropped audio)

- `AAudioStream_write` returned a short count, or 0, as soon as the host ring was full, whatever `timeoutNanoseconds` said.
  AOSP's legacy path (`AudioStreamTrack::write`, android-15.0.0_r1) makes any positive timeout a fully blocking write and a
  zero timeout a non-blocking one. SDL's AAudio backend writes each mix buffer with a 1 ms timeout, ignores the count it gets
  back and has no other pacing, so every short write threw away the rest of the buffer: Doki Doki Literature Club's music had
  a click at each 1024-frame boundary and burned emulated CPU retrying. A positive timeout now waits for ring space until
  everything is written (2 s budget, pump lock released); a stopped or paused stream returns what fit. `test_android_audio`
  covers a full ring.

### Added (setting up from the library)

- `asgard setup` runs the steps of `make android-provision` that a tree is still missing (runtime, APK tools, adapters,
  launcher, framework, ART image, microG), after checking the host tools, and `asgard setup --check [--json]` lists what is
  missing. The desktop library asks at start and, for a checkout that lacks something, offers **Set up…** with a
  description of what it will download and build, live progress, and a retry after a failure; an install that could not
  work is no longer started, and an install that fails on a missing piece leads to the same offer. An installed copy that is
  incomplete is told to reinstall instead. The step list is tied to the Makefile and the installer by tests.
- A run that ends because the host window would not open now says so ("Couldn't open a window") with advice for a missing
  SDL3 or a session with no desktop, instead of "Couldn't start". Checked with fake commands, Qt's offscreen platform and log
  lines taken from the source; the real downloads and builds were not run, nor a real failed window open.

### Added (Activity relaunch on a window resize)

- An Activity whose manifest `configChanges` lacks a field that a host window resize changed is now relaunched as Android
  does (`ActivityThread.handleRelaunchActivity`): `onPause`, `onStop`, `onSaveInstanceState`, `onDestroy` with
  `isChangingConfigurations()` true, then a new instance with the saved state, the retained instance and the Intent
  `setIntent()` last set. The decision follows `ActivityRecord` (size changes that cross no threshold of the app's own
  resources do not relaunch; window bounds never do), a stopped Activity takes the change when it is restarted, and one that
  declares the change still only gets `onConfigurationChanged`. Checked on the real runtime with a new fixture for both
  cases; not with a real app that needs it. It does not fix YouTube staying in its landscape layout when narrowed: YouTube
  declares orientation, size and layout in `configChanges`, so Android would not relaunch it either, and the cause is untraced.

### Added (fullscreen and remembered window size)

- **F11** in an Android game window toggles fullscreen, and the key never reaches the app. The window's size is now kept
  per app (`launcher-window.txt` beside the app's settings, written when the window closes) and applied at the next start
  after the app has set its window up, as a resize: a fixed-size app's panel is unchanged, an app that asked for an
  orientation keeps its shape inside the remembered size, and the size is held inside the display. Position, fullscreen and
  a maximised window are not remembered. Checked with a new SDL-free test (`make test-android-window-size`), the SDL3 backend
  test against a fake SDL, and the settings tests; not on a real compositor or in a game.

### Added (minimised windows stop the app)

- A game window that the desktop minimises, hides or covers now stops the app's Activities (`onPause`, `onStop`) and
  resumes them when it is visible again, as Android does for a task that leaves the screen. Before, a minimised game ran at
  full speed. The window plugin has a new `BIFROST_WINDOW_VISIBILITY` event (no new callback; existing plugins are
  unaffected). The SDL3 backend reads the window's flags after each shown, hidden, minimised, restored, occluded or exposed
  event and reports changes; X11 sends minimised (with occluded) and restored, and a window merely covered by another one
  does not stop, while Wayland sends no minimise event and relies on the
  compositor suspending the window, which not every compositor does for a minimised one. A window the desktop minimised is
  not hidden again by the app, and an app run without the library also stops and resumes. Checked with the plugin and
  surface-manager unit test, the SDL3 backend test against a fake SDL, and the managed launcher building; not on a real
  compositor or in a game.

### Added (realm idle timeout)

- An Asgard realm with no app attached ends after 10 minutes (`ASGARD_REALM_IDLE_SECONDS`, `0` to keep it): the broker stops its
  codec services and removes its socket. Before, `asgard run` left a detached broker, with up to four runtime processes under it,
  until `asgard realm stop`; two had run for 4.5 hours with no app. The next launch starts a fresh realm. Apps' Binder channels
  keep the realm alive, control requests only restart the clock, and an older emulator is started without the option, with a
  note. Checked with the real emulator and the Binder suite; a realm with media services attached is not tested.

### Changed (FP compares in the host flags)

- `fcmp` and `fcmpe` feeding a conditional branch or an integer select leave their result in the host flags, as `SUBS` does, instead
  of building pstate with `pushfq` and up to three data-dependent branches (about 22 instructions and 110 bytes per compare).
  On a reconstructed kernel set cull went from 33.9 to 27.1 times native, collide from 11.4 to 8.1 and particles from 3.4 to 3.0; a
  frame of all nine kernels took 7.3% less time and mispredicted 12.6% fewer branches. Other consumers (`fcsel`, `mrs`) keep the
  old sequence, which is faster when the outcome is predictable. `jit_fcmp_flags` is new (2328 checks, also run under QEMU).
  [Details](../../External/frostjit/Docs/archive/JIT-history.md#fp-compares-in-the-host-flags-and-where-last-level-misses-come-from-2026-11-07).

### Changed (scalar FP cold steps after the block)

- The ARM-semantic NaN step of every scalar FP operation is emitted after the block, as the vector guards already were, so the hot
  path no longer jumps over a few hundred bytes of cold code per operation. In a profiled loop the executed code spans 29% fewer
  cache lines, and L1 instruction misses fell 20% on a multi-kernel frame; run time did not change on any workload measured here, and
  total emitted bytes are unchanged. [Details](../../External/frostjit/Docs/archive/JIT-history.md#scalar-fp-cold-steps-after-the-block-2026-11-07).

### Added (NEON structure loads and stores in the block)

- `LD2`-`LD4` and `ST2`-`ST4` (multiple structures, every element size and both widths) are native `SIMD_STRUCT_MEM` ops that stay
  inside the block, replacing a C++ helper that ended it and ran a generic loop. Clang emits them for array-of-structure data (float4
  positions and quaternions, RGBA pixels, stereo samples). On a reconstructed engine-shaped kernel set, a quaternion blend went from
  22.7 to 4.2 times a native AVX2 build and 4-bone skinning from 45.8 to 11.2; the other seven kernels did not move. `LD3`/`ST3`
  use a correct but untuned gather. Lane and replicate forms, `.1D` and register lists past V31 keep the helper; Tier-2 stops at
  the op. Checked by `jit_neon_struct` (1699 checks against a reference model, which also passes under QEMU), `--no-jit`,
  `BIFROST_JIT_VERIFY` and `make verify`; measured on this machine only, with a game running. [Details](../../External/frostjit/Docs/archive/JIT-history.md#ld2-ld4-and-st2-st4-inside-the-block-2026-11-07).

### Fixed (post-index by X30)

- A post-index register offset of X30 on `LD1`-`LD4`/`ST1`-`ST4` (multiple structures and single lanes) moved the base by zero in the
  interpreter, in the helper and in the JIT's plain `LD1`/`ST1`; only `Rm` = 31 selects the immediate. QEMU agrees with the fix.

### Fixed (broker start failures)

- A broker that could not start was reported as "Asgard Binder broker did not start" (a launched app's private broker) or
  "exited with status N; see broker.log" (the realm broker), so a failure on a machine other than the maintainer's, such as
  a Steam Deck in Game Mode, could not be diagnosed from the message. Both paths now say how the broker ended (a signal by
  name, status 127 as the dynamic loader failing before `main`) and print the last 15 lines it wrote in that start. The 5 s
  readiness limit is unchanged: the broker is ready in about 25 ms here, also with an empty environment (observed on this
  machine only). This does not fix a Steam Deck failure; it makes the cause readable.

### Fixed (app updates)

- Updating an app installed by an earlier Bifrost failed with "Installed adapters differ; create a fresh app state":
  the install compared the app root's runtime adapters with this build's, and a Bifrost update rebuilds them, so every
  installed app needed its data wiped to update (Umamusume 1.35.2 to 1.35.3 on 2026-11-07). An update now replaces
  adapters that still match the hashes recorded at the earlier install with this build's, and refuses only files that
  match neither, as a modified app root. App data and settings stay. A package test
  (`test_update_replaces_an_earlier_bifrosts_adapters_and_refuses_modified_ones`) covers both and fails on the old code.

### Changed (tests)

- `jit_mt_publication` names the check that failed (a worker's result, no Tier-2 region published, or which
  published bytes changed); CI had reported only `MT publication: 1 failures`. Its self-loop check also expected every
  loop to return at `head + 16`, but kind 3 (FADD/CBNZ) is a word longer, so a run that finished before the ticker
  interrupted it failed: it did once in 40 runs on two starved cores, and not in 140 after the fix. The CI failure
  of 2026-11-07 (run 42347801011, first layout) did not reproduce in 140 starved runs on gcc 15 and gcc 13, so its cause is
  unknown until the next failure prints its message.

- The scheduled full-suite run passes its rootfs stage again: on 2026-11-07, with `test_start_page` no longer writing
  the runner's real config (8def9a9d), 373 of 376 passed (208 of 370 on 2026-11-02). Of the three left,
  `jit_mt_publication` and `jit_profiler` built the headless library inside their timeouts on a job that had built the
  SDL/GL one: the host harnesses that link `libbifrost.a` now build the configuration under test
  (`Scripts/Testing/host_library.sh`, from `BIFROST_EMU`). The third, `vulkan`, fails only on the runner's llvmpipe
  device and its failing check was cut off: a failing test now shows the later lines that name a failure or an error and
  its last lines, not only its first 20.
- With that output the `vulkan` failure showed every `vkMapMemory2`/`vkUnmapMemory2` check failing: the runner's loader is
  Vulkan 1.3 and does not resolve these 1.4 commands, yet the guest's `vkGetInstanceProcAddr` returned their trampolines,
  which only fail when called. A command the host loader could not resolve is now NULL to the guest, as the loader
  answers, so an app (and the test, which then skips that section) takes its other path.

- The Vulkan texture and audio test no longer ships third-party character art or an unlicensed sound clip: the
  Matikanetannhauser image and the "Mambo" sound effect (`Assets/Mambo`, baked into `mambo_tex.h` and
  `mambo_audio.h`) are removed. `test_mambo_vulkan` is now `test_vulkan_texture` (`run_tests.sh` entry
  `vulkan_texture`): it draws a CC0 cat photo covering the whole window, cropped like `object-fit: cover` from the
  swapchain's size, and plays a CC0 cat meow once through the ALSA arm. Both sources (Wikimedia Commons, CC0 1.0) are
  named in `vulkan_texture_cat.h` and `vulkan_texture_meow.h`. The removed files remain in the repository's history.

### Changed (compatibility records)

- Hungry Shark Evolution 14.5.0 and Hungry Shark World 8.2.6 are playable on the maintainer's report of stable gameplay
  (2026-11-06), with no capture; both only ran bounded sessions before. The badge reads 15 playable of 19. Hungry Shark
  World's Play Games sign-in still does not complete.
- Umamusume's 30 FPS is recorded as the game's own frame cap (maintainer's report, 2026-11-07), not an open question:
  its page, the README table and `compatibility.json` say so, and finding the cap's source is no longer remaining work.

### Fixed (smaller changes)

- **A `/proc/self/pagemap` scan rebuilt every mapping on each read.** `ProcMemoryNode` built the whole `/proc/self/maps` list
  (a walk of the per-page file tree) for every `read()`, so a guest that reads pagemap one entry at a time spent a thread on it:
  a live profile of Zenless Zone Zero showed 21 % of the process, one guest thread at 88 % CPU, in `Memory::mappings_snapshot()`.
  The node now asks `Memory::page_kinds` (one lock, a walk of only the pages read, unmapped gaps skipped) through
  `Yggdrasil::set_pagemap_provider`; a 20,000-read fixture went from 1,240 µs to 0.1 µs per read. `test_proc_mem_pagemap` also
  checks a range read across a hole.
- **ASTC LDR textures for Vulkan guests on a host without ASTC.** The RX 7600's driver (RADV) reports no
  `textureCompressionASTC_LDR` but has BC7, so an Android engine such as Zenless Zone Zero's Unity fell back to
  uncompressed textures. When the host has BC7 and no ASTC the thunk now tells the guest ASTC works, keeps each ASTC
  image as a BC7 image, and transcodes the guest's blocks when the upload is submitted (`VulkanAstc.cpp`; decoder,
  encoder and strip transcoder in `Source/System/Graphics/TextureCodec`). BC7 is the same 8 bits per texel as ASTC 4x4
  and 2.2 to 4 times the size of ASTC 6x6 to 8x8; it is about a quarter of RGBA8. The encoder runs at roughly 4.5 to
  5.5 Mpix/s per thread (half the cores by default, `BIFROST_ASTC_THREADS`) at 46 to 52 dB against the decoded source on
  game screenshots; `BIFROST_VK_NO_ASTC=1` turns the feature off. Checked: a host test (hand-built ASTC blocks,
  table properties, fuzz, every BC7 mode through an independent decoder, the transcoder over all 14 footprints);
  a guest test through the thunk on the real GPU (`vulkan_astc`: queries, both device-creation forms, four footprints
  with mips and edge blocks, staging memory mapped and unmapped); and the GPU's own BC7 decode of 2,232 blocks in
  modes 0, 1, 2, 3, 6 and 7 across all 64 partitions, which matches the independent decoder exactly. Not checked: ARM's
  reference ASTC decoder (none was available to run, so multi-partition and dual-plane blocks are checked only for
  self-consistency) or any game. Not covered: reading back, copying or blitting an ASTC image, 3D and HDR ASTC, and the
  GL/GLES path.
- **`vkGetPhysicalDeviceImageFormatProperties2` took the `Properties2` shortcut.** The hand arm for the
  `vkGetPhysicalDevice*Properties2` and `*Features2` queries matched by name and passed two arguments to the host, but
  this command takes three. It now takes only the two-argument commands; the rest go through their own plans.
- **The crash line named no library for an Android app.** `[crash] ... pc=0x7153f5c0` found its module only through the
  emulator's own dynamic linker, and an Android app's libraries are mapped by Bionic's linker inside the guest, so a
  crash in `libil2cpp.so` or `libunity.so` showed bare addresses (an intermittent Zenless Zone Zero crash could not be
  placed). The line now names the file and offset of both `pc` and `x30` from the guest's own mappings.
- **The ASTC transcoder took about 60% of Zenless Zone Zero's CPU during story scenes.** A passive profile of a play
  session (cel-shaded scenes keep streaming character textures) put BC7 encoding and ASTC decoding at roughly 60 to 70%
  of the game's samples. The transcoder's helper threads now run at nice 19 (they take only idle cycles; the calling
  thread keeps its priority), and finished transcodes are cached under a hash of the ASTC blocks (`Bc7Cache`, 256 MiB,
  `BIFROST_ASTC_CACHE_MB`), so a texture uploaded again is copied, not encoded. `BIFROST_ASTC_STATS=1` logs the
  hit rate. Cache effect in a real session is not yet measured; the in-memory cache does not survive a restart.
- **Every swapchain frame of an Android Vulkan app was copied through staging in both directions.**
  `vkAcquireImageANDROID` uploaded the whole gralloc frame (a CPU `memcpy` into staging, then a GPU copy into the image)
  and `vkQueueSignalReleaseImageANDROID` read it back (a GPU copy, a wait for the GPU, a CPU `memcpy`). The host image
  already holds exactly what the last release wrote and the compositor only reads the buffer, so the acquire upload is
  now skipped after an image's first release; an empty submission signals the loader's semaphore and fence. At 3440x1384
  that is 18 MiB of copying and one GPU round trip less per frame. Built and checked to compile only: the path runs
  only inside an Android app, so it needs a ZZZ relaunch (`APP_SURFACE_FRAMES present_ms`) to confirm. The release
  read-back, its wait and the copy into the window remain.
- **Subway Surfers recorded on a Steam Deck (2026-11-08, Desktop mode).** The maintainer ran it on SteamOS at 20 to 40 FPS (mostly 30
  to 40), stable, with stutters, a hot CPU and close to 30 W of system power: the first run on a CPU other than the development
  desktop's. Found at the same time, none fixed: Game Mode shows a black screen, and the library cannot be added as a plain non-Steam game
  because Steam's environment variables have to be unset first. After quitting from the game's own dialog the window did not come
  back on Return to app; the maintainer's conclusion is that this was the Deck's CPU being slow to open and close windows, not a bug
  (not traced here). Details are in the compatibility record, the support matrix and the
  roadmap.
- **A damaged dynamic linker file no longer crashes the emulator.** A program whose `PT_INTERP` names a truncated or malformed
  interpreter (a bad segment range, a program-header table past the end of the file, or a non-AArch64 file) now stops with an
  `interpreter:` error. It used to fault inside the emulator or copy bytes from outside the file into the guest.

## [2.0.0-beta.1] — app keystore, Vulkan for Android apps, WebView fences and a faster JIT (2026-11-03)

**2.0.0-beta.1** collects the changes made after 2.0.0-alpha.3 (2026-11-01): an Android Keystore so apps such as PolyTrack
can save, real GPU fences for WebView, cheaper guest memory barriers, and a series of Tier-1 JIT changes (shared cold paths,
tighter exits and flags, native scalar and vector FP by element and LD1R, loop bodies kept in one block, lighter Q-register
accesses). It also gives Android apps a Vulkan device through a guest HAL over the host thunk, with placed memory maps and
deep-marshalled Vulkan structs, gamepads for Android apps, records Zenless Zone Zero and Doki Doki Literature Club as
playable, and fixes the CI-only test failures. It is the first beta label, not a completed beta scope: the [v2.0 goals](roadmap.md) and the beta.1 items still open
there (guided provisioning, update/reinstall) remain in progress.

- The version is 2.0.0-beta.1 in `Version.hpp`, the Makefile, README, the sample config, the Debian package and manual pages,
  the generated rootfs `os-release`, the C API comment and the stats-overlay test. Measurements recorded on 2.0.0-alpha.3 (app
  pages, CoreMark tables, screenshots) keep that label.

### Added (gamepads)

- Android apps see host gamepads as Android 15 does an Xbox 360 pad. The SDL3 window opens SDL's gamepads with
  hotplug and reports them through a new optional plugin callback, `poll_gamepad` (`BIFROST_WINDOW_GAMEPAD`
  events): `KEYCODE_BUTTON_*` keys, sticks X/Y and Z/RZ, triggers and the d-pad as hat axes, released and centered
  when the window loses focus. Each pad gets an Android device id and controller number; buttons arrive as
  `KEYBOARD|GAMEPAD` keys and axes as `SOURCE_JOYSTICK` motion (batched, with `AMotionEvent_getAxisValue`).
  The managed launcher lists each pad in InputManager with an `InputDevice` (sources, `Generic.kcm`, motion ranges),
  notifies InputManager's listener on connection and removal, falls back through `Generic.kcm` for unhandled buttons
  (B is Back), repeats held buttons and turns unhandled stick and hat motion into d-pad keys like
  `ViewRootImpl.SyntheticJoystickHandler`. `generate-key-layout.py` now also generates `Generic.kcm`'s table.
  Using a pad hides the pointer until the mouse moves, as Steam does. The maintainer plays Subway Surfers with the 2026
  Steam Controller (2026-11-06). Rumble, back paddles and remapping are not implemented.

### Fixed (system calls)

- `ioctl(fd, FIOCLEX/FIONCLEX, NULL)` returned EFAULT: the terminal helper rejected every NULL argument before
  checking whether it handled the request at all. CPython calls it after each `fopen` and fails the open on any error
  but ENOTTY/EACCES, so Ren'Py (Doki Doki Literature Club) quit with "can't open file 'main.py': [Errno 14] Bad
  address". The two requests now set and clear the guest descriptor's close-on-exec flag for every fd type, and an
  unhandled argument-free request is ENOTTY. `test_fcntl_owner` covers it and passes natively on the host kernel.

### Fixed (Vulkan marshalling)

- 38 hand-written Vulkan rows were plain `VULKAN` although their structs carry guest pointers, so the host driver got
  the guest's `pNext` chain (or allocator callbacks) unconverted. Zenless Zone Zero crashed in `libvulkan_radeon`
  walking a `VkImageViewCreateInfo` chain. Create infos (image view, buffer, buffer view, sampler, fence, semaphore,
  event, query and command pools, pipeline cache, swapchain, headless surface) and info/query structs
  (`vkSignalSemaphore`, `vkAcquireNextImage2KHR`, surface and device-group capabilities) now have generated deep
  plans, and allocator-only destroys null the allocator. `vkxmlcheck.py` (in `make generated-check`) fails any such
  row that names no hand arm, so the class cannot return unnoticed. Two device-group rows the HAL work had put inside
  the generated Vulkan block now sit after it, where `vkcoverage.py` leaves them alone.
- Debug labels and object names (`vkCmdBeginDebugUtilsLabelEXT`, `vkSetDebugUtilsObjectNameEXT`), the KHR
  device-address alias and the acceleration-structure create/destroy rows were `-` rows with the same untranslated
  pointers; they have plans now, and the `vkxmlcheck.py` rule covers `-` rows too.
- Struct descriptors staged a pointer member's elements at 8 bytes whenever the element type was an enum, a flags type
  or `void`: `VkSpecializationInfo.pData`, `VkPipelineCacheCreateInfo.pInitialData` and push-constant values read 8x
  their byte count, and stage-mask and format arrays (`VkSubmitInfo.pWaitDstStageMask`,
  `VkPipelineRenderingCreateInfo.pColorAttachmentFormats`) twice theirs. An over-read that crossed an unmapped page
  zero-filled the whole staged buffer. `vkxml.py` sizes them now (a counted `void*` is a byte buffer); 67 fields changed.
- `vkAllocateMemory` dropped its whole `pNext` chain, including dedicated allocations and the device-address flag. It
  stages the chain now and keeps dedicated, allocate-flags, priority and capture-address structs; import/export structs
  stay out (they carry guest fd numbers or guest pointers).
- The Android HAL's `vkCreatePipelineCache` no longer discards the app's cache blob (the host stages it now), and its
  swapchain staging buffer prefers cached host memory: the CPU reads it back every frame, and the first coherent type
  can be device-local VRAM.
- A host fault inside a DisplayThunk or AudioThunk call now names the call (`thunk=` in the report), as GraphicThunk
  calls already did.
- A device-level core entry point newer than the apiVersion the guest created its instance with (1.0 or 1.1) is
  rejected with `VK_ERROR_FEATURE_NOT_PRESENT`. The loader builds a device dispatch table only for the instance's
  version, so such a call jumped through a null slot and killed the host at pc 0 (`vkGetBufferMemoryRequirements2` on
  1.0, `vkMapMemory2` on 1.1). The thunk records the version at `vkCreateInstance`; `test_vulkan` checks a 1.1 entry
  point on a 1.0 instance.

### Changed

- Vulkan memory maps are placed in the guest window (`VK_EXT_map_memory_placed`) when the host driver supports it, so
  the guest reads and writes the driver's memory directly. Before, every `vkWaitForFences`/`vkQueueWaitIdle`/
  `vkDeviceWaitIdle` copied every mapped allocation back into its guest bounce and every submit compared them all,
  serialized on one lock: about 70% of Zenless Zone Zero's host CPU across eight fence-waiting threads (perf call
  graphs). On an RX 9060 XT (RADV, Mesa 26.2) the same scene went from about 0.8 to about 18 fps (observed in the
  window, not a benchmark). Drivers without the extension keep the bounce; `BIFROST_VK_NO_PLACED=1` forces it.
  `test_vulkan` checks a ranged map lands at base + offset in both modes.

### Fixed

- **A fork child that exited without `exec` could leave its parent waiting forever.** `exit` (93) only ended the
  calling guest thread, so a host-fork child whose forking thread was its only task fell through to normal C++
  teardown. `Audio::close()` then waited in SDL's PipeWire backend (`pw_thread_loop_stop`) for a loop thread that
  fork does not copy, so the child never terminated and the parent's `wait4` never returned. Zenless Zone Zero froze
  this way: its main thread was inside WebView's `System.loadLibrary`, waiting on such a child after the SDK's fork.
  A child with no other guest or SDL thread now takes the same `_exit` path as `exit_group`
  (`has_only_calling_thread`); `test_fork_stuck_report` covers a child that exits instead of execing.
- FrostJIT honours Android's data top-byte-ignore: tagged (Scudo heap) addresses are untagged before the memory guards
  instead of failing the window bound and being interpreted one instruction at a time. Zenless Zone Zero's game process
  interpreted 39.7M guest instructions in a 150 s startup run before and 10.1M after; its frame rate did not change
  (about 0.8 fps, not limited by the JIT). `android_loader_host` checks tagged loads, stores, pairs, Q stores, LSE and
  LL/SC against the interpreter, and its stale `clone_for_fork` check now uses a host fork.

### Added (Android Vulkan HAL)

- Android apps see a Vulkan device. `Guest/Android/Adapters/vulkan_hal.c` is a guest HAL module
  (`/vendor/lib64/hw/vulkan.bifrost.so`, selected by `ro.hardware.vulkan=bifrost`) that forwards every command to the host
  Vulkan thunk. The AOSP loader keeps its dispatch table in the first word of each dispatchable object, so every
  `VkInstance`, `VkPhysicalDevice`, `VkDevice`, `VkQueue` and `VkCommandBuffer` it returns is a two-word guest object
  (dispatch slot, host handle). `vulkan_native_buffer.c` implements `VK_ANDROID_native_buffer` by copying: the software
  gralloc allocator is a sealed memfd the host driver cannot import, so each presented frame costs a full-frame copy and
  there is no zero-copy path. `vkCreateInstance` drops instance extensions the host does not advertise, and device
  groups that list their members explicitly are rejected. Unity now reports the host GPU (Zenless Zone Zero logs
  `AMD Radeon RX 9060 XT (RADV GFX1200)`, Vulkan 1.3.0). The module and its limits are described in
  [ANDROID_RUNTIME.md](../Development/Android/ANDROID_RUNTIME.md); the roadmap's "no Android Vulkan HAL" gap is replaced by the
  zero-copy item.

### Fixed (GPU surfaces)

- A GPU producer's surface no longer takes the app down. The `ImageReader` behind a `SurfaceView` was always created
  as YUV, so Unity's RGBA_8888 gralloc buffers made `acquireLatestImage` throw on the frame thread and killed the
  process. The queue now follows the holder's requested format; a mismatch is logged once (`APP_SURFACE_UNREADABLE`) and
  that surface stops consuming. The RGBA plane goes to the host (op 26), which swizzles the visible region and presents
  it: packing the `int[]` in the guest cost about 150 ms for 1600x900 per frame, and the host path measures 1.5 to
  3.2 ms. The `GET_DISPLAY_STATS` display-service call is answered, because Unity asks libgui for the refresh cycle
  while it sets up its surface.

### Fixed (audio)

- An AAudio stream opened without a format (`AAUDIO_FORMAT_UNSPECIFIED`) is FLOAT, which matches producers that leave
  it unset and write float samples (Wwise in Zenless Zone Zero); a requested I16 stream stays I16. The guest callback
  buffer is sized for 32-bit samples even on an I16 stream, so a producer that writes wider samples cannot run off its
  mapping: that overflow was a SIGSEGV in `memcpy` one page past the bounce (2026-11-06).

### Changed (window stats)

- The GPU line names the host device for a Vulkan-only guest. Such a guest has no GL context and so no renderer
  string; it falls back to the host Vulkan loader's device name, from one instance created on first use (empty when
  the host has no loader).

### Changed (fault reports)

- A fault at pc 0 (a call through a null function pointer) also prints the first sixteen slots of the table the call
  went through (`ldr x9,[x19]; blr x9`), each named, so the missing entry is identified rather than guessed.

### Fixed (guest memory)

- **A 16 GiB reservation failed with ENOMEM while most of a 512 GiB realm window was empty, and Zenless Zone Zero's
  WebView aborted.** Unhinted mappings above 4 GiB came from one cursor that only moves up, and a hinted or fixed mapping
  above it moves it past that mapping. The space it skipped was in neither the free ranges nor reach of the cursor. By
  the time the WebView loaded, a replay of the mmap trace showed about 35 GiB live and the cursor about 7 GiB below the
  window's top, with a 366 GiB hole beneath it. Chromium's PartitionAlloc on Android arm64 uses a 30-bit address hint
  mask (`AslrMask(30)`, checked against its source), so its 8 GiB-aligned hints repeat and collide; it falls back to a
  16 GiB reservation, got ENOMEM, and aborted with a `brk` (SIGTRAP at `libwebviewchromium.so+0x3f3fc68`, the same pc in
  all ten tombstones that had a backtrace; every stock run died within about a minute). `Memory::mmap_alloc` now takes
  the first hole in the mapping index (`find_gap_locked`) when the cursor cannot fit a request; the hole is zeroed like
  any reused range. `memory_high_gap` places a mapping near the top of a 512 GiB `Memory`, then asks for 16 GiB, 2 GiB
  and a freed hole again; it fails without the change and passes with it. One Zenless Zone Zero session ran 44 minutes
  afterwards with no failed reservation and no WebView crash. That is one session, not a pass rate, and which hinted
  mapping first moved the cursor was not identified.

### Fixed (tests and CI)

- CI's strict regressions failed six tests that had passed only on a provisioned machine. `jit_guard_stubs.c` used
  `UFFD_USER_MODE_ONLY` (Linux 5.11 uapi), which CI's pinned Bootlin musl toolchain (4.19 headers) lacks, so
  `make setup-tests` silently skipped the fixture; it now defines the flag when the headers do not. `jit_profiler`
  built the SDL/GL library inside its 60 s timeout on a runner that had built only the headless one; it and
  `memory_high_gap`, neither of which uses SDL or GL, link the headless library like the other host harnesses.
  `exec_jit` and `rootfs_profile` exit 77 when their fetched busybox fixture or cross toolchains are absent.
  `sdl_surface_format` and `window_stats` exit 77 in a build without host SDL2, whose stub `SDL_Init` reports
  success: `SDL_GetVersion` leaves the version zeroed there. `test_window_stats.sh` also ran `./bifrost-emu` instead
  of the emulator `run_tests.sh` names in `BIFROST_EMU`.
- `Tools/CodeGen/vkcoverage.py` is executable in git again, which CI's mode check requires.

### Changed (compatibility records)

- `compatibility.json`, the README table and badge (13 playable of 19) and the support page now record Zenless Zone Zero
  3.3.0 and Doki Doki Literature Club 1.3.11.1 as playable on the maintainer's report (2026-11-06); both were untested
  before. Each carries its known defects: Zenless Zone Zero's very low-resolution textures, heavy lag and a progress bar
  that freezes while the window is maximized, and Doki Doki Literature Club's corrupted audio and graphics that break when
  the window is resized. The causes are not established.

### Apps get their own network security config (2026-11-05)

The launcher never installed an app's network security config, which Android does before loading app code. The process default
stayed the `android` package's, so Zenless Zone Zero, which allows cleartext and has a `domain-config`, exited at startup with
"Found multiple conflicting per-domain rules". It now starts and reaches Unity, then crashes with a null dereference in `libunity`
during graphics startup; that is not fixed. Other apps now have their own config and its TLS rules applied.

### Returns take less code, and a flaky test was wrong (2026-11-05)

The inline lookup behind every `RET` and `BR` was 10% of the hot code that missed the instruction cache in Arknights. It shrinks
from 105 to 73 bytes in MT, still one per site, which makes a large-footprint test program 1.7% faster and `bench_dispatch` about 2%.
No game has been timed with it. `jit_mt_publication` failed about 6% of runs because it treated the JIT's own preemption ticker as an
error, and it now also proves that an invalidation revokes a leased table entry.

### Tier-2's A/B trial tells the truth, and CoreMark keeps regions (2026-11-04)

The trial was the reason Tier-2 kept nothing, more than the code it was judging. Each probe saved flags with `popfq`, which
costs more than the loops being timed: a three-block loop that runs 1.58 times faster as a region measured 1.2 times slower,
and was thrown away. Loop windows also had to reach 256 iterations in a row, so CoreMark's loops, which leave after a few
dozen, failed all 128 attempts and never got a verdict.

Probes now leave the flags alone, and each arm pools time and guest instructions until a pair compares time per instruction.
This replaces the exact work and fingerprint match, which variable trip counts could never pass. That loop now measures 0.70
(its real ratio is 0.63), and CoreMark keeps regions for the first time. Regions kept in use exposed two costs: side exits
went through C++ and the dispatcher (the bookkeeping now stays in generated code), and retiring a region left its
predecessors unlinked for good (69 times the dispatches). Retired blocks are now rebuilt and relinked at a dispatch boundary.

That also fixes a stale-chain bug from the settling change above: a relinked predecessor was missing from `back_refs_`, so a
later retirement could not unpatch it and it kept jumping into retired code.

With `BIFROST_TIER2=1`, CoreMark moves from about 5% slower than Tier-1 to level with it (24,610 against 24,150 iterations/s
over five alternating runs, within noise; measured on a Ryzen 5 9600X overclocked to 5.68 GHz, not the Ryzen 7 5800X3D of the
October 27 table, so these figures do not compare with that table's), and the three-block loop runs about 1.5 times faster. Tier-2 stays opt-in: no
title is faster with it yet. `BIFROST_TIER2_GRAPH` reports the natural loop around each hot head.

Hot heads now have to show a rate, not just 1,000 lifetime entries. In Arknights that takes Tier-2 code from 33.5 MB (the
whole budget) to 3.7 MB and compile time from 812 ms to 106 ms, with no measurable change in the game's pipeline use over
one run each. Arknights spends about a third of its issue slots waiting on the frontend, against 10% for CoreMark.

### Tier-2 no longer taxes code it has finished with (2026-11-04)

Hot counters and branch counters stayed in Tier-1 blocks for life, costing CoreMark 18% with `BIFROST_TIER2=1`. A decided block is now
retranslated clean, which brings that to about 4%. Tier-2 stays opt-in and still does not beat Tier-1.

### A realm costs 750 MB less RAM, and cleans up after itself (2026-11-04)

Each realm kept a 750 MB service root in `/tmp`, which is RAM on many systems, and never removed it. It now lives in
`~/.cache/bifrost/media-roots/`, goes when the realm stops, and is swept after a crash.

### Ten more test scripts run in the suite, and what they found (2026-11-04)

20 of 32 test scripts were in no suite. Ten now run in `run_tests.sh`. `jit_mt_publication` had failed unseen since the loop-body
change; a Tier-2 trial could overwrite a frame return with NOPs, a crash reachable in MT mode, reproduced with `BIFROST_NO_CHAIN`
(27% of runs, now 0 of 100); and the fallback profile could read its path after exit had destroyed it.

### An app with no ARM64 code says so (2026-11-04)

An APK with only 32-bit ARM or x86 native code used to install and then fail inside the app ("Your hardware does not support this
application"). Install and launch now refuse it, name its architecture and exit with status 3.

### New threads get clean TLS and a full-size SDL stack (2026-11-04)

vkQuake 1.33.1, cross-built for SDL2 with mimalloc's debug checks on, aborted while loading textures and then corrupted memory. Two
emulator bugs caused it. Under the built-in linker, new threads copied `.tdata` from the main thread's live TLS block, so they
inherited whatever main had stored there (its mimalloc heap); they now start from the mapped PT_TLS image, as glibc does. SDL threads
had a 256 KiB unguarded stack where SDL's default is the pthread one, 8 MiB on a default Linux, and vkQuake's workers `alloca` whole
textures, overrunning neighbouring memory; they now get 8 MiB with guard pages. `test_dyn_tls_template` and a 4 MiB stack check in
`test_dyn_sdl_thread_malloc` cover these. Five 15 s runs after the fix did not crash (four of six before), and the user reached a map on
LibreQuake data with no texture corruption seen. Original Quake data was not retested. A guest abort can still leave the process
hanging at exit, and vkQuake under `--guest-ld` crashed in `Task_Worker` before the stack fix (not retested with it).

### RenderScript runs, and audio effect classes load (2026-11-04)

`android.renderscript` intrinsics such as blur now run on the CPU driver. `android.media.audiofx` no longer fails to load: it reports
no effects, as a device without an engine does, so `Equalizer` is refused rather than applied. `ScriptC` kernels remain unsupported.

### Apps use your time zone, and the library your clock (2026-11-04)

Android apps ran in GMT. The host's zone now reaches them through `persist.sys.timezone`, on any distribution: `TZ`, the
`/etc/localtime` link, `/etc/timezone`, `/etc/sysconfig/clock`, or the zone matching a copied `/etc/localtime`. Native code needed a
second fix: Bionic's cached properties read empty because the property area's serial was 0. The Asgard library shows 4:26 PM or
16:26, as your desktop or locale does, instead of always 24-hour.

### The library shows the icon a phone shows (2026-11-04)

An adaptive icon now wins over its bitmap fallback, which can be unrelated art: FNAF Mobile Port's library card showed the Catrobat
template's panda instead of Freddy. A foreground `<inset>` is honoured, and installed apps are rescanned without a reinstall.

### Five more Android calls (2026-11-04)

`getTasks` (`ActivityManager.getRunningTasks`, which ended FNAF Mobile Port and reached Battle Cats), `moveActivityTaskToBack`,
`getProcessMemoryInfo`, `getProcessesInErrorState` and `getDevicesForAttributesUnprotected`, ranked from the
`SERVICE_CALL_UNSUPPORTED` lines of every saved session.

### MediaPlayer, MediaMetadataRetriever and SoundPool work (2026-11-04)

The broker runs the image's real `mediaserver`, so `media.player` exists, and `libsoundpool.so` is provisioned. Any libGDX game
needed the second: `android.media.SoundPool` could not load at all. FNAF Mobile Port now runs with picture and sound.

### Vector reciprocal and pairwise FP leave the interpreter (2026-11-04)

`FADDP`, `FRECPE`/`FRSQRTE`, `FRECPS`/`FRSQRTS` and the vector `FCVTN/P/M/A` forms are native SIMD helpers instead of an
interpreter step from translated code. In Arknights these were about 58% of interpreted instructions. The gain has not been measured.

### Tier-2 stops scanning every block (2026-11-04)

Retiring a region walked every block and every branch profile. With Arknights' thousands of rejected trials that was 43% of its
user-mode CPU; retirement now finds its victims through the code index. Single-thread hot counters moved out of the code buffer,
where each entry was a self-modifying-code store, and branch counters are no longer `lock`ed in MT. Tier-2 stays opt-in: it is
still about 30% slower than Tier-1 in Arknights, and keeps about 1% of the regions it tries.

### `asgard` explains itself and takes short names (2026-11-04)

- **`asgard --help` listed 19 command names and nothing else, `asgard run -h` showed that same list instead of the options of `run`, and a
  mistyped app name ended in `[Errno 2] No such file or directory: '.../package.json'`.** `asgard` and `asgard --help` now print one line
  per command and examples; `asgard COMMAND -h` shows that command's options (usage lines say `asgard`, not `android_package.py`); a
  mistyped command suggests the closest one. Commands that take an app accept part of its package name or title (`asgard run subway`,
  `asgard config 2048`), say which app they chose, and name the candidates when more than one fits. `uninstall` and `clear-data` still
  need the full package name and answer a partial one with a suggestion, so a guess cannot delete the wrong app. A name that is not
  installed points to `asgard list`; a missing `.apk` says `No such file`. Error lines start with `Asgard:` rather than `Android package:`.
- **The library's Developer panel no longer has "Run in the interpreter".** It only added `--no-jit` to a launch; `asgard run --no-jit`
  does the same from a terminal.
- Tested for the name matching, the refusal to guess for deletion, the command table against `android_package.py`, and forwarded
  `-h`. Not checked: the launcher window itself after removing the checkbox (no display session driven here).

### Menu entries with icons for installed apps (2026-11-04)

- **Installed apps had no presence on the desktop: not in the application menu, and a game window had no application id for the
  taskbar to match.** `android_desktop.py` writes `asgard-PACKAGE.desktop` with the app's icon after an install, removes it after an
  uninstall, and `asgard desktop [--remove]` does it on request (details in [APK tooling](../Development/Android/ANDROID_APK_REFERENCE.md#menu-entries-2026-11-04)).
  Game processes now get `SDL_APP_ID=asgard-PACKAGE`; on KDE Plasma (Wayland) a 2048 window reported that desktop file name. Entries
  pass `desktop-file-validate`, `Exec` quoting is round-tripped through a specification-style parser in a test, and entries are
  made only for the default state root. Launching an entry for real found two faults in the first version, now fixed: its `Exec` did not
  name the state root (the launcher then looked in the wrong place), and without `Categories` KDE filed it under "Lost & Found" (now Games).
- **The Battle Cats had no icon in the library either:** its record named `icon-foreground.png`, which was never in the app's
  directory. `refresh-icons` (which the library runs once) now also restores adaptive icons whose layer files are missing; the
  Battle Cats icon is back (the cat with the "13 Years" banner).
- Not checked: GNOME, X11, native-activity apps, or the entries on a desktop other than the one here.

### The profiler splits the body by operation (2026-11-04)

- **The profile said where in a block time goes, not what the body's time is made of.** With `BIFROST_PROF`, each translated IR operation's
  code range is kept, and the report adds a line with the body's samples by guest state moves, memory (with guards), integer ALU, flags,
  branches, helper calls and FP/SIMD, plus the share inside operations whose code contains spills or reloads (an upper bound on spill cost).
  `jit_profiler` checks it through a real translation: the body's samples are fully accounted for, the `mov`/`add` are ALU and the result a
  guest-state move. Nothing about codegen changed; the strict suites were rerun. Not run on a game yet.

### Menu entries for only the apps you choose (2026-11-04)

- **Menu entries are chosen per app, and off until chosen.** The per-app setting `menu_entry` (on or off; `asgard config`, and "Application
  menu" in the library's app settings) decides, and an app without it follows a state-wide default, `asgard desktop --default on|off`
  (off at first). The first version defaulted to on, so the library showed the box checked for every app while no entry existed;
  that was wrong and is fixed. Changes apply at once and remove or write just that app's
  entry; hand-written entries and ones for another state root are still never touched. Tested for the setting, the default, the
  dialog's checkbox and `asgard config`. Not checked in a live desktop session beyond the entries themselves.

### A silent exit gets a reason when Google Play's licence check failed (2026-11-04)

- **Flying Gorilla installed, opened a window and then returned to the prompt with no message.** Its pairip app protection asks the Play
  Store's licensing service to confirm the install, fails (Bifrost has no Play Store), retries three times and calls `System.exit(0)`, so
  there was no failure status to report. The library card and drawer now say "Play licence check failed" (the first wording, "Closed itself: Google Play licence check", was clipped at both ends of the card: 208 px of room for 220 px of text), and the terminal
  prints the same with the log path. Checked on the real session log and on a live run of the XAPK; ordinary exits stay quiet. The
  check is not answered: Bifrost does not fake a licence response, so the game still cannot run.

### A profiler that works on every thread and says where in a block (2026-11-04)

- **`BIFROST_PROF` resolved only the calling thread's samples, and charged shared stubs to whichever block came first.** Its
  per-thread rings and the block lookup are replaced by `Runtime/SampleProfile.cpp`: a ring per thread that survives the thread, and
  a registry of where each translated block's entry, body, exit and cold code are. The report now gives the JIT samples split into
  those parts and the shared stubs, per thread and for the hottest guest blocks, and counts lost samples instead of hiding them
  (details in [JIT.md](../Development/PROFILING.md#where-host-time-goes-bifrost_prof)). On `bench_dispatch` 56.5% of the samples fell in block
  exits and 43.5% in bodies (85 samples, one run): a first reading, not a measurement of a game.
- **`BIFROST_REGALLOC_PROFILE` is capped** at `BIFROST_REGALLOC_PROFILE_MB` (default 256 MiB). An Android game had written 3.3 GB to
  it in 15 seconds, enough to fill a tmpfs `/tmp` before it reached steady state.
- `jit_profiler` gains a deterministic check of the report. Not checked: a full game session; the persistent cache (its blocks are
  not registered, so their samples count as shared stubs); a JIT code-cache replacement during a long run.

### Apps linked against OpenGL ES 1.x load (2026-11-04)

- **DevilutionX's APK installed and then exited with status 1:** its native library imports OpenGL ES 1.x names (SDL2's GLES1
  renderer), `dlopen` failed on `glBlendEquationOES`, and the Java side ended on a null `SurfaceView`. The `libGLESv1_CM` adapter now
  exports the missing names: `GL_OES_framebuffer_object` and the OES blend extensions forward to the ES 2 functions of the same
  arguments, and `GL_OES_draw_texture` and the 85 fixed-function commands of ES 1.x are stubs that report themselves on the first
  call, since Bifrost has no ES 1 context. Rebuilt, DevilutionX loads and reaches its "Game Data" prompt for `DIABDAT.MPQ`.
  `test_gles1_adapter_provides_every_name_an_es1_app_imports` checks every command of the registry's `gles1` feature and the five
  OES extensions against the exports, and fails on the old adapter.
  The managed geometry fixture also runs the OES calls against a live context (framebuffer drawing, renderbuffer size, blend
  state) and fails on the old adapter with a fatal exception.
- **Not checked:** the game itself. It was not started past that prompt (no `DIABDAT.MPQ`), so no game has called an ES 1
  function. NativeActivity apps still get no `libGLESv1_CM.so`. Real fixed-function rendering would need an ES 1 context on the
  host.

### Asgard no longer leaves its command running (2026-11-04)

- **`asgard` ran `android_package.py` as a child and waited, so signalling or killing only the `asgard` process orphaned the real
  command** (a library window closing, `kill`, a test's `terminate()`): a library launcher kept running with its socket under `/tmp`,
  and each test run left more of them, some for hours. `asgard` now replaces itself with the command (`exec`), so signals and exit
  codes reach it directly. Exit codes and output were compared with the old behavior for `list`, `status`, `stop` and a bad
  `--debug`; `test_asgard_launcher_command_is_one_process` fails on the old code. Not checked: the library's own app start and
  stop in a live desktop session.

### Larger Play asset packs install (2026-11-03)

- **Play asset packs whose expanded APK contents exceed 2 GiB now install.** The input package keeps its 2 GiB limit;
  expanded contents are bounded separately at 4 GiB.

### Vector by-element FMA, LD1R, longer loop blocks and cheaper Q loads/stores (2026-11-03)

- **Four JIT changes found by comparing engine-shaped test kernels with a native AVX2 build.** Vector `fmla`/`fmls` by element
  and single-register `ld1r` no longer call out of translated code; loop bodies of 33 to 64 instructions stay one block instead of
  splitting every iteration; and Q-register loads and stores use the same light bounds check as scalar ones. Skinning went from
  2.72 to 0.71 ms per frame and particles from 0.40 to 0.26; the nine kernels average 4.2 times native, from 5.8 at the start of
  the day ([details](../../External/frostjit/Docs/archive/JIT-history.md#vector-fmla-by-element-ld1r-loop-bodies-and-q-accesses-2026-11-03)).
- New `jit_ld1r` test; `jit_simd_fp_indexed` and `jit_guard_stubs` cover the new paths, including 16-byte accesses crossing into
  a missing page. Not checked against QEMU, and no game or CoreMark measurement yet.

### Scalar FP multiplies by element run natively (2026-11-03)

- **`fmul`, `fmulx`, `fmla` and `fmls` on a scalar and a vector element no longer run in the interpreter.** clang emits them for
  matrix-times-vector code, and Unity's engine library holds about 2,000 to 3,000 of them. A test kernel doing 4-bone skinning
  got 3 times faster (8.25 to 2.72 ms per frame); the vector forms that then dominated it are in the entry above
  ([details](../../External/frostjit/Docs/archive/JIT-history.md#scalar-fp-by-element-2026-11-03)).
- `jit_fp_pw_elem` now sweeps every form and element over special values, register aliasing and both register caches. It was
  checked against C references and the interpreter, not QEMU.

### Tighter JIT code around exits, flags and CSET (2026-11-03)

- **Fixes from a review of the hottest translated blocks of a mixed test workload.** Returns and indirect branches no longer store
  their target to a dead stack slot. A conditional branch that finds its flags only in memory tests HI/LS/GE/LT/GT/LE there, as it
  already did for one-flag conditions, instead of rebuilding them in 14 instructions. `cset` is `setcc` + `movzx`, from five
  instructions. Flag commits skip a needless RAX save, small negative constants take 7 bytes instead of 10, and fault exits drop
  dead stores ([details](../../External/frostjit/Docs/archive/JIT-history.md#exit-spills-cset-and-two-flag-branches-2026-11-03)).
- On that workload code is 6.6% smaller and a run about 3% faster, on one desktop. CoreMark and games were not measured.
  `jit_csel` and `jit_imm_flags_zext` gain exact checks for the new forms.

### Indirect-branch tables that grow, shared exits and a minimum CPU (2026-11-03)

- **A 4,096-entry indirect-branch table missed constantly in Unity.** Every miss cost a trip through `run_block`, 11.9% of cycles in a
  Subway Surfers profile. Each thread's table now starts at 1,024 entries and quadruples up to 65,536 as targets replace each other. In
  its lobby dispatches fell 47% (64.6M to 34.1M per minute), `run_block` to 2.5% of cycles and cycles about 4.7% (one run against two
  baselines, which repeated within 1.3%). Dispatch tables took up to about 56 MB more ([details](../../External/frostjit/Docs/archive/JIT-history.md#growing-indirect-branch-tables-and-shared-block-exits-2026-11-03)).
- **Generated code is about 5% smaller.** Frame exits are a shared stub and the indirect-branch probe uses short jumps: 64.5 to 61.0 bytes per
  guest instruction in that lobby, with no measurable change in its CPU time. Pinned benchmarks moved under 1%, except `bench_dispatch`,
  2.6% slower. A shared probe reached 57.8 bytes but made `bench_dispatch` 44% slower, so it was dropped.
- **The JIT needs SSE4.1 and FMA3** and now refuses to start without them; `--no-jit` still runs on any x86-64 CPU. The refusal has not been
  exercised on such a CPU. Fallback code for older CPUs remains in the tree.
- **New per-app settings:** `enter_key` (Enter as `KEYCODE_DPAD_CENTER` or `KEYCODE_BUTTON_A` outside text fields, for games that draw their
  own cursor), `jit_disk_cache` and `jit_disk_cache_mb`. The library's Save now applies only what the dialog changed, so it no longer
  erases a value `asgard config` saved while it was open. No game has been confirmed to respond to `enter_key` yet.
- **Window stats no longer change the disk cache's fingerprint.** Turning them on discarded an app's recording. The disk cache's format
  version is now 3. Reuse in an Android app has not been confirmed.
- ART's zero-page scan during `mremap` tests a cache line at a time, and `BIFROST_BINDER_TRACE` names the limits a failed transaction hit.

### Cheaper guest memory barriers (2026-11-03)

- **A full barrier cost an MFENCE, 16 ns on a Ryzen 5 9600X.** In a Subway Surfers profile one `dmb ish` in Unity's job queue
  took about 8% of all translated-code time, and MFENCE about 9% overall. A full DMB (and every DSB) is now
  `lock not` on a per-CPU word, which orders loads and stores the same way for the write-back memory guests use, without
  touching flags: 4.05 ns in a guest store/barrier/load loop. `DMB ISHLD`/`ISHST` and other load- or store-only barriers emit
  nothing, as x86 never reorders those accesses (0.55 ns, from 17). The barrier stays in the IR, so translation still moves
  nothing across it ([details](../../External/frostjit/Docs/JIT.md#guest-memory-barriers)).
- `test_atomic_stress` adds an ISHST/ISHLD message-passing check; its store-buffer checks fail 16 to 29% of rounds when full
  barriers emit nothing. A Subway Surfers profile with the change has not been taken yet, so the in-game gain is unmeasured.

### Android Keystore for apps (2026-11-02)

- **PolyTrack could not save or load anything.** Its Capacitor SQLite plugin encrypts by default and asks `AndroidKeyStore` for an
  AES master key. That provider is installed by Zygote, which does not run here, so the plugin failed to load with
  `AndroidKeyStore not found` and every database call failed. Each managed process now installs the provider and serves keystore2
  (`FrameworkKeystore`) with a software KeyMint for AES and HMAC keys. Its checks and errors follow the AOSP reference KeyMint
  ([details and limits](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#android-keystore-2026-11-02)). PolyTrack now creates its key and encrypted
  preferences, opens its database and reaches its menu, where a track starts; its second start reuses the key. Longer play and
  saved progress were not checked.
- Keys are kept unencrypted per uid in `/data/misc/keystore`. They survive runtime replacement and are removed by `clear-data`. RSA,
  EC and 3DES keys, attestation and keys that need user authentication are not implemented. `ManagedServiceBatch` covers the new
  service.

### WebView gets real GPU fences (2026-11-02)

- **A WebView showing video logged two errors for every failed fence, about 40 failures a second in a Battle Cats ad.** Chromium
  calls `eglDupNativeFenceFDANDROID` without checking the extension string, and the EGL adapter always failed the call. The host's
  `sync_file` now reaches the guest as a guest descriptor (`AndroidNativeFences`). A throwaway WebView page drawing a looping H.264
  video to a canvas and WebGL went from 4,672 failures in 35 s with the old stub to none in 90 s, with about 20 fences open at a time
  and 30 fps either way. The extension stays unadvertised, so HWUI's choice of sync path does not change.
- **Fences work across the descriptor boundary in both directions.** `SYNC_IOC_MERGE` and `SYNC_IOC_FILE_INFO` returned `ENOTTY`; they
  now translate their descriptors and pointers. Importing a fence through `eglCreateSync[KHR]` passed the guest's fd number to the
  driver as if it were a host descriptor; the driver now gets a host duplicate and the guest fd is consumed, as the extension
  requires. `gles_native_fence` covers export, both ioctls, import at both attribute widths and 2,000 exports for leaks.
- This did not make the stuck TikTok ad closable, and was not shown to be related. No ad was shown through the fix; a driver without
  the extension was not tested and would still fail these calls.

### Smaller JIT code from shared cold paths (2026-11-02)

- **A third less generated code on a mixed test workload.** Each Tier-1 guarded memory access carried its own page checks and
  fault exit, which normally never run. One copy per JIT now serves them all
  ([details and limits](../../External/frostjit/Docs/archive/JIT-history.md#shared-cold-stubs-and-smaller-encodings-2026-11-02)). Battle Cats launches measured 103.5 bytes per
  guest instruction before and 70.6 after, in runs of different lengths; frame rates were not measured. Accesses are slower
  while an ART compaction has software checks on (2.5 to 4.3 ns per four accesses in a loop).
- **Smaller encodings and less hot work.** No bare REX prefixes or zero displacements, no RAX save around the flag commit
  on conditional exits, and no stack store for each CSEL result. `jit_guard_stubs` is the new regression test.

## [2.0.0-alpha.3] — installable runtime, fork and memory fixes, smaller JIT code, video through Android's media extractor (2026-11-01)

### No more pops when a game restarts a sound (2026-11-01)

- **Battle Cats' attack sound popped** when attacks came quickly, though one attack alone was clean. The game reuses a few OpenSL
  players with stop and start, and a recording showed jumps on the mixer's 1024-frame chunks, with hit sounds breaking off partway.
  A stream now fades over 3 ms when it leaves or rejoins the mix (`StreamDeclick.hpp`), whether it was paused, cleared or starved,
  and an AAudio callback stream restarted after a stop drops the old audio it had queued. The user reports that the pop is gone in
  the game. The fade is in the shared mixer, so every host audio stream gets it.

### Provisioning Asgard from a clone (2026-11-01)

- **`make bootstrap`** is the one command from a fresh clone to a working install: host packages, the emulator, then Asgard, under
  `~/.local` unless you give a `PREFIX`. **`make deps`** is the host packages alone, with apt, dnf, zypper or pacman
  (`Scripts/Setup/install-deps.sh`). It installs only what is missing, so it needs `sudo` only then. That includes PyQt6 for the
  desktop launcher, which nothing installed before; the `bifrost-emu-asgard` package now recommends it too. `make bootstrap` is not
  yet confirmed end to end, and `make deps` failed, undiagnosed, in Arch and openSUSE containers: see the [support matrix](../Players/SUPPORT.md).
- **`make provision-asgard`** goes from a fresh clone to a working `asgard` command: the runtime, signing tools, adapters,
  launcher, ART and framework, microG, then the install. It can be run again, respects `PREFIX` and `DESTDIR`, and checks that
  it can write to the prefix before downloading anything, so the default `/usr/local` without `sudo` fails at once and not after 1.5 GB.
  `make android-provision` is the same without the install, so `sudo make install-asgard` need not download as root.
- **`install-asgard.py` no longer installs an unusable tree.** An empty `build/microg` used to pass, and the first app launch
  then failed with `PermissionError`. It now checks the two pinned APKs by name and size and downloads what is missing or the
  wrong size during a real install. Missing or empty `bifrost-art.json` and `bifrost-framework.json` are rejected, so an empty
  or unfinished ART or framework tree is refused. `--dry-run` never downloads and writes nothing, not even `__pycache__`.
- **`android_microg.archive()`** replaces a truncated APK instead of failing on it until someone deleted the file.
- **`install-rootfs.sh --full` survives a mirror problem.** The 12 MB package index shared the 90-second limit meant for small
  `.deb` files, curl's error went to `/dev/null`, and the failure aborted the whole build. The index now has its own limit with
  stall detection, curl's error is shown, a corrupt index is an error, and the optional libraries failing leaves a warning and a
  working rootfs.
- **`fetch-realworld-libs.sh` finds packages in the Debian index**, like `fetch-curl-deps.sh`, instead of hardcoded versions
  (`libblkid1_2.38.1-5+deb12u1` was already gone from the mirror, and `libselinux1` was a release behind the rest). Neither script
  now dies at its closing summary when no library arrived.

### A start page (2026-11-01)

- **`bifrost-emu` with no arguments** was the same 53 lines of options as `--help`, including ones only Asgard uses, and said it runs
  static programs. It now shows how to run something and what is installed, using the lookups a launch uses, and names the command
  for what is missing. `--help` lists the options by group and `--help-all` adds the internal ones. All three print to stdout.
- **`--rootfs-default NAME`** saves which rootfs Linux programs use, so choosing the `games` profile needs no flag or hand-edited config.

### The library says what happened, and shows real icons (2026-11-01)

- **"Last run failed" now means something failed:** a card says what went wrong ("Crashed in native code", "Stopped responding",
  "Ended unexpectedly") and a click opens the drawer with what to try. A session's time limit and an app killing its own process
  with no crash in the log are no longer shown as failures. In the maintainer's library that cleared two of four red lines; one
  stays "Last run failed" because its log shows no known cause.
- **Adaptive icons:** an app whose launcher icon has only adaptive layers (Geometry Dash Lite, The Battle Cats, YouTube) showed a
  lettered tile. The library now composes the layers, looking through split APKs too, and existing installs get theirs once
  without a reinstall. Vector layers still get the lettered tile.
- **An app library:** the window says "App library", "8 apps" and "App settings", since not everything in it is a game.
- **Google account dialog:** it is marked experimental and speaks of apps, not games. "Sign in with Google…" lost its first
  letter and the wrapped hint ran into an empty account list; every label now fits, and the list only shows when an account does.

### Documentation (2026-11-01)

- **Smaller guides:** dated checkpoints and per-game investigations moved, unchanged, out of `JIT.md` (3,247 to about
  1,550 lines) and `ANDROID_RUNTIME.md` (4,253 to about 3,120) into [the JIT history](../../External/frostjit/Docs/archive/JIT-history.md) and
  [the runtime history](../archive/ANDROID_RUNTIME-history.md). Each guide lists what moved under "Recorded changes", and
  links across the docs follow. 2.0.0-alpha.2 moved to [its own archive file](../archive/CHANGELOG-2.0.0-alpha.2.md).
- **Links:** those pointing at sections that left `TESTS.md` earlier now reach the test history.
- **App pages:** a new [Umamusume page](../Apps/umamusume.md), and current screenshots and readings for
  [Azur Lane](../Apps/azur-lane.md) and [SpongeBob](../Apps/spongebob.md). The account ID on one SpongeBob screen is covered.
  The [Doom 3 page](../Apps/doom3.md) records the maintainer's report of mostly sustained 60 FPS in the demo, even in heavy
  scenes. It is not an instrumented measurement and does not cover the full game.

### Asgard launcher cleanup (2026-11-01)

- **Game settings:** the Runtime line no longer clips, Save and Cancel lose the desktop theme's clip-art, and tabs and
  buttons match the library. "Clear data…" and "Uninstall…" moved into the General tab, away from Save and Restore.
- **Confirmations:** they name the action on the button ("Uninstall", "Remove") instead of Yes/No, with Cancel as the
  default.
- **Library:** a slim scrollbar with a gap from the cards, equal-height heading controls, nothing selected on launch and
  no year on dates in the current year.

### Video through Android's media extractor (2026-11-01)

- **`media.extractor`:** the image's real daemon now runs in the realm. Without it `AMediaExtractor` and `MediaExtractor`
  could not open a file, and Oddmar stayed on a black screen waiting for its splash video. It now gets past that screen
  (user report) and went on to its next video in a 75 s session. Gameplay has not been confirmed.
- **POSIX timers:** `timer_create` and friends were `ENOSYS`, which aborted that daemon on its first request. They are
  now implemented on host timerfds for every guest (`test_posix_timers`, which also passes on a native kernel).
- **Java Binder abort:** a native thread reaching a Java-hosted service in its own process aborted with `env null. Attach
  JVM?`, which ended Oddmar when the splash video finished. A preloaded library now attaches such threads. Firefox
  reports the same message; it has not been re-tested.

### Window stats: session RAM (2026-11-01)

- The `RAM` title field and the overlay's `Emulator` figure counted only the windowed process's `VmRSS`. They now show
  the whole session's memory by PSS: the app, its Binder realm and their descendants
  ([details](../Development/window-stats.md)). Azur Lane read 2.70 GiB while the realm held 3.21 GiB, by a separate `smaps_rollup` snapshot. The
  new sampler matched such a snapshot on that live realm (2.816 GiB against 2.82). In an Azur Lane window it shows
  `RAM 3349/33567 MB` and `3.3 GB` at 60 FPS; its effect on frame pacing has not been measured.

### Other CPUs, compilers and distributions (2026-11-01)

- **Older x86-64 CPUs:** `CLZ` without LZCNT (Intel before Haswell) and `FCVT{N,P,M,A}S` without SSE4.1 (Core 2 and older)
  left a stale register, giving wrong values and crashes. `UMINP`/`UMAXP` on bytes and `SMINP`/`SMAXP` on halfwords hit
  `SIGILL` without SSSE3. LZCNT is now detected on CPUs without CPUID leaf 7. Checked on emulated CPUs only
  (`test_host_cpu_models.sh`), not real old hardware.
- **Multithreaded JIT:** chain slots after a frame pop read the CPU through the caller's RBX (ordinary frames and Tier-2
  only; the default Tier-1 layout was not affected). It crashed or hung depending on the compiler.
- **Fresh clones:** 58 scripts and the `toybox` and `zstd` fixtures were not executable in git, so `./Scripts/...` failed.
  Four test scripts no longer need ripgrep, clang builds again, and the launcher build finds a JDK that is not on `PATH`.
- **CI:** repaired the steps that failed every run, and added clang, executable-mode and older-CPU checks. The workflow
  was checked locally on Ubuntu 24.04's compilers for this release. `test_exec_mt` and `jit_disk_cache` still fail with `BIFROST_NO_CHAIN_SKIP=1`, which is not the default.
- **`test_jit_mt_publication`:** it exited 1 without a message, so its later checks had not run since syscalls began leaving
  generated code on October 25. It assumed one `run_block` finishes a sigreturn; it now runs the pending syscall, and all
  its checks pass. It names a failure now, too.
- **Three fixtures failed on CI's compiler and account; the emulator was not at fault.** `jit_fp_ldst_cache` wrote `v8`-`v15`
  undeclared, and its section 3 hash had been recorded from the corrupted loop (corrected value checked on the JIT, the
  interpreter, QEMU and natively on x86). `test_thread_exit_unmapped_tls` used libc `clone()`, which musl 1.2.5 refuses for
  these flags. `android_service_manager` compared Binder's answer with the host UID, so it only passed at listed UIDs such
  as 1000. The local workflow check missed them because it reused fixtures built with `musl.cc`'s toolchain, under UID 1000.
- **A guest had two identities:** in a plain run `getuid` was the host account while `getresuid`, `AT_UID`,
  `/proc/self/status` and `getgroups` said root, with every capability. They now all report the host account, and an
  unprivileged guest has no capabilities. Binder is unchanged: its sender stays 0 outside the Android runtime.
- **Threads the emulator creates skipped `__ctype_init`:** on glibc before 2.42 (Ubuntu 24.04 has 2.39) `isalpha` and
  `toupper` returned 0 and `%.3f` printed `3.14` in SDL threads, audio callbacks and SDL filter workers. From 2.42 they ignored `setlocale`.
- **Ubuntu builds could not find host GL by name:** its toolchain drops `-lGL`, so every guest `glMapBuffer` returned NULL.
  libGL is now loaded at startup.
- **`/dev/dsp` hung without a sound device:** nothing drained the stream, so a guest blocked for good once the ring filled.
  Streams now drain at the device rate, as on a silent device.
- **CI's full-suite job:** it installs `zstd` and Mesa's software Vulkan driver. `div_loop`, `div_loop2`, `div_simple`, `div_test`,
  `loop_div` and `simple_div` were required but had no source in git; their sources are rebuilt from the old binaries (identical
  output) and they now check that output. The runner no longer takes ALSA and `XDG_RUNTIME_DIR` messages for a test failure.
  It passed on GitHub on November 1, on Ubuntu 24.04 with no display, GPU or sound.
- **A fork child could hang for good:** `fork` copied two kinds of lock while other threads held them: the JIT list, which
  every cache invalidation takes, and the exclusive monitor's buckets, held across a store-exclusive. The child then waited for
  a thread that does not exist in it. The list now joins the locks held across `fork`, and the child clears any held bucket.
  `test_fork_lock_contention` adds a worker that hammers LL/SC on a word the child touches: the old binary passed 0 of 4 runs
  under the interpreter, the new one 52 of 52 with both engines. How often a real app hit this is not known.
- **Thread create and join could crash or end a musl guest:** the parent wrote `CLONE_PARENT_SETTID` after starting the child,
  and `exit` zeroed `TPIDR_EL0 - 0xa0`, which is musl's `detach_state` and not its tid as assumed. A new thread could see tid 0 and
  misuse musl's thread-list lock, a joiner could free a thread's stack too early, and late writes then landed in memory a new
  thread was reusing. Both now follow the kernel. Under load the guest crashed, hung or exited 0 with no output, where QEMU
  passed. Bionic's `pthread_create` and `pthread_join` cannot reach either path (from its source; no game was run for this).

### Firefox starts (2026-11-01)

- Firefox 159 reaches onboarding and a GeckoView surface, through repeated-provider rules, three `ANativeWindow` exports,
  and the `role` and `shortcut` services. Pages do not load yet: see `Scripts/Android/compatibility.json`.

### YUV video frames convert 14 times faster (2026-10-31)

- A TextureView's video (YUV 4:2:0 gralloc buffers) was converted to RGBA by a scalar loop, on HWUI's render thread, at
  every `glEGLImageTargetTexture2DOES`: 9 to 10 ms for a 1080p frame and 40 ms for 4K (4.7 ns a pixel), more than a
  frame at 60 fps. It duplicated the SurfaceView converter's maths. Both now share `yuv420_to_argb` (`Yuv420.cpp`) with a
  runtime-gated AVX2 kernel, bit-identical to the scalar definition that remains the fallback: 1080p 0.66 ms, 4K 2.6 ms
  (0.32 ns a pixel); semi-planar (NV12-style) chroma, odd crops and a padded or tight plane end are handled. A SurfaceView
  layer scaled to a larger size gains 3 times (13.8 to 4.6 ms; the scalar sample gather is most of the rest).
- Limited-range TextureView pixels move by at most 2 levels of 255 (the old code folded the range scaling into the
  coefficients; full range is identical). A gralloc YUV buffer smaller than its geometry was read past; it is now refused
  and shows opaque black.
- Checked: `make test-android-yuv420` compares the kernel with the scalar code on 3,744 layouts (sizes around the 16-pixel
  block, odd columns, padded and semi-planar chroma, scaled, regions, both byte orders, planes ending at an unmapped
  guard page; removing the kernel's chroma bounds check makes it fault), the full JIT strict suite and the Android
  fixtures `test_managed_hardware_canvas` (an ImageWriter YUV frame read back through a TextureView), the SurfaceView
  lifecycle and the dialog/popup windows. Micro-benchmark numbers only: the frame-time gain in YouTube is not measured,
  hosts without AVX2 are covered by the forced-scalar comparison, not a run on such a machine.

### A window that becomes visible takes focus back (2026-10-30)

- The dialogs and popups of a stopped Activity were still shown, touchable and focusable: only its decor was hidden.
  `FrameworkActivities` now tells `FrameworkWindows` when an Activity stops or is visible again, and its windows
  follow, as under WindowManagerService (`WindowState.canReceiveKeys` needs a visible Activity). Hidden windows give
  up their host layers and focus, so a stopped root's dialog no longer takes focus or draws over the Activity on top.
  `test_managed_activity_stack` gives the root a dialog and a covering window that is not focusable, and fails
  without the hook. Checked against AOSP 15 `WindowState`, `Activity` and `ActivityThread`; whether it changes any
  game's behaviour is untested.
- A window added to a stopped Activity now gets no `ADD_FLAG_APP_VISIBLE` (WindowManagerService sets it only for a
  client-visible Activity), and `FrameworkWindows` sends `IWindow.dispatchAppVisibility` to its views when the
  Activity stops or restarts, as `WindowState.sendAppVisibilityToClients` does, so ViewRootImpl hides and shows them.
  `test_managed_dialog_and_popup_windows` adds a SurfaceView dialog to the stopped root under the Engine Activity,
  which gets its surface only after the root is visible again; without the dispatch it never does.
- Windows stack as under WindowManagerService instead of in add order: by layer
  (`WindowManagerPolicy.getWindowLayerFromTypeLw`: toasts above application windows, then overlays and input
  methods), an Activity's windows together in the order of its first window (a dialog added late to a covered
  Activity stays below the Activity on top), its base window below its dialogs, and sub-windows inside their
  parent's subtree by sub-layer (`getSubWindowLayerFromTypeLw`: a PopupWindow of an Activity's window is below the
  dialogs added after that window). `APP_POPUP_ADDED` now ends with `stack=<ids, bottom to top>`. The same test shows
  a dialog, a PopupWindow and the next Activity's window under a toast that is still up, and fails without the
  layering or without the sort.

- After an ad closed, Geometry Dash Lite stayed black: its game window never got `onWindowFocusChanged(true)`.
  The ad took focus, the game's window was marked invisible while its Activity stopped, and when the ad went the
  game window was still invisible, so nothing was focused. Its "visible again" `relayout` then did not recompute
  focus, which was only done when a window was added or removed. `FrameworkWindows.relayout` now recomputes focus
  when a window's visibility or flags change, as WindowManagerService does. `test_managed_dialog_and_popup_windows`
  covers it: the Activity's decor is invisible when the first dialog goes and the window must gain focus when it is
  visible again; the test fails without the fix. This follows the code and the order of events in the log; the
  game's own handling of window focus was not decompiled, and the game itself was not rerun.

### Compatibility records from the maintainer's reports (2026-10-29)

- `compatibility.json`, the README table, the support page and the roadmap now record Azur Lane 9.3.7, The Battle Cats
  15.6.1, Umamusume Global 1.35.2, Subway Surfers 3.70.3 (ads work) and Geometry Dash Lite 2.2.148 (ads somewhat
  stable) as playable on the maintainer's report, with no captures. Umamusume JP 2.32.0 is blocked: it stops at a
  device integrity check when it connects. YouTube 21.42.247 gets a README row, and its entry no longer lists the
  MediaSession blocker fixed on October 28. See [Azur Lane](../Apps/azur-lane.md).

### A system-wide Asgard install is readable by its users (2026-10-28)

- `bifrost-emu app.xapk` failed with `Permission denied: .../asgard/build/android-framework/rootfs/bifrost-framework.json`
  after `sudo make install-asgard`. Upgrading a framework or ART manifest's inventory rewrote it through a 0600 temporary
  file, and the installer copied that mode, so root's copy was unreadable for anyone else. The rewritten manifests and
  downloaded microG archives are now 0644, and `install-asgard.py` gives every installed file `a+rX` without group or
  other write; re-running it repairs an existing install. See [the APK guide](../Players/ANDROID_APK.md).

### Bitmaps get the display's density (2026-10-28)

- YouTube's like, dislike and comment icons drew at half size: bitmaps created without a density got 160 (the unset
  `ro.sf.lcd_density` default) on a 320 dpi window, and the app's image drawable scales by density. The launcher now
  sets `Bitmap`'s default density to the window's, as `ActivityThread` does. See
  [the runtime guide](../Development/Android/ANDROID_RUNTIME.md).

### Hardware bitmaps keep their pixels: images load (2026-10-28)

- No image loaded in YouTube (thumbnails and avatars were gray boxes) and nothing was logged. Image loaders produce
  `Bitmap.Config.HARDWARE` bitmaps; HWUI uploads their pixels into the bitmap's gralloc buffer through an EGL image, and
  this runtime's image was a read-only snapshot, so the pixels went to a host texture only and the bitmap read back as
  zeros. The upload is now also copied into the buffer. `ManagedHardware` copies a bitmap to `HARDWARE` and back and checks
  the pixel. See [the runtime guide](../Development/Android/ANDROID_RUNTIME.md).

### Dialogs and popup menus draw on the GPU (2026-10-28)

- YouTube exited when a popup menu drew an image: `IllegalArgumentException: Software rendering doesn't support hardware
  bitmaps`. Only base application windows used their ThreadedRenderer; dialogs and popup menus were drawn on a software
  canvas, which refuses the hardware bitmaps an image loader (Glide) hands out. Every window whose ViewRootImpl has a
  renderer now draws on the GPU, as on Android. See [the runtime guide](../Development/Android/ANDROID_RUNTIME.md).
- That left their `FLAG_DIM_BEHIND` dim in the software dim layer, above every surface, so popups looked dimmed. A GPU
  window now keeps its dim in a display-sized layer just below its own. The fixture asserts the dim's alpha, not the
  stacking itself.

### Video frames convert on the host, off the main thread (2026-10-28)

- Profiling YouTube on a 3440x1440 monitor: a video layer's YUV to ARGB conversion took 237 to 763 ms a frame in Java
  on the main Looper (1.3 fps, main thread 104% busy), so the UI starved and a search's video page stayed gray. The
  conversion is host code now (about 16 ms a frame at the same sizes, visible region only) and frames are handled on
  their own thread. `APP_SURFACE_FRAMES` reports the per-frame cost while video plays. See
  [the runtime guide](../Development/Android/ANDROID_RUNTIME.md).

### SurfaceView layers are clipped; large surfaces no longer end the app (2026-10-28)

- Scrolling YouTube's Shorts drew whole videos over the UI and killed the process (`Surface geometry: -22`, a layer
  taller than 4096 px). A video layer is now clipped to the part of its view that shows and only that part is
  converted and presented; the geometry call takes sizes up to 16384. GL SurfaceViews are still positioned whole. See
  [the runtime guide](../Development/Android/ANDROID_RUNTIME.md).

### Battery follows the host; usage and network stats services (2026-10-28)

- Battery: the guest now sees the host's `/sys/class/power_supply` (read-only), and `FrameworkBattery` reports the
  machine's real battery, status, charger and plug type, re-read every 30 s with Android's transition broadcasts
  (`ACTION_BATTERY_CHANGED`, power connected/disconnected, low/okay). A host without a battery (a desktop) is a full
  battery on AC mains instead of "absent, unknown status". See [Battery](../Development/Android/ANDROID_RUNTIME.md).
- YouTube resumed after a permission result and crashed with a `NullPointerException` in a constructor: the app asks
  for `NetworkStatsManager` (`netstats`) and `UsageStatsManager` (`usagestats`), which were not published, so
  `getSystemService` returned null. Both exist now, modelled on the Android 15 services for one app: standby bucket
  ACTIVE, empty history and traffic, the services' permission gates and argument checks, and
  `TrafficStats.UNSUPPORTED` for kernel counters. `batterystats.takeUidSnapshot` no longer throws.
- Also published, as YouTube looked them up at start: `media_metrics`, `locale`, `legacy_permission` and `auth`
  (see the service table in [the runtime guide](../Development/Android/ANDROID_RUNTIME.md)).

### Window shape: Roblox no longer opens near-square (2026-10-28)

- Roblox's window was a near-square 1440x1384 that the app then froze (it is not resizable): its splash declares no
  orientation, so a portrait 720x1280 window was requested and KWin clamped its height to the work area. A new window is
  now asked again for the requested shape at the largest size that fits, apps with no orientation open landscape, and a
  fixed-size app's rotation takes its panel's other shape (landscape 1230x692, portrait 389x692 desktop units on a 1440p
  panel) instead of swapping clamped pixels. Roblox's lobby surface matches its 2460x1384 window. A maximized 21:9 window
  letterboxes the 16:9 panel. See [Window shape](../Development/Android/ANDROID_RUNTIME.md). A landscape game was not run.

### Foreground services and notification posting (2026-10-28)

- YouTube played a video and a tap on pause ended the session: the playback service calls `Service.stopForeground`,
  `activity.setServiceForeground` was unsupported and nothing caught the exception (exit 1). Foreground services are now
  modelled on `ActiveServices.setServiceForegroundInnerLocked` (android-15.0.0_r1): `startForegroundService`,
  `startForeground` with the manifest-type and permission checks of the framework's own type policy, `stopForeground`
  (a no-op on a service that is not foreground), `getForegroundServiceType`, `FLAG_FOREGROUND` in
  `getRunningServices`, for services in the app and in child processes. Their notification, and an app's own, go to an
  in-memory store (`enqueueNotificationWithTag`, `cancelNotificationWithTag`, `getAppActiveNotifications`) that drops posts
  as `NotificationManagerService` does. Nothing is shown on the host yet. See
  [Foreground services](../Development/Android/ANDROID_RUNTIME.md).

### MediaSession: an app can create and publish its own sessions (2026-10-28)

- YouTube's home screen drew, and a tap then ended the session: the app creates an `android.media.session.MediaSession`
  and `media_session.createSession` was unsupported, so `new MediaSession(...)` threw and nothing caught it (exit 1). The
  `media_session` stand-in only accepted media keys. It now keeps real sessions (`FrameworkMediaSessions`, modelled on
  `MediaSessionRecord` and its `SessionStub`/`ControllerStub`, read from android-15.0.0_r1): an `ISession` and its
  `ISessionController` per session, the state the app publishes, controller callbacks delivered in order on one thread
  as the platform's handler does, a playing position that moves on with the clock, and a controller's transport
  commands, `sendCommand` and media buttons forwarded to the app's `ISessionCallback`. See
  [the service table](../Development/Android/ANDROID_RUNTIME.md).
- The next call YouTube made after the session was created, `audio.registerModeDispatcher` (`AudioManager.addOnModeChangedListener`),
  was also unsupported and was also uncaught. It is accepted like the loudness dispatcher (one shared register/unregister
  helper now): a listener is kept until removed or its process dies, and never called, because the audio mode is always
  `MODE_NORMAL` here.
- Checked in `ManagedServiceBatch` (660 checks, JIT and interpreter) through the real `MediaSession`, `MediaController`
  and `VolumeProvider`: metadata, paused and playing state with the moving position, a two-item queue and its title,
  extras and rating type, local and remote volume info, six commands reaching the session callback in order (play,
  skip, seek, a custom action, a rating, a media button), the global-priority flag refused, destruction telling a
  controller (and one registered later), and the 100-session-per-uid limit (checked against `MediaSessionService.createSessionInternal`) with a slot freed by `release()`. Not checked: YouTube
  itself with the fix (the tap that crashed it), playback, other packages' sessions, media key routing to a session,
  and the platform's content-URI grant check on metadata art (not applied: nothing is shared across apps here).

### YouTube gets past native library loading; two exports an app can fail to load without (2026-10-28)

- Tried the YouTube 21.42.247 APKMirror bundle from Downloads (`asgard.py install` accepts it: 35 signed APKs, 37
  ARM64 libraries). Its first run ended in `Application.onCreate` with `UnsatisfiedLinkError: cannot locate symbol
  "ASurfaceControl_createFromWindow" referenced by libgoogle3.so`. Bionic binds an app library's imports at
  `dlopen`, so one missing export fails the whole library even if it is never called. The managed `libandroid.so`
  deliberately leaves window-handle functions out of its forwarders, and nothing provided this one. It is now a
  wrapper in `surface.c`: NULL for a host window handle (creation failed, as the NDK allows), the image's own
  function for a framework Surface (also NULL while `ISurfaceComposer.createConnection` is not served).
- The next symbol was `glGetUniformBlockIndex`, and an audit of every core ES 2.0-3.2 command in gl.xml against the
  GLES rows found a second: `glTexImage3D` (every 3D texture upload). Neither had a GLES row, so the Android
  `libGLESv2.so` never exported them, and any app importing them failed to load. Cause: `glcoverage.py` skipped
  `glGetUniformBlockIndex` because gl.xml gives its `const GLchar *` the length `COMPSIZE()`, which it read as a
  bulk pixel buffer (the skip was printed and unnoticed), and `glTexImage3D` had no ES size entry. Both are fixed
  in the generator, and `glxmlcheck.py` now fails any core ES command without a GLES row (`make generated-check`).
  `test_android_adapter_exports.py` checks the built libraries; it fails on the previous Roblox-era libraries with
  exactly these three exports missing.
- Cause of the class loading failure, found by loading the failing classes in the live loader: `asga` and `aqrn`
  extend `org.apache.http.protocol.HttpRequestHandler`, the Apache HTTP legacy library that Android 9 removed from
  the boot classpath. YouTube declares `<uses-library org.apache.http.legacy required="false">`, and the platform
  puts a declared library's jar in the app's class loader. Bifrost had no shared libraries at all: the image's
  `/system/etc/permissions` was not provisioned and nothing resolved `<uses-library>`.
- Fix, in three layers. Provisioning (`android_framework.py`): the image's five `<library>` declarations
  (`org.apache.http.legacy`, `android.test.base/mock/runner`, `javax.obex`) and their jars are added with pinned
  digests, to a fresh runtime and, like the shell, to an existing one in place (1,053 to 1,063 files; the next
  `asgard run` does it). They are read-only, because ART refuses dex a process could write ("Writable dex file ...
  is not allowed"), and every managed root is checked on reuse. Runtime (`FrameworkSharedLibraries`): reads the
  declarations and resolves an app's `<uses-library>` entries as PackageManagerService does, including adding
  `org.apache.http.legacy` for apps targeting API below 28 (`OrgApacheHttpLegacyUpdater`, android-15.0.0_r1),
  recording `SharedLibraryInfo` objects in `ApplicationInfo.sharedLibraryInfos`: Android 15's `LoadedApk.makePaths`
  keeps only `.apk` entries of `sharedLibraryFiles`, so the jar had to arrive as a library loader. A required library the
  image lacks is logged and the app still starts (the platform would refuse the install).
- Then `ActivityManager.getDeviceConfigurationInfo` (`activity_task`) was the next wall, thrown into YouTube's startup. It
  is answered from the global configuration as `ActivityTaskManagerService` does (touchscreen, keyboard, navigation,
  the input features they imply, `ro.opengles.version`). That configuration now describes the device's input: a
  finger touchscreen, no physical keyboard, no navigation device, as WMS derives from the input devices; the platform
  defaults left all three undefined for every app. `ro.opengles.version` is 3.0 (196608), the floor the managed graphics
  need, with 3.1 and 3.2 hosts still reporting their real version through `glGetString`.
- Result: YouTube loads, creates its Application and Activity and shows its home screen (the maintainer's
  screenshot: search bar, Home, Shorts, Subscriptions and You tabs). A tap then ends the session: the app creates an
  `android.media.session.MediaSession` and the `media_session` stand-in does not implement `createSession`, so the
  exception is uncaught (exit 1). That needs a MediaSession service, not a stub; YouTube is recorded as `title`.
- Checked: 645 `ManagedServiceBatch` checks in both engines (the resolver against fixture declarations, the recorded
  `SharedLibraryInfo` objects, the device configuration), the provisioning tests (install from the image, idempotence,
  tampered and mismatched files, read-only), and Subway Surfers still starting, drawing and showing an ad Activity after
  the configuration change (one run, not played). Not checked: an app other than YouTube that needs a library, the
  system packages (GmsCore, microG), which do not get libraries resolved yet, and playback.

### Four more framework calls apps make are answered (2026-10-28)

- Found by ranking `SERVICE_CALL_UNSUPPORTED` lines across all 606 recorded sessions of 17 apps (the report exists
  since 2026-10-25, so the list is short): `queryIntentReceivers` (Magic Tiles, Umamusume; 29 sessions),
  `notification.getZenMode` (Geometry Jump Lite), `appwidget.notifyProviderInheritance` (Roblox) and
  `activity.getServices` (Magic Tiles). `PackageManager.queryBroadcastReceivers` resolves manifest receivers like
  the activity query (one query, now shared); `getZenMode` reports Do Not Disturb off; `notifyProviderInheritance`
  validates its packages as `AppWidgetServiceImpl` does and records nothing; `getRunningServices` reports the
  app's own created services from the service runtime, with pid, process, started flag, client count and
  times, instead of throwing, so the common "is my service running?" scan gets a true answer.
- Checked in `ManagedServiceBatch` through the real managers (629 checks, JIT): an explicit and a non-matching
  receiver query, the interruption filter, the inheritance cases (null, own package, foreign package), and the
  batch's own started `ProbeService` appearing with its uid, pid, process and flags. Not checked: an app that
  uses them, a receiver query that matches a manifest filter (the batch package has no `<receiver>` filters),
  `getRunningServices` from a child process (not routed), and a foreground service (still unsupported).
- Not added, and why: `ISurfaceComposer` transaction 3, `createConnection()` (5 apps, 60 sessions), hands libgui an
  `ISurfaceComposerClient`; answering it means the SurfaceControl layer model, not a stub.

### Android windows follow an app's pointer icon (2026-10-28)

- An Android app's `PointerIcon` (hand over a link, text beam over an editor, resize arrows, a hidden pointer) now
  changes the host cursor; before, every window showed the desktop's default cursor and a game that hid its pointer
  still showed one. Host input bypasses `ViewRootImpl`, which normally resolves the icon, so after a mouse hover the
  launcher asks the Activity's view tree (`View.onResolvePointerIcon`) and sends the nearest of twelve shapes to the
  window (`FrameworkCursors`, syscall op 24, optional plugin callback `set_cursor`). The SDL3 backend uses SDL system
  cursors. Only hover updates it, an app's own bitmap cursor shows the arrow, and the first failure turns the feature
  off with `APP_CURSOR_UNAVAILABLE`; see [pointer icons](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#pointer-icons-2026-10-28).
- Checked: the SDL3 backend against a fake SDL3 (create, reuse, hide, show, free before quit), the plugin host and its
  fixture (valid, out-of-range, refused, absent callback), and the Java mapping and send-on-change through a real
  `View` in `ManagedServiceBatch`. Not checked: a game that sets a pointer icon, or a live window.

### Smaller additions (2026-10-27 and 28)

- `asgard compat game.apk` works: it failed with "Invalid package name", and now reads the package from the APK with the
  bundled aapt2, as `install` takes the same file.
- `APP_VIEW_DUMP` lists an app's visible ImageViews once, with their sizes, drawables and Bitmaps, while
  `data/local/tmp/bifrost-dump-views` exists in its root.
- With `BIFROST_TIER2=1` and a second vCPU, the JIT stats dump adds a histogram of how often blocks with a multithreaded
  hot counter ran, to judge how many compiled blocks run only once or twice.
- Hardware bitmap capture forgets a texture name when it is deleted or reallocated, and copies only uploads covering the
  whole image. This is defensive: a 24-bitmap cross-contamination check passed with and without it.
- The Doom 3 page and README carry the maintainer's report of about 60 FPS through most of the early game, as an
  observation and not an instrumented measurement.

### Roblox's vertex shaders compile on Mesa (2026-10-27)

- 29 of the 925 shaders in Roblox's `shaders_glsles3.pack` (grass, smooth terrain, mesh vertex shaders) failed on Mesa with
  "could not implicitly convert operands to arithmetic operator", and Roblox logged `failed to create shader GrassVSUnified`.
  Extracting every `#version 300 es` source from the installed pack and compiling it on the host (Mesa 26.2.3, headless EGL)
  reproduced exactly 29 failures, all in one pattern: SPIRV-Cross indexes a flattened uniform array with a `uint` scaled by an
  `int` literal, `CB3[(_500 & 63u) * 1 + 0]`. GLSL ES 3.00 has no implicit int to uint conversion; mobile drivers accept it.
- Not fixable by exposing `GL_EXT_shader_implicit_conversions`: the extension needs ES 3.1 (Khronos registry; Mesa answers
  "unsupported in vertex shader" for a `300 es` shader), and a `310 es` vertex shader does not link with a `300 es` fragment
  shader ("all shaders must use same shading language version", tested on Mesa). Instead `glCompileShader` has a new policy,
  `COMPILE_SHADER`: an ES 3.x source the driver rejects is compiled once more with the operand of each `[E * N + M]` index
  wrapped in `int()` (`ShaderIndexConversion`). If that fails too, the app's own source is restored and compiled, so the
  app sees its own status and log. A shader the driver accepts is never changed.
- Checked: all 29 compile on Mesa with the rewrite (host tool, not the game); `gles_uint_index` fails on the previous binary
  (3 failures) and passes now; `make test-shader-index-conversion` (it caught `#version 300   es` with extra spaces); the
  `gles_*` group passes; `make generated-check` has no errors; the headless build has no warnings. Not checked: Roblox itself
  with the fix, whether the shaders render correctly (compile success only), other drivers, and any shader that fails for a
  different implicit conversion. `glCreateShaderProgramv` and program binaries do not take the retry.

**2.0.0-alpha.3** collects the changes made after 2.0.0-alpha.2 (2026-10-21): installable Asgard and rootfs,
`bifrost-emu app.apk`, a Debian package, guest `ptrace` and pseudo terminals, fork/exec and memory fixes, less
generated JIT code, an experimental persistent JIT cache, the window stats overlay and more Android service
contracts. The [v2.0 goals](roadmap.md) remain in progress; the WebView, media and ad scope planned for this
milestone is not complete. Older version labels below are historical records.

### Release validation and a CoreMark runner fix (2026-10-27)

- The version is 2.0.0-alpha.3 in `Version.hpp`, the Makefile, the sample config, the Debian package and manual
  pages, the generated rootfs `os-release`, the C API comment and the stats-overlay test.
- `Scripts/Bench/run_benchmarks.py` ran CoreMark for 110,000 iterations, which the current build finishes in 8.4 s,
  under CoreMark's ten-second minimum (the program prints "Must execute for at least 10 secs"). It now runs
  160,000 iterations with `crcfinal` 0xa14c, the value QEMU 11.1.1 prints for that count.
- Measured medians (three interleaved runs, all CRCs valid): 13,156 iterations/s for the shipped build, 12,981
  for the same source built headless, 12,332 for the alpha.2 release commit built headless, 7,710 for QEMU 11.1.1.
  Method and limits: [JIT.md](../../External/frostjit/Docs/archive/JIT-history.md#coremark-checkpoint-2026-10-27). The `bench_*` table in the README was
  rerun the same day.
- `run_tests.sh --strict`: 375/375 with the JIT, 360/360 with `--no-jit` (15 JIT-only tests are not selected
  there). `make verify`: 100 differential fixtures and 10 threaded oracle runs. `make generated-check` passed.
  Not run: `Scripts/Testing/test_window_stats.sh`, the Android package suites (`make test-android-*`), the
  `USE_SDL2=0` headless test suite and `make debug`.

### A clearer stats overlay (2026-10-27)

- The overlay panel has lower case (with descenders), a double-size frame rate, right-aligned details, more line
  spacing and an 85% opaque body with an outline and anti-aliased corners, so dim text stays legible over bright
  scenes. Accented Latin titles print without accents instead of `?`, long names end in an ellipsis, and a title
  the font cannot show is left out. The X11 desktop HUD for Linux guests now draws the same panel instead of its
  own text block.

### Block exits drop two dead register loads (2026-10-26)

- Under chain-skip (the default) no chain target reads RDI/RSI, so exits no longer load them; the MT chain slot,
  the indirect-branch probe and the Tier-2 trial wrapper address the CPU through RBX. `qt_test` emits 95.2 bytes
  per guest instruction instead of 98.6.

### Smaller memory fault exits (2026-10-26)

- A guarded access's fault exit no longer reloads the PC (`jit_fault_step` returns it), loads the block PC only
  for `BIFROST_FAULT_TRACE`, aligns its call with one `push` instead of `pushf`/`popf`, and jumps to a frame
  return already emitted in the block. `qt_test` emits 98.6 bytes per guest instruction instead of 110.2. Block
  exits keep their own frame return: sharing it made the dispatch benchmark 10% slower.

### A fifth less generated code (2026-10-26)

- The checked path of each guarded load/store (run only while software page checks are on) is one compact
  sequence: the page-flag table's address comes from the header page instead of a 10-byte immediate, the flag
  tests are byte-sized and both pages share one check. `qt_test` emits 19% fewer bytes per guest instruction,
  Umamusume's game process 18% fewer (148 to 121).

### Guarded loads and stores no longer test the software-check flag (2026-10-26)

- The header-page bounds table doubles as the gate: Memory writes 0 into it while some page needs software
  checks, so one `cmp`/`jae` per scalar access replaces the bounds compare plus the flag test, and the checked
  path compares with a second table of real bounds. `bench_fib` 10%, `bench_memcpy` 6%, `bench_sort` 5% faster;
  emitted code 0.6% larger (the cold path gained the bound compare). `jit_window_bounds` checks out-of-window
  faults with the gate closed.

### ART apps no longer check page flags on every memory access (2026-10-26)

- ART calls `userfaultfd()` when libart loads, which used to switch every guest load and store in an Android
  app to the software page check for the rest of the process (1.8x slower on a load/store loop). The flag is
  now set only while a userfaultfd-registered page is missing, which for ART means during a compaction.
  Registration refreshes stale MISSING bits from `/proc/self/pagemap` plus page contents (host transparent
  huge pages populate untouched pages), and execute-only pages are readable, as Linux arm64 maps them on a CPU
  without Enhanced PAN (the emulated Cortex-A72). Umamusume ran 150 s and 240 s to its title with the flag
  clear between collections; no in-game frame rate was measured. `[mem] software page checks:` reports the
  state. Regressions in `test_userfaultfd` and `test_mem_guard`.

### Persistent JIT translation cache, experimental and off by default (2026-10-26)

- `--jit-disk-cache` (`BIFROST_JIT_DISK_CACHE=1`, `[jit] disk_cache`) stores Tier-1 translations of file-backed
  code in `~/.cache/bifrost/jit/<app>/<fingerprint>/` and installs them in later launches after checking the guest
  words; `--jit-disk-cache=verify` compares each stored record with a fresh compile. A block is stored only when a
  second compile at shifted guest PCs explains every difference; host addresses must be declared and lie inside what
  they name, and an undeclared one (a constant in mapped host memory) leaves the block uncached. The budget is
  `BIFROST_JIT_DISK_CACHE_MB` (512 per application); a new build prunes older builds' directories first. The cache
  stays off in a directory others can write to or without `flock`. The fingerprint's switch list is generated
  by the build. Measured: `qt_test` starts in about 105 ms from the cache against 185 ms without it, but the
  recording launch takes about 287 ms. In Umamusume, verify mode found every reused record equal to a fresh compile
  across the game and its helper processes (after making the imm64 choice depend on the value alone), and launches
  from the cache install 200,000 to 390,000 blocks instead of compiling them; no startup gain is established yet and
  play past the title from the cache is not yet checked. `test_jit_disk_cache.sh`
  covers it.

### fcntl owner, signal and lease commands: Umamusume no longer ends itself about 8 s in (2026-10-26)

- `fcntl` answered `F_SETOWN`, `F_GETOWN`, `F_SETSIG`, `F_GETSIG`, `F_SETLEASE` and `F_GETLEASE` with `EINVAL`. They now
  follow Linux `fs/fcntl.c` and `fs/locks.c` (v6.12): the owner (`Node::async_owner`) and signal belong to the open
  file description, so a `dup()` shares them; `F_SETOWN` of a pid or group that does not exist is `ESRCH`, `INT_MIN` is
  `EINVAL`, a group reads back negative, and `F_SETSIG` takes 0 to 64. `F_SETLEASE` works on regular files, procfs
  ones included (the memory file of `/proc/<pid>/mem`), and is `EINVAL` on pipes, sockets and directories; releasing a lease
  that is not held is `EAGAIN`; `F_GETLEASE` reads it back (`F_UNLCK` when none). `test_fcntl_owner` covers it
  natively, in the emulator and with `--no-jit`, and fails on the previous binary.
- Limits: nothing is delivered. Leases are recorded and never broken, because the emulator sees no other opener, and a
  read lease conflicts only with this description's own write mode (Linux counts every opener). The owner-permission
  check (`EACCES` for a file the caller does not own) is not made. Kernels from 6.15 refuse leases on procfs files
  (`simple_nosetlease`; the 7.2.8 host does), so `test_fcntl_owner` accepts that refusal natively and requires the
  older behaviour of the Android kernels only when run with the `emu` argument.
- **Why Umamusume ended itself.** The anti-tamper code (lib__4e06__.so unpacks it into anonymous memory) forks a helper
  that inherits the descriptor of `/proc/<app pid>/mem`, which the app opened just before. The helper calls
  `fcntl(fd, F_SETOWN, app pid)`, `F_SETSIG(SIGIO)` and `F_SETLEASE(F_WRLCK)` on it (a lease whose break signal would
  report anyone opening the file) and takes any failure as a detection: by the disassembly the first reported event
  is stored, ends the helper and becomes its exit status (event 142, `0x8e`), and the app ends itself with status 0, or is killed (137),
  about 8 s in. With the commands implemented, the helper no longer exits 142 and the app ran for the whole 90 s of the
  test, loading its WebView and services; no crash, abort or tombstone was logged.
- Checked against sources: the kernel behaviour above (fetched `fs/fcntl.c` and `fs/locks.c`) and, on the host kernel, the
  results of the same calls in a native program. Observed in the emulator only: the call sequence and its `EINVAL`
  (syscall trace), the exit status 142, the layout of the helper's result record (decoded from memory dumps of the
  helper), and that the app survives 90 s. Not established: that the game is playable past the title, that the lease
  step was the only check (the later helpers it forks were not examined), or the meaning of the helper's other event
  ids. The `stat("/proc")` / `stat("/proc/%d")` pair seen in the helper's trace is a `realpath` of the unformatted
  template that fails the same way on Linux; it is not the cause.

### Android audio: a missing libaaudio adapter fails the AudioTrack instead of the process (2026-10-26)

- With Android's own `libaaudio.so` in the process instead of the Bifrost adapter (the batch without `--managed-graphics`),
  `FrameworkAudioTracks.create` opened its host stream through the real library, which plays through `AudioTrack` and so
  back into `AudioFlinger.createTrack` on the same thread: unbounded recursion that ended in a `StackOverflowError` and
  the death of the process (run with the new mode and the old code: two overflow reports, exit -9). `createTrack` now
  refuses a request nested on its own thread (`NO_INIT`, logged as `AUDIOTRACK_REFUSED`), which fails the stream open and
  the app's AudioTrack creation. The normal path is unchanged (`ManagedServiceBatch`, 604 checks, JIT). It was not
  observed in a game: shipped sessions install the adapter. `ManagedServiceBatch` argument `no-audio-adapter` is the
  regression check.

### Android display: the DisplayManager queries apps reach no longer throw (2026-10-25)

- A probe of the display API an app sees found `DisplayManager.getMatchContentFrameRateUserPreference` and five hidden
  queries throwing from the stand-in (`getStableDisplaySize`, the HDR getters, the user preferred mode); the other
  six answered here follow the same AOSP code. Eleven `IDisplayManager` methods now answer as `DisplayManagerService` at `android-15.0.0_r1` does
  on a phone with one built-in panel; the stable size is the natural size of the first host window size. Brightness,
  virtual-display and mode-request calls stay unsupported and are named in the log. The fixed 60 Hz mode and the zero
  vsync offset and presentation deadline are unchanged, and are not host timing.
- `FrameworkDisplayProbe` grew to 70 checks and passes in both engines. This is not a fix for the Umamusume
  transparency, which none of these queries explain.

### Android services: unsupported calls are named in the log (2026-10-25)

- An app call that a service stand-in does not answer (an `UnsupportedOperationException` from a Java service, or a
  transaction a native Binder stand-in refuses) now writes `SERVICE_CALL_UNSUPPORTED <service> <call>` once per process,
  where it used to surface only as an exception in the app or an unknown-transaction status. Opt-in APK tracing was the
  only other way to see which method an app needed. The app's behaviour is unchanged. `FrameworkServices` holds the
  reporter (capped at 256 distinct calls); the seven native stand-ins in `FrameworkNativeServices`, the audio track,
  pending-intent sender and account-response binders report through it.
- `ManagedServiceBatch` (604 checks, real emulator, JIT mode) passes with the new check; its normal run names two
  deliberate limits, `uimode setApplicationNightMode` and `activity sendIntentSender`. The interpreter-mode run was not repeated.

### Asgard: service processes end with the session supervisor (2026-10-25)

- When a session's supervisor was killed mid-shutdown, the Play services and system helper processes it had started kept
  running: two were still resident 44 minutes after their game crashed (about 490 MB). `ProcessHost.spawn` now passes
  `--asgard-service-parent <supervisor pid>`, the flag the broker and codec helpers already use, so the kernel
  SIGKILLs each child when the spawning thread's process dies (`PR_SET_PDEATHSIG`, then a parent-pid recheck for the race).
  `Scripts/Android/test_asgard_process_host.py` checks the command line, kills a real supervisor and requires the emulator
  child to be gone, and runs a control without the flag to show the check can see a leak.
- `asgard realm stop --force` still ends those service processes: `broker_clients` keeps ignoring parent-bound helpers
  but counts `--service-child` processes as clients.
- `Scripts/Testing/verify_jit.sh` runs `jit_dispatch_cache_growth` (four caller threads and a thread mapping and unmapping
  code) in threaded-oracle mode, like the other concurrent fixtures; shared-memory replay is unsafe for it.

### Graphics thunks: pointer queries return the guest's pointer, not the driver's (2026-10-25)

- The seven commands the new registry guard listed as pending (`glGetPointerv`, `glGetBufferPointerv`,
  `glGetVertexAttribPointerv` and their `EXT`/`KHR`/`OES`/`NV` forms, ten rows) write a pointer into a guest `void *`, and
  the guest was handed the driver's value. Measured with `Tests/Apps/test_gles_pointer_queries.c` before the fix:
  `GL_BUFFER_MAP_POINTER` returned a host heap address (`0x555e8bc8d210`) instead of the pointer `glMapBufferRange` had
  returned (`0x19e70000`), a client vertex array came back as its host-side alias (`0x155e5c3d11d0` for `0x51581d0`), and
  `glGetPointerv(GL_DEBUG_CALLBACK_FUNCTION / _USER_PARAM)` returned 0 because the thunk keeps the callback to itself. A guest
  that compared or dereferenced those values got a host address or NULL. The rows now use a `POINTER_QUERY` policy that
  corrects the written value after the host call; the registry guard's pending list is empty.
- The test passes under the JIT and the interpreter; the unmapped, after-unmap and byte-offset cases already passed. Not
  covered: the legacy desktop `GL_*_ARRAY_POINTER` names of `glGetPointerv` get the same address correction but are not
  tested, and a client array that was bounced instead of aliased (a pointer the guest could not map) cannot be recovered.

### Graphics thunks: a guard against the next untranslated array, and crash reports that name the call (2026-10-25)

- `Tools/CodeGen/glxmlcheck.py` (in `make generated-check`) now fails a GL/GLES thunk row whose `gl.xml` parameter is a
  pointer-to-pointer when the row has no policy. It reports the seven commands (ten rows) whose `void **` parameter
  is an output pointer as PENDING instead (`glGetPointerv`, `glGetBufferPointerv`, `glGetVertexAttribPointerv` and their
  `EXT`/`KHR`/`OES`/`NV` forms): the driver writes a pointer value into guest memory there, which is likely a host
  address for `GL_BUFFER_MAP_POINTER`; whether any of them misbehaves has not been tested. Reverting either of
  the string-array fixes in a copy of the spec fails the check.
- A host fault inside a graphics thunk call now names it: `[host-fault] sig=11 … map=/usr/lib/libc.so.6+0x1b471d
  thunk=glGetUniformIndices`. Finding that call in the Geometry Dash Lite crash took a core dump and gdb. Checked by
  re-breaking the `glGetUniformIndices` row in a build and running `test_gles_string_arrays`; AudioThunk and DisplayThunk
  calls are not marked, and no automated test triggers a fault (that would need a deliberately broken row).

### Graphics thunks: arrays of strings reach the driver as host pointers (2026-10-25)

- A WebView ad in Geometry Dash Lite killed the whole game: Chromium's GPU thread called `glGetUniformIndices`, whose
  `const GLchar* const* uniformNames` the thunk translated only as far as the array itself. Every entry stayed a guest
  address, and the host driver's `strlen` took SIGSEGV on it (core dump: `Chrome_InProcGp`, thunk 1644). The same
  shape was unhandled in the GLES `glTransformFeedbackVaryings` and in `glCreateShaderProgramv` (GL, GLES, `EXT`);
  `glShaderSource` and the GL `glTransformFeedbackVaryings` already had a policy. The GLES `glTransformFeedbackVaryings` row
  now uses the existing `TF_VARYINGS` policy, and the others use a new `STRING_ARRAY` policy that rebuilds the array
  from host string pointers (bouncing a string that is not one accessible host range, any count up to 65,536 instead
  of 64) before the ordinary call, return value and output writeback. The array is read through guest memory.
- `Tests/Apps/test_gles_string_arrays.c` (headless EGL pbuffer, GLES 3): uniform lookup by name against the driver's own
  `glGetActiveUniform`, a missing name, 200 names, a transform feedback varying and a separable program. It crashes
  the previous build with the same `libc` fault (exit 139) and passes under the JIT and the interpreter.
- Checked against `gl.xml`: every command with a `const GLchar *const*` parameter now has a policy
  (`glShaderSource`, `glTransformFeedbackVaryings` and its `EXT` form, `glGetUniformIndices`, `glCreateShaderProgramv` and its
  `EXT` form, and `glCompileShaderIncludeARB`, found by that scan and covered by the same policy but not by the test: Mesa does not
  offer `GL_ARB_shading_language_include`). `glShaderSourceARB` has no row, so a guest cannot call it. Nested arrays of
  other kinds (for example Vulkan) were not examined.

### Android: three platform errors every game logged are gone (2026-10-25)

- Read from a Geometry Dash Lite session (134 error lines): `AudioSystem … Line: 1001 Failed` came from
  `getDeviceConnectionState`, which the `media.audio_policy` stand-in did not answer (it now answers `UNAVAILABLE`: the
  profile has no ports); `AudioTrack: binding to audio service failed` was native `AudioTrack` finding no `audio` service in
  the native ServiceManager (published now, with the calls native `IAudioManager` makes); and `ViewRootImpl:
  SensitiveContentProtectionService shouldn't be null` was the missing Android 15 service (a validating stub: nothing here
  shares the screen). Audio worked throughout; these were failed calls with a fallback. `ManagedServiceBatch` has 14 new
  checks (594 in all), each failing when its fix is removed; the `binding to audio service failed` lines in the batch's own
  log went from 2 to 0. An installed Asgard needs `asgard realm stop` and `sudo make install-asgard` to pick the launcher up.
- Looked at and left: the ad SDKs' own messages (AppLovin, LevelPlay, InMobi, Inneractive), a first-run SQLite table
  message, "Google Play services out of date" (microG reports its real version, and raising it would claim APIs it lacks),
  `OmxInfoBuilder`, the WebView relro file, and no sensors on a PC. The 96 `AconfigFlags` lines come from the missing
  `/system/etc/aconfig_flags.pb`; supplying the real file is not just cosmetic, because the framework then keeps the
  permission elements those flags guard (today every flag-guarded element is skipped), and it changes every app root's hash.

### Terminal: glibc 2.42+ guests see a tty (2026-10-25)

- glibc 2.42 and newer implement `isatty`, `tcgetattr` and `tcsetattr` with `TCGETS2`/`TCSETS2`/`TCSETSW2`/`TCSETSF2`
  (the 44-byte `termios2`), which were unhandled: on a real terminal `isatty()` returned 0 and `tcgetattr` failed with
  `ENOTTY`, so line editing, raw mode and colour detection broke for any guest built on glibc 2.42 or newer, including the
  bundled Arm GNU toolchain and rootfs. They are now forwarded to the host terminal, and the synthetic terminal that
  stdio presents for a redirected stdin/stdout answers `TCGETS2` too. Checked on a pty owned by a test harness against
  `qemu-aarch64` with the bundled glibc 2.42 (dynamic `isatty`/`tcgetattr`) and a glibc 2.44 static program (raw mode,
  `SIGWINCH`, `^C`, `^Z`, `^D`, canonical restore); `Tests/Unit/test_termios2.c` checks the ABI against the same expectations.

### Guests can create and drive their own pseudo terminals (2026-10-25)

- `openpty`, `forkpty`, `posix_openpt` and everything built on them (`script`, `tmux`, `ssh`, Python's `pty`) failed
  inside the guest: `/dev/ptmx` opened, but the pty setup requests were unhandled. The master's `TIOCGPTN`, `TIOCSPTLCK`,
  `TIOCGPTLCK` and `TIOCGPTPEER` (which returns a new descriptor) are now forwarded, with the tty controls programs use on
  them: `TIOCSWINSZ` (also missing for ordinary terminals, so `stty rows` and window resizes from a guest did nothing),
  `TCFLSH`, `TCSBRK`, `TCSBRKP`, `TCXONC`, `TIOCOUTQ`, `TIOCPKT` and the exclusive-mode requests. The value-argument requests
  accept 0 (the old null-pointer check turned `tcflush(fd, TCIFLUSH)` into `EFAULT`). `TIOCSCTTY` is forwarded (a plain
  run's `EPERM` for "not a session leader" counts as success because its session is virtual), `TIOCNOTTY` is never forwarded,
  and a host-identity process answers `TIOCGSID` from the host so it agrees with `getsid`.
- `setsid` is now real in a host-fork child of a plain run, which `forkpty` and every daemon need (it was `EPERM`). The PID-1
  model still answers 1 and the Android runtime keeps `EPERM`.
- Checked: `Tests/Unit/test_pty.c` (41 checks on raw ioctls: lock state, slave number, peer, window size, data both ways,
  flush, drain, packet mode, exclusive mode, errno for non-ptys, a forkpty-style child that leads a session and takes the slave,
  hang-up with `EIO`) gives the same result as a native x86-64 build on this machine's kernel, under the JIT and the
  interpreter. `Tests/Unit/test_forkpty.c` runs the libc view (posix_openpt/grantpt/unlockpt/ptsname_r, raw `tcsetattr`,
  `openpty`, `forkpty` + exec, an interactive `sh` on the pty with its exit status) and passes; the same program built
  against the bundled glibc 2.42 and run dynamically passes too. `qemu-user` lacks `TIOCGPTLCK`/`TIOCGEXCL`, so the kernel
  is the reference for those. Not run: bash, vi, tmux or screen themselves, and SIGWINCH delivery to a guest foreground group
  through a master-side resize (no foreground group exists in the unit test).

### Android buffer images: no per-image RGBA copy, no leaked textures (2026-10-25)

- An `EGL_NATIVE_BUFFER_ANDROID` image (HWUI, WebView, TextureView video) kept a full RGBA copy of its buffer for its
  whole life and converted into it on every bind. RGBA8 buffers now upload straight from the gralloc mapping (a row
  length carries the stride; contexts without one still convert), and other formats convert into one scratch shared by
  all images. A texture of an image destroyed while another context was current was never deleted; it is now freed at
  its context's next bind. Checked by the 11 windowless GL/EGL tests and `test_managed_hardware_canvas` (window, RGBA
  and YUV frames read back). The saving is one frame-sized copy per live image, not measured in a game.
- Found, not changed: four APEX entries (`runtime`, `virt`, `i18n`, `nfcservices`) link to `/system/lib64/libc++.so`,
  which the provisioned system image never carried, so `liblog.so` cannot load for an executable outside the `[art]`
  linker section (Crashlytics' crash helper under `/data/app` prints `libc++.so not found`). Linking it to the ART APEX
  copy fixes it but changes the framework manifest hash, which every prepared app root includes, so each installed app would
  rebuild its root and re-optimise once; left for the next framework provisioning change.
- Found, not reproduced: one Melon Playground session (2026-10-24, an older build) ended after its WebView renderer,
  showing an AdMob ad, logged a Chromium IPC validation error (`VALIDATION_ERROR_UNEXPECTED_STRUCT_HEADER`: a message
  that did not parse) and exited; the app then took a null-pointer SIGSEGV (`fault_addr=0x0 pc=0x724ef774`, last
  syscall 135). It is the only one in the 40 recorded sessions (80,000 log lines); the other frequent errors there are
  fallbacks or app-specific (audio policy queries, a host-driver fence message, missing `SensitiveContentProtectionService`,
  purchases and ads without Play services).

### `[mem]` line: where a process's resident memory is (2026-10-25)

- With `BIFROST_STATS_PERIOD=N` (and at exit with `--verbose`) each emulator process prints one `[mem]` line next to
  the `[JIT]` ones: resident MB split into the guest's own pages (inside the guest window: what the game uses),
  JIT code, host heap, glibc malloc arenas, host thread stacks, other anonymous memory and files, plus the thread
  count (`System/Core/Emulator/MemoryBreakdown.cpp`, from `/proc/self/smaps`; arenas and stacks are recognized by
  size and alignment, so they are approximate). Everything but `guest` is the emulator's. Checked on a code-heavy
  guest and an idle-threads guest (the classes add up to the process's measured RSS).

### Idle guest threads cost 0.15 MiB instead of 1.8 MiB, and the guest sees real RAM (2026-10-25)

- Every guest CPU built a 16,384-entry interpreter decode cache (1.7 MiB) when it was created, writing every entry,
  so each thread held 1.7 MiB resident whether or not it ever interpreted an instruction. Measured with idle
  threads: 100 threads 239 MB before, 76 MB after; 300 threads 594 MB before, 106 MB after (peak RSS of the
  emulator, one core pinned). The cache is now one anonymous mapping, mapped on the first interpreted
  instruction and faulted in page by page (an empty entry is an all-zero tag, the tag holds the complement of the
  PC), and released on `execve`. The interpreter is no faster or slower (two micro-benchmarks, interpreter only,
  within 1%). A game with 363 threads should drop by roughly 640 MB (363 x 1.7 MiB: calculated, not yet measured
  in the game), and each helper runtime by its own thread count.
- `/proc/meminfo` was a fixed fake (16 GiB total, 12 GiB available, no pressure, whatever the host had), so on a
  smaller machine a game, Unity and Chromium sized their caches for 16 GiB and Android's
  `ActivityManager.MemoryInfo` could never report low memory. `/proc/meminfo` and `sysinfo` now share one view
  (`System/Core/GuestMemoryView`): the host's real free and available memory under a total capped at 8 GiB
  (`BIFROST_GUEST_MEMORY_MB`, 0 = no cap). `sysinfo` reports no swap and `mem_unit` 1, as `/proc/meminfo` does. How much this
  trims a game is not measured.
- Tests: `thread_memory` (200 idle threads may add at most 120 MB; the old build adds 352 MB) and `guest_memory`
  (policy edge cases on the host, then both views inside the guest at three caps).

### A full JIT code cache is replaced, and syscalls leave generated code (2026-10-25)

- The JIT never freed or reused generated code, so a long session only grew (Melon Playground: 968 MB of
  code mapping after ten minutes, 4.7 to 5.0 GB for the game process) and a full 1 GiB cache left the process
  in the interpreter for good. When the budget (`BIFROST_JIT_CACHE_MB`, default now 512 MiB) runs out, the
  emulator replaces the whole `FrostJIT`; a reaper frees the old code mapping and per-block metadata once no
  thread can still run it. At most one retired instance may wait to be released, so the worst case, a thread that
  never leaves its generated frames, is twice the budget (the old 1 GiB) and then the old interpreter fallback.
  Non-thunk syscalls now leave the generated block before running (`cpu.jit_svc_pc`), so threads blocked in
  futex, epoll or sleep do not pin it; thunk calls stay inline.
- Measured on a guest that compiles 680 MB of code per pass: peak RSS 949 MB before, 179 MB at a 64 MiB budget,
  138 MB at 32 MiB; the price is recompiling code that no longer fits (20.7 s instead of 7.1 s for that
  guest, a cycle larger than the cache). A syscall costs about 12 ns more; indirect calls are unchanged. In one
  five-minute Melon Playground run (played, default budget) the game held 3.87 GB at 266 s against 4.70 GB in an
  earlier session, the JIT was replaced twice and both old copies were released; not a controlled comparison,
  and hitching was not recorded. `[JIT] generations:` (with `--verbose` or `BIFROST_STATS_PERIOD`) shows whether
  generations are released and how many threads delay it. Details in
  [JIT.md](../../External/frostjit/Docs/archive/JIT-history.md#code-cache-generations-and-syscall-exits-2026-10-25). New `jit_generations` test.

### Wheel, trackpad pinch and middle-drag zoom and pan touch apps (2026-10-25)

- Touch-driven games had no way to zoom or move their view with a mouse. The mouse wheel and a trackpad pinch now
  pinch-zoom around the cursor, Shift+wheel (or a sideways scroll) pans with two fingers, and holding the middle
  button drags both fingers with the cursor. The fingers are synthetic, go down together and lift when the wheel has
  been quiet for 160 ms, so nothing stays pressed; a zoom that runs out of room lifts and starts again, so a long
  scroll keeps zooming. They are off while the left or right button is held. Implemented in
  `Source/System/Android/Window/WheelGestures`; checked by `make test-android-wheel-gestures` and through the SDL3
  backend with a fake SDL3 (`make test-android-sdl-backend`). Not yet tried on a live window.

### `asgard-setup` shows download progress (2026-10-24)

- The setup's downloads (about 1.5 GB, 734 MiB of it the Android 15 system image) printed nothing until they were done.
  Each now shows what it is fetching, how much and how fast: on a terminal one line updates in place
  (`Android 15 system image  [=====>   ]  33%  8.0 MiB/24.0 MiB  6.4 MiB/s  ETA 0:02`), and in a log it prints a line per
  ten percent after two seconds, plus a one-line summary for anything of 1 MiB or more or taking a second. Small, fast
  files (the AOSP header archives) stay quiet. `asgard-setup` also prints a numbered heading for each of its nine steps.
  The helper is `Tools/Android/download_progress.py`, used by the Bionic runtime, AAPT2, signing tools, system image,
  microG and header downloads. Checked with a throttled local server on a pseudo-terminal and piped, and unit tests with
  an injected clock; not run against the real downloads (they are 1.5 GB and the pinned files already exist here).

### `BIFROST_FORK_STUCK_SECONDS`: where a fork child that never execs is blocked (2026-10-24)

- A game's `BGAd-Normal` fork child was still blocked in `futex_wait`, holding a copy of the game's memory and 1,887
  descriptors, after the fork fixes above were installed, and the game was gone before its stack could be read. With
  `BIFROST_FORK_STUCK_SECONDS=N` a fork child that has not finished an `execve` after N seconds prints its guest PC
  and return address as library+offset, and the host stack of its blocked thread (by signalling itself; it then carries
  on). A long-lived child that never execs is reported once as well. `test_fork_stuck_report` checks it.

### Helpers that leave an app's process group no longer outlive it (2026-10-24)

- A forked helper that calls `setsid` is not in the app's process group, so ending the session missed it: after a
  Subway Surfers session, seven processes (several holding a copy of the game, swapped out) were still running hours
  later. The session supervisor now becomes a child subreaper, so such orphans come to it, and ends the emulator
  processes among them with the app. The test fails with the old behavior. Processes already orphaned by earlier
  sessions are not found; `asgard realm stop --force` ends those joined to a broker.

### Asgard: a broker left running by an older build is restarted; `realm stop --force` and `realm restart` (2026-10-24)

- After an upgrade, a new app failed at startup with `IllegalArgumentException` in `ServiceManager.addService`: the
  broker from before the upgrade was still running (its program file had been replaced), the protocol number still
  matched, and the new Binder behavior did not. `start` and `run` now compare the broker's program (read through
  `/proc`, which still opens a replaced file) with the emulator being launched. An idle one is restarted; one with
  apps still joined is refused with a message naming `asgard realm stop --force`.
- `realm stop --force` ends the app processes still joined to the broker (SIGTERM, then SIGKILL after 3 s) before
  stopping it; a plain `stop` now warns when apps are joined. `realm restart [--force]` stops and starts it.
  `test_asgard_stale_broker.py` starts real brokers from a deliberately different copy of the emulator.

### Fork children no longer hang or copy the game, and an exec'd child drops the parent's memory (2026-10-24)

- Melon Sandbox's game process alone reached 3.5 GiB, with hung children on top. Its ad SDKs run helper commands from
  Java, which is a host fork of the emulator. The children (`pag_io_N`, `TBBGThread`, `default_npth_th`) never ran:
  each sat in `futex_wait`, holding a copy of the game's memory and about 2,000 descriptors. A stack of a hung child
  (read from a fixture, not from the game) showed two causes. `Memory::shared_futex_word` waited for a read lock on
  the guest memory index, and, with the JIT busy, `FrostJIT::invalidate_range` waited for the block table's lock. A
  host `fork()` copies lock state: a lock another thread held stays held, and a read/write lock also copies its queue of
  waiting writers and hands the lock to one that does not exist in the child.
- `fork_guest` now holds the comm table, futex shards, thread lists, guest descriptor table and guest memory index
  across the fork (all-or-none with backoff, falling back to the old behavior after 3 s), re-initializes the memory
  read/write lock in the child, and drops the inherited JIT there (the child ran interpreted anyway; an exec'd Linux
  image still gets a fresh one).
- `execve` in a fork child wrote zeros through every old mapping: a host buffer as large as each mapping and a private
  copy of every page, just before discarding them. It now drops the pages. A 256 MiB parent's exec'd child held
  262 MiB of private memory and now holds 6 MiB. The old zeroing also wrote through mappings shared with the parent.
- `test_fork_lock_contention`: fork and fork+exec with six kinds of contending threads; the first three forks hung on
  the previous build every time, now none of 200 per run do. `fork_exec_memory` measures the exec'd child from the
  host's `/proc`. 70 of 71 related repo tests pass on a headless build; `sdl_thread` fails identically on the
  unmodified headless build. Not checked: Melon Sandbox itself on this build, and any SDL/GL build of these changes.
  Zombie children the guest never waits for remain (they hold no memory).

### Closing a game window exits with status 0 (2026-10-24)

- Closing an Android game's window ends with the app killing itself (`Process.killProcess`, SIGKILL). The session
  supervisor already recorded that as state `closed` ("Closed normally" in the library), but `bifrost-emu app.apk` and
  `asgard.py run` still returned the raw 137, which a shell reports as a failure and the managed launcher printed as
  "Managed app exited with status 137". A close after `APP_HOST_CLOSED` now returns 0 and prints nothing; the record
  keeps `exit_code` 137. A SIGKILL without the marker, a crash and `--timeout` expiry still return their real
  statuses. Reported as exit code 127; the code paths here only produce 137 for a close, so the 127 itself was not
  reproduced (127 comes from a package or Asgard that cannot be found, `Source/System/Android/Package`).

### Window stats overlay: cleaner layout and real GPU data (2026-10-24)

- The overlay panel is now aligned rows with a meter each for CPU, GPU, VRAM and RAM, thin rules between sections
  and a dim footer, instead of a dense block of text; window size and frame count are gone. Rendered offscreen and
  looked at over bright and dark backgrounds; not yet seen on a live window.
- GPU readings were missing because the GPU was only identified from a GL context current on the presenting thread,
  and the lookup gave up after four frames. It is now found from the DRM node the process holds open (fdinfo), so
  usage, temperature and VRAM appear without a context. amdgpu's own counters give whole-GPU usage and VRAM; other
  drivers fall back to the kernel's per-process `drm-engine-*` times (this process's share). On this machine's AMD GPU
  both usage paths agree (about 20 and 24 percent for a running game against the whole GPU). Other drivers are
  untested on hardware; NVIDIA's proprietary driver is still unsupported (it needs NVML).

### Window stats are opt-in, with an in-window overlay and layout modes (2026-10-24)

- Window stats were on by default and filled the window title. They are now **off**: a window shows only the game's
  own title. `--window-stats` turns them on; `--window-stats-mode 1|2|3` (or `minimal|normal|overlay`) picks a layout
  and turns them on: 1 the title statistics, 2 (default) title and an overlay, 3 the overlay only. Per app:
  `window_stats` and `window_stats_mode` (`asgard.py config`, and the library's profile dialog, whose stats checkbox
  now starts unchecked). `BIFROST_WINDOW_STATS_MODE` picks the layout in the environment without turning stats on.
- The overlay is a small translucent panel inside the Android window's top-left corner, on Wayland and X11: the
  emulator name and version, app title, FPS and frame time, CPU and GPU usage and temperature, VRAM, system and
  emulator RAM, and the CPU and GPU names. It is an ARGB layer through the window backend's popup interface (reserved
  id `0xFFFF0001`), so it needs no GL state and takes no input; it refreshes four times a second.
- Readings come from `/proc`, hwmon, thermal zones and DRM sysfs (new `HostSensors`), once a second. Checked against
  `sensors` and `/proc/meminfo` on one AMD CPU and GPU; Intel, ARM, thermal-zone and other-GPU layouts are tested
  against fixture trees only, and NVIDIA's proprietary driver exposes none of these files, so it shows `--`. The
  overlay was checked as an offscreen rendering and through a recording backend, not yet on a live Wayland or X11
  window. SDL, GLFW and Vulkan windows of Linux guests keep the X11-only HUD (with CPU/GPU load lines added; it and
  the stats window need a desktop session, so those lines were compiled but not run); the embedded panel is
  Android-only. Layout numbers 1, 2, 3 follow the order minimal, normal, overlay.
- The desktop HUD helper is the emulator run again (`/proc/self/exe --window-stats-ui`). A native window no longer
  starts it (it draws its own overlay), and a helper never starts another (`BIFROST_WINDOW_STATS_HELPER`): a test
  binary that linked this code once re-ran itself without end and exhausted the machine. The tests that can reach
  it now run under a process and memory cap.

### Android: packages whose manifest has a backslash install again (2026-10-24)

- Installing Melon Sandbox (an XAPK) stopped with `Invalid \escape: line 1 column 4 (char 3)`. Its manifest has
  `android:pathPattern=".*\.melsave"`, and `android_preflight.xmltree_nodes` decoded AAPT2's `(Raw: "...")` text with
  `json.loads`. AAPT2 prints that value verbatim between the quotes without escaping (`tools/aapt2/Debug.cpp`, AOSP
  `android-15.0.0_r1`), so any regex path pattern, and any value containing a backslash, failed every install. The
  value is now taken literally. `test_android_preflight.py` fails on the old parser with the same error; the real
  package then installs into a scratch state root (2 signed APKs, 22 ARM64 libraries). Installed copies under
  `$PREFIX/share/bifrost/asgard` need `make install-asgard` to pick this up. Not checked: whether the game runs.

### Android: images without a `linker64` interpreter run instead of ending the emulator (2026-10-24)

- A Subway Surfers run on an Ubuntu 25.10 VM ended in Play services with a failure about `linker64` and a program that
  was not Bionic-linked. The log was not available here, so the exact program is unconfirmed. What was reproduced:
  `--android-runtime` and `execve` under it threw `Android runtime bootstrap requires a Bionic linker64 PT_INTERP` for
  every AArch64 image whose PT_INTERP is not `/system/bin/linker64` or the APEX `linker64`, which kills the guest
  process. That covers statically linked Bionic executables and `linker64` itself (`linker64 PROGRAM ARGS`, the idiom
  for running a binary from app data). The kernel runs an image without PT_INTERP itself with `AT_BASE` 0, and
  `linker64` expects exactly that (`__linker_init` locates itself from `AT_PHDR` when `AT_BASE` is 0; AOSP
  `android-15.0.0_r1`). Both loaders now do this; any other interpreter still fails, with an error naming the program
  and the interpreter it asked for.
- `Scripts/Android/test_android_bionic.sh` gains a section (JIT and interpreter): a freestanding static image as the
  bootstrap program, `linker64` as the bootstrap program, and both through `execve` from a Bionic process. It fails on
  the previous binary and passes now; the 12-run bootstrap matrix still passes. The static image has no libc, so this
  tests the loader contract, not a full static Bionic executable.
- Not fixed or checked: Hungry Shark World's black screen on the same VM (no log; host GL/EGL differences are the
  suspect), and whether this is what the VM hit.

### Memory: smaller JIT bookkeeping, small per-thread caches, no Play Store for billing (2026-10-24)

- Battle Cats used 5.25 GiB PSS over five Android runtimes; guest memory was about 1.1 GiB. The rest was mostly JIT
  code (1.4 GB, all live) and live host heap. A new `[JIT] metadata MiB:` stats line attributes the per-block heap.
  `BlockEntry` shrank from 232 to 160 bytes (fields grouped by size, 32-bit code offsets), MT keeps no back-reference
  index, and the per-edge slot map is gone (an edge records its slot). A 29,638-block MT fixture went from 658 to
  468 bytes per block. Per-thread inline dispatch caches start at 16 KiB and grow to the previous 512 KiB only after
  evicting one target per set (the game has ~200 threads). Generated code is unchanged.
- The Play Store companion's billing service is no longer bound (in-app purchases are not offered): it had started a
  ~370 MiB runtime per game; games now see billing as unavailable. Cached helper processes stop after 60 s with no
  service, provider reference or receiver (not yet observed to fire in a game).
- Battle Cats with both: 4.41 GiB peak (runs of different length; indicative). New `jit_dispatch_cache_growth`. Not
  addressed: JIT code size, the game's remaining non-JIT heap (~500 MiB), why the WebView service stays alive.

### `--guest-ld`: threads the emulator creates no longer corrupt the heap (2026-10-24)

- neverball under `--guest-ld` aborted within seconds with glibc "malloc(): unsorted double linked list corrupted"
  (5 of 5 runs). Threads the emulator creates itself (SDL_CreateThread, the audio pump, the SDL filter worker) must
  clear glibc's `__libc_single_threaded`, as `pthread_create` does; the address was only known to the built-in linker,
  so under `--guest-ld` the flag stayed set and malloc ran without its arena locks on two threads. The emulator now
  reads the symbol from the libc the guest `ld.so` mapped (`GuestLibcSymbol`) on first use, and stores exactly the
  char byte (the clone path stored four). Found with a fixture of two threads mallocing at once (crashed 3 of 3 under
  `--guest-ld`, passed under the built-in linker), then `test_dyn_sdl_thread_malloc`; neverball survived 40 s in two
  of three runs afterwards and was closed cleanly in the third. Both full suites pass 358/358. Not checked: other
  games under `--guest-ld`; supertux2 does not start there (its rootfs `libcurl-gnutls` wants glibc 2.43) and
  crashes under the built-in linker as well (not caused by the loader precedence change).

### Debian/Ubuntu package (2026-10-24)

- `debian/` builds `bifrost-emu_2.0.0~alpha.2_amd64.deb` (`make deb`): the binary in `/usr/bin`, the sample config, the
  project changelog, and the rootfs setup scripts in `/usr/share/bifrost/setup` (with the AArch64 `toybox` they install as the
  rootfs shell). `bifrost-emu --setup-rootfs` now also runs from an installed package, using a copy of those scripts in
  `~/.cache/bifrost/setup`. Asgard is not in the package.
- A second package, `bifrost-emu-asgard`, holds Asgard's tooling (the Android scripts, adapter and launcher sources, headers, and the
  GL registry the adapters are generated from) and one command, `asgard-setup`. It copies the tree to `~/.cache/bifrost/setup`,
  downloads and checks the pinned Android pieces, builds the adapters and launcher, provisions ART and the framework, fetches
  microG and runs `install-asgard.py`. The Android system image, ART, the framework and microG are downloaded on first use, not
  shipped. In a clean Ubuntu 25.10 userland both packages installed and `asgard-setup` completed (ART 532 files, framework 1,053
  files, install 1.1 GB, a second install a no-op, `asgard compat` runs); no Android app was run there. `install-asgard.py` no
  longer crashes when `git` is missing or the tree is not a checkout (the revision stamp is optional).
- Built and tested in a clean Ubuntu 25.10 userland (gcc 15.2, SDL 3.2.20, ffmpeg 7.1): the source compiled there for the first
  time; the installed package ran `--version`, an AArch64 `toybox`, `--setup-rootfs` (toolchain download and rootfs build),
  and dynamically linked glibc and musl hello programs, also under `--guest-ld`. Package builds set their own `CXXFLAGS`, which
  replaces the Makefile's default flags, so `debian/rules` passes the project's flags after the hardening ones (and turns LTO
  off). `test_setup_rootfs.sh` covers the packaged-scripts path.

### Android provisioning on a fresh Ubuntu machine (2026-10-24)

- Found by the first run on an Ubuntu 25.10 VM. `fetch-android-package-tools.py` failed with HTTP 404: it asked Google's
  `android-15.0.0_r1` tag for `Tools/linux/lib/d8.jar` and `apksigner.jar`, which live under lowercase `tools/`; this machine
  already had the files, so it never fetched them. With the corrected paths both match their pinned SHA-256 (checked against a
  fresh download into an empty tree).
- `lpunpack` is not packaged by Ubuntu 24.04, 25.10 or 26.04 (only `simg2img`), so ART, framework and media provisioning could
  not run there. `Tools/Android/android_super.py` now unpacks the dynamic partitions (liblp metadata, checksum-verified, linear
  and zero extents). All five partitions of the pinned image are byte-identical to `lpunpack`'s, and ART (532 files), framework
  (1,053) and media (154 libraries) provisioning pass their pinned inventories with `lpunpack` absent from `PATH`.
  `test_android_super.py` covers it with a synthetic image.
- Not an error: `clang`/`lld`/`libsdl3-dev` must be installed for the Android steps (the VM bundle's steps now say so).

### `/proc/<pid>/status` is a complete status file (2026-10-24)

- For a task the guest debugger knows (every process in the fork family, including the app itself), `/proc/<pid>/status`
  was the debugger's eight-field summary (about 150 bytes: no `Threads`, `VmRSS`, signal masks, `Seccomp`, ...). It is now the
  same complete text as `/proc/self/status` with the debugger's name, state, ids, tracer and credentials filled in
  (`Yggdrasil::proc_status_text`). Found while tracing Umamusume's anti-tamper thread, which reads `/proc/<own pid>/status` every
  100 ms and then kills the app (SIGKILL, exit 137, about 10 s in). **This did not stop that kill**: with the full file the
  game still ends itself at the same point, so the check that fails is something else. `test_proc_pid_status` covers the file.
- **Orphans see parent 1.** (The parent pid is taken in the parent before the fork; recording it in the child raced with a parent
  that exited first and failed `test_orphan_ppid` once in a full run.) `getppid()` and `/proc/self/stat` reported the host's adopter (a session manager or subreaper, pid 1283 here)
  once a forked process's parent had died; a guest orphan now sees parent 1, the guest's init, as on Linux and Android
  (`Yggdrasil::process_ids` compares against the parent recorded at start). `test_orphan_ppid` fails on the previous binary.
- **`/proc/self/stat` has real resource fields.** State, CPU times, nice, thread count, start time and resident size come from the
  host process (the guest is one), and `vsize` from the guest's mappings; they were `R` and zeros. `test_proc_pid_status` checks them.
- **`/proc/self/mem` and `/proc/self/pagemap` are the guest's.** `open("/proc/<own pid>/mem")` failed with ENOENT and pagemap reads
  came from the host's page table (`ProcMemoryNode` now serves both over the guest's memory: mem reads and writes it, EIO where
  unmapped; pagemap reports present, file-backed and exclusive flags with the frame number hidden). Umamusume opens both right before
  it starts forking helpers; with them fixed its self-destruct helper (SIGKILL, exit 137) no longer runs and the app instead exits
  with status 0 about 8 s in, after a forked child that stats `/proc` and `/proc/%d` exits with code 142. `test_proc_mem_pagemap`
  passes natively and in the emulator and fails on the previous binary.
- **Umamusume still does not run (fixed 2026-10-26, see the fcntl entry above).** Its anti-tamper code forks a helper, which forks a monitor that kills the helper,
  waits for it to vanish with `kill(helper, 0)`, reads `/proc/<own pid>/stat` and then kills the app. That self-destruct sequence
  only completed after `4dfec242` made `kill(pid, 0)` honest (restoring the old behaviour once let the game run; it was reverted
  because it hangs every `kill -0` polling loop). The status, orphan, `stat` and memory-file fixes above changed the outcome from
  SIGKILL to a clean exit about 8 s in; which environment check the game still fails is unknown. Checks seen before the exit:
  its own library, `/proc/self/maps` and `environ`, the three `libc.so` paths, `/proc/<pid>/status`, `libart.so`, pagemap, `mem`, and a
  forked child that stats `/proc` and `/proc/%d`.

### Rootfs profiles and a game-library rootfs (2026-10-24)

- Named rootfs profiles: `install-rootfs.sh --profile NAME` installs to `<data>/rootfs.d/NAME`; `--rootfs-profile NAME`,
  `BIFROST_ROOTFS_PROFILE` and `[paths] profile` select it for libraries (no path sandbox), `--rootfs-list` shows the
  installed ones, and an unknown profile is an error naming the places searched. `--rootfs`/`BIFROST_ROOT` still wins.
- `--games` fetches the libraries games need (OpenAL, SDL2_ttf, Vorbis, libpng, libjpeg, libcurl, ...) from pinned Debian
  trixie arm64 packages, checked against the `Release`/`Packages.xz` hashes, leaving out the C runtime and the host-backed
  libraries. Motivation: dhewm3 run without the development rootfs crashed at OpenAL setup, because the rootfs found had no
  OpenAL and the emulator's 29-function OpenAL stub left `alcIsExtensionPresent` and others unresolved. With a `games`
  profile dhewm3 ran 120 s under both the built-in linker and `--guest-ld`, with no crash. `test_rootfs_profile.sh` (14
  checks, no network) and the discovery unit test cover profiles; `fetch-game-libs.py` needs the network and is not in
  the suite (its resolver output was checked with `--list`, and the downloaded libraries by the dhewm3 runs).

### `--guest-ld`: emulator-created threads get their TLS from the guest ld.so (2026-10-24)

- A thread the emulator creates itself (SDL_CreateThread, the audio pump, the SDL filter worker) had its TLS laid out
  from the built-in linker's objects, which under `--guest-ld` do not include the libc the guest `ld.so` loaded: the
  block lacked libc's TLS images, so locale-dependent calls died (`strtod` asserted "decimal_len > 0" in an SDL thread).
  `Emulator::allocate_thread_tls_` now calls the guest `ld.so`'s `_dl_allocate_tls` (found by `GuestLibcSymbol`) on a
  throwaway vCPU and uses the block it returns, with the real DTV and TLS images. Without a glibc `ld.so` (musl) it
  keeps the built-in layout. `test_dyn_sdl_thread_malloc` now also calls strtod, ctype and printf in the SDL thread
  (fails with the old layout, passes with both linkers); both full suites pass 358/358; neverball and dhewm3 ran
  without errors under `--guest-ld`. Not covered: musl `--guest-ld` threads, which keep the old layout.

### `bifrost-emu --setup-rootfs` (2026-10-24)

- One command to install the guest rootfs: `bifrost-emu --setup-rootfs [--system|--prefix DIR|--full|--no-fetch|--uninstall]`
  runs the checkout's `install-rootfs.sh` and returns its status (127 when the executable has no checkout beside it).
  The "no rootfs found" message now points to it. It is a front end: the toolchain download and rootfs build
  stay in the scripts. `test_setup_rootfs.sh` covers install, a flag-free run from the installed layout, uninstall
  and the 127 case.

### Host GL thunks beat a discovered rootfs's Mesa (2026-10-24)

- With `./rootfs` next to the executable, `gles_*` and `wayland_*` programs loaded the rootfs's real AArch64
  `libEGL.so.1` instead of the host GL thunk and crashed. The loader fell back to the thunk only when the library
  file was missing or not AArch64; it now prefers the thunk for GL/EGL/GLES/Wayland/gbm/Vulkan libraries found in
  the rootfs or system directories. Program-bundled copies (RUNPATH/RPATH, `LD_LIBRARY_PATH`) and Android system
  libraries are unchanged. Checked with the loader trace on `test_gles_contexts`; the windowed tests were not rerun.

- **Test runner.** `run_tests.sh --filter` no longer reports "relative guest write escaped the root" when the
  sandbox tests were filtered out; the sandbox fixture and its post-checks run only if one of them is selected.

- **glibc thread-stack cache.** Overlapping threads with 8 MiB stacks overflow glibc's stack cache, which frees
  stacks through the versioned `_dl_deallocate_tls@GLIBC_PRIVATE`; the shim overrode only the unversioned name, so
  the real ld-linux version ran and called a NULL `__rtld_free`. Both names now map to the shim
  (`test_dyn_thread_stack_cache`).

- **Shell prompt.** The rootfs `/etc/profile` sets `PS1='\h:\w\$ '`, so toybox `sh` shows the host and working directory
  instead of a bare `$ ` (`\u` printed a blank in toybox, so it is not used). Existing rootfs installs keep the old
  profile until `install-rootfs.sh` is rerun.

### Real-world shell fixes found by differential testing (2026-10-24)

A differential run of BusyBox `ash` scripts against native Linux (and single BusyBox processes against `qemu-aarch64`)
found these; each has a regression test.

- **`mkdir -p` and trailing slashes.** `mkdir a/` and every BusyBox `mkdir -p` failed with ENOENT, because path
  splitting turned `a/` into an empty name; `/` and direct children of `/` (`mkdir -p /tmp/x/y`) failed the same
  way. Trailing slashes are now stripped, with the Linux rules kept where they differ: `unlink("file/")` and
  `rename("file/", ...)` are ENOTDIR, creating a symlink, link or node at `"x/"` is ENOENT.
- **Signals to yourself.** `kill(getpid(), SIGUSR1)`, `kill(0, ...)`, `tgkill` and `tkill` with an installed handler
  returned their first argument (so BusyBox reported "can't kill pid 1") and called the handler with signal 0: the
  result was written after the handler frame had been built. `raise()` and `pthread_kill` were unaffected.

- **The guest's environment.** Without a sandbox the guest always got a fixed environment (`HOME=/root`,
  `TERM=linux`, `PATH=/tmp/aarch64-bin:...`, no custom variables) instead of the caller's. It now gets the caller's
  own, as under qemu-user: `HOME`, `TERM`, `LANG`, `PATH` and anything else (`DEBUG=1 bifrost-emu prog` works,
  `cd $HOME/dir` stops failing, colour and terminal handling follow the real `TERM`). `LD_*`, `BIFROST_*` and `_` are
  not passed, `PATH` and `HOME` get a default only when missing, and `PWD` names the real directory. The block is
  read from `/proc/self/environ`, because sdl2-compat adds `SDL2_COMPAT` and `SDL3_VERSION` to the emulator's own
  environment before `main`. Programs in a `--rootfs` sandbox keep the curated environment.
- **`getcwd` after `cd` through a symlink.** `chdir` recorded its argument text, so `cd link; pwd -P` printed `link`;
  it now records the real directory.
- **`execve` rewritten** (`Process/Exec.cpp`): it ignored its `envp` argument, so `FOO=bar cmd`, `export` and
  `PATH=... cmd` never reached any program started from a shell, and it truncated arguments at 4 KiB. It now passes
  exactly the environment it was given (a NULL `envp` is empty) and arguments up to 128 KiB; follows `#!` scripts
  (BusyBox ran none, "applet not found"); returns ENOENT, EACCES and ENOEXEC like Linux; updates `/proc/self/exe`
  and `/proc/self/maps` for the new program; and gives `AT_RANDOM` real entropy (it was all zeros, so stack
  canaries in every program started from a shell were predictable). The old code answered a **missing** file by
  re-running the current program under the missing name, which made any `execvp` over a `PATH` with an early
  missing directory (`env`, `make`, `xargs`) run the wrong program, and made a non-multi-call program exec itself
  in a loop. That redirect now applies only to existing foreign ELF files and only when the running program is a
  multi-call binary (BusyBox, toybox). Android's exec branch keeps its previous checks.
- **`posix_spawn`, `system()` and `popen()` failed for every C program.** Both libcs start the child with
  `clone(CLONE_VM|CLONE_VFORK)`, which was refused with ENOSYS (musl's plain `vfork()` already worked, glibc's did
  not). It now runs as a copy-on-write fork on the caller's stack. Differences from a real `vfork`, documented in
  the code: the parent is not suspended, and the child's writes are not visible to it, so with glibc a missing
  program returns 0 from `posix_spawn` and the child exits 127 (musl returns ENOENT through its pipe).
- **Resource limits.** `getrlimit` answered "unlimited" for everything and `setrlimit` did nothing: `ulimit -n`
  printed `unlimited`, `ulimit -n 64` had no effect, and anything sizing itself by the descriptor limit saw infinity.
  The guest now has its own limit table seeded from the host's (NOFILE 1048576, STACK 8 MiB, as qemu-user reports),
  inherited by fork and kept across exec; `setrlimit`/`prlimit64` change only that table, validate (EINVAL, EPERM,
  ESRCH) and `RLIMIT_NOFILE` is enforced (EMFILE).
- **`kill(pid, 0)`** succeeded for any pid, so `kill -0 $pid` loops waiting for a process to exit never ended; it now
  reports ESRCH or EPERM like Linux.
- **Programs started by a shell ran about 70 times slower.** A fork child inherits a disabled copy of the parent's
  JIT and `execve` never switched it back on, so every command a shell launched ran in the interpreter: sorting
  100,000 numbers took 150 s through `ash` against 2.2 s run directly (and 119 s with `--no-jit`). `execve` now gives
  the new image a fresh JIT, and the preemption ticker is restarted in a fork child so an exec'd multi-threaded
  program can be preempted. Results are unchanged (a pipeline's checksum matches the host's); Android's exec branch
  and `--no-jit` are unchanged.
- **`FD_CLOEXEC`** was neither tracked nor honoured: descriptors opened with `O_CLOEXEC` (or `F_SETFD`,
  `F_DUPFD_CLOEXEC`, `pipe2`, `dup3`, sockets, `MSG_CMSG_CLOEXEC`...) stayed open in the new program, and
  `F_SETFD` changed the host descriptor shared by every `dup`. The flag is now kept per guest descriptor and
  `execve` closes flagged ones (not in the Android branch).
- **`signalfd`** returned the raw host fd to the guest, so reads failed; it is registered like other descriptors.

### `getcwd` reports the real directory without a sandbox (2026-10-24)

A program run without `BIFROST_ROOT` always saw `/` as its working directory, though its relative paths resolved
against the real one. `ls` worked, but BusyBox's `cd dir` builds `getcwd() + "/dir"` and failed with "can't cd to dir"
(found on a clean Ubuntu VM; toybox's `pwd` printed `/folder` after `cd folder`). The guest cwd now starts as the host cwd
when no sandbox is active; sandboxed programs are unchanged. This long predates the other changes in this release.

### Guest linker with a discovered rootfs (2026-10-24)

`--guest-ld` now works with an installed rootfs found automatically; it used to need an explicit `--rootfs`, which also
sandboxes the program. A library overlay in the VFS answers the guest's read-only opens, stats, access checks and
readlinks of `/lib`, `/lib64`, `/usr/lib`, `/usr/lib64` and `/etc/ld.so.cache` from that rootfs, and only from it: a
host x86-64 library at the same path (CachyOS's `/lib64` is `/usr/lib`) is never offered to the guest, so thunked
libraries such as `libGL.so.1` still get their in-memory stub. Resolution stays inside the rootfs (absolute and `..`
symlinks included); writes, other paths and sandboxed runs are unchanged. The guest interpreter and the thunk-stub
check read through the same opens. The built-in linker remains the default; the guest linker adds about 8 to 15 ms of
startup per run. The rest of this entry is what was checked: see [TESTS.md](../archive/TESTS-history.md#guest-linker-with-a-discovered-rootfs-2026-10-24).

### Installable Asgard (2026-10-24)

`Scripts/Setup/install-asgard.py` (and `make install-asgard` / `uninstall-asgard`) installs a self-contained Asgard
(about 1 GiB: scripts, tools, framework and ART images, adapters, managed launcher, microG) under
`<prefix>/share/bifrost/asgard` with an `asgard` command, and `bifrost-emu app.apk` finds it beside its own `bin/`, in
`$XDG_DATA_HOME/bifrost/asgard`, or in `/usr/local` or `/usr/share`. Running the installer again copies only files whose
size, time, mode or link target changed (`--verify` compares contents), replaces each atomically, removes files the
checkout dropped, and reports an interrupted run. An installed Asgard keeps app state in
`~/.local/share/bifrost/android`; `BIFROST_ANDROID_STATE` selects another directory for every layout. Checkout
behavior is unchanged. See [Install and update](../Players/INSTALL.md#install).

### Running an installed package file skips the installer (2026-10-24)

`asgard.py run FILE` (and so `bifrost-emu FILE`) ran `install` on every launch: signature verification,
`aapt2` inspection and extraction and hashing of every library and asset, only to find at the end that the same
package was already installed. `install` now records the file's SHA-256 (`source_sha256`), and `run` skips the installer
when an installed app with an existing root recorded the same hash. Apps installed earlier are installed once more,
which records it. Reinstalling by `asgard.py install` is unchanged.

### `bifrost-emu app.apk` (2026-10-24)

Giving `bifrost-emu` a `.apk`, `.apkm`, `.apks` or `.xapk` file now installs and runs it through Asgard, like
`asgard.py run`, instead of rejecting it as a non-ELF. Exit status and signals pass through (the process is replaced),
`-d` and `--android-window-plugin` are forwarded, and `BIFROST_ROOT` is dropped. Asgard is found next to the
executable or at `$BIFROST_ASGARD`; a binary installed on its own has no Android tooling and says so. Details in
[ANDROID_APK.md](../Players/ANDROID_APK.md).

### Installable rootfs (2026-10-24)

`Scripts/Setup/install-rootfs.sh` builds a standard rootfs (glibc and musl, about 70 MB) and installs it where
discovery finds it: `--user` (default, `~/.local/share/bifrost/rootfs`), `--system`, or `--prefix DIR`;
`--full` adds the real-world libraries and `--uninstall` removes it. It builds beside the destination and renames
into place, so a failed run keeps the old install. `make install-rootfs` / `uninstall-rootfs` do the same under
`$(DESTDIR)$(PREFIX)/share/bifrost/rootfs` without downloading, and `make install` points to them. Layout and search
order are in [ROOTFS.md](../Development/ROOTFS.md).

### Dynamic programs start without `--rootfs` (2026-10-24)

`bifrost-emu prog` now finds a rootfs for a dynamic program by itself: `<executable dir>/rootfs`,
`<executable dir>/../share/bifrost/rootfs`, `$XDG_DATA_HOME/bifrost/rootfs` (default
`~/.local/share/bifrost/rootfs`), then `/usr/local/share` and `/usr/share`. A discovered rootfs supplies libraries
only; guest paths still resolve on the host, as with `qemu-aarch64 -L`. `--rootfs`, `BIFROST_ROOT` and
`[paths] rootfs` keep their meaning (library root plus path confinement).

- Before this, a musl program outside a checkout with no `--rootfs` ran into a null-pointer crash after "could not
  find libc.so" (glibc worked only through the checkout's bundled toolchain directory). A missing libc is now a
  fatal error that lists the places searched.
- Any native link failure now stops with its reason (exit 1). The loader used to print "falling back to guest
  ld.so" and carry on, but nothing ran the guest linker (`--guest-ld` is chosen before linking, and
  `BIFROST_NO_NATIVE_DYNLINK` before that), so the unrelocated program crashed with SIGSEGV.
- A `[paths] rootfs` in the config file only changed the launch pre-check; it now reaches `BIFROST_ROOT` like
  `--rootfs`. The pre-check error no longer says only static binaries run.

### Thread exit after the guest unmaps its own stack (2026-10-23)

A detached Bionic thread unmaps its stack and TLS block and then calls `exit`. The exit path still
wrote the musl-layout tid word (`TPIDR_EL0 - 0xa0`) and the registered `clear_child_tid` afterwards.
By then another thread could have mapped the freed range, so the late store either zeroed that
thread's TCB or took a host `SEGV_ACCERR` in `Memory::write` (Hungry Shark World crashed this way
in several runs). `munmap` now records that the calling thread freed those words and exit skips
them. `test_thread_exit_unmapped_tls` reproduces it (QEMU passes; the previous binary host-faults).

### Multithreaded JIT overhead (2026-10-23)

- Once a process runs a second vCPU, native code no longer decrements a shared budget at every back-edge, indirect
  branch and loop iteration. It reads a global preemption epoch (advanced by a 1 ms ticker and by every
  invalidation) and returns to the dispatcher when it moves. Forward static edges need no check at all, MT self-loops
  jump straight to their body, and `BL` calls the callee through a revocable cell instead of the helper.
- Measured against `e7ed1b3c`, the cost of an idle second vCPU fell from +21% to +10% on an arithmetic loop, from
  +9% to 0% on a branchy kernel, from +22% to +5% on recursive calls, from +53% to +14% on a byte copy, from +17% to +6% on
  a mutex loop and from +58% to +22% on `malloc`/`free`; single-threaded speed is unchanged. A two-instruction
  loop still pays +35%.
- Signals and exits still reach a thread spinning in native code (about 1.4 ms in a test fixture); the thread loops
  drain them on each tick.
- Fixed: the `simd_minmax` and `simd_pixel` rows in `run_tests.sh` timed out under `--no-jit`.

### Desktop library redesign (2026-10-23)

- The Asgard game library has a new visual design: icon-forward cards with calm tonal Play/Stop
  buttons, a status chip, a version and install-date line and a "last played / running for / last run
  failed" line; consistent rounded icon tiles (padded launcher bitmaps are cropped to fill; games
  without an icon get a fixed-palette tile with their initial); monochrome glyphs drawn by the
  launcher in the palette's colors instead of whatever icon theme or fallback the system supplies;
  cards that stretch to fill the window; a header with a search field, a sort menu, account and
  install buttons that no longer clips its title or placeholder at narrow widths; styled empty,
  no-match, notice, last-session and drag-and-drop states.
- Fixed: the grid computed its columns from the viewport width before the window's layout, so a
  freshly opened or resized window could show two columns and leave over half of itself empty. The
  empty-state hint is no longer clipped to one line.
- Added: double-click/Enter/Space to play, arrow-key navigation, a context menu, drag-and-drop and
  multi-file installation, a Recently-played sort, remembered window size and sort order, and polling
  that slows down when the window is idle and stops while minimized (it used to start a Python process
  every 1.5 s regardless).
- `android_launcher.build()` now builds the window without the single-instance socket or event loop,
  which `show()` adds; the new offscreen `LauncherLibraryTests` use it. Refactoring `show()` briefly dropped
  an import its activation handler needs; the new process test catches that.

### Pixel and media integer NEON forms (2026-10-23)

- Halving add/subtract (`SHADD/UHADD`, `SRHADD/URHADD`, `SHSUB/UHSUB`), rounding shifts (`SRSHR/URSHR`),
  `RSHRN/RSHRN2`, `CMTST`, `CMGT/CMGE/CMLE/CMLT #0`, `MUL .8b/.16b`, `MLS`, `SABA/UABA` and `REV32/REV16`
  compile to inline SSE sequences instead of stepping the interpreter (about 130 ns each, and the block lost the
  vector cache). Found by profiling the English Umamusume client and sweeping the FP/SIMD space against QEMU.
  A pixel-loop fixture with four such ops falls from 1.28 s to 0.07 s. Encodings are native kinds in
  `native_simd.txt` (1,480 to 2,169 QEMU-checked words); `make test-native-simd-helpers` now checks the helper
  bodies the JIT no longer reaches. New regressions: `jit_simd_pixel`, `jit_simd_round`.
- Still interpreted: the saturating family (`SQADD`, `SQSHRN`, `SQRDMULH`, ...), register rounding shifts and
  `CLS/CLZ`.

### Self-loop layout reconcile (2026-10-23)

- `BIFROST_JIT_VERIFY=1` mis-stored a vector register in a loop with more live vectors than XMM slots (`v28`
  received `v27`'s value) because the single-thread back-edge reconciled the demand-slot layout before its
  patchable `jmp`, so the unpatched slot used by replay ran the reconcile and then an exit written for the old
  layout. The reconcile is now emitted out of line and the slot patched to it. Production runs, where the slot
  is always patched, never reached the bad exit; the previous commit shows the same divergence. A 12-accumulator
  loop is unchanged in speed. New regression: `jit_vec_pressure_loop`.

### Native unsigned halfword min/max (2026-10-23)

- `UMAX`/`UMIN` `.4h`/`.8h` were interpreted one instruction at a time (about 130 ns each, and the
  block could not use the vector cache). They now compile to `pminuw`/`pmaxuw` on SSE4.1 hosts.
  Found by profiling the English Umamusume client and confirmed with a pixel-loop fixture
  (1.38 s to 0.64 s with two of its four interpreted ops removed). New regression:
  `Tests/Unit/jit_simd_minmax.c`.

### Per-process Android compatibility defaults (2026-10-23)

`FrameworkCompatibility` now initializes ART's target SDK and disabled compatibility changes for each app process
before `Application` creation, using the image's `etc/compatconfig/*.xml` metadata (`enableSinceTargetSdk`,
`enableAfterTargetSdk`, disabled-by-default). Main apps and service children use their own `ApplicationInfo`; a child no
longer inherits the game's target SDK. Before, the default delegate enabled every queried change, so microG's API-29
processes got `ENFORCE_READ_ONLY_JAVA_DCL`, which applies only to API 34+ targets.
`FrameworkCompatibilityTests` run real ART VMs targeting API 29, 33, 34 and 35 in both engines. Only the metadata in the
provisioned image is implemented, not `system_server`'s per-package overrides, and no hardware attestation or Google
verdict is supplied. A later approved Japanese Uma restart got a nonempty integrity token from Phonesky with no
writable-DEX exception; that is API success, not acceptance by the game.

### Child service routing (2026-10-23)

Service children now send start, stop, bind, unbind, peek and stop-self requests over the authenticated Binder
controller to the session parent, which alone holds the host process-supervisor capability. The controller checks the
child's key, Binder PID and UID, then resolution checks package, user, export status and permissions (cached service
records included). Isolated callers cannot start or bind other services, and a dead child releases its bindings. This
lets nested clients such as Phonesky call microG's DroidGuard. `FrameworkServiceRoutingTests` run three supervised
processes under real ART and Binder headlessly; real isolated-process lifecycles, sticky restarts and the full
background-execution policy are not covered.

### ART cache scope (2026-10-23)

The compiled-code cache is keyed by its compilation inputs only (`managed/dexopt.json`): framework/ART image identity,
APK contents and location, boot classpath, class-loader context, ART properties, compiler filter and reference profile.
Launcher, microG, media routing and unrelated property changes, `ro.kernel.qemu` included, no longer invalidate it.
Runtime replacement carries verified artifacts forward, older records migrate only when their original key still
matches, and an unchanged failed compile is not retried. The compiler is mocked in the cache tests; a separate
headless app compiled with the real `dex2oat64` ran from the retained odex in JIT and interpreter modes.

### Asgard app profiles and startup visibility (2026-10-23)

- The launcher's app settings open a compatibility profile editor: window stats, Back key, network mode, the bundled
  Android API and an emulator-flag selector (Runtime default, Off, On) with an editable property list.
- `asgard.py config APP property.NAME VALUE` saves per-app Android property overrides for managed apps (at most 91
  UTF-8 bytes, no control characters); they survive upgrades and runtime reprovisioning and rebuild the generated
  runtime at the next start without touching app data.
- `install --allow-downgrade` (`-d`; also `run FILE -d`) installs an older version. The signer must still match and every
  signature and integrity check still runs; saves are kept and are not converted to the older schema.
- A starting session shows its current preparation step (file verification, media, runtime, optimization, launch) with
  a running clock, and Open full log opens the preparation log until the game writes output; Uma had sat in
  preparation for about 108 seconds with a frozen display.

### Managed Activity orientation (2026-10-22)

The top Activity's requested orientation now controls the SDL window in play mode (portrait, landscape, release;
`BEHIND` inherits the next Activity), with display rotation, bounds and configuration published through the resize path.
Fixed-size apps keep their panel dimensions with the axes swapped. Before this, the request was stored and never
applied, which held Uma Global's `Screen.WaitDeviceOrientation` coroutine on its cover art. An approved live run
advanced past the cover art; gameplay and Google sign-in were not tested. Physical sensor rotation and Activity
recreation are not implemented.

### Remote Activity results (2026-10-22)

A remote Activity (microG's sign-in window) returns its result through the authenticated process host as soon as it is
destroyed (`activity_finished`), instead of waiting for its service processes to go idle. Waiting left Global Uma paused
behind a black microG window after cancellation. Process exit remains the fallback for crashes and older launchers.

### Guest ptrace (2026-10-22)

The unconditional `ptrace` EPERM is replaced by cooperative tracing of an emulator's fork family: TRACEME, ATTACH, SEIZE,
INTERRUPT, CONT, DETACH, SINGLESTEP (one interpreted instruction, then back to the JIT), PEEK/POKE, GETSIGINFO,
GETREGSET/SETREGSET for AArch64 GPR, FPSIMD and TLS, EXITKILL, `wait4`/`waitid` stops, and TracerPid in
`/proc/<tid>/status`. No host debugger is attached and no host register state is exposed. Syscall tracing,
fork/clone/exec event options, hardware debug registers and unrelated emulator processes are unsupported;
`BIFROST_PTRACE_TRACE=1` logs requests. `test_ptrace` matches native Linux on the portable checks and runs the AArch64
register and stepping checks in every Bifrost engine. Global's forked self-debugging child (a concrete startup
blocker) now attaches and reaches Application creation; the same run later fails in surface preparation, so
rendering and gameplay are unverified.

### Procfs inode identity (2026-10-22)

Synthetic procfs nodes now report the directory-entry inode from path stat, descriptor stat, relative directory-fd stat,
`AT_EMPTY_PATH` and `statx`, as one file should; path stat returned the host proc inode and a descriptor the backing
memfd's. A loader integrity check in Global compared `/proc/filesystems`' entry inode with `newfstatat`. `/proc/self/exe`
keeps its own path. `test_proc_rewind` passes on native Linux and every Bifrost engine mode; SysFS/DevFS identity and
procfs `d_type` constants are not changed.

### Crash reports name the library (2026-10-21)

- With `--debug fault` (`BIFROST_FAULT_TRACE`), a guest fault now also prints the mapping, file and
  file offset (or the `[anon lo-hi rwx]` range) of the faulting PC and of the return address, and for
  a jump to address 0 the eight instructions before the caller. `BIFROST_TRACE_UNIMPLEMENTED=1` reports each
  syscall that ends in ENOSYS and each ioctl request that ends in ENOTTY, once, with its caller (Binder's
  `BINDER_ENABLE_ONEWAY_SPAM_DETECTION` is one that every app triggers and libbinder ignores). `BIFROST_TRACE_MMAP` lines say who
  called `mmap`. Found with the global Umamusume build, whose loader called a null `__errno`
  pointer because the runtime lacked Android's standard Bionic compatibility links.

### Bionic compatibility paths (2026-10-21)

- Bootstrap, ART and framework provisioning now retain `/system/lib64/libc.so`, `libm.so`
  and `libdl.so` as links to the canonical APEX libraries. Verified cached ART/framework
  roots gain the links and updated inventories; managed roots refresh on their next start.
  Tracing global Umamusume confirmed that restoring these paths resolves `__errno` and
  removes its initial null-call crash. Later startup and gameplay remain unverified.
  See [runtime evidence](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#bionic-compatibility-paths-2026-10-21).

### Signal queries and fork-child shutdown (2026-10-22)

- Permit read-only SIGKILL/SIGSTOP disposition queries, matching Linux and
  Bionic's spawn requirements. Fork children start with empty private futex
  queues and terminate `exit_group` without tearing down copied host display
  resources. Focused signal/fork fixtures pass against QEMU and all engines;
  existing process/signal/futex/exit checks pass 10/10 in each engine.
  Global Umamusume now gets past the child-exit hang, requests HOME and exits
  127; the reason for that app-requested termination remains unconfirmed.
  See [the trace](../archive/ANDROID_RUNTIME-history.md#global-umamusume-after-the-null-call-fix-2026-10-22).

### Play Games profile creation is a user choice (2026-10-21)

- Play Games sign-in fails with HTTP 404 on `games/v1/players/me` when the account has no Play Games
  profile; microG would create one but its setting is off. `asgard.py google games-profile
  on|off|status` stores the user's choice (default off, with a notice) and every app root gets it
  before its session starts. Nothing changes unless the user turns it on. See
  [Play Games sign-in answers 404](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#play-games-sign-in-answers-404-2026-10-21).

### AudioTrack playback and shared-memory futexes (2026-10-21)

- Native `AudioTrack` clients play: `media.audio_flinger` implements `createTrack` for linear PCM
  streaming tracks, with the shared control block and ring in a memfd and a native server
  (`audio_track.c`) that feeds the host engine through one AAudio callback stream per track.
  Umamusume's FMOD logged about 60 `AudioTrack` failures and now none. See
  [AudioTrack playback](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#audiotrack-playback-2026-10-21).
  Not yet: static (shared-buffer) tracks, kernel timestamps, rate changes after creation.
- Fix: a futex on a MAP_SHARED file mapping (memfd, ashmem, file) is now a host futex, so a wake
  through another mapping of the page, in the same process or another, reaches the waiter. The
  in-process table keyed words by guest address and never delivered it (`futex_shared_memfd`).
- `BIFROST_NO_SHARED_FUTEX=1` turns the host-futex path off for A/B tests. `make all` no longer fails to refresh
  the root `bifrost-emu` while a broker has it open (copy, then rename), which had left it stale.
- `media.metrics` is a stub service; native `LogItem::record()` no longer waits 5 s, twice, per track.

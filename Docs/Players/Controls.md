# Use a controller and adjust the picture

[All guides](../README.md) · [Install a game](ANDROID_APK.md) · [Keep your saves](Saves.md)

## In the library

Move with the left stick or D-pad. Press **A** to choose the highlighted action or **B** to go back.
These names use the Xbox layout. On a PlayStation pad, the bottom button is **Cross**.

- **Start** opens the library menu. Choose **Install APK…** to add a game or **Desktop layout** to search.
  For the full-screen view on a desktop, choose **Gamepad layout** there.
- **Y** opens the selected game's menu. **Select/View** opens and closes its last session when one is available.
- In the desktop layout you can reach every button too: down from a game goes to its own buttons, and up from the top row goes to the
  search box and the buttons beside it.
- To change a setting in the gamepad layout, open **Settings**, pick a tab with **LB** and **RB**, and move up or down
  to the row. Use **Left/Right** to change a choice or **A** to flip a switch. **Start** saves. **B** cancels.
  In this screen **Y** restores defaults instead of opening the menu.
- A mouse works there too. Click a row to change it, or click the arrows beside its value.
- To change what a game is told about its phone, open the **Compatibility** tab and choose **Add a device property…**. On a Steam Deck, hold
  **STEAM** and press **X** to type.

## Play a touch-only game

If the pad works in the library but the game expects a tap, try this **in the game**:

1. Press **Start + Select** together. A touch cursor should appear.
2. Move it with the **left stick** and press **A** to tap. Hold **A** and move the stick to drag.
   Hold **X** to keep a second finger in one spot. For finer movement, hold the **left trigger**.
3. Press **Start + Select** again to return to regular gamepad input.

The cursor hides after four seconds. Move the stick to bring it back.
Still no cursor? Check the game's **Settings → Controller** in Asgard, save and restart the game.

- **Auto** lets you switch between the two modes with the shortcut.
- **Touch cursor always on** starts with the cursor.
- **Gamepad only** gives Start and Select to the game. The cursor and recording shortcuts won't work.

## Vibration

Your controller vibrates when an Android game shakes it, and also when the game would make a phone vibrate. You don't have
to turn anything on. If you don't like it, look for a vibration switch in the game's own settings.

If you feel nothing, the game may not use vibration, or it may be off in the game. The controller also stays still while another
window has the focus.

## Scroll and zoom with the mouse wheel

The wheel **scrolls in apps**, such as a browser, and **zooms in games**. Hold **Ctrl** for the other one, and **Shift** to go sideways.

To change it for one app, open its **Settings** in Asgard and set **Mouse wheel**. If a game's lists ignore the wheel, try
**Drags one finger**.

## Fix the picture

Press **F11** in the game to enter or leave fullscreen. For other changes, open the game's **Settings**
in Asgard, save and restart the game. Try one change at a time.

- **Stretched image:** set **Window** to **Keep the app's shape**. Black bars can appear when the shapes differ.
  Move the pointer onto the picture to zoom or pan with the mouse wheel. Scrolling over the black bars does nothing.
- **Slow at fullscreen:** try a lower **Resolution**. This changes how much the game draws, not the size of your window.
- **Uneven motion:** try **Frame rate → 60 Hz**. This changes the refresh rate the game sees,
  not your monitor's settings. Switch back to **Match the display** to undo it.

To undo one change, put that setting back. **Restore defaults** resets the whole profile when you save.
You don't need to clear game data.

## See how a game runs

Press **F10** in the game to show or hide the performance figures, such as the frame rate. To have them on from the start, turn
them on in the game's settings.

To record how a game runs:

1. Press **F9** in the game. On a controller, hold **Select** and click the **right stick**. A small timer shows that it's recording.
2. Play for a minute or two, then do the same again. The result stays on screen for 20 seconds.
   If the game closes or crashes first, the recording is kept, up to its last few seconds.
3. Later, open the game's settings in Asgard and choose **Benchmarks** to see it again. It's a tab on the desktop and a row in the
   gamepad layout. **Copy results** puts the figures on the clipboard, and **Show file** opens the folder with the recording.
   To find out why a game stutters, start with **Shift+F9** instead. The result then also says what held up the slow frames.

To find out whether a change helped, record the same route about three times before and three times after it.
If the game already runs at its limit, such as 60 FPS, look at the processor time per frame instead of the frame rate.
The controller shortcut is off if the game's **Controller** setting is **Gamepad only**. On a Steam Deck, Select is the **View** button.

[Full gamepad reference](../Development/Android/ANDROID_APK_REFERENCE.md#gamepad) · [All settings](../Development/Android/ANDROID_APK_REFERENCE.md#per-app-settings)

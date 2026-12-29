// Host gamepads as Android 15 input devices (android-15.0.0_r1). The host reports each one like an
// Xbox 360 pad (Vendor_045e_Product_028e.kl): KEYCODE_BUTTON_* keys, sticks X/Y and Z/RZ, triggers
// and the d-pad as hat axes. Pads other than Microsoft's press BUTTON_L2 and BUTTON_R2 with their triggers too, as their
// own key layouts have it. This class is the device side InputManagerService and InputDispatcher
// keep on a device (its motors are FrameworkGamepadVibrators'):
//  - InputManager's device list and its change listener (IInputDevicesChangedListener pairs),
//  - an InputDevice per pad (KEYBOARD|GAMEPAD|JOYSTICK, Generic.kcm, the pad's motion ranges),
//  - key repeat and Generic.kcm fallbacks for buttons the app leaves unhandled (B is BACK).
// Axis motion goes to the focused window's input channel (FrameworkWindows), whose ViewRootImpl turns motion
// nothing handled into d-pad keys itself (SyntheticJoystickHandler).
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewConfiguration;
import java.lang.reflect.Method;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Map;
import java.util.TreeMap;

final class FrameworkGamepads {
    // Where a key goes: the focused window or the Activity. `finished` learns whether it was handled, at once or later
    // (a window answers through its input channel).
    interface KeyTarget { void dispatch(KeyEvent event, java.util.function.Consumer<Boolean> finished) throws Exception; }
    private static final java.util.function.Consumer<Boolean> IGNORED = handled -> {};

    // InputReader's sources for a pad: keys from KEYBOARD|GAMEPAD, axes from JOYSTICK.
    static final int SOURCES = InputDevice.SOURCE_KEYBOARD | InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK;
    // The op-3 record's axis slots (BIFROST_GAMEPAD_AXIS_*), from word 20.
    private static final int[] AXES = {MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z,
            MotionEvent.AXIS_RZ, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_RTRIGGER,
            MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y};
    private static final int FIRST_AXIS_WORD = 20;

    // JoystickInputMapper::getCompatAxis: the older axis that mirrors a trigger in motion events and motion ranges, or -1. Unity's
    // Input System reads the triggers only there.
    private static int compatAxis(int axis) {
        return axis == MotionEvent.AXIS_LTRIGGER ? MotionEvent.AXIS_BRAKE : axis == MotionEvent.AXIS_RTRIGGER ? MotionEvent.AXIS_GAS : -1;
    }

    private static final class Pad {
        int id, controller, vendor, product;
        boolean triggerKeys, vibrates;
        String name;
        InputDevice device;
    }

    final FrameworkGamepadVibrators vibrators;
    private final Map<Integer, Pad> pads = new TreeMap<>();
    private final ArrayList<Object> listeners = new ArrayList<>();
    // Made on first use: ManagedLauncher builds this class before the main Looper exists.
    private Handler handler;
    private KeyCharacterMap characterMap;
    // InputDispatcher: the fallback each held key was turned into, and the held key that repeats.
    private final Map<Integer, Integer> fallbacks = new TreeMap<>();
    private Runnable repeat;

    FrameworkGamepads(FrameworkGamepadVibrators vibrators) { this.vibrators = vibrators; }

    // The device every touch names (InputEvent::device_id in Surface.hpp); pads come after it.
    static final int TOUCHSCREEN = 1;
    // Raised with each new display size, which is the touchscreen's X and Y range (TouchInputMapper::configureInputDevice).
    private int touchscreenGeneration = 1;

    synchronized int touchscreenGeneration() { return touchscreenGeneration; }

    // The display has another size: who has the touchscreen's InputDevice drops it, hears onInputDeviceChanged and asks again.
    void touchscreenResized(int virtualKeyboard) throws Exception {
        synchronized (this) { ++touchscreenGeneration; }
        announceDevices(virtualKeyboard);
    }

    synchronized int[] deviceIds(int virtualKeyboard) {
        int[] ids = new int[pads.size() + 2];
        ids[0] = virtualKeyboard;
        ids[1] = TOUCHSCREEN;
        int i = 2;
        for (int id : pads.keySet()) ids[i++] = id;
        return ids;
    }

    // The keys every pad reports (Vendor_045e_Product_028e.kl); one with trigger keys has BUTTON_L2 and BUTTON_R2 too.
    // IInputManager.hasKeys answers from this: Chromium's WebView, in an ad, lists the gamepads on its first hover event and
    // asks each which buttons it has, and an exception out of that kills the app.
    private static final int[] PAD_KEYS = {KeyEvent.KEYCODE_DPAD_UP, KeyEvent.KEYCODE_DPAD_DOWN, KeyEvent.KEYCODE_DPAD_LEFT,
            KeyEvent.KEYCODE_DPAD_RIGHT, KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X,
            KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_BUTTON_THUMBL,
            KeyEvent.KEYCODE_BUTTON_THUMBR, KeyEvent.KEYCODE_BUTTON_START, KeyEvent.KEYCODE_BUTTON_SELECT,
            KeyEvent.KEYCODE_BUTTON_MODE};

    // IInputManager.hasKeys: `exists[i]` says whether the device has key `keyCodes[i]`. False for a device that does not exist
    // (nothing is written then), as InputManagerService answers. The virtual keyboard has every key except the gamepad buttons.
    synchronized boolean hasKeys(int id, int[] keyCodes, boolean[] exists, int virtualKeyboard) {
        if (id == TOUCHSCREEN) {
            java.util.Arrays.fill(exists, false);
            return true;
        }
        final boolean keyboard = id == virtualKeyboard;
        if (!keyboard && !pads.containsKey(id)) return false;
        final boolean triggers = !keyboard && pads.get(id).triggerKeys;
        for (int i = 0; i < keyCodes.length && i < exists.length; i++) {
            boolean pad = triggers && (keyCodes[i] == KeyEvent.KEYCODE_BUTTON_L2 || keyCodes[i] == KeyEvent.KEYCODE_BUTTON_R2);
            for (int key : PAD_KEYS) pad |= key == keyCodes[i];
            exists[i] = keyboard ? keyCodes[i] > 0 && !KeyEvent.isGamepadButton(keyCodes[i]) : pad;
        }
        return true;
    }

    synchronized InputDevice device(int id) throws Exception {
        Pad pad = pads.get(id);
        if (pad == null) return null;
        if (pad.device == null) pad.device = build(pad);
        return pad.device;
    }

    // IInputManager.registerInputDevicesChangedListener: InputManagerGlobal registers one per process.
    synchronized void register(Object listener) {
        if (listener != null) listeners.add(listener);
    }

    // An op-3 device record: word 4 action (1 added, 0 removed), 6 the device id, 7 and 8 the USB ids,
    // 9 the controller number, 10 whether its triggers are keys too (bit 0) and whether it can vibrate (bit 1), 13 the name's
    // length and its bytes from word 14.
    void deviceEvent(long[] e, int virtualKeyboard) throws Exception {
        synchronized (this) {
            int id = (int) e[6];
            if (e[4] == 1) {
                Pad pad = new Pad();
                pad.id = id;
                pad.vendor = (int) e[7];
                pad.product = (int) e[8];
                pad.controller = (int) e[9];
                pad.triggerKeys = (e[10] & 1) != 0;
                pad.vibrates = (e[10] & 2) != 0;
                byte[] bytes = new byte[(int) Math.max(0, Math.min(e[13], 255))];
                for (int i = 0; i < bytes.length; i++) bytes[i] = (byte) (e[14 + i / 8] >>> (8 * (i % 8)));
                pad.name = new String(bytes, java.nio.charset.StandardCharsets.UTF_8);
                pads.put(id, pad);
                if (pad.vibrates) vibrators.add(id);
                System.out.println("APP_GAMEPAD_ADDED " + id + " " + pad.name);
            } else if (pads.remove(id) != null) {
                vibrators.remove(id);
                System.out.println("APP_GAMEPAD_REMOVED " + id);
            } else {
                return;
            }
        }
        announceDevices(virtualKeyboard);
    }

    // Tells every process's InputManagerGlobal the (id, generation) of every device; a pad never changes, so its generation
    // stays 1.
    private void announceDevices(int virtualKeyboard) throws Exception {
        int[] pairs;
        Object[] targets;
        synchronized (this) {
            int[] ids = deviceIds(virtualKeyboard);
            pairs = new int[ids.length * 2];
            for (int i = 0; i < ids.length; i++) {
                pairs[2 * i] = ids[i];
                pairs[2 * i + 1] = ids[i] == virtualKeyboard ? 0 : ids[i] == TOUCHSCREEN ? touchscreenGeneration : 1;
            }
            targets = listeners.toArray();
        }
        // Through the AIDL interface: InputManagerGlobal's listener class is private.
        Method changed = Class.forName("android.hardware.input.IInputDevicesChangedListener")
                .getMethod("onInputDevicesChanged", int[].class);
        for (Object listener : targets) changed.invoke(listener, (Object) pairs);
    }

    // A pad's button: the app first, then its Generic.kcm fallback once the app has finished the key unhandled;
    // held buttons repeat like InputDispatcher's.
    void key(KeyEvent event, KeyTarget target) throws Exception {
        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) startRepeat(event, target);
        if (event.getAction() == KeyEvent.ACTION_UP) stopRepeat();
        deliver(event, target);
    }

    private void deliver(KeyEvent event, KeyTarget target) throws Exception {
        target.dispatch(event, handled -> {
            try { afterKey(event, handled, target); }
            catch (Exception error) { throw new RuntimeException(error); }
        });
    }

    // InputDispatcher::afterKeyEventLockedInterruptable (android-15.0.0_r1): the fallback is latched on the initial
    // down; a key the app handles cancels a fallback in progress; an unhandled one sends its fallback with the same
    // action and repeat count, and its up releases it.
    private void afterKey(KeyEvent event, boolean handled, KeyTarget target) throws Exception {
        int code = event.getKeyCode();
        boolean up = event.getAction() == KeyEvent.ACTION_UP;
        Integer fallback = fallbacks.get(code);
        if (up) fallbacks.remove(code);
        if (handled) {
            if (fallback != null) {
                if (fallback != KeyEvent.KEYCODE_UNKNOWN) cancelFallback(event, fallback, target);
                fallbacks.remove(code);
            }
            return;
        }
        boolean initialDown = !up && event.getRepeatCount() == 0;
        if (fallback == null && !initialDown) return;
        Integer wanted = fallbackKey(code, event.getMetaState());
        // HOME leaves the app on a device; here it would only confuse the Activity.
        if (wanted != null && wanted == KeyEvent.KEYCODE_HOME) wanted = null;
        if (initialDown) {
            fallback = wanted != null ? wanted : KeyEvent.KEYCODE_UNKNOWN;
            fallbacks.put(code, fallback);
        }
        if (fallback != KeyEvent.KEYCODE_UNKNOWN && !fallback.equals(wanted)) {
            cancelFallback(event, fallback, target);
            fallback = KeyEvent.KEYCODE_UNKNOWN;
            if (!up) fallbacks.put(code, fallback);
        }
        if (fallback == KeyEvent.KEYCODE_UNKNOWN) return;
        target.dispatch(new KeyEvent(event.getDownTime(), event.getEventTime(), event.getAction(), fallback,
                event.getRepeatCount(), event.getMetaState(), event.getDeviceId(), 0,
                event.getFlags() | KeyEvent.FLAG_FALLBACK, event.getSource()), IGNORED);
    }

    // InputDispatcher's CANCEL_FALLBACK_EVENTS: the fallback key goes up, canceled.
    private static void cancelFallback(KeyEvent event, int fallback, KeyTarget target) throws Exception {
        target.dispatch(new KeyEvent(event.getDownTime(), event.getEventTime(), KeyEvent.ACTION_UP, fallback, 0,
                event.getMetaState(), event.getDeviceId(), 0,
                event.getFlags() | KeyEvent.FLAG_FALLBACK | KeyEvent.FLAG_CANCELED, event.getSource()), IGNORED);
    }

    private Handler handler() {
        if (handler == null) handler = new Handler(Looper.getMainLooper());
        return handler;
    }

    private Integer fallbackKey(int code, int metaState) throws Exception {
        if (characterMap == null) characterMap = FrameworkKeyboard.gamepadCharacterMap();
        Object action = KeyCharacterMap.class.getMethod("getFallbackAction", int.class, int.class)
                .invoke(characterMap, code, metaState);
        if (action == null) return null;
        int fallback = action.getClass().getField("keyCode").getInt(action);
        action.getClass().getMethod("recycle").invoke(action);
        return fallback == KeyEvent.KEYCODE_UNKNOWN ? null : fallback;
    }

    private void startRepeat(KeyEvent down, KeyTarget target) {
        stopRepeat();
        repeat = new Runnable() {
            KeyEvent last = down;
            @Override
            public void run() {
                if (repeat != this) return;
                last = KeyEvent.changeTimeRepeat(last, SystemClock.uptimeMillis(), last.getRepeatCount() + 1);
                try { deliver(last, target); } catch (Exception error) { throw new RuntimeException(error); }
                handler().postDelayed(this, ViewConfiguration.getKeyRepeatDelay());
            }
        };
        handler().postDelayed(repeat, ViewConfiguration.getKeyRepeatTimeout());
    }

    private void stopRepeat() {
        if (repeat != null) handler().removeCallbacks(repeat);
        repeat = null;
    }

    // A joystick motion from an op-3 record: one pointer whose coordinates carry the pad's axes.
    static MotionEvent motion(long[] e) {
        final long ms = 1000000;
        MotionEvent.PointerProperties[] properties = {new MotionEvent.PointerProperties()};
        properties[0].id = 0;
        properties[0].toolType = MotionEvent.TOOL_TYPE_UNKNOWN;
        MotionEvent.PointerCoords[] coords = {new MotionEvent.PointerCoords()};
        for (int i = 0; i < AXES.length; i++) {
            float value = Float.intBitsToFloat((int) e[FIRST_AXIS_WORD + i]);
            coords[0].setAxisValue(AXES[i], value);
            if (compatAxis(AXES[i]) >= 0) coords[0].setAxisValue(compatAxis(AXES[i]), value);
        }
        return MotionEvent.obtain(e[11] / ms, e[12] / ms, MotionEvent.ACTION_MOVE, 1, properties, coords, 0, 0,
                1f, 1f, (int) e[6], 0, (int) e[5], 0);
    }

    // InputDevice.Builder is hidden; reached by reflection like the virtual keyboard's.
    private InputDevice build(Pad pad) throws Exception {
        Object builder = Class.forName("android.view.InputDevice$Builder").getConstructor().newInstance();
        set(builder, "setId", int.class, pad.id);
        set(builder, "setGeneration", int.class, 1);
        set(builder, "setControllerNumber", int.class, pad.controller);
        set(builder, "setName", String.class, pad.name);
        set(builder, "setVendorId", int.class, pad.vendor);
        set(builder, "setProductId", int.class, pad.product);
        set(builder, "setDescriptor", String.class, descriptor(pad));
        set(builder, "setExternal", boolean.class, true);
        set(builder, "setSources", int.class, SOURCES);
        set(builder, "setHasVibrator", boolean.class, pad.vibrates);
        set(builder, "setKeyboardType", int.class, InputDevice.KEYBOARD_TYPE_NON_ALPHABETIC);
        if (characterMap == null) characterMap = FrameworkKeyboard.gamepadCharacterMap();
        set(builder, "setKeyCharacterMap", KeyCharacterMap.class, characterMap);
        Method range = builder.getClass().getMethod("addMotionRange", int.class, int.class, float.class,
                float.class, float.class, float.class, float.class);
        // JoystickInputMapper's normalized ranges; the sticks keep the key layout's flat 4096 of 32767.
        for (int axis : AXES) {
            boolean trigger = axis == MotionEvent.AXIS_LTRIGGER || axis == MotionEvent.AXIS_RTRIGGER;
            boolean hat = axis == MotionEvent.AXIS_HAT_X || axis == MotionEvent.AXIS_HAT_Y;
            float min = trigger ? 0f : -1f, flat = trigger || hat ? 0f : 4096f / 32767f;
            range.invoke(builder, axis, InputDevice.SOURCE_JOYSTICK, min, 1f, flat, 0f, 0f);
            if (compatAxis(axis) >= 0) range.invoke(builder, compatAxis(axis), InputDevice.SOURCE_JOYSTICK, min, 1f, flat, 0f, 0f);
        }
        return (InputDevice) builder.getClass().getMethod("build").invoke(builder);
    }

    private static void set(Object builder, String method, Class<?> type, Object value) throws Exception {
        builder.getClass().getMethod(method, type).invoke(builder, value);
    }

    // EventHub's descriptor is a SHA-1 of the device's identity; this one is stable for a pad's connection.
    private static String descriptor(Pad pad) throws Exception {
        byte[] digest = MessageDigest.getInstance("SHA-1").digest(
                (pad.vendor + ":" + pad.product + ":" + pad.name + ":" + pad.id).getBytes("UTF-8"));
        StringBuilder text = new StringBuilder();
        for (byte b : digest) text.append(String.format("%02x", b & 0xff));
        return text.toString();
    }
}

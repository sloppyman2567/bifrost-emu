// The motors of host gamepads, as InputManagerService and VibratorInputMapper run them on Android 15 (android-15.0.0_r1):
//  - a pad that can vibrate has the vibrators 0 (its strong, low-frequency motor) and 1 (the weak one),
//  - it plays one vibration at a time, the newest, and a caller's token cancels only the caller's own,
//  - a vibration is a list of steps, each a length and a strength for each motor, and may repeat from one of them on,
//  - only one-shots and step waveforms can play; any other effect plays nothing.
// The phone's own vibrator (FrameworkVibrator) plays on every pad. The host stops the motors when the window loses focus and
// refuses them until it is back; the steps go on meanwhile, so a repeating vibration is felt again afterwards.
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.IInterface;
import android.os.RemoteCallbackList;
import android.util.SparseArray;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.TreeSet;

final class FrameworkGamepadVibrators {
    // Runs a pad's motors (0..255 each) for some milliseconds or until the next call; both 0 stops them.
    interface Motors { int run(int device, int strong, int weak, int milliseconds); }
    private static native int rumble(int device, int strong, int weak, int milliseconds);

    private static final int STRONG = 0, WEAK = 1, FULL = 255;
    // InputManagerService.DEFAULT_VIBRATION_MAGNITUDE, and config_defaultVibrationAmplitude for the phone's vibrator.
    private static final int PAD_DEFAULT = 192, PHONE_DEFAULT = 255;
    // SDL ends a rumble after 65.5 seconds: a longer step is played in parts.
    private static final long LONGEST_MS = 60_000;

    private static final class Steps {
        final long[] lengths;
        final int[] strong, weak;
        final int repeat;  // the step to go on with after the last one, or -1

        Steps(long[] lengths, int[] strong, int[] weak, int repeat) {
            this.lengths = lengths; this.strong = strong; this.weak = weak;
            long repeated = 0;
            for (int i = Math.max(repeat, 0); i < lengths.length; i++) repeated += lengths[i];
            this.repeat = repeated > 0 ? repeat : -1;  // steps without any length would repeat for ever at once
        }
    }

    // One vibration on one pad, until another replaces it, it ends or its caller cancels it.
    private final class Playing implements Runnable {
        final int device;
        final Steps steps;
        final IBinder token;
        int step = -1;
        long left;  // of the current step

        Playing(int device, Steps steps, IBinder token) { this.device = device; this.steps = steps; this.token = token; }

        @Override public void run() {
            synchronized (FrameworkGamepadVibrators.this) {
                if (playing.get(device) != this) return;
                while (left == 0) {
                    if (++step == steps.lengths.length) {
                        if (steps.repeat < 0) { stop(device); return; }
                        step = steps.repeat;
                    }
                    left = steps.lengths[step];
                }
                long part = Math.min(left, LONGEST_MS);
                left -= part;
                motors.run(device, steps.strong[step], steps.weak[step], (int) part);
                handler().postDelayed(this, part);
            }
        }
    }

    private final Motors motors;
    private final Set<Integer> pads = new TreeSet<>();
    private final Map<Integer, Playing> playing = new TreeMap<>();
    private final Map<Integer, RemoteCallbackList<IInterface>> listeners = new TreeMap<>();
    private Handler handler;  // made for the first vibration

    FrameworkGamepadVibrators() { this(FrameworkGamepadVibrators::rumble); }
    FrameworkGamepadVibrators(Motors motors) { this.motors = motors; }

    synchronized void add(int device) { pads.add(device); }
    synchronized void remove(int device) {
        stop(device);
        pads.remove(device);
        listeners.remove(device);
    }

    synchronized int[] ids(int device) { return pads.contains(device) ? new int[] {STRONG, WEAK} : new int[0]; }
    synchronized boolean isVibrating(int device) { return playing.containsKey(device); }

    // IInputManager.vibrate: one VibrationEffect for both motors.
    void vibrate(int device, Object effect, IBinder token) throws Exception { play(device, steps(effect, PAD_DEFAULT), token); }

    // IInputManager.vibrateCombined: the same for both motors (Mono), or one effect for each vibrator id (Stereo). The motors
    // share the first effect's lengths, and a second effect with another number of steps plays nothing.
    void vibrateCombined(int device, Object combined, IBinder token) throws Exception {
        String type = combined.getClass().getName();
        if (type.equals("android.os.CombinedVibration$Mono")) {
            vibrate(device, call(combined, "getEffect"), token);
        } else if (type.equals("android.os.CombinedVibration$Stereo")) {
            SparseArray<?> effects = (SparseArray<?>) call(combined, "getEffects");
            Steps first = null;
            int[][] strengths = new int[2][];
            for (int i = 0; i < effects.size(); i++) {
                Steps steps = steps(effects.valueAt(i), PAD_DEFAULT);
                if (first == null) first = steps;
                if (steps.lengths.length != first.lengths.length) return;
                if (effects.keyAt(i) == STRONG || effects.keyAt(i) == WEAK) strengths[effects.keyAt(i)] = steps.strong;
            }
            if (first == null) return;
            for (int i = 0; i < 2; i++) if (strengths[i] == null) strengths[i] = new int[first.lengths.length];
            play(device, new Steps(first.lengths, strengths[STRONG], strengths[WEAK], first.repeat), token);
        }
    }

    synchronized void cancel(int device, IBinder token) {
        Playing now = playing.get(device);
        if (now != null && now.token == token) stop(device);
    }

    // The phone's vibrator: every pad plays `effect`, or stops what `token` started.
    void vibratePhone(Object effect, IBinder token) throws Exception {
        Steps steps = steps(effect, PHONE_DEFAULT);
        synchronized (this) { for (int device : pads) play(device, steps, token); }
    }
    synchronized void cancelPhone(IBinder token) { for (int device : pads) cancel(device, token); }

    synchronized boolean register(int device, IInterface listener) throws Exception {
        RemoteCallbackList<IInterface> list = listeners.get(device);
        if (list == null) listeners.put(device, list = new RemoteCallbackList<>());
        if (!list.register(listener)) return false;
        onVibrating(listener, isVibrating(device));
        return true;
    }
    synchronized boolean unregister(int device, IInterface listener) {
        RemoteCallbackList<IInterface> list = listeners.get(device);
        return list != null && list.unregister(listener);
    }

    private synchronized void play(int device, Steps steps, IBinder token) {
        if (!pads.contains(device)) return;
        Playing next = new Playing(device, steps, token), last = playing.put(device, next);
        if (last != null) handler().removeCallbacks(last);
        else tell(device, true);
        next.run();
    }

    private void stop(int device) {
        Playing last = playing.remove(device);
        if (last == null) return;
        handler().removeCallbacks(last);
        motors.run(device, 0, 0, 0);
        tell(device, false);
    }

    private void tell(int device, boolean vibrating) {
        RemoteCallbackList<IInterface> list = listeners.get(device);
        if (list == null) return;
        for (int i = list.beginBroadcast(); i-- > 0; ) {
            try { onVibrating(list.getBroadcastItem(i), vibrating); }
            catch (Exception error) { System.err.println("VIBRATOR_LISTENER " + error); }
        }
        list.finishBroadcast();
    }

    private static void onVibrating(IInterface listener, boolean vibrating) throws Exception {
        Class.forName("android.os.IVibratorStateListener").getMethod("onVibrating", boolean.class).invoke(listener, vibrating);
    }

    private Handler handler() {
        if (handler == null) {
            HandlerThread thread = new HandlerThread("GamepadVibration");
            thread.start();
            handler = new Handler(thread.getLooper());
        }
        return handler;
    }

    // InputManagerService.VibrationInfo: the lengths and strengths of a one-shot or a step waveform; no steps for anything else.
    private static Steps steps(Object effect, int defaultStrength) throws Exception {
        List<?> segments = segments(effect);
        long[] lengths = new long[segments.size()];
        int[] strengths = new int[lengths.length];
        for (int i = 0; i < lengths.length; i++) {
            Object segment = segments.get(i);
            if (!segment.getClass().getName().equals("android.os.vibrator.StepSegment"))
                return new Steps(new long[0], new int[0], new int[0], -1);
            float amplitude = (Float) call(segment, "getAmplitude");  // 0..1, or DEFAULT_AMPLITUDE (-1)
            strengths[i] = amplitude < 0 ? defaultStrength : Math.min((int) (amplitude * FULL), FULL);
            lengths[i] = (Long) call(segment, "getDuration");
        }
        return new Steps(lengths, strengths, strengths, lengths.length == 0 ? -1 : (Integer) call(effect, "getRepeatIndex"));
    }

    // VibrationEffect.Composed's segments; none for another kind of effect.
    static List<?> segments(Object effect) throws Exception {
        return effect != null && effect.getClass().getName().equals("android.os.VibrationEffect$Composed")
                ? (List<?>) call(effect, "getSegments") : new ArrayList<>();
    }

    static Object call(Object target, String method) throws Exception { return target.getClass().getMethod(method).invoke(target); }
}

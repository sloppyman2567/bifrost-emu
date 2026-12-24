// VibratorManagerService ("vibrator_manager"). The phone has one vibrator (id 0, with amplitude control and no built-in
// effects), and the host's gamepads are its motors: a vibration plays on every pad that can vibrate, as Android sends it to
// input devices with "vibrate input devices" on, and without a pad nothing is felt. The vibrator is always there because an
// app asks once and keeps the answer (SystemVibratorManager), and a pad may come later. Haptic feedback of views is not
// played. Permission checks follow Android 15's service.
import android.content.res.Resources;
import android.os.IBinder;
import android.os.Process;
import android.os.VibrationEffect;
import android.util.SparseArray;
import java.util.List;
import java.util.Objects;

final class FrameworkVibrator implements FrameworkServices.Call {
    private enum Contract {
        getVibratorIds,
        getVibratorInfo,
        isVibrating,
        registerVibratorStateListener,
        unregisterVibratorStateListener,
        setAlwaysOnEffect,
        performHapticFeedbackForInputDevice,
        vibrate,
        cancelVibrate,
        performHapticFeedback
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;

    private final FrameworkGamepadVibrators pads;

    FrameworkVibrator(FrameworkPackages packages, FrameworkGamepadVibrators pads) { this.packages = packages; this.pads = pads; }

    void install(FrameworkServices services) throws Exception {
        services.register("vibrator_manager", "android.os.IVibratorManagerService", this);
    }

    private void enforce(String permission) {
        if (!packages.granted(permission)) throw new SecurityException(permission);
    }

    // IVibrator.CAP_AMPLITUDE_CONTROL. No supported effects is an answer; leaving them unset would mean "unknown".
    private static Object info() throws Exception {
        Object builder = Class.forName("android.os.VibratorInfo$Builder").getConstructor(int.class).newInstance(0);
        builder.getClass().getMethod("setCapabilities", long.class).invoke(builder, 1L << 2);
        for (String list : new String[] {"setSupportedEffects", "setSupportedBraking"})
            builder.getClass().getMethod(list, int[].class).invoke(builder, (Object) new int[0]);
        return FrameworkGamepadVibrators.call(builder, "build");
    }

    // The effect for vibrator 0, with a predefined one (EFFECT_CLICK and so on) as the waveform VibrationSettings plays on a
    // vibrator that does not have it.
    private static Object effect(Object combined) throws Exception {
        String type = combined.getClass().getName();
        Object effect = type.equals("android.os.CombinedVibration$Mono") ? FrameworkGamepadVibrators.call(combined, "getEffect")
                : type.equals("android.os.CombinedVibration$Stereo")
                        ? ((SparseArray<?>) FrameworkGamepadVibrators.call(combined, "getEffects")).get(0) : null;
        List<?> segments = FrameworkGamepadVibrators.segments(effect);
        if (segments.size() != 1 || !segments.get(0).getClass().getName().equals("android.os.vibrator.PrebakedSegment")
                || !(Boolean) FrameworkGamepadVibrators.call(segments.get(0), "shouldFallback")) return effect;
        String pattern;
        switch ((Integer) FrameworkGamepadVibrators.call(segments.get(0), "getEffectId")) {
            case VibrationEffect.EFFECT_CLICK: pattern = "config_virtualKeyVibePattern"; break;
            case VibrationEffect.EFFECT_DOUBLE_CLICK: pattern = "config_doubleClickVibePattern"; break;
            case VibrationEffect.EFFECT_TICK: pattern = "config_clockTickVibePattern"; break;
            case VibrationEffect.EFFECT_HEAVY_CLICK: pattern = "config_longPressVibePattern"; break;
            default: return effect;
        }
        Resources resources = Resources.getSystem();
        int[] timings = resources.getIntArray(resources.getIdentifier(pattern, "array", "android"));
        long[] lengths = new long[timings.length];
        for (int i = 0; i < timings.length; i++) lengths[i] = timings[i];
        return lengths.length == 1 ? VibrationEffect.createOneShot(lengths[0], VibrationEffect.DEFAULT_AMPLITUDE)
                : VibrationEffect.createWaveform(lengths, -1);
    }

    @Override public Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("vibrator_manager." + method); }
        switch (contract) {
            case getVibratorIds: return new int[] {0};
            case getVibratorInfo: return (Integer) a[0] == 0 ? info() : null;
            case isVibrating:
            case registerVibratorStateListener:
            case unregisterVibratorStateListener:
                enforce("android.permission.ACCESS_VIBRATOR_STATE");
                return false;
            case setAlwaysOnEffect:
                enforce("android.permission.VIBRATE_ALWAYS_ON");
                return false;
            case vibrate: {
                // vibrateWithPermissionCheck, then vibrateInternal's checks.
                enforce("android.permission.VIBRATE");
                Objects.requireNonNull(a[3], "vibration");
                if (a[6] == null) return null;  // "token must not be null": logged and dropped
                if ((Integer) a[0] != Process.myUid()) enforce("android.permission.UPDATE_APP_OPS_STATS");
                pads.vibratePhone(effect(a[3]), (IBinder) a[6]);
                return null;
            }
            case cancelVibrate:
                enforce("android.permission.VIBRATE");
                pads.cancelPhone((IBinder) a[1]);
                return null;
            case performHapticFeedback:
            case performHapticFeedbackForInputDevice: return null;
            default: throw new UnsupportedOperationException("vibrator_manager." + method);
        }
    }
}

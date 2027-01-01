package org.bifrost.stress;

import android.app.Activity;
import android.app.Instrumentation;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.lang.reflect.Method;

/** A tap and the Back key, as the user's: through Asgard's own input path there, injected into our own window on a device. */
final class Input {
    static void tap(float x, float y) {
        if (Window.find() == null) {
            long now = SystemClock.uptimeMillis();
            for (int action : new int[] {MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP})
                new Instrumentation().sendPointerSync(MotionEvent.obtain(now, now, action, x, y, 0));
            return;
        }
        long[][] events = new long[3][];
        int[] actions = {MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP};
        for (int i = 0; i < 3; i++) {
            long[] e = event(2, actions[i], InputDevice.SOURCE_TOUCHSCREEN);
            e[6] = e[13] = 1;
            e[14] = Float.floatToIntBits(x) & 0xffffffffL;
            e[15] = Float.floatToIntBits(y) & 0xffffffffL;
            e[16] = Float.floatToIntBits(i == 0 ? 0f : 1f) & 0xffffffffL;
            events[i] = e;
        }
        send(events);
    }

    static void back() {
        if (Window.find() == null) {
            new Instrumentation().sendKeyDownUpSync(KeyEvent.KEYCODE_BACK);
            return;
        }
        long[][] events = {event(1, KeyEvent.ACTION_DOWN, InputDevice.SOURCE_KEYBOARD), event(1, KeyEvent.ACTION_UP, InputDevice.SOURCE_KEYBOARD)};
        for (long[] e : events) e[8] = KeyEvent.KEYCODE_BACK;
        send(events);
    }

    private static long[] event(int type, int action, int source) {
        long[] e = new long[55];
        e[0] = type;
        e[4] = action;
        e[5] = source;
        e[11] = e[12] = SystemClock.uptimeMillis() * 1000000L;
        return e;
    }

    private static void send(long[][] events) {
        new Handler(Looper.getMainLooper()).post(() -> {
            try {
                Method dispatch = ClassLoader.getSystemClassLoader().loadClass("ManagedLauncher")
                        .getDeclaredMethod("dispatch", Activity.class, long[].class);
                dispatch.setAccessible(true);
                for (long[] e : events) dispatch.invoke(null, Screen.live.get(0), e);
            } catch (ReflectiveOperationException error) { throw new IllegalStateException(error); }
        });
    }
}

package org.bifrost.fixture;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/** A scrollable view receiving a host mouse-wheel record through ManagedLauncher.dispatch. */
public final class ManagedScroll extends Activity {
    private final Handler main = new Handler();
    private ScrollView scroll;

    private final class Scroll extends ScrollView {
        Scroll(Activity activity) { super(activity); }

        @Override public boolean onGenericMotionEvent(MotionEvent event) {
            System.out.println("MANAGED_SCROLL_GENERIC action=" + event.getActionMasked()
                    + " source=" + event.getSource() + " tool=" + event.getToolType(0)
                    + " x=" + event.getX() + " y=" + event.getY()
                    + " h=" + event.getAxisValue(MotionEvent.AXIS_HSCROLL)
                    + " v=" + event.getAxisValue(MotionEvent.AXIS_VSCROLL));
            return super.onGenericMotionEvent(event);
        }
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        scroll = new Scroll(this);
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        for (int i = 0; i < 60; i++) {
            TextView row = new TextView(this);
            row.setText("Row " + i);
            row.setPadding(20, 20, 20, 20);
            row.setOnClickListener(v -> System.out.println("MANAGED_SCROLL_CLICK " + row.getText()));
            column.addView(row);
        }
        scroll.addView(column);
        setContentView(scroll);
    }

    @Override public void onResume() {
        super.onResume();
        main.postDelayed(() -> new Handler(Looper.getMainLooper()).post(() -> {
            long[] e = new long[55];
            long now = SystemClock.uptimeMillis() * 1000000L;
            e[0] = 2;  // AINPUT_EVENT_TYPE_MOTION
            e[4] = MotionEvent.ACTION_SCROLL;
            e[5] = InputDevice.SOURCE_MOUSE;
            e[6] = 1;
            e[11] = now; e[12] = now; e[13] = 1;
            e[14] = Float.floatToIntBits(200) & 0xffffffffL;
            e[15] = Float.floatToIntBits(200) & 0xffffffffL;
            e[16] = Float.floatToIntBits(0) & 0xffffffffL;
            e[17] = Float.floatToIntBits(1) & 0xffffffffL;
            e[18] = 0;
            e[28] = Float.floatToIntBits(-2f) & 0xffffffffL;  // AXIS_HSCROLL
            e[29] = Float.floatToIntBits(-3f) & 0xffffffffL;  // AXIS_VSCROLL: down
            try {
                java.lang.reflect.Method dispatch = ClassLoader.getSystemClassLoader()
                        .loadClass("ManagedLauncher").getDeclaredMethod("dispatch", Activity.class, long[].class);
                dispatch.setAccessible(true);
                dispatch.invoke(null, ManagedScroll.this, e);
            } catch (ReflectiveOperationException error) {
                throw new IllegalStateException(error);
            }
            main.postDelayed(() -> {
                System.out.println("MANAGED_SCROLL_Y " + scroll.getScrollY());
                finish();
            }, 500);
        }), 800);
    }
}

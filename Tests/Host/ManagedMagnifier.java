package org.bifrost.fixture;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.View;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.Magnifier;

/**
 * The text magnifier is a SurfaceControl layer, which does not exist here: showing one ended the app. It stays away
 * instead. Shows one as an app or a WebView does, then drags the cursor of a text field, where TextView shows its own.
 */
public final class ManagedMagnifier extends Activity {
    private final Handler main = new Handler();
    private EditText edit;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        FrameLayout content = new FrameLayout(this);
        edit = new EditText(this);
        edit.setSingleLine(true);
        edit.setText("a name that is long enough to drag through");
        content.addView(edit, new FrameLayout.LayoutParams(900, 160));
        setContentView(content);
    }

    @Override public void onResume() {
        super.onResume();
        edit.requestFocus();
        main.postDelayed(this::show, 1000);
    }

    private void show() {
        Magnifier magnifier = new Magnifier.Builder(edit).build();
        magnifier.show(60, 60);
        magnifier.show(90, 60, 200, 300);
        magnifier.update();
        System.out.println("MANAGED_MAGNIFIER_SHOWN position=" + magnifier.getPosition());
        magnifier.dismiss();
        long down = SystemClock.uptimeMillis();
        touch(down, MotionEvent.ACTION_DOWN, 60);
        drag(down, 1);
    }

    private void drag(long down, int step) {
        main.postDelayed(() -> {
            if (step <= 12) {
                touch(down, MotionEvent.ACTION_MOVE, 60 + 30 * step);
                drag(down, step + 1);
                return;
            }
            touch(down, MotionEvent.ACTION_UP, 60 + 30 * 12);
            System.out.println("MANAGED_MAGNIFIER_DRAGGED cursor=" + (edit.getSelectionStart() > 0));
            main.postDelayed(this::finish, 300);
        }, 40);
    }

    private void touch(long down, int action, float x) {
        View root = getWindow().getDecorView();
        int[] at = new int[2];
        edit.getLocationInWindow(at);
        MotionEvent event = MotionEvent.obtain(down, SystemClock.uptimeMillis(), action, at[0] + x, at[1] + 80, 0);
        event.setSource(android.view.InputDevice.SOURCE_TOUCHSCREEN);
        root.dispatchTouchEvent(event);
        event.recycle();
    }
}

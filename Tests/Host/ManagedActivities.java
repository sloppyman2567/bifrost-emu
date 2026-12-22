package org.bifrost.fixture;

import android.app.Activity;
import android.app.Dialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.IntentSender;
import android.content.pm.ResolveInfo;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.view.SurfaceView;
import android.widget.Button;
import android.widget.TextView;
import java.util.Arrays;
import java.util.List;

/**
 * A second Activity above a SurfaceView Activity: start for result, window, finish, resume.
 * First a provider intent query and a permission request round trip. The opaque second
 * Activity stops the root and hides its window; the translucent one only pauses it.
 */
public final class ManagedActivities extends Activity {
    private final Handler main = new Handler();
    private boolean requested, started;
    private boolean pendingStarted;
    private int permissionResults;
    private int returned;  // results received

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(new SurfaceView(this));
        // A window of the root's own: it goes with the root when another Activity covers it.
        Dialog dialog = new Dialog(this) {
            @Override public void onWindowFocusChanged(boolean focused) {
                super.onWindowFocusChanged(focused);
                System.out.println("MANAGED_ACTIVITIES_DIALOG_FOCUS " + focused);
            }
        };
        TextView text = new TextView(this);
        text.setText("Root dialog");
        dialog.setContentView(text);
        dialog.show();
    }

    @Override public void onResume() {
        super.onResume();
        System.out.println("MANAGED_ACTIVITIES_ROOT_RESUMED returned=" + returned);
        if (returned == 1) {
            // Second round: translucent, closed with the Back key instead of a button.
            // Time for the root's dialog to report the focus it regained before the next round takes it.
            main.postDelayed(() -> startActivityForResult(
                    new Intent(this, Translucent.class).putExtra("back", true), 43), 500);
            return;
        }
        if (returned == 2) {
            if (!pendingStarted) {
                pendingStarted = true;
                try {
                    android.app.PendingIntent.getActivity(this, 9, new Intent(this, Translucent.class)
                            .putExtra("back", true).putExtra("pending", true), android.app.PendingIntent.FLAG_IMMUTABLE).send();
                } catch (android.app.PendingIntent.CanceledException error) { throw new AssertionError(error); }
                return;
            }
            System.out.println("MANAGED_ACTIVITIES_PENDING_RETURNED");
            // An IntentSender of another process (Play services' sign-in UI)
            // is reported cancelled; this app's own one starts for a result.
            try {
                IntentSender foreign = IntentSender.class.getConstructor(IBinder.class).newInstance(new Binder());
                startIntentSenderForResult(foreign, 45, null, 0, 0, 0);
                throw new AssertionError("foreign IntentSender started");
            } catch (IntentSender.SendIntentException expected) {
                System.out.println("MANAGED_ACTIVITIES_FOREIGN_SENDER_CANCELED");
            } catch (ReflectiveOperationException error) { throw new AssertionError(error); }
            try {
                startIntentSenderForResult(android.app.PendingIntent.getActivity(this, 10,
                        new Intent(this, Translucent.class).putExtra("back", true),
                        android.app.PendingIntent.FLAG_IMMUTABLE).getIntentSender(), 44, null, 0, 0, 0);
            } catch (IntentSender.SendIntentException error) { throw new AssertionError(error); }
            return;
        }
        if (returned == 3) {
            System.out.println("MANAGED_ACTIVITIES_SENDER_RETURNED");
            // The photo picker without a recent touch: cancelled. No app expects a device without one. The pointer crossing
            // the window is not a touch; a file window opening here would wait for a choice.
            hover();
            startActivityForResult(new Intent(android.provider.MediaStore.ACTION_PICK_IMAGES), 46);
            return;
        }
        if (returned == 4) {
            main.postDelayed(this::finish, 300);
            return;
        }
        if (started) return;
        if (!requested) {
            requested = true;
            try {
                // No browser is installed: an implicit view Intent has no handler.
                startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse("https://example.invalid/")));
                throw new AssertionError("implicit Intent resolved");
            } catch (ActivityNotFoundException expected) {
                System.out.println("MANAGED_ACTIVITIES_UNRESOLVED_OK");
            }
            // Provider intent filters come from the installed split cluster's manifest.
            List<ResolveInfo> files = getPackageManager().queryIntentContentProviders(
                    new Intent("org.bifrost.fixture.FILES"), 0);
            if (files.size() != 1 || !files.get(0).providerInfo.name.equals(Files.class.getName())
                    || !getPackageManager().queryIntentContentProviders(
                            new Intent("org.bifrost.fixture.NONE"), 0).isEmpty())
                throw new AssertionError("provider intent query incorrect: " + files);
            System.out.println("MANAGED_ACTIVITIES_PROVIDER_QUERY_OK");
            // Off the main thread, as Unity requests permissions.
            new Thread(() -> requestPermissions(new String[] {android.Manifest.permission.INTERNET,
                    android.Manifest.permission.CAMERA}, 7)).start();
            return;
        }
        if (permissionResults < 2) return;
        started = true;
        startActivityForResult(new Intent(this, Second.class).putExtra("value", 7), 42);
    }

    @Override public void onRequestPermissionsResult(int request, String[] names, int[] grants) {
        System.out.println("MANAGED_ACTIVITIES_PERMISSIONS " + request + " " + Arrays.toString(names)
                + " " + Arrays.toString(grants));
        // A finished request allows the next one; a stale pending request
        // would cancel it with empty arrays.
        if (++permissionResults == 1)
            requestPermissions(new String[] {android.Manifest.permission.CAMERA}, 8);
    }

    /** Real manifest provider, also resolved through its intent filter. */
    public static final class Files extends android.content.ContentProvider {
        @Override public boolean onCreate() { return true; }
        @Override public android.database.Cursor query(android.net.Uri uri, String[] projection,
                String selection, String[] args, String order) { return null; }
        @Override public String getType(android.net.Uri uri) { return "application/bifrost-fixture"; }
        @Override public android.net.Uri insert(android.net.Uri uri, android.content.ContentValues values) {
            throw new UnsupportedOperationException();
        }
        @Override public int delete(android.net.Uri uri, String selection, String[] args) {
            throw new UnsupportedOperationException();
        }
        @Override public int update(android.net.Uri uri, android.content.ContentValues values,
                String selection, String[] args) { throw new UnsupportedOperationException(); }
    }

    @Override public void onPause() {
        super.onPause();
        System.out.println("MANAGED_ACTIVITIES_ROOT_PAUSED");
    }

    @Override public void onStop() {
        super.onStop();
        System.out.println("MANAGED_ACTIVITIES_ROOT_STOPPED");
    }

    @Override public void onRestart() {
        super.onRestart();
        System.out.println("MANAGED_ACTIVITIES_ROOT_RESTARTED");
    }

    /** One op-3 event record of the launcher: the mouse at (100, 100), no button down. */
    private void hover() {
        long[] event = new long[64];
        event[0] = 2;
        event[4] = android.view.MotionEvent.ACTION_HOVER_MOVE;
        event[5] = android.view.InputDevice.SOURCE_MOUSE;
        event[11] = event[12] = android.os.SystemClock.uptimeMillis() * 1000000;
        event[13] = 1;
        event[14] = event[15] = Float.floatToIntBits(100);
        try {
            java.lang.reflect.Method dispatch = ClassLoader.getSystemClassLoader().loadClass("ManagedLauncher")
                    .getDeclaredMethod("dispatch", Activity.class, long[].class);
            dispatch.setAccessible(true);
            dispatch.invoke(null, this, event);
        } catch (ReflectiveOperationException error) { throw new AssertionError(error); }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        System.out.println("MANAGED_ACTIVITIES_RESULT " + request + " " + result + " "
                + (data == null ? "null" : data.getIntExtra("answer", -1)));
        returned++;
    }

    @Override public void onDestroy() {
        super.onDestroy();
        System.out.println("MANAGED_ACTIVITIES_ROOT_DESTROYED");
    }

    /** Theme.Translucent in the manifest: the root stays visible beneath it. */
    public static final class Translucent extends Second {}

    public static class Second extends Activity {
        private final Handler main = new Handler();

        @Override public void onCreate(Bundle state) {
            super.onCreate(state);
            if (getIntent().getBooleanExtra("pending", false)) {
                if (getCallingActivity() != null) throw new AssertionError("PendingIntent invented a result caller");
                System.out.println("MANAGED_ACTIVITIES_PENDING_CREATED");
            }
            System.out.println("MANAGED_ACTIVITIES_SECOND_CREATED value="
                    + getIntent().getIntExtra("value", -1) + " caller=" + getCallingActivity());
            Button close = new Button(this);
            close.setText("Close second");
            close.setOnClickListener(view -> {
                System.out.println("MANAGED_ACTIVITIES_SECOND_CLICKED");
                setResult(RESULT_OK, new Intent().putExtra("answer", 42));
                finish();
            });
            setContentView(close);
        }

        @Override public void onResume() {
            super.onResume();
            System.out.println("MANAGED_ACTIVITIES_SECOND_RESUMED");
            // Leave time for the launcher to lay out and draw the window,
            // then press the button through the Activity's view tree.
            main.postDelayed(() -> {
                android.view.View decor = getWindow().getDecorView();
                if (!decor.isAttachedToWindow() || decor.getWidth() == 0)
                    throw new IllegalStateException("second Activity window was not laid out");
                System.out.println("MANAGED_ACTIVITIES_SECOND_WINDOW " + decor.getWidth() + "x" + decor.getHeight());
                if (getIntent().getBooleanExtra("back", false)) {
                    // FrameworkWindows delivers host keys to the focused
                    // window's view tree; BACK finishes with RESULT_CANCELED.
                    for (int action : new int[] {android.view.KeyEvent.ACTION_DOWN, android.view.KeyEvent.ACTION_UP})
                        decor.dispatchKeyEvent(new android.view.KeyEvent(action, android.view.KeyEvent.KEYCODE_BACK));
                    // requestFinish posts finishAfterTransition, as in AOSP.
                    System.out.println("MANAGED_ACTIVITIES_SECOND_BACK");
                    return;
                }
                Runnable click = () -> ((android.view.ViewGroup) decor.findViewById(android.R.id.content))
                        .getChildAt(0).performClick();
                if (getIntent().hasExtra("value")) {
                    // Nothing focusable is left above the stopped root: its dialog must not take focus.
                    getWindow().addFlags(android.view.WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
                    main.postDelayed(click, 500);
                } else {
                    click.run();
                }
            }, 1500);
        }

        @Override public void onWindowFocusChanged(boolean focused) {
            super.onWindowFocusChanged(focused);
            System.out.println("MANAGED_ACTIVITIES_SECOND_FOCUS " + focused);
        }

        @Override public void onDestroy() {
            super.onDestroy();
            System.out.println("MANAGED_ACTIVITIES_SECOND_DESTROYED");
        }
    }
}

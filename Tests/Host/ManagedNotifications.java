package org.bifrost.fixture;
// A notification whose button, click and dismissal come back from the desktop (test_android_package.py plays the desktop). The
// button leaves the notification, the click opens the Activity from the background and takes the auto-cancel notification away,
// and the dismissal sends the delete intent. A click that opens a file the app saved goes to the desktop's program, not to the app.
// Then a start that clears the Activity above and one with the app's launcher Intent: both reach the Activity that is there.
import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.RemoteInput;
import android.content.BroadcastReceiver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.provider.MediaStore;
import java.io.OutputStream;

public class ManagedNotifications extends Activity {
    private NotificationManager manager;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            System.out.println("NOTE_" + intent.getAction() + " active=" + manager.getActiveNotifications().length);
            if ("READ".equals(intent.getAction())) moveTaskToBack(true);
            else if ("EXPIRED".equals(intent.getAction()))   // two tags that begin alike, longer than the desktop's side takes
                for (char last : "ab".toCharArray())
                    manager.notify(new String(new char[150]).replace('\0', 't') + last, 2, note(last == 'a' ? "Second" : "Third")
                            .setOngoing(last == 'b').setDeleteIntent(broadcast(last == 'a' ? "DISMISSED" : "WRONG", PendingIntent.FLAG_IMMUTABLE)).build());
            else startActivity(new Intent(ManagedNotifications.this, Detail.class));
        }
    };

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        System.out.println("NOTE_CREATED");
        manager = getSystemService(NotificationManager.class);
        manager.createNotificationChannel(new NotificationChannel("news", "News", NotificationManager.IMPORTANCE_DEFAULT));
        IntentFilter filter = new IntentFilter("READ");
        filter.addAction("DISMISSED");
        filter.addAction("EXPIRED");
        filter.addAction("WRONG");
        registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        Notification.Action reply = new Notification.Action.Builder(null, "Reply", broadcast("REPLY", PendingIntent.FLAG_MUTABLE))
                .addRemoteInput(new RemoteInput.Builder("text").build()).build();
        Notification.Action read = new Notification.Action.Builder(null, "Mark read", broadcast("READ", PendingIntent.FLAG_IMMUTABLE)).build();
        Intent open = new Intent(this, ManagedNotifications.class).putExtra("page", 5).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        manager.notify(1, note("First").setAutoCancel(true).addAction(reply).addAction(read)
                .setContentIntent(PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE)).build());
    }

    private PendingIntent broadcast(String action, int flags) {
        return PendingIntent.getBroadcast(this, 0, new Intent(action).setPackage(getPackageName()), flags);
    }

    private Notification.Builder note(String title) {
        return new Notification.Builder(this, "news").setSmallIcon(android.R.drawable.ic_dialog_info).setContentTitle(title);
    }

    @Override protected void onNewIntent(Intent intent) {
        System.out.println("NOTE_OPENED page=" + intent.getIntExtra("page", 0) + " active=" + manager.getActiveNotifications().length);
        if (intent.getIntExtra("page", 0) == 6) {
            startActivity(getPackageManager().getLaunchIntentForPackage(getPackageName()));
            new Handler().postDelayed(this::finish, 500);
            return;
        }
        try { saved(); } catch (Exception error) { throw new AssertionError(error); }
    }

    private void saved() throws Exception {
        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, "picture.png");
        values.put(MediaStore.MediaColumns.MIME_TYPE, "image/png");
        Uri picture = getContentResolver().insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
        try (OutputStream out = getContentResolver().openOutputStream(picture)) { out.write(new byte[] {1, 2, 3}); }
        Intent view = new Intent(Intent.ACTION_VIEW).setDataAndType(picture, "image/png")
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_GRANT_READ_URI_PERMISSION);
        manager.notify(3, note("Saved").setAutoCancel(true).setContentIntent(PendingIntent.getActivity(this, 0, view, PendingIntent.FLAG_IMMUTABLE)).build());
        Handler handler = new Handler();
        handler.post(new Runnable() {
            @Override public void run() {
                if (manager.getActiveNotifications().length != 0) { handler.postDelayed(this, 50); return; }
                manager.notify(4, note("For a moment").setOngoing(true).setTimeoutAfter(300)
                        .setDeleteIntent(broadcast("EXPIRED", PendingIntent.FLAG_IMMUTABLE)).build());
            }
        });
    }

    public static final class Detail extends Activity {
        private boolean started;

        @Override protected void onResume() {
            super.onResume();
            if (started) return;
            started = true;
            new Handler().post(() -> startActivity(new Intent(this, ManagedNotifications.class).putExtra("page", 6)
                    .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP)));
        }

        @Override protected void onDestroy() {
            super.onDestroy();
            System.out.println("NOTE_DETAIL_DESTROYED finishing=" + isFinishing());
        }
    }
}

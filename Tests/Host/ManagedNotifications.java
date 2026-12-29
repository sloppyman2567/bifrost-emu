package org.bifrost.fixture;
// A notification whose button, click and dismissal come back from the desktop (test_android_package.py plays the desktop). The
// button leaves the notification, the click opens the Activity from the background and takes the auto-cancel notification away,
// and the dismissal sends the delete intent.
// Then a start that clears the Activity above and one with the app's launcher Intent: both reach the Activity that is there.
import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.RemoteInput;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Bundle;
import android.os.Handler;

public class ManagedNotifications extends Activity {
    private NotificationManager manager;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            System.out.println("NOTE_" + intent.getAction() + " active=" + manager.getActiveNotifications().length);
            if ("READ".equals(intent.getAction())) moveTaskToBack(true);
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
        manager.notify("tag", 2, note("Second").setDeleteIntent(broadcast("DISMISSED", PendingIntent.FLAG_IMMUTABLE)).build());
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

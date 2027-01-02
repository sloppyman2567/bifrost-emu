// Sends the notifications an app posts to the supervisor (ProcessHost `notify` and `notify_cancel`), which shows them on
// the desktop while the app's Notifications setting is allow (Scripts/Android/android_notify.py). The supervisor is not
// trusted to be quick and the app is not trusted at all: posting only queues, a daemon thread of its own makes the
// requests (so no binder thread or store lock waits for the supervisor), and the host cleans and limits every value
// again. Lengths are capped so a request stays well under the supervisor's 8192 bytes (four bytes a character at most).
// Ongoing, foreground-service and group-summary notifications are not sent: they are a service's standing state, not news.
// A process that fails three requests in a row stops sending (a system app's session has no notifier, for one). Only the
// session's own process holds the supervisor's token, so a child process sends nothing: its notifications are not shown.
import android.app.Notification;
import android.app.RemoteInput;
import android.os.Bundle;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

final class FrameworkNotificationRelay {
    private static final int TITLE_MAX = 128, TEXT_MAX = 1024, TAG_MAX = 128, QUEUE_MAX = 1024;
    private static final int LABEL_MAX = 40, MAX_BUTTONS = 3;   // Notification.MAX_ACTION_BUTTONS, which is hidden
    private static final long TIMEOUT_MAX_MILLIS = 3600000;

    // Static initializers stay constants (the Zygote initializes every Framework class): all state is created on first use.
    // What is still to be sent, by notification: only the latest of each, so that a flood of updates never pushes out a cancel.
    private static LinkedHashMap<String, JSONObject> queue;
    private static Thread thread;
    private static int failures;
    private static boolean unavailable, busy;

    private FrameworkNotificationRelay() {}

    // Nothing is queued or on its way to the supervisor (ManagedServiceBatch waits for it before it ends).
    static synchronized boolean idle() {
        return (queue == null || queue.isEmpty()) && !busy;
    }

    // Whether the notification stays off the desktop.
    static boolean skipped(Notification notification) {
        return (notification.flags & (Notification.FLAG_ONGOING_EVENT | Notification.FLAG_NO_CLEAR
                | Notification.FLAG_FOREGROUND_SERVICE | Notification.FLAG_GROUP_SUMMARY)) != 0;
    }

    private static String cut(CharSequence text, int max) {
        if (text == null) return "";
        String value = text.toString();
        return value.length() > max ? value.substring(0, max) : value;
    }

    // The buttons the desktop shows: Android's first three, without those that need a typed answer (a reply) or that a
    // helper suggested. The desktop's answer names a button by its place in this list.
    static List<Notification.Action> buttons(Notification notification) {
        List<Notification.Action> buttons = new ArrayList<>();
        if (notification.actions == null) return buttons;
        for (Notification.Action action : notification.actions) {
            RemoteInput[] inputs = action.getRemoteInputs();
            if (action.actionIntent != null && action.title != null && (inputs == null || inputs.length == 0)
                    && !action.isContextual() && buttons.size() < MAX_BUTTONS) buttons.add(action);
        }
        return buttons;
    }

    static String label(Notification.Action action) { return cut(action.title, LABEL_MAX); }

    // A notification that was posted or updated; `importance` is its channel's.
    static void post(String packageName, int id, String tag, Notification notification, int importance) {
        Bundle extras = notification.extras;
        CharSequence title = extras == null ? null : extras.getCharSequence(Notification.EXTRA_TITLE);
        CharSequence text = extras == null ? null : extras.getCharSequence(Notification.EXTRA_BIG_TEXT);
        if (text == null && extras != null) text = extras.getCharSequence(Notification.EXTRA_TEXT);
        if (title == null) title = notification.tickerText;
        try {
            JSONObject request = key("notify", packageName, id, tag)
                    .put("title", cut(title, TITLE_MAX)).put("text", cut(text, TEXT_MAX)).put("importance", importance)
                    .put("timeout", (int) Math.min(Math.max(notification.getTimeoutAfter(), 0), TIMEOUT_MAX_MILLIS));
            JSONArray actions = new JSONArray();
            for (Notification.Action action : buttons(notification)) actions.put(label(action));
            if (actions.length() > 0) request.put("actions", actions);
            enqueue(request);
        } catch (JSONException failure) {
            System.out.println("APP_NOTIFICATION_RELAY_FAILED " + failure);
        }
    }

    static void cancel(String packageName, int id, String tag) {
        try {
            enqueue(key("notify_cancel", packageName, id, tag));
        } catch (JSONException failure) {
            System.out.println("APP_NOTIFICATION_RELAY_FAILED " + failure);
        }
    }

    static void cancelAll(String packageName) {
        try {
            JSONObject request = new JSONObject().put("operation", "notify_cancel").put("package", packageName).put("all", true);
            synchronized (FrameworkNotificationRelay.class) {
                if (queue != null) queue.keySet().removeIf(key -> key.startsWith(packageName + "|"));
                enqueue(request);
            }
        } catch (JSONException failure) {
            System.out.println("APP_NOTIFICATION_RELAY_FAILED " + failure);
        }
    }

    // A tag as the supervisor takes it. A longer one ends in a digest, so that the answer for it finds its notification.
    static String tag(String tag) {
        if (tag == null || tag.length() <= TAG_MAX) return tag;
        try {
            StringBuilder digest = new StringBuilder("#");
            for (byte each : MessageDigest.getInstance("SHA-256").digest(tag.getBytes(StandardCharsets.UTF_8)))
                digest.append(String.format("%02x", each));
            return tag.substring(0, TAG_MAX - digest.length()) + digest;
        } catch (NoSuchAlgorithmException impossible) { throw new AssertionError(impossible); }
    }

    private static JSONObject key(String operation, String packageName, int id, String tag) throws JSONException {
        JSONObject request = new JSONObject().put("operation", operation).put("package", packageName).put("id", id);
        if (tag != null) request.put("tag", tag(tag));
        return request;
    }

    private static synchronized void enqueue(JSONObject request) {
        if (unavailable || System.getenv("ASGARD_PROCESS_TOKEN") == null) return;
        if (queue == null) queue = new LinkedHashMap<>();
        String key = request.optString("package") + "|" + request.opt("id") + "|" + request.opt("tag");
        queue.remove(key);   // the new one goes to the end
        if (queue.size() >= QUEUE_MAX) queue.remove(queue.keySet().iterator().next());
        queue.put(key, request);
        if (thread == null) {
            thread = new Thread(FrameworkNotificationRelay::send, "NotificationRelay");
            thread.setDaemon(true);
            thread.start();
        }
        FrameworkNotificationRelay.class.notifyAll();
    }

    private static void send() {
        while (true) {
            JSONObject request;
            synchronized (FrameworkNotificationRelay.class) {
                while (queue.isEmpty()) {
                    try {
                        FrameworkNotificationRelay.class.wait();
                    } catch (InterruptedException stopped) {
                        return;
                    }
                }
                request = queue.remove(queue.keySet().iterator().next());
                busy = true;
            }
            try {
                FrameworkProcessRuntime.host(request);
                synchronized (FrameworkNotificationRelay.class) { failures = 0; busy = false; }
            } catch (Exception failure) {
                synchronized (FrameworkNotificationRelay.class) {
                    busy = false;
                    if (++failures == 1) System.out.println("APP_NOTIFICATION_RELAY_FAILED " + failure);
                    if (failures >= 3) {
                        unavailable = true;
                        queue.clear();
                        return;
                    }
                }
            }
        }
    }
}

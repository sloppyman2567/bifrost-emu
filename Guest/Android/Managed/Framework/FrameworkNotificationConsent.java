// The user's answer to "may this app post notifications": ask (the default), allow or block, the app's Notifications
// setting. POST_NOTIFICATIONS is a runtime permission and this profile has no permission UI of its own, so it used to stay
// denied; FrameworkPackages now answers it from this state. While the state is ask, an app's request for the permission
// puts Android's question in the app's own window (an app targeting below Android 13 never asks, so the question comes
// once it has created a notification channel and has an Activity on screen, as the system does), and the answer is saved
// on the host (ProcessHost `notification_consent`) for the next launch. Only the session's own process holds the
// supervisor's token, so only it asks and saves, and it looks at the saved answer now and then while it is still at ask; a
// child process (a service in another process) keeps the value it was started with. The host keeps the choice and takes an answer only while it is
// still ask, so an app cannot change what the user chose; a launch that sets allow or block
// (BIFROST_ANDROID_NOTIFICATIONS) never asks. Back or a touch outside the question denies once and saves nothing.
import android.app.Activity;
import android.app.AlertDialog;
import android.content.pm.PackageInfo;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.function.Supplier;
import org.json.JSONObject;

final class FrameworkNotificationConsent {
    static final String POST_NOTIFICATIONS = "android.permission.POST_NOTIFICATIONS";
    static final String ASK = "ask", ALLOW = "allow", BLOCK = "block";
    // How often a process that is still at ask looks at the host's saved answer.
    private static final long REFRESH_NANOS = 5_000_000_000L;

    // Set by FrameworkActivities: the Activity on top while it is resumed, or null. Only the main thread calls it.
    static volatile Supplier<Activity> resumedActivity;

    // Everything below is guarded by the class lock, except `waiting`, which only the main thread touches. Static
    // initializers stay constants (the Zygote initializes every Framework class), so nothing here reads the environment
    // until a process asks.
    private static String state;
    private static boolean asked, refreshing, showing, wanted, prompted;
    private static long refreshed;
    private static List<Runnable> waiting;

    private FrameworkNotificationConsent() {}

    private static boolean supervised() { return System.getenv("ASGARD_PROCESS_TOKEN") != null; }

    // ask, allow or block. Never waits for the supervisor: a process at ask starts a look at the saved answer and goes on.
    static synchronized String state() {
        if (state == null) {
            String value = System.getenv("BIFROST_ANDROID_NOTIFICATIONS");
            state = ALLOW.equals(value) || BLOCK.equals(value) ? value : ASK;
        }
        if (ASK.equals(state) && !refreshing && supervised() && (!asked || System.nanoTime() - refreshed > REFRESH_NANOS)) {
            asked = refreshing = true;
            refreshed = System.nanoTime();
            Thread look = new Thread(() -> {
                String value = null;
                try {
                    value = FrameworkProcessRuntime.host(new JSONObject().put("operation", "notification_consent"))
                            .optString("value");
                } catch (Exception unavailable) {
                    // No supervisor answer (a system app's session, or a busy supervisor): the launch value stays.
                }
                synchronized (FrameworkNotificationConsent.class) {
                    refreshing = false;
                    if (ASK.equals(state) && (ALLOW.equals(value) || BLOCK.equals(value))) state = value;
                }
            }, "NotificationConsent");
            look.setDaemon(true);
            look.start();
        }
        return state;
    }

    // Android 13 grants it implicitly to an app that targets below it, and only an app that declares it can hold it.
    static boolean declared(PackageInfo pkg) {
        return pkg.applicationInfo.targetSdkVersion < Build.VERSION_CODES.TIRAMISU
                || pkg.requestedPermissions != null && Arrays.asList(pkg.requestedPermissions).contains(POST_NOTIFICATIONS);
    }

    // Whether the session's app holds POST_NOTIFICATIONS now.
    static boolean granted(PackageInfo pkg) { return ALLOW.equals(state()) && declared(pkg); }

    // The app asked for `names` from `activity`. When one is POST_NOTIFICATIONS and the state is ask, the question is
    // put up, true is returned, and `done` runs on the main thread once it is gone (answered or not); false means there
    // is nothing to ask and the caller delivers its result at once. Main thread.
    static boolean request(Activity activity, PackageInfo pkg, String[] names, Runnable done) {
        boolean wantsIt = false;
        for (String name : names) wantsIt |= POST_NOTIFICATIONS.equals(name);
        if (!wantsIt || !declared(pkg) || !supervised() || !ASK.equals(state())) return false;
        show(activity, done);
        return true;
    }

    // An app that targets below Android 13 has created channels: the question follows at the next Activity on screen.
    static void channelsCreated(PackageInfo pkg) {
        if (pkg.applicationInfo.targetSdkVersion >= Build.VERSION_CODES.TIRAMISU || !supervised()) return;
        synchronized (FrameworkNotificationConsent.class) {
            if (prompted || !ASK.equals(state())) return;
            wanted = true;
        }
        new Handler(Looper.getMainLooper()).post(FrameworkNotificationConsent::askIfWanted);
    }

    // FrameworkActivities: an Activity has just resumed. Main thread.
    static void activityResumed() {
        synchronized (FrameworkNotificationConsent.class) { if (!wanted) return; }
        askIfWanted();
    }

    private static void askIfWanted() {
        Supplier<Activity> top = resumedActivity;
        Activity activity = top == null ? null : top.get();
        if (activity == null) return;
        synchronized (FrameworkNotificationConsent.class) {
            if (!wanted || prompted || showing || !ASK.equals(state())) return;
            wanted = false;
            prompted = true;
        }
        show(activity, null);
    }

    private static void show(Activity activity, Runnable done) {
        if (waiting == null) waiting = new ArrayList<>();
        if (done != null) waiting.add(done);
        synchronized (FrameworkNotificationConsent.class) {
            if (showing) return;    // one question at a time: a second request waits for its answer
            showing = true;
        }
        try {
            CharSequence label = activity.getApplicationInfo().loadLabel(activity.getPackageManager());
            System.out.println("APP_NOTIFICATION_QUESTION " + activity.getPackageName());
            new AlertDialog.Builder(activity)
                    .setTitle("Allow " + label + " to send you notifications?")
                    .setPositiveButton("Allow", (dialog, button) -> answer(ALLOW))
                    .setNegativeButton("Don't allow", (dialog, button) -> answer(BLOCK))
                    .setOnDismissListener(dialog -> finish())
                    .show();
        } catch (RuntimeException failure) {
            // A window that cannot be shown (the Activity is going away) must not leave the app waiting for its result.
            System.out.println("APP_NOTIFICATION_QUESTION_FAILED " + failure);
            finish();
        }
    }

    // What the question's buttons record (ManagedServiceBatch calls it too).
    static void answer(String value) {
        synchronized (FrameworkNotificationConsent.class) { state = value; }
        System.out.println("APP_NOTIFICATION_ANSWER " + value);
        Thread save = new Thread(() -> {
            try {
                FrameworkProcessRuntime.host(new JSONObject().put("operation", "notification_consent").put("value", value));
            } catch (Exception failure) {
                System.out.println("APP_NOTIFICATION_ANSWER_UNSAVED " + failure);
            }
        }, "NotificationConsentSave");
        save.setDaemon(true);
        save.start();
    }

    private static void finish() {
        synchronized (FrameworkNotificationConsent.class) { showing = false; }
        List<Runnable> done = waiting;
        waiting = null;
        if (done != null) for (Runnable run : done) run.run();
    }
}

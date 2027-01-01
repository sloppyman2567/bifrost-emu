// Activities the app starts above its launcher Activity (full-screen ads,
// sign-in and web pages). IActivityTaskManager.startActivity arrives here;
// the launch follows ActivityThread.performLaunchActivity and
// handleResumeActivity on the main thread. The new Activity's window is added
// through WindowManager, so FrameworkWindows lays it out, draws it in software
// and routes input to it. The Activity beneath is paused; when the new one
// occludes it (its theme is not translucent or floating), it is also stopped
// and its window becomes invisible, so its layer and SurfaceViews leave the
// host, as on Android. Finishing restarts and resumes the caller and delivers
// any requested result.
import android.app.Activity;
import android.app.Application;
import android.app.Instrumentation;
import android.app.PendingIntent;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Looper;
import android.os.RemoteCallbackList;
import android.view.View;
import android.view.WindowManager;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

final class FrameworkActivities {
    // ActivityManager start results (hidden constants, Android 15 values).
    private static final int START_SUCCESS = 0;
    private static final int START_INTENT_NOT_RESOLVED = -91;
    private static final int START_CLASS_NOT_FOUND = -92;
    // Non-fatal (Instrumentation.checkStartActivityResult returns): the system declined the start.
    private static final int START_ABORTED = 102;
    // PackageManager permission-request @SystemApi strings (Android 15).
    private static final String ACTION_REQUEST_PERMISSIONS = "android.content.pm.action.REQUEST_PERMISSIONS";
    private static final String EXTRA_REQUEST_PERMISSIONS_NAMES =
            "android.content.pm.extra.REQUEST_PERMISSIONS_NAMES";
    private static final String EXTRA_REQUEST_PERMISSIONS_RESULTS =
            "android.content.pm.extra.REQUEST_PERMISSIONS_RESULTS";
    // Activity.REQUEST_PERMISSIONS_WHO_PREFIX alone: the Activity's own request.
    private static final String ACTIVITY_PERMISSIONS_WHO = "@android:requestPermissions:";

    private static final class Record {
        volatile Activity activity;  // replaced by a relaunch; the token and everything else stay
        final ActivityInfo info;
        final Intent intent;
        // ActivityRecord.mLastReportedConfiguration: what the Activity last knew, to find what a window change altered.
        Configuration reported;
        // android.window.SizeConfigurationBuckets of this instance's resources (null: not computed, or none).
        Object sizeBuckets;
        boolean sizeBucketsKnown;
        final IBinder token;
        final Record caller;      // receives the result, or null
        final String resultWho;
        final int requestCode;
        boolean occludes = true;  // ActivityRecord.mOccludesParent
        int resultCode = Activity.RESULT_CANCELED;
        Intent resultData;
        final List<Result> results = new ArrayList<>();  // for it, until it is resumed (ActivityRecord.results); under its own lock
        boolean answered;  // its own result is among its caller's
        // The Activity that started a session's root from another process.
        ComponentName remoteCaller;
        // ActivityRecord.mCaptureCallbacks (IScreenCaptureObserver).
        final RemoteCallbackList<IInterface> captureObservers = new RemoteCallbackList<>();
        Record(Activity activity, ActivityInfo info, Intent intent, IBinder token, Record caller, String resultWho,
                int requestCode) {
            this.activity = activity; this.info = info; this.intent = intent; this.token = token; this.caller = caller;
            this.resultWho = resultWho; this.requestCode = requestCode;
        }
    }

    private static final class Result {
        final String who;
        final int request, code;
        final Intent data;
        Result(String who, int request, int code, Intent data) { this.who = who; this.request = request; this.code = code; this.data = data; }
    }

    // A link opens in the host browser only just after the user pressed or
    // touched the window, as Android allows a start from the foreground only
    // in response to input: an ad must not open tabs on its own.
    private static final long BROWSER_INPUT_WINDOW_MS = 5000;
    private volatile long lastInput = -BROWSER_INPUT_WINDOW_MS - 1;
    void userInput() { lastInput = android.os.SystemClock.elapsedRealtime(); }

    private final Map<IBinder, Integer> orientations;
    private final FrameworkDisplay displays;
    private final FrameworkPackages packages;
    private final FrameworkNotifications notifications;
    private final FrameworkRemoteActivities remote;
    private final List<Record> stack = new ArrayList<>();  // root first; main thread
    private Handler main;
    private Object thread, loaded;
    private Instrumentation instrumentation;
    private Application application;
    private volatile boolean background;
    private final java.util.concurrent.atomic.AtomicBoolean choosingDocument = new java.util.concurrent.atomic.AtomicBoolean();
    private long nextTaskPoll;
    boolean isBackground() { return background; }

    static boolean homeIntent(Intent intent) {
        if (!Intent.ACTION_MAIN.equals(intent.getAction()) || !intent.hasCategory(Intent.CATEGORY_HOME)
                || intent.getComponent() != null || intent.getPackage() != null) return false;
        for (String category : intent.getCategories())
            if (!Intent.CATEGORY_HOME.equals(category) && !Intent.CATEGORY_DEFAULT.equals(category)) return false;
        return true;
    }

    void moveTaskToBack() throws Exception {
        FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "home"));
    }

    // The host window was minimised, hidden, covered or shown by the desktop: stop or resume like the library's
    // request does, without asking the window to change again.
    // `eventNanos` is when the host saw the change (System.nanoTime's clock). The line it prints, only when the state
    // changed, separates our delay from the desktop's: queued_ms from the host event to here, change_ms to stop or resume
    // the Activities, report_ms for telling the supervisor. What came before the event (the compositor) is not in it.
    void windowVisible(boolean visible, long eventNanos) throws Exception {
        boolean before = background;
        long start = System.nanoTime();
        taskVisible(visible, false, null);
        if (background == before) return;
        long end = System.nanoTime();
        System.out.println("APP_WINDOW_VISIBILITY visible=" + visible
                + " queued_ms=" + (eventNanos > 0 ? (start - eventNanos) / 1000000 : -1)
                + " change_ms=" + (transitionNanos - start) / 1000000 + " report_ms=" + (end - transitionNanos) / 1000000);
    }
    private long transitionNanos;

    private void taskVisible(boolean visible) throws Exception {
        taskVisible(visible, true, null);
    }

    // The user chose the app somewhere else on the desktop (a notification): its window comes to the front, also when it only
    // lies behind others. `activation` is the desktop's token that allows it, or null.
    void comeForward(String activation) throws Exception {
        userInput();
        if (background) taskVisible(true, true, activation);
        else showWindow(true, activation);
    }

    private String desktopToken;   // of the desktop click whose Intent is being sent

    // The user chose the app's PendingIntent on the desktop. What it opens comes to the front: the app, or the desktop's own
    // program for a web link or a file the app saved, which then gets the click's token.
    void openFromDesktop(PendingIntent intent, String activation) throws Exception {
        Intent target = intent != null && intent.isActivity() ? (Intent) PendingIntent.class.getMethod("getIntent").invoke(intent) : null;
        if (target == null || target.getComponent() != null || browserLink(target) == null && FrameworkMediaStore.shown(target) == null) {
            comeForward(activation);
            if (intent != null) intent.send();
            return;
        }
        userInput();
        desktopToken = activation;
        try { intent.send(); }
        catch (PendingIntent.CanceledException refused) { comeForward(activation); }
        finally { desktopToken = null; }
    }

    private void taskVisible(boolean visible, boolean changeWindow, String activation) throws Exception {
        if (background == !visible) return;
        if (changeWindow && visible) showWindow(true, activation);
        background = !visible;
        if (background) {
            List<Record> records;
            synchronized (this) { records = new ArrayList<>(stack); }
            for (int i = records.size() - 1; i >= 0; --i) stop(records.get(i).activity);
            // The window goes last, as on Android. eglSwapBuffers on a hidden Wayland window can wait until it is shown again, and a
            // GLSurfaceView's onPause waits for the thread that swaps.
            if (changeWindow) showWindow(false, null);
        } else {
            List<Record> revealed = ensureVisibility();
            Record record = topLive();
            if (record != null && !resumedState(record.activity)) resume(record);
            for (Record each : revealed) setVisible(each.activity, true);
        }
        transitionNanos = System.nanoTime();
        // A window's own minimise or restore also reaches an app run without the library's supervisor.
        if (System.getenv("ASGARD_PROCESS_TOKEN") != null)
            FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "task_state")
                    .put("background", background));
        System.out.println(background ? "APP_TASK_BACKGROUND" : "APP_TASK_FOREGROUND");
    }

    private static void showWindow(boolean visible, String activation) {
        int error = ManagedLauncher.setTaskVisible(visible, activation);
        if (error != 0) throw new IllegalStateException("host task visibility: " + error);
    }

    void pollTask() throws Exception {
        long now = android.os.SystemClock.elapsedRealtime();
        if (now < nextTaskPoll || System.getenv("ASGARD_PROCESS_TOKEN") == null) return;
        nextTaskPoll = now + 100;
        org.json.JSONObject command = FrameworkProcessRuntime.host(
                new org.json.JSONObject().put("operation", "poll_task"));
        if (command.has("visible")) taskVisible(command.getBoolean("visible"));
        org.json.JSONArray answers = command.optJSONArray("notifications");
        for (int i = 0; answers != null && i < answers.length(); i++)
            notifications.fromDesktop(answers.getJSONObject(i), this);
        org.json.JSONArray links = command.optJSONArray("links");
        for (int i = 0; links != null && i < links.length(); i++) openLink(links.getString(i));
    }

    // A link the desktop hands back, as a browser on the device starts it: an implicit VIEW that only the app's exported
    // BROWSABLE Activities answer. It can carry a sign-in code, so the log does not show it.
    private void openLink(String link) throws Exception {
        String own = application.getPackageName();
        Intent intent = new Intent(Intent.ACTION_VIEW, android.net.Uri.parse(link)).addCategory(Intent.CATEGORY_BROWSABLE)
                .setPackage(own).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        ActivityInfo target = null;
        for (android.content.pm.ResolveInfo found
                : application.getPackageManager().queryIntentActivities(intent, PackageManager.MATCH_DEFAULT_ONLY))
            if (target == null && found.activityInfo.exported) target = found.activityInfo;
        if (target == null) {
            System.out.println("APP_LINK_UNRESOLVED");
            return;
        }
        System.out.println("APP_LINK_OPENED " + target.name);
        comeForward(null);
        intent.setComponent(new ComponentName(own, target.name));
        start(new Object[] {null, own, null, intent, null, null, null, -1, 0, null, null});
    }

    FrameworkActivities(Map<IBinder, Integer> orientations, FrameworkDisplay displays,
            FrameworkPackages packages, FrameworkProcessRuntime processes, FrameworkNotifications notifications) {
        this.orientations = orientations;
        this.displays = displays;
        this.packages = packages;
        this.notifications = notifications;
        this.remote = new FrameworkRemoteActivities(packages, processes, this::deliverRemote);
    }

    // The result of an Activity run in another window or process, delivered
    // to the Activity waiting for it.
    private void deliverRemote(IBinder resultTo, String who, int requestCode, int code, Intent data)
            throws Exception {
        Record caller = find(resultTo);
        if (caller != null) deliverResult(caller, who, requestCode, code, data);
    }

    // Activity.attach receives the ActivityThread from performLaunchActivity;
    // Instrumentation.newActivity passes none. Activity.startActivity and
    // other client paths use mMainThread.getApplicationThread().
    static void attachThread(Activity activity, Object thread) throws Exception {
        Field field = Activity.class.getDeclaredField("mMainThread");
        field.setAccessible(true);
        field.set(activity, thread);
    }

    // The launcher Activity, registered before its onCreate: launches it
    // requests are posted and run once it has been resumed.
    synchronized void attach(Object thread, Object loaded, Instrumentation instrumentation,
            Application application, Activity root, ActivityInfo info, Intent intent, IBinder token) {
        this.thread = thread;
        this.loaded = loaded;
        this.instrumentation = instrumentation;
        this.application = application;
        main = new Handler(Looper.getMainLooper());
        FrameworkNotificationConsent.resumedActivity = this::resumedTop;
        remote.attach(application, main);
        Record record = new Record(root, info, intent, token, null, null, -1);
        record.reported = new Configuration(root.getResources().getConfiguration());
        stack.add(record);
        reordered();
    }

    // Tells the windows the new order. It can move the focus, which runs code of the app: not under this object's lock.
    private void reordered() {
        List<IBinder> tokens = new ArrayList<>();
        synchronized (this) { for (Record record : stack) tokens.add(record.token); }
        try { ManagedLauncher.activityOrder(tokens); }
        catch (Exception error) { throw new IllegalStateException(error); }
    }

    // IActivityTaskManager.startActivity(caller, callingPackage, callingFeatureId,
    // intent, resolvedType, resultTo, resultWho, requestCode, flags,
    // profilerInfo, options). Returns a start result; the launch is posted.
    int start(Object[] a) throws Exception {
        Intent intent = new Intent((Intent) a[3]);
        IBinder resultTo = (IBinder) a[5];
        String resultWho = (String) a[6];
        int requestCode = (Integer) a[7];
        synchronized (this) {
            if (main == null) throw new UnsupportedOperationException("activity_task.startActivity");
        }
        ComponentName component = intent.getComponent();
        FrameworkDesktopFiles.Request pick = requestCode >= 0 && resultTo != null ? FrameworkDesktopFiles.request(intent) : null;
        if (pick != null) {
            // Not refused as an Activity nobody has: apps know every device has a picker, and end when it is missing.
            if (background || find(resultTo) != top()
                    || android.os.SystemClock.elapsedRealtime() - lastInput > BROWSER_INPUT_WINDOW_MS
                    || !choosingDocument.compareAndSet(false, true))
                documentResult(resultTo, resultWho, requestCode, null);
            else chooseDocument(waiting -> FrameworkDesktopFiles.pick(pick, waiting), resultTo, resultWho, requestCode);
            return START_SUCCESS;
        }
        if (FrameworkDocuments.requested(intent) && requestCode >= 0 && resultTo != null) {
            if (background || resumedTop() == null || find(resultTo) != top()
                    || android.os.SystemClock.elapsedRealtime() - lastInput > BROWSER_INPUT_WINDOW_MS)
                return START_INTENT_NOT_RESOLVED;
            if (!choosingDocument.compareAndSet(false, true)) {
                documentResult(resultTo, resultWho, requestCode, null);
            } else {
                chooseDocument(waiting -> FrameworkDocuments.select(intent, waiting), resultTo, resultWho, requestCode);
            }
            return START_SUCCESS;
        }
        if (homeIntent(intent)) {
            FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "home"));
            return START_SUCCESS;
        }
        if (component == null && ACTION_REQUEST_PERMISSIONS.equals(intent.getAction())
                && FrameworkPackages.PERMISSION_CONTROLLER.equals(intent.getPackage())) {
            String[] requested = intent.getStringArrayExtra(EXTRA_REQUEST_PERMISSIONS_NAMES);
            String[] names = requested == null ? new String[0] : requested;
            postGrantResult(names, resultTo, resultWho, requestCode, 0);
            return START_SUCCESS;
        }
        // Apps start the platform Settings app (microG's account menu, an
        // all-files-access request), which is not provisioned. A device always
        // has one, so apps do not catch ActivityNotFoundException: the start is
        // declined (logged, ActivityManager.START_ABORTED) instead of ending the session.
        if (component == null && intent.getAction() != null && intent.getAction().startsWith("android.settings.")) {
            System.out.println("APP_ACTIVITY_SETTINGS_UNAVAILABLE " + intent.getAction());
            return START_ABORTED;
        }
        // Play services' Activities run in a window of their own.
        ActivityInfo system = remote.resolve(intent);
        if (system != null) {
            Record caller = resultTo == null ? null : find(resultTo);
            ComponentName calling = caller != null ? caller.activity.getComponentName() : root().getComponentName();
            return remote.start(system, intent, calling, resultTo, resultWho, requestCode);
        }
        String link = component == null ? browserLink(intent) : null;
        if (link != null && android.os.SystemClock.elapsedRealtime() - lastInput <= BROWSER_INPUT_WINDOW_MS) {
            try {
                FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "open_url").put("url", link)
                        .put("activation", desktopToken));
                System.out.println("APP_ACTIVITY_BROWSER " + link);
                return START_SUCCESS;
            } catch (Exception refused) {
                System.out.println("APP_ACTIVITY_BROWSER_REFUSED " + refused.getMessage());
            }
        }
        java.io.File saved = FrameworkMediaStore.shown(intent);
        if (saved != null && android.os.SystemClock.elapsedRealtime() - lastInput <= BROWSER_INPUT_WINDOW_MS) {
            try {
                FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "open_media").put("path", saved.getPath())
                        .put("activation", desktopToken));
                System.out.println("APP_ACTIVITY_DESKTOP_FILE");
                return START_SUCCESS;
            } catch (Exception refused) {
                System.out.println("APP_ACTIVITY_DESKTOP_FILE_REFUSED " + refused.getMessage());
            }
        }
        if (component == null) {
            // Intent-filter resolution and other packages (browser, store)
            // are not provisioned: like a device without a handler.
            System.out.println("APP_ACTIVITY_UNRESOLVED " + intent.toUri(0));
            return START_INTENT_NOT_RESOLVED;
        }
        ActivityInfo info;
        try {
            info = application.getPackageManager().getActivityInfo(component, 0);
        } catch (PackageManager.NameNotFoundException missing) {
            System.out.println("APP_ACTIVITY_UNRESOLVED " + component.flattenToShortString());
            return START_CLASS_NOT_FOUND;
        }
        // ActivityTaskManager adds the record to the task before startActivity
        // returns: a caller finishing right after (a splash screen) does not
        // leave the task empty while the launch is posted.
        synchronized (this) { pendingLaunches++; }
        main.post(() -> {
            try {
                launch(info, intent, resultTo, resultWho, requestCode);
            } catch (Exception error) {
                // An exception from the app's Activity creation is fatal, as
                // in ActivityThread.
                throw new RuntimeException("Unable to start activity " + component, error);
            } finally {
                synchronized (this) { pendingLaunches--; }
            }
        });
        return START_SUCCESS;
    }

    // Asks the user in a desktop file window: the result Intent, or null; ends early when `waiting` turns false.
    private interface DesktopWindow { Intent ask(java.util.function.BooleanSupplier waiting) throws Exception; }

    // Waiting for a desktop file window must not occupy either Android's UI thread or the host supervisor.
    private void chooseDocument(DesktopWindow window, IBinder token, String who, int request) {
        Thread worker = new Thread(() -> {
            Intent result = null;
            try {
                result = window.ask(() -> {
                    Record caller = find(token);
                    return caller != null && caller == top() && !caller.activity.isFinishing();
                });
            } catch (Exception refused) {
                System.out.println("APP_DOCUMENT_WINDOW_UNAVAILABLE " + refused.getMessage());
            } finally {
                choosingDocument.set(false);
            }
            documentResult(token, who, request, result);
        }, "AsgardDocumentPicker");
        worker.setDaemon(true);
        worker.start();
    }

    private void documentResult(IBinder token, String who, int request, Intent chosen) {
        main.post(() -> {
            Record caller = find(token);
            if (caller == null || caller != top() || caller.activity.isFinishing()) {
                if (chosen != null) FrameworkDocuments.abandon(chosen);
                return;
            }
            try {
                deliverResult(caller, who, request, chosen == null ? Activity.RESULT_CANCELED : Activity.RESULT_OK, chosen);
            } catch (Exception error) {
                if (chosen != null) FrameworkDocuments.abandon(chosen);
                throw new RuntimeException("Unable to deliver document result", error);
            }
        });
    }

    // The web page an ACTION_VIEW Intent asks for, or null: an http(s) URL for
    // the default browser (or Chrome by name), and the Play Store's web page
    // for a market: link or a Play URL addressed to the store. Intents that
    // name another app's package are left unresolved so apps fall back as they
    // do on a device without that app.
    private static String browserLink(Intent intent) {
        android.net.Uri data = intent.getData();
        if (!Intent.ACTION_VIEW.equals(intent.getAction()) || data == null || data.getScheme() == null) return null;
        String scheme = data.getScheme().toLowerCase(java.util.Locale.ROOT), pkg = intent.getPackage();
        boolean store = "com.android.vending".equals(pkg);
        if (pkg != null && !store && !"com.android.chrome".equals(pkg)) return null;
        if (scheme.equals("http") || scheme.equals("https")) return FrameworkLinks.webLink(data.toString());
        if (scheme.equals("market") && data.getQueryParameter("id") != null)
            return FrameworkLinks.storePage(data.getQueryParameter("id"));
        return null;
    }

    // GrantPermissionsActivity: RESULT_OK with each requested name and its
    // grant. The only permission with a question is POST_NOTIFICATIONS
    // (FrameworkNotificationConsent); any other not granted at install time
    // stays denied, as when the user declines. Like the controller's
    // translucent Activity, the caller pauses, receives the result, then
    // resumes.
    // Activity.requestPermissions records its request (mHasCurrentPermissionsRequest)
    // only after startActivityForResult returns; on Android the result
    // arrives later from another process. A request made off the main thread
    // (Unity's) may still be returning, and an earlier result would leave the
    // flag set, cancelling every later request. Wait for the record, at most
    // about a second; fragment requests (a longer who) do not use it.
    private void postGrantResult(String[] names, IBinder resultTo, String resultWho, int requestCode,
            int attempt) {
        main.postDelayed(() -> {
            try {
                Record caller = resultTo != null && requestCode >= 0 ? find(resultTo) : null;
                if (caller != null && ACTIVITY_PERMISSIONS_WHO.equals(resultWho) && attempt < 1000) {
                    Field pending = Activity.class.getDeclaredField("mHasCurrentPermissionsRequest");
                    pending.setAccessible(true);
                    if (!pending.getBoolean(caller.activity)) {
                        postGrantResult(names, resultTo, resultWho, requestCode, attempt + 1);
                        return;
                    }
                }
                grantResult(names, caller, resultWho, requestCode);
            } catch (Exception error) {
                throw new RuntimeException("Unable to deliver permission result", error);
            }
        }, attempt == 0 ? 0 : 1);
    }

    private void grantResult(String[] names, Record caller, String resultWho, int requestCode)
            throws Exception {
        if (caller == null) return;
        // The question for POST_NOTIFICATIONS is an ordinary dialog over the caller, which stays resumed while it is
        // up; the result follows the answer. A dismissed question denies once. An Activity that finished meanwhile
        // gets no result.
        PackageInfo installed = packages.installedPackage();
        if (installed != null && FrameworkNotificationConsent.request(caller.activity, installed, names, () -> {
            if (caller.activity.isFinishing()) return;
            try { deliverGrants(names, caller, resultWho, requestCode); }
            catch (Exception error) { throw new RuntimeException("Unable to deliver permission result", error); }
        })) return;
        deliverGrants(names, caller, resultWho, requestCode);
    }

    private void deliverGrants(String[] names, Record caller, String resultWho, int requestCode)
            throws Exception {
        int[] grants = new int[names.length];
        for (int i = 0; i < names.length; i++)
            grants[i] = packages.checkPermission(names[i], application.getApplicationInfo().uid,
                    Context.DEVICE_ID_DEFAULT);
        Intent data = new Intent(ACTION_REQUEST_PERMISSIONS)
                .putExtra(EXTRA_REQUEST_PERMISSIONS_NAMES, names)
                .putExtra(EXTRA_REQUEST_PERMISSIONS_RESULTS, grants);
        deliverResult(caller, resultWho, requestCode, Activity.RESULT_OK, data);
    }

    // ActivityRecord.sendResult: a resumed Activity pauses, receives the result and resumes (ActivityThread.handleSendResult).
    // Any other, paused or stopped or in a hidden task, gets it when it is resumed again.
    private void deliverResult(Record caller, String who, int request, int code, Intent data) throws Exception {
        if (caller.activity.isFinishing()) return;
        Result result = new Result(who, request, code, data);
        if (!resumedState(caller.activity)) {
            synchronized (caller.results) { caller.results.add(result); }
            return;
        }
        pause(caller.activity);
        dispatch(caller, result);
        resume(caller.activity);
        System.out.println("APP_ACTIVITY_RESUMED " + caller.activity.getClass().getName());
    }

    private static void dispatch(Record record, Result result) throws Exception {
        method(Activity.class, "dispatchActivityResult", String.class, int.class, int.class, Intent.class, String.class)
                .invoke(record.activity, result.who, result.request, result.code, result.data, "bifrost");
    }

    private static void deliverWaiting(Record record) throws Exception {
        List<Result> waiting;
        synchronized (record.results) {
            waiting = new ArrayList<>(record.results);
            record.results.clear();
        }
        for (Result result : waiting) dispatch(record, result);
    }

    // TaskFragment.resumeTopActivity: the results that waited for the Activity come first. One that finishes over them is not
    // resumed (ActivityThread.performResumeActivity); update() goes on with the Activity below it.
    private void resume(Record record) throws Exception {
        deliverWaiting(record);
        if (record.activity.isFinishing()) return;
        resume(record.activity);
        setVisible(record.activity, true);
        System.out.println("APP_ACTIVITY_RESUMED " + record.activity.getClass().getName());
    }

    private void launch(ActivityInfo info, Intent intent, IBinder resultTo, String resultWho,
            int requestCode) throws Exception {
        Record caller = resultTo != null && requestCode >= 0 ? find(resultTo) : null;
        // The SDK's local resolution Activity pauses the game before requesting the remote
        // Google window. That request is already denied for this session; return its
        // canceled result without pausing the caller or starting a doomed Activity.
        // The SDK starts it without a request code and waits for the answer in the
        // ResultReceiver it passes along: without one, the game's sign-in never ends.
        if ("com.google.android.gms.games.internal.v2.resolution.GamesResolutionActivity".equals(info.name)
                && "0".equals(System.getenv("BIFROST_ANDROID_GOOGLE_ACCOUNT"))) {
            System.out.println("APP_ACTIVITY_GOOGLE_CANCELED " + info.name);
            android.os.ResultReceiver receiver = intent.getParcelableExtra("resultReceiver", android.os.ResultReceiver.class);
            if (receiver != null) receiver.send(Activity.RESULT_CANCELED, new android.os.Bundle());
            if (caller != null) deliverRemote(resultTo, resultWho, requestCode, Activity.RESULT_CANCELED, null);
            return;
        }
        List<Record> replaced = new ArrayList<>();
        if (requestCode < 0 && reuse(info, intent, replaced)) return;
        Record below = top();
        // The caller pauses before the new Activity is created.
        if (below != null && resumedState(below.activity)) pause(below.activity);
        Binder token = new Binder();
        orientations.put(token, info.screenOrientation);
        Context context = (Context) method(Class.forName("android.app.ContextImpl"), "createActivityContext",
                thread.getClass(), loaded.getClass(), ActivityInfo.class, IBinder.class, int.class,
                Configuration.class).invoke(null, thread, loaded, info, token, 0, displays.activityOverride());
        ClassLoader loader = (ClassLoader) method(loaded.getClass(), "getClassLoader").invoke(loaded);
        intent.setExtrasClassLoader(loader);
        Activity activity = instrumentation.newActivity(
                loader.loadClass(info.targetActivity != null ? info.targetActivity : info.name), context, token,
                application, intent, info, info.loadLabel(application.getPackageManager()),
                null, null, null);
        attachThread(activity, thread);
        method(context.getClass(), "setOuterContext", Context.class).invoke(context, activity);
        if (info.getThemeResource() != 0) activity.setTheme(info.getThemeResource());
        Record record = new Record(activity, info, intent, token, caller, resultWho, requestCode);
        record.reported = new Configuration(activity.getResources().getConfiguration());
        record.occludes = occludesParent(info);
        synchronized (this) { stack.add(record); }
        reordered();
        System.out.println("APP_ACTIVITY_STARTING " + info.name);
        instrumentation.callActivityOnCreate(activity, null);
        if (!activity.isFinishing()) {
            method(Activity.class, "performStart", String.class).invoke(activity, "bifrost");
            instrumentation.callActivityOnPostCreate(activity, null);
        }
        if (!activity.isFinishing()) {
            if (!background) {
                resume(record);
                FrameworkNotificationConsent.activityResumed();
            }
            // Once the new Activity is visible, the ones it covers stop.
            for (Record revealed : ensureVisibility()) setVisible(revealed.activity, true);
        }
        // An Activity finishing during creation is torn down by update().
        for (Record old : replaced) clear(old);
        // They may have covered others that show beside the new one.
        if (!replaced.isEmpty() && !background)
            for (Record revealed : ensureVisibility()) setVisible(revealed.activity, true);
    }

    // ActivityInfo.name, or for an <activity-alias> the Activity it stands for (ActivityRecord.mActivityComponent).
    private static String realName(ActivityInfo info) { return info.targetActivity != null ? info.targetActivity : info.name; }

    // ActivityStarter.deliverToCurrentTopIfNeeded and complyActivityFlags in this one task, for a start that wants no result:
    // whether an Activity that is already there answers it instead of a new one. `replaced` receives the ones a new Activity
    // takes the place of (FLAG_ACTIVITY_CLEAR_TOP to a standard Activity). Task affinities and FLAG_ACTIVITY_CLEAR_TASK are not
    // modelled.
    private boolean reuse(ActivityInfo info, Intent intent, List<Record> replaced) throws Exception {
        List<Record> live = liveRecords();
        if (live.isEmpty()) return false;
        int flags = intent.getFlags(), mode = info.launchMode, at = live.size() - 1;
        String name = realName(info);
        boolean singleTop = mode == ActivityInfo.LAUNCH_SINGLE_TOP || (flags & Intent.FLAG_ACTIVITY_SINGLE_TOP) != 0;
        boolean single = mode == ActivityInfo.LAUNCH_SINGLE_TASK || mode == ActivityInfo.LAUNCH_SINGLE_INSTANCE
                || mode == ActivityInfo.LAUNCH_SINGLE_INSTANCE_PER_TASK;
        boolean clearTop = single || (flags & Intent.FLAG_ACTIVITY_CLEAR_TOP) != 0;
        while (at >= 0 && !realName(live.get(at).info).equals(name)) at--;
        if (at >= 0 && (singleTop && at == live.size() - 1 || clearTop)) {
            Record target = live.get(at);
            if (!single && !singleTop) {
                replaced.addAll(live.subList(at, live.size()));
                return false;
            }
            for (int i = live.size() - 1; i > at; i--) clear(live.get(i));
            deliver(target, intent);
            return true;
        }
        if (at >= 0 && (flags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) != 0) {
            Record target = live.get(at), top = live.get(live.size() - 1);
            if (target != top && resumedState(top.activity)) pause(top.activity);
            synchronized (this) { stack.remove(target); stack.add(target); }
            reordered();
            deliver(target, intent);
            return true;
        }
        // The app's own launcher Intent: its task is in front already, as when its icon is tapped again.
        Record root = live.get(0);
        if ((flags & Intent.FLAG_ACTIVITY_NEW_TASK) == 0 || !realName(root.info).equals(name)) return false;
        // Task.isSameIntentFilter: only one of the two may name the package or go through an alias.
        return new Intent(intent).setComponent(root.intent.getComponent()).setPackage(root.intent.getPackage()).filterEquals(root.intent);
    }

    // Task.performClearTop: the Activity ends though it did not call finish().
    private void clear(Record record) throws Exception {
        Field finished = Activity.class.getDeclaredField("mFinished");
        finished.setAccessible(true);
        finished.setBoolean(record.activity, true);
        destroy(record, false);
    }

    // ActivityThread.handleNewIntent: the Activity is started and paused when it receives the Intent, then resumes.
    private void deliver(Record target, Intent intent) throws Exception {
        if (resumedState(target.activity)) pause(target.activity);
        List<Record> revealed = background ? new ArrayList<>() : ensureVisibility();
        Activity activity = target.activity;  // a window change it missed may just have made a new instance of it
        intent.setExtrasClassLoader(activity.getClassLoader());
        Field fragments = Activity.class.getDeclaredField("mFragments");
        fragments.setAccessible(true);
        Object controller = fragments.get(activity);
        method(controller.getClass(), "noteStateNotSaved").invoke(controller);
        System.out.println("APP_ACTIVITY_NEW_INTENT " + activity.getClass().getName());
        if (!background) deliverWaiting(target);
        instrumentation.callActivityOnNewIntent(activity, intent);
        if (background || activity.isFinishing()) return;
        resume(target);
        for (Record uncovered : revealed) setVisible(uncovered.activity, true);
    }

    // ActivityRecord: an Activity occludes those beneath it unless its theme is
    // translucent or floating; one showing the wallpaper always does. Without
    // a manifest theme, the default theme is opaque.
    private boolean occludesParent(ActivityInfo info) {
        int themeId = info.getThemeResource();
        if (themeId == 0) return true;
        int[] attrs = {android.R.attr.windowIsTranslucent, android.R.attr.windowIsFloating,
                       android.R.attr.windowShowWallpaper};
        int[] sorted = attrs.clone();
        java.util.Arrays.sort(sorted);  // obtainStyledAttributes requires ascending ids
        android.content.res.Resources.Theme theme = application.getResources().newTheme();
        theme.applyStyle(themeId, true);
        android.content.res.TypedArray values = theme.obtainStyledAttributes(sorted);
        try {
            boolean translucent = values.getBoolean(java.util.Arrays.binarySearch(sorted, attrs[0]), false);
            boolean floating = values.getBoolean(java.util.Arrays.binarySearch(sorted, attrs[1]), false);
            boolean wallpaper = values.getBoolean(java.util.Arrays.binarySearch(sorted, attrs[2]), false);
            return !(translucent || floating) || wallpaper;
        } finally {
            values.recycle();
        }
    }

    // EnsureActivitiesVisibleHelper, top down: Activities stay visible until
    // one occludes its parent; everything beneath it stops and its window
    // becomes invisible. A stopped Activity uncovered again restarts; the
    // caller makes the returned ones visible after any resume, as
    // handleResumeActivity does.
    private List<Record> ensureVisibility() throws Exception {
        List<Record> records;
        synchronized (this) { records = new ArrayList<>(stack); }
        List<Record> revealed = new ArrayList<>();
        boolean covered = background;
        for (int i = records.size() - 1; i >= 0; i--) {
            Record record = records.get(i);
            if (record.activity.isFinishing()) continue;
            if (covered) {
                stop(record.activity);
            } else if (stoppedState(record.activity)) {
                method(Activity.class, "performRestart", boolean.class).invoke(record.activity, true);
                System.out.println("APP_ACTIVITY_RESTARTED " + record.activity.getClass().getName());
                // ActivityRecord.ensureActivityConfiguration skips a stopped Activity; it applies the missed window
                // change once the Activity is visible again, as a relaunch if the Activity does not handle it.
                reconfigure(record, false, false);
                revealed.add(record);
            }
            covered |= record.occludes;
        }
        return revealed;
    }

    // ActivityThread.handleStopActivity: performStop, the state saved after it (callActivityOnStop) in case the system ends the
    // process, which the app uses to save its progress, then updateVisibility(false).
    private void stop(Activity activity) throws Exception {
        if (stoppedState(activity)) return;
        if (resumedState(activity)) pause(activity);
        method(Activity.class, "performStop", boolean.class, String.class).invoke(activity, false, "bifrost");
        if (!activity.isFinishing()) instrumentation.callActivityOnSaveInstanceState(activity, new Bundle());
        setVisible(activity, false);
        System.out.println("APP_ACTIVITY_STOPPED " + activity.getClass().getName());
    }

    // ActivityThread.updateVisibility: the server's visibility of the decor.
    private static void setVisible(Activity activity, boolean show) throws Exception {
        ManagedLauncher.appVisible((IBinder) method(Activity.class, "getActivityToken").invoke(activity), show);
        Field decorField = Activity.class.getDeclaredField("mDecor");
        decorField.setAccessible(true);
        View decor = (View) decorField.get(activity);
        if (decor == null) {  // a new instance, or one that was started while the task was hidden
            if (show && !activity.isFinishing()) show(activity);
            return;
        }
        Field server = Activity.class.getDeclaredField("mVisibleFromServer");
        server.setAccessible(true);
        if (show == server.getBoolean(activity)) return;
        server.setBoolean(activity, show);
        if (!show) {
            decor.setVisibility(View.INVISIBLE);
        } else {
            Field client = Activity.class.getDeclaredField("mVisibleFromClient");
            client.setAccessible(true);
            if (client.getBoolean(activity)) method(Activity.class, "makeVisible").invoke(activity);
        }
    }

    // handleResumeActivity: the decor becomes a TYPE_BASE_APPLICATION window.
    // The launcher Activity uses the same path.
    static void show(Activity activity) throws Exception {
        if (activity.getWindow() == null) return;
        View decor = activity.getWindow().getDecorView();
        WindowManager.LayoutParams attrs = activity.getWindow().getAttributes();
        attrs.type = WindowManager.LayoutParams.TYPE_BASE_APPLICATION;
        Field field = Activity.class.getDeclaredField("mDecor");
        field.setAccessible(true);
        field.set(activity, decor);
        Field server = Activity.class.getDeclaredField("mVisibleFromServer");
        server.setAccessible(true);
        server.setBoolean(activity, true);
        method(Activity.class, "makeVisible").invoke(activity);
    }

    // IActivityClientController.finishActivity(token, resultCode, resultData,
    // finishTask): records the result, for a caller that waits at once, so that several arrive in the order the Activities
    // finished (ActivityRecord.finishActivityResults). Teardown happens on the UI loop.
    synchronized boolean finishing(IBinder token, int resultCode, Intent data) throws Exception {
        Record record = find(token);
        if (record == null) return false;
        record.resultCode = resultCode;
        record.resultData = data;
        Record caller = record.caller;
        if (caller != null && !record.answered && stack.contains(caller) && !resumedState(caller.activity)) {
            deliverResult(caller, record.resultWho, record.requestCode, resultCode, data);
            record.answered = true;
        }
        return true;
    }

    // ActivityClientController.isTopOfTask: the topmost Activity that is not finishing.
    synchronized boolean isTopOfTask(IBinder token) {
        for (int i = stack.size() - 1; i >= 0; --i)
            if (!stack.get(i).activity.isFinishing()) return stack.get(i).token == token;
        return false;
    }

    // Task.shouldUpRecreateTaskLocked: Up needs a new task when the parent's affinity is not this Activity's.
    synchronized boolean shouldUpRecreateTask(IBinder token, String affinity) {
        Record record = find(token);
        return record != null && (record.info.taskAffinity == null || !record.info.taskAffinity.equals(affinity));
    }

    // ActivityClientController.finishActivityAffinity: the Activity and those directly below it with its affinity
    // finish. The caller marks itself finished from the answer; the others are finished here.
    boolean finishAffinity(IBinder token) {
        List<Record> below = new ArrayList<>();
        synchronized (this) {
            Record record = find(token);
            if (record == null) return false;
            for (int i = stack.indexOf(record) - 1; i >= 0
                    && java.util.Objects.equals(stack.get(i).info.taskAffinity, record.info.taskAffinity); --i)
                below.add(stack.get(i));
        }
        for (Record each : below) each.activity.finish();
        return true;
    }

    // The launcher Activity (task root); before attach, every known token is.
    synchronized boolean isRoot(IBinder token) {
        return stack.isEmpty() || stack.get(0).token == token;
    }

    // ActivityRecord.resultTo: the Activity awaiting this one's result.
    synchronized ComponentName callingActivity(IBinder token) {
        Record record = find(token);
        if (record == null) return null;
        return record.caller == null ? record.remoteCaller : record.caller.activity.getComponentName();
    }

    // A session started for an Activity of another app (see
    // FrameworkRemoteActivities): its root reports that app as its caller,
    // and finishes on Back like a dialog instead of staying in front.
    private boolean dialogRoot;
    synchronized void remoteRoot(ComponentName caller) {
        stack.get(0).remoteCaller = caller;
        dialogRoot = true;
    }
    synchronized boolean finishesOnBack(IBinder token) { return dialogRoot && stack.get(0).token == token; }

    // What the root Activity returned with setResult/finish.
    synchronized int rootResultCode() { return stack.get(0).resultCode; }
    synchronized Intent rootResultData() { return stack.get(0).resultData; }

    // The task's root: the launcher Activity until it finishes while others
    // remain (a splash screen that starts the main Activity), then the next.
    synchronized Activity root() { return stack.isEmpty() ? null : stack.get(0).activity; }
    // WindowContainer.getOrientation: the topmost Activity decides, but one that is see-through and asks for nothing, as a login
    // sheet over a game, leaves it to the one below (providesOrientation).
    synchronized int requestedOrientation() {
        for (int i = stack.size() - 1; i >= 0; --i) {
            Record record = stack.get(i);
            if (record.activity.isFinishing()) continue;
            int request = orientations.getOrDefault(record.token, ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
            if (request == ActivityInfo.SCREEN_ORIENTATION_BEHIND
                    || request == ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED && !record.occludes) continue;
            return request;
        }
        return ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
    }
    // Activities in the task, counting launches not yet created.
    synchronized int size() { return stack.size() + pendingLaunches; }
    private int pendingLaunches;
    synchronized List<Activity> all() {
        List<Activity> result = new ArrayList<>();
        for (Record record : stack) result.add(record.activity);
        return result;
    }

    // ActivityInfo.CONFIG_WINDOW_CONFIGURATION (hidden): a bounds change alone never relaunches
    // (ActivityRecord.getConfigurationChanges).
    private static final int CONFIG_WINDOW_CONFIGURATION = 0x20000000;

    // The host window changed size or rotation: every Activity learns of it as ActivityRecord.ensureActivityConfiguration
    // delivers it. One that does not handle the change itself (its manifest configChanges lacks a changed field) is
    // relaunched; the others get onConfigurationChanged. A stopped Activity (covered, or the task hidden) waits until it
    // is restarted. Called from the launcher's UI loop after the display and resources were updated.
    void configurationChanged() throws Exception {
        List<Record> records;
        synchronized (this) { records = new ArrayList<>(stack); }
        for (Record record : records) {
            if (stackContains(record)) reconfigure(record, !background, true);
        }
    }

    // `always`: deliver onConfigurationChanged even when the configuration is the one the Activity last knew (a window
    // event that changed nothing it can see, as before); a restart delivers only what it missed.
    private void reconfigure(Record record, boolean resumeAfterRelaunch, boolean always) throws Exception {
        Activity activity = record.activity;
        if (activity.isFinishing() || stoppedState(activity)) return;
        Configuration current = new Configuration(activity.getResources().getConfiguration());
        if (!always && current.equals(record.reported)) return;
        int changes = configurationChanges(record, current);
        record.reported = current;
        // ActivityRecord.shouldRelaunchLocked: a change in a field the Activity does not list in configChanges.
        if ((changes & ~(Integer) method(ActivityInfo.class, "getRealConfigChanged").invoke(record.info)) != 0) {
            relaunch(record, changes, resumeAfterRelaunch && resumedState(activity));
            return;
        }
        Field field = Activity.class.getDeclaredField("mCurrentConfig");
        field.setAccessible(true);
        field.set(activity, current);
        activity.onConfigurationChanged(current);
    }

    // ActivityRecord.getConfigurationChanges: the difference from what the Activity last knew, without the size
    // changes that cross none of the thresholds its resources (layout-w600dp) care about, and without the window
    // bounds, which never relaunch.
    private static int configurationChanges(Record record, Configuration current) throws Exception {
        int changes = record.reported.diff(current);
        if (!record.sizeBucketsKnown) {
            // ActivityThread.reportSizeConfigurations: none reported means the server filters nothing.
            Configuration[] sizes = (Configuration[]) method(android.content.res.Resources.class, "getSizeConfigurations")
                    .invoke(record.activity.getResources());
            record.sizeBuckets = sizes == null ? null : Class.forName("android.window.SizeConfigurationBuckets")
                    .getConstructor(Configuration[].class).newInstance((Object) sizes);
            record.sizeBucketsKnown = true;
        }
        if (record.sizeBuckets != null)
            changes = (Integer) method(record.sizeBuckets.getClass(), "filterDiff", int.class, Configuration.class,
                    Configuration.class, record.sizeBuckets.getClass())
                    .invoke(null, changes, record.reported, current, record.sizeBuckets);
        return changes & ~CONFIG_WINDOW_CONFIGURATION;
    }

    // ActivityThread.handleRelaunchActivity: onPause, onStop, onSaveInstanceState (it follows onStop since P), the
    // non-configuration instance retained, onDestroy with isChangingConfigurations() true; then a new instance of the
    // same Activity (same token, Record, results and Intent) is created with that state and the retained instance,
    // started, restored and, if the old one was resumed, resumed.
    private void relaunch(Record record, int changes, boolean resume) throws Exception {
        Activity old = record.activity;
        String name = old.getClass().getName();
        System.out.println("APP_ACTIVITY_RELAUNCH " + name + " changes=0x" + Integer.toHexString(changes));
        Field changing = Activity.class.getDeclaredField("mChangingConfigurations");
        changing.setAccessible(true);
        changing.setBoolean(old, true);
        Field flags = Activity.class.getDeclaredField("mConfigChangeFlags");
        flags.setAccessible(true);
        flags.setInt(old, flags.getInt(old) | changes);
        Intent intent = old.getIntent();  // Activity.setIntent() may have replaced the launching one
        if (resumedState(old)) pause(old);
        if (!stoppedState(old))
            method(Activity.class, "performStop", boolean.class, String.class).invoke(old, false, "bifrost");
        Bundle state = new Bundle();
        instrumentation.callActivityOnSaveInstanceState(old, state);
        Object retained = method(Activity.class, "retainNonConfigurationInstances").invoke(old);
        method(Activity.class, "performDestroy").invoke(old);
        removeWindow(old);
        finalCleanup(old);
        System.out.println("APP_ACTIVITY_DESTROYED " + name);

        Context context = (Context) method(Class.forName("android.app.ContextImpl"), "createActivityContext",
                thread.getClass(), loaded.getClass(), ActivityInfo.class, IBinder.class, int.class,
                Configuration.class).invoke(null, thread, loaded, record.info, record.token, 0,
                displays.activityOverride());
        Activity fresh = instrumentation.newActivity(old.getClass(), context, record.token, application,
                record.intent, record.info, record.info.loadLabel(application.getPackageManager()), null, null,
                retained);
        attachThread(fresh, thread);
        method(context.getClass(), "setOuterContext", Context.class).invoke(context, fresh);
        if (record.info.getThemeResource() != 0) fresh.setTheme(record.info.getThemeResource());
        fresh.setIntent(intent);
        record.activity = fresh;
        record.sizeBuckets = null;
        record.sizeBucketsKnown = false;
        record.reported = new Configuration(fresh.getResources().getConfiguration());
        Field current = Activity.class.getDeclaredField("mCurrentConfig");
        current.setAccessible(true);
        current.set(fresh, new Configuration(record.reported));
        ManagedLauncher.activityReplaced(old, fresh);
        System.out.println("APP_ACTIVITY_STARTING " + record.info.name);
        instrumentation.callActivityOnCreate(fresh, state);
        if (fresh.isFinishing()) return;  // torn down by update()
        method(Activity.class, "performStart", String.class).invoke(fresh, "bifrost");
        instrumentation.callActivityOnRestoreInstanceState(fresh, state);
        instrumentation.callActivityOnPostCreate(fresh, state);
        if (background) return;
        if (resume) {
            resume(record);
        } else if (record != topLive()) {
            // ActivityRecord.relaunchActivityLocked asks for a paused Activity, which the client reaches through onResume: its
            // window is added there. Without it a game under a login sheet was gone once the window had turned.
            resume(fresh);
            show(fresh);
            pause(fresh);
        }  // else it is resumed next
    }

    // Called from the launcher's UI loop: destroys finished Activities, newest
    // first, the root included while another remains. The launcher closes
    // the last one, which ends the app. While a start is on its way the finished one stays, as on Android: what is beneath
    // does not resume in between, and its window is there until the new one is.
    void update() throws Exception {
        while (true) {
            Record done = null;
            synchronized (this) {
                if (pendingLaunches > 0) return;
                for (int i = stack.size() - 1; i >= 0 && stack.size() > 1; i--)
                    if (stack.get(i).activity.isFinishing()) { done = stack.get(i); break; }
            }
            if (done == null) return;
            destroy(done, true);
        }
    }

    // Host window close: destroy every Activity above the root.
    void closeAll() throws Exception {
        while (true) {
            Record top;
            synchronized (this) {
                if (stack.size() <= 1) return;
                top = stack.get(stack.size() - 1);
            }
            destroy(top, false);
        }
    }

    // ActivityThread.performPauseActivity, then the caller's result and
    // resume, then performStopActivity and handleDestroyActivity.
    private void destroy(Record record, boolean resumeBelow) throws Exception {
        resumeBelow &= !background;
        Activity activity = record.activity;
        synchronized (this) { stack.remove(record); }
        if (resumedState(activity)) pause(activity);
        if (record.caller != null && !record.answered && stackContains(record.caller))
            deliverResult(record.caller, record.resultWho, record.requestCode, record.resultCode, record.resultData);
        // Restart what the finished Activity uncovered, resume the new top, then show the uncovered windows: a stopped
        // caller sees onRestart/onStart, onActivityResult, then onResume. One that is finishing too stays as it is.
        List<Record> revealed = resumeBelow ? ensureVisibility() : new ArrayList<>();
        Record below = topLive();
        if (resumeBelow && below != null && !resumedState(below.activity)) resume(below);
        for (Record uncovered : revealed) setVisible(uncovered.activity, true);
        if (!stoppedState(activity))
            method(Activity.class, "performStop", boolean.class, String.class).invoke(activity, false, "bifrost");
        method(Activity.class, "performDestroy").invoke(activity);
        removeWindow(activity);
        finalCleanup(activity);
        reordered();  // once its windows are gone, which kept their place until now
        orientations.remove(record.token);
        record.captureObservers.kill();
        System.out.println("APP_ACTIVITY_DESTROYED " + activity.getClass().getName());
    }

    // ActivityTaskManagerService.(un)registerScreenCaptureObserver after its
    // DETECT_SCREEN_CAPTURE check: an unknown token is ignored. Nothing here
    // detects a screenshot, so no observer is ever called back.
    void screenCaptureObserver(IBinder token, IInterface observer, boolean register) {
        Record record = find(token);
        if (record == null) return;
        if (register) record.captureObservers.register(observer);
        else record.captureObservers.unregister(observer);
    }

    // handleDestroyActivity: an added decor window is removed after onDestroy,
    // then every window the Activity left open (dialogs on its token, panels
    // on its decor's) is closed as leaked. WindowManagerGlobal.closeAll lets
    // each window die on the thread that owns it.
    static void removeWindow(Activity activity) throws Exception {
        Field added = Activity.class.getDeclaredField("mWindowAdded");
        added.setAccessible(true);
        IBinder decorToken = null;
        if (activity.getWindow() != null) {
            View decor = activity.getWindow().peekDecorView();
            if (decor != null) decorToken = decor.getWindowToken();
            if (added.getBoolean(activity) && decor != null)
                activity.getWindowManager().removeViewImmediate(decor);
        }
        Object global = Class.forName("android.view.WindowManagerGlobal").getMethod("getInstance").invoke(null);
        Method closeAll = global.getClass().getMethod("closeAll", IBinder.class, String.class, String.class);
        String name = activity.getClass().getName();
        IBinder token = (IBinder) method(Activity.class, "getActivityToken").invoke(activity);
        if (decorToken != null) closeAll.invoke(global, decorToken, name, "Activity");
        closeAll.invoke(global, token, name, "Activity");
        ManagedLauncher.appVisible(token, true);  // forget the stopped state with the Activity
    }

    // handleDestroyActivity cleans up a ContextImpl base context only: apps
    // may attach a ContextWrapper of their own (attachBaseContext).
    static void finalCleanup(Activity activity) throws Exception {
        android.content.Context base = activity.getBaseContext();
        Class<?> impl = Class.forName("android.app.ContextImpl");
        if (!impl.isInstance(base)) return;
        method(impl, "scheduleFinalCleanup", String.class, String.class)
                .invoke(base, activity.getClass().getName(), "Activity");
    }

    static boolean resumedState(Activity activity) throws Exception {
        return (Boolean) method(Activity.class, "isResumed").invoke(activity);
    }

    private static boolean stoppedState(Activity activity) throws Exception {
        Field stopped = Activity.class.getDeclaredField("mStopped");
        stopped.setAccessible(true);
        return stopped.getBoolean(activity);
    }

    private synchronized boolean stackContains(Record record) {
        return stack.contains(record);
    }

    // The one launcher task: activity_client.getTaskForActivity reports it.
    static final int TASK_ID = 1;
    private Object appTask;  // IAppTask, created on first request

    // ActivityTaskManagerService.getAppTasks: tasks of the caller's UID whose
    // base package is `callingPackage` (RecentTasks.getAppTasksList).
    List<IBinder> appTasks(String callingPackage, FrameworkServices services) throws Exception {
        if (packages.packageUid(callingPackage) != android.os.Process.myUid())  // assertPackageMatchesCallingUid
            throw new SecurityException("Calling uid " + android.os.Process.myUid()
                    + " cannot match package " + callingPackage);
        List<IBinder> tasks = new ArrayList<>();
        Record root;
        synchronized (this) { root = stack.isEmpty() ? null : stack.get(0); }
        if (root == null || !callingPackage.equals(root.activity.getPackageName())) return tasks;
        synchronized (this) {
            // AppTaskImpl: only getTaskInfo is implemented; the task's
            // finish/move/start/exclude operations remain unsupported.
            if (appTask == null) appTask = services.local("app_task", "android.app.IAppTask",
                    new FrameworkServices.Call() {
                @Override public String[] methods() { return new String[] {"getTaskInfo"}; }
                @Override public Object invoke(String method, Object[] a) throws Exception {
                    if (method.equals("getTaskInfo")) return taskInfo();
                    throw new UnsupportedOperationException("app_task." + method);
                }
            });
        }
        tasks.add(((android.os.IInterface) appTask).asBinder());
        return tasks;
    }

    // ActivityTaskManagerService.getTasks and RunningTasks: an app sees only its
    // own UID's tasks, here the launcher task while it has a live Activity. The
    // visible-recents filter drops home, recents, dream, pinned and lock-task
    // tasks (RecentTasks.isVisibleRecentTask), which this task never is.
    List<android.app.ActivityManager.RunningTaskInfo> runningTasks(int maxNum, boolean keepIntentExtra,
            int displayId) throws Exception {
        List<android.app.ActivityManager.RunningTaskInfo> tasks = new ArrayList<>();
        List<Record> records = liveRecords();
        if (maxNum <= 0 || records.isEmpty() || (displayId != -1 && displayId != 0)) return tasks; // -1: INVALID_DISPLAY
        android.app.ActivityManager.RunningTaskInfo info = new android.app.ActivityManager.RunningTaskInfo();
        fillTaskInfo(info, records, !keepIntentExtra);
        info.id = TASK_ID;
        tasks.add(info);
        return tasks;
    }

    // RecentTasks.createRecentTaskInfo for the launcher task.
    private android.app.ActivityManager.RecentTaskInfo taskInfo() throws Exception {
        List<Record> records = liveRecords();
        if (records.isEmpty()) throw new IllegalArgumentException("Unable to find task ID " + TASK_ID);
        android.app.ActivityManager.RecentTaskInfo info = new android.app.ActivityManager.RecentTaskInfo();
        fillTaskInfo(info, records, false);
        info.id = TASK_ID;
        info.persistentId = TASK_ID;
        return info;
    }

    // The stack without finishing Activities (Task.getTopNonFinishingActivity).
    private List<Record> liveRecords() {
        List<Record> records;
        synchronized (this) { records = new ArrayList<>(stack); }
        records.removeIf(record -> record.activity.isFinishing());
        return records;
    }

    // Task.fillTaskInfo: base and top Activities from the stack, one display,
    // visible and focused. stripExtras is Intent.cloneFilter, as there. The task
    // description is the default (no setTaskDescription tracking);
    // window-organizer, PiP and cutout fields keep their defaults.
    private void fillTaskInfo(android.app.TaskInfo info, List<Record> records, boolean stripExtras) throws Exception {
        Activity root = records.get(0).activity, top = records.get(records.size() - 1).activity;
        info.taskId = TASK_ID;
        info.baseIntent = stripExtras ? root.getIntent().cloneFilter() : new Intent(root.getIntent());
        info.isRunning = true;
        info.baseActivity = root.getComponentName();
        info.topActivity = top.getComponentName();
        info.origActivity = null;
        info.numActivities = records.size();
        info.taskDescription = new android.app.ActivityManager.TaskDescription();
        setHidden(info, "realActivity", root.getComponentName());
        setHidden(info, "userId", android.os.Process.myUid() / 100000);
        setHidden(info, "displayId", 0);
        setHidden(info, "lastActiveTime", android.os.SystemClock.elapsedRealtime());
        setHidden(info, "isFocused", !background);
        setHidden(info, "isVisible", !background);
        setHidden(info, "topActivityInfo", application.getPackageManager().getActivityInfo(top.getComponentName(), 0));
        ((android.content.res.Configuration) hiddenField(info, "configuration"))
                .setTo(top.getResources().getConfiguration());
    }

    private static Field taskInfoField(Object target, String name) throws Exception {
        Field field = Class.forName("android.app.TaskInfo").getDeclaredField(name);
        field.setAccessible(true);
        return field;
    }

    private static void setHidden(Object target, String name, Object value) throws Exception {
        taskInfoField(target, name).set(target, value);
    }

    private static Object hiddenField(Object target, String name) throws Exception {
        return taskInfoField(target, name).get(target);
    }

    private synchronized Record top() {
        return stack.isEmpty() ? null : stack.get(stack.size() - 1);
    }

    // TaskFragment.topRunningActivity: the topmost one that is not finishing.
    private synchronized Record topLive() {
        for (int i = stack.size() - 1; i >= 0; i--) if (!stack.get(i).activity.isFinishing()) return stack.get(i);
        return null;
    }

    // The Activity on top while it is resumed (FrameworkNotificationConsent puts its question over it), or null.
    private Activity resumedTop() {
        try {
            Record record = top();
            return record != null && resumedState(record.activity) ? record.activity : null;
        } catch (Exception error) {
            return null;
        }
    }

    synchronized boolean contains(IBinder token) { return find(token) != null; }

    synchronized void result(IBinder token, String who, int requestCode, int code, Intent intent) {
        Record record = find(token);
        if (record == null || record.activity.isFinishing()) return;
        Intent data = intent == null ? null : new Intent(intent);
        main.post(() -> {
            try {
                if (stackContains(record)) deliverResult(record, who, requestCode, code, data);
            } catch (Exception error) { throw new RuntimeException("PendingIntent Activity result", error); }
        });
    }

    private synchronized Record find(IBinder token) {
        for (Record record : stack) if (record.token == token) return record;
        return null;
    }

    private static Method method(Class<?> type, String name, Class<?>... types) throws Exception {
        for (Class<?> c = type; c != null; c = c.getSuperclass()) {
            try {
                Method method = c.getDeclaredMethod(name, types);
                method.setAccessible(true);
                return method;
            } catch (NoSuchMethodException next) {
                // Inherited: continue with the superclass.
            }
        }
        throw new NoSuchMethodException(type.getName() + "." + name);
    }

    private static void pause(Activity activity) throws Exception {
        method(Activity.class, "performPause").invoke(activity);
        ManagedLauncher.reportProcessState(19);
        System.out.println("APP_ACTIVITY_PAUSED " + activity.getClass().getName());
    }

    private static void resume(Activity activity) throws Exception {
        method(Activity.class, "performResume", boolean.class, String.class).invoke(activity, false, "bifrost");
        ManagedLauncher.reportProcessState(2);
    }
}

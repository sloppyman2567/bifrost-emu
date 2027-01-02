// Managed installed-Activity runtime for Bifrost. Uses the real guest
// ActivityThread, Instrumentation, LoadedApk and main Looper with a bounded
// in-process service profile. ManagedLauncher --app starts and resumes an app;
// ActivityProbe delegates to probe() for framework assertions and checkpoints.
// Host input, resize and teardown are owned here; every Activity, including
// the launcher one, is a FrameworkWindows window. There is no system_server.
import android.app.Activity;
import android.app.ActivityManager;
import android.app.Application;
import android.app.GameManager;
import android.app.Instrumentation;
import android.content.AttributionSource;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.pm.Signature;
import android.content.res.Configuration;
import android.hardware.Sensor;
import android.hardware.SensorManager;
import android.hardware.input.InputManager;
import android.media.AudioManager;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Looper;
import android.os.Process;
import android.os.PowerManager;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.os.RemoteException;
import android.os.UserHandle;
import android.os.storage.StorageVolume;
import android.provider.Settings;
import android.telephony.TelephonyManager;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import java.io.File;
import java.io.DataInputStream;
import java.io.FileInputStream;
import java.io.FileDescriptor;
import java.io.IOException;
import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import android.system.Os;
import android.system.OsConstants;
import android.system.ErrnoException;
import java.lang.reflect.Array;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.Map;
import java.util.UUID;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

public final class ManagedLauncher {
    private static final FrameworkServices services = new FrameworkServices();
    private static final FrameworkPackages packages = new FrameworkPackages();
    private static final FrameworkServiceRuntime serviceRuntime = new FrameworkServiceRuntime(packages);
    private static final FrameworkConnectivity connectivity = new FrameworkConnectivity();
    private static final FrameworkContent content = new FrameworkContent();
    private static boolean diagnostic;
    private static boolean created;
    private static volatile Activity activeActivity;
    private static volatile boolean windowOpen;
    private static final Map<IBinder, Long> fullyDrawn = new ConcurrentHashMap<>();
    // The package installed by app mode; the only package that exists here.
    private static volatile PackageInfo installed;
    private static final FrameworkAudio audio = new FrameworkAudio(packages);
    private static final FrameworkNotifications notifications = new FrameworkNotifications(packages);
    private static final FrameworkPower power = new FrameworkPower(packages, () -> windowOpen);
    private static final FrameworkWifi wifi = new FrameworkWifi(packages, connectivity::online);
    private static final FrameworkInputMethod inputMethod = new FrameworkInputMethod((name, uid) ->
            installed != null && installed.packageName.equals(name) && installed.applicationInfo.uid == uid);
    private static String androidId;
    // ActivityRecord's requested orientation is initialized from its manifest.
    private static final Map<IBinder, Integer> orientations = new ConcurrentHashMap<>();
    private static final FrameworkDisplay displays = new FrameworkDisplay();
    private static final FrameworkWindows windows = new FrameworkWindows(displays,
            new FrameworkSurfaces(new FrameworkSurfaces.Host() {
                @Override public long prepare(android.view.Surface surface, boolean opaque) {
                    return prepareSurface(surface, opaque);
                }
                @Override public void release(long window) { releaseSurface(window); }
            }));
    private static final FrameworkActivities activities =
            new FrameworkActivities(orientations, displays, packages, serviceRuntime.processes(), notifications);
    private static boolean play;
    private static FrameworkRemoteActivities.Request remoteRequest;
    private static final FrameworkJobs jobs = new FrameworkJobs(packages, () -> windowOpen);
    private static final FrameworkAppOps appOps = new FrameworkAppOps(packages);
    private static final FrameworkPermissions permissions = new FrameworkPermissions(packages);
    private static final FrameworkUiMode uiMode = new FrameworkUiMode(packages);
    private static final FrameworkBattery battery = new FrameworkBattery(packages);
    private static final FrameworkTelephony telephony = new FrameworkTelephony(packages);
    private static final FrameworkSettings settings = new FrameworkSettings(packages, content);
    private static final FrameworkBroadcasts broadcasts = new FrameworkBroadcasts(packages, battery);
    private static final FrameworkPendingIntents pendingIntents =
            new FrameworkPendingIntents(services, packages, activities, serviceRuntime, broadcasts);
    // Host gamepads: InputManager's devices beside the virtual keyboard, their input and their motors.
    private static final FrameworkGamepads gamepads = new FrameworkGamepads(new FrameworkGamepadVibrators());
    private static final FrameworkVibrator vibrator = new FrameworkVibrator(packages, gamepads.vibrators);
    private static final FrameworkUsageStats usageStats = new FrameworkUsageStats(packages, appOps);
    private static final FrameworkNetworkStats networkStats = new FrameworkNetworkStats(packages);
    private static final FrameworkMediaMetrics mediaMetricsManager = new FrameworkMediaMetrics();
    private static final FrameworkLocales locales = new FrameworkLocales(packages);
    private static final FrameworkLegacyPermissions legacyPermissions = new FrameworkLegacyPermissions(packages, appOps);
    private static final FrameworkAuth auth = new FrameworkAuth(packages, appOps);
    private static final FrameworkKeyguard keyguard = new FrameworkKeyguard(packages);
    private static final FrameworkKeystore keystore = new FrameworkKeystore();
    private static final FrameworkClipboard clipboard =
            new FrameworkClipboard(packages, () -> windowOpen, new FrameworkClipboard.Desktop() {
                @Override public void text(String text) { copyToDesktop(text); }
                @Override public void picture(java.io.FileDescriptor png) throws Exception {
                    if (!windowOpen) return;
                    try (ParcelFileDescriptor file = ParcelFileDescriptor.dup(png)) {
                        int result = shareClipboardImage(file.getFd());
                        if (result != 0) throw new java.io.IOException("The desktop did not take the picture (" + result + ")");
                    }
                }
            });
    private static final FrameworkAppWidgets appWidgets = new FrameworkAppWidgets(packages, displays);
    private static final FrameworkRoles roles = new FrameworkRoles(packages);
    private static final FrameworkShortcuts shortcuts = new FrameworkShortcuts(packages);
    private static final FrameworkUriGrants uriGrants = new FrameworkUriGrants(packages);
    private static final FrameworkAlarms alarms = new FrameworkAlarms(packages);
    private static final FrameworkAccounts accounts = new FrameworkAccounts(packages);
    private static final FrameworkLocation location = new FrameworkLocation(packages);
    private static final FrameworkUsers users = new FrameworkUsers(packages);
    private static final FrameworkDeviceIdle deviceIdle = new FrameworkDeviceIdle(packages);
    private static final FrameworkCursors cursors = new FrameworkCursors(ManagedLauncher::setCursor);
    static { windows.hoverIcons(cursors::hover); }
    // Guest/Android/Adapters/activity_window.c: Bifrost syscall 0x100E ops 2 and 3.
    private static native int openWindow(int width, int height);
    // BIFROST_WINDOW_AWAKE_* (Include/Bifrost/AndroidWindowPlugin.h).
    private static final int AWAKE_NO = 0, AWAKE_GAME = 1, AWAKE_SCREEN_ON = 2;
    private static int awake = AWAKE_NO;  // what the desktop was last told

    private static boolean isGame(ApplicationInfo app) {
        return app.category == ApplicationInfo.CATEGORY_GAME || (app.flags & ApplicationInfo.FLAG_IS_GAME) != 0;
    }
    // A key that types or navigates ends touch mode, and a view that gets the focus after it is tinted
    // (View.switchDefaultFocusHighlight). A game is often one view that keeps the focus, so its whole picture was tinted and
    // no click took it off. View's first constructor reads the setting, for every later view.
    private static void hideFocusHighlight(Context context) throws ReflectiveOperationException {
        new View(context);
        Field enabled = View.class.getDeclaredField("sUseDefaultFocusHighlight");
        enabled.setAccessible(true);
        enabled.setBoolean(null, false);
    }
    // A phone turns its screen off when nobody touches it, unless an app keeps it on. The desktop does not see a gamepad as
    // somebody there, so a game keeps it on by itself; any other app does so when it asks for it, as for a video. None does in
    // the background, where Android too ignores a screen wake lock (PowerManagerService.setWakeLockDisabledStateLocked).
    private static void syncAwake() {
        int now = activities.isBackground() ? AWAKE_NO : isGame(installed.applicationInfo) ? AWAKE_GAME : windows.keepScreenOn() || power.screenOn() ? AWAKE_SCREEN_ON : AWAKE_NO;
        if (now == awake) return;
        awake = now;
        int error = setAwake(now);
        System.out.println("APP_AWAKE " + (now == AWAKE_GAME ? "game" : now == AWAKE_SCREEN_ON ? "screen on" : "no")
                + (error != 0 ? " (" + error + ")" : ""));
    }
    private static native int setWindowIdentity(byte[] titleUtf8, int[] argb, int width, int height);
    private static native int pollWindow(long[] event);
    private static native int connectedGamepad(long[] event);
    // Op 20: starts or stops the host's text input; the rectangle anchors its composition.
    private static native int setTextInput(boolean active, int x, int y, int width, int height);
    static native int setTaskVisible(boolean visible, String activation);

    // An Activity stopped or visible again: its dialogs and popups follow.
    static void appVisible(IBinder token, boolean visible) throws Exception { windows.appVisible(token, visible); }
    static void activityOrder(java.util.List<IBinder> tokens) throws Exception { windows.activityOrder(tokens); }
    // Op 24: the pointer shape over the window, a BIFROST_WINDOW_CURSOR_* value.
    private static native int setCursor(int cursor);
    private static native int windowMetrics(long[] metrics); // pixel width, height, density dpi
    private static native int setAwake(int reason);
    private static native int systemTheme(); // the desktop's colour scheme: 2 dark, 1 light, 0 unknown
    // Ops 31 and 32: new desktop clipboard text into out (its length, 0 none), and the app's copy ("" takes it back).
    private static native int takeClipboard(byte[] out);
    private static native int shareClipboard(byte[] utf8);
    private static final int CLIPBOARD_MAX = 256 * 1024;  // BIFROST_WINDOW_CLIPBOARD_MAX

    // An app's copy goes to the desktop clipboard; a process without the play window keeps it to itself.
    private static void copyToDesktop(String text) {
        if (!windowOpen) return;
        byte[] utf8 = text.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        if (utf8.length <= CLIPBOARD_MAX) shareClipboard(utf8);
    }

    // Ops 37 and 38: the desktop clipboard's picture into a file, a PNG (its size), and the app's copied one.
    private static native int readClipboardImage(int fd);
    private static native int shareClipboardImage(int fd);

    private static ParcelFileDescriptor desktopPicture() throws Exception {
        java.io.FileDescriptor file = android.system.Os.memfd_create("desktop-clipboard", 0);
        try {
            ParcelFileDescriptor png = ParcelFileDescriptor.dup(file);
            int result = readClipboardImage(png.getFd());
            if (result > 0) return png;
            png.close();
            throw new java.io.IOException("No picture on the desktop's clipboard (" + result + ")");
        } finally { android.system.Os.close(file); }
    }

    private static void desktopClipboardChanged(boolean picture) {
        if (picture) { clipboard.fromDesktop(ManagedLauncher::desktopPicture); return; }
        byte[] utf8 = new byte[CLIPBOARD_MAX];
        int length = takeClipboard(utf8);
        if (length > 0) clipboard.fromDesktop(new String(utf8, 0, length, java.nio.charset.StandardCharsets.UTF_8));
    }
    private static native int fixWindow(int width, int height); // non-resizable app: scale the host window to fit

    // The Resolution setting (BIFROST_ANDROID_RESOLUTION): the short side, in pixels, the app's display is drawn at; 0 follows
    // the window. The host reads the same variable, so a value it rejects is no setting here either.
    private static int resolutionSetting() {
        String text = System.getenv("BIFROST_ANDROID_RESOLUTION");
        if (text == null || !text.matches("[0-9]{1,5}")) return 0;
        int value = Integer.parseInt(text);
        return value >= 240 && value <= 4320 ? value : 0;
    }
    private static native int orientWindow(int axis);
    private static boolean fixedWindowSize;
    private static int appliedOrientation = Integer.MIN_VALUE;
    private static native int displaySize(long[] size); // host display pixel width, height
    private static native void setWheelScrolls(boolean scrolls); // what the mouse wheel does where the user chose nothing
    private static native long displayPeriod(); // display clock period in ns, negative errno without a window
    static native int audioConfig(long[] config); // also FrameworkNativeServices.AudioFlinger
    private static native int activeAudioOutputs();
    private static native int processState(int state);

    static void reportProcessState(int state) throws Exception {
        if (!(Boolean) Class.forName("android.os.SystemProperties")
                .getMethod("getBoolean", String.class, boolean.class)
                .invoke(null, "servicemanager.ready", false)) return;
        loadActivityLibrary();
        // Establish this process's realm endpoint before reporting lifecycle.
        Object service = Class.forName("android.os.ServiceManager")
                .getMethod("getService", String.class).invoke(null, "processinfo");
        if (service == null) throw new IllegalStateException("Realm processinfo is unavailable");
        int result = processState(state);
        if (result != 0) throw new IllegalStateException("Process lifecycle report: " + result);
    }

    // The launcher's JNI bridge; loading the same path again is a no-op.
    private static void loadActivityLibrary() {
        System.load("/system/lib64/libbifrost-activity.so");
    }
    private static native long prepareSurface(android.view.Surface surface, boolean opaque);
    private static native void releaseSurface(long window);

    private static void checkServiceRegistration() throws Exception {
        if (!(Boolean) Class.forName("android.os.SystemProperties")
                .getMethod("getBoolean", String.class, boolean.class)
                .invoke(null, "servicemanager.ready", false))
            return;
        Class<?> manager = Class.forName("android.os.ServiceManager");
        Method add = manager.getMethod("addService", String.class, IBinder.class);
        Method check = manager.getMethod("checkService", String.class);
        // Exercise real libbinder Parcel recycling and local Binder unflattening,
        // independently of the Java service cache used by the framework stubs.
        for (int i = 0; i < 8; ++i) {
            Binder binder = new Binder();
            add.invoke(null, "bifrost.registration_probe", binder);
            if (check.invoke(null, "bifrost.registration_probe") != binder)
                throw new AssertionError("registered Binder identity changed");
        }
        System.out.println("ACTIVITY_SERVICE_REGISTRATION_OK");
    }

    public static final class ProbeActivity extends Activity {
        @Override
        protected void onCreate(Bundle state) {
            super.onCreate(state);
            created = true;
            System.out.println("ACTIVITY_CREATED");
        }
    }

    private static InputDevice virtualKeyboard;
    // The virtual keyboard EventHub always creates (id -1, classes
    // KEYBOARD|ALPHAKEY|DPAD, name "Virtual"): KeyCharacterMap.load falls
    // back to it, and Unity's render thread loads it during startup. Its map
    // is Virtual.kcm (FrameworkKeyboard). The Builder is a hidden API, reached
    // by reflection like the other hidden framework calls in this probe.
    private static synchronized InputDevice virtualKeyboardDevice() throws Exception {
        if (virtualKeyboard != null) return virtualKeyboard;
        Object map = FrameworkKeyboard.characterMap();
        Object builder = Class.forName("android.view.InputDevice$Builder")
                .getConstructor().newInstance();
        call(builder, "setId", new Class<?>[] {int.class},
                KeyCharacterMap.VIRTUAL_KEYBOARD);
        call(builder, "setName", new Class<?>[] {String.class}, "Virtual");
        call(builder, "setSources", new Class<?>[] {int.class},
                InputDevice.SOURCE_KEYBOARD | InputDevice.SOURCE_DPAD);
        call(builder, "setKeyboardType", new Class<?>[] {int.class},
                InputDevice.KEYBOARD_TYPE_ALPHABETIC);
        call(builder, "setKeyCharacterMap",
                new Class<?>[] {Class.forName("android.view.KeyCharacterMap")}, map);
        virtualKeyboard = (InputDevice) call(builder, "build", new Class<?>[0]);
        return virtualKeyboard;
    }

    // The screen the host's mouse and fingers touch, with TouchInputMapper's ranges (populateDeviceInfo). Apps look for it: EA's
    // engine counts the devices with SOURCE_TOUCHSCREEN and drops every touch when there are none. The desktop keyboard's keys
    // carry this id too, so its map is the virtual keyboard's.
    private static InputDevice touchscreenDevice() throws Exception {
        Object builder = Class.forName("android.view.InputDevice$Builder").getConstructor().newInstance();
        call(builder, "setId", new Class<?>[] {int.class}, FrameworkGamepads.TOUCHSCREEN);
        call(builder, "setGeneration", new Class<?>[] {int.class}, gamepads.touchscreenGeneration());
        call(builder, "setName", new Class<?>[] {String.class}, "Bifrost Touchscreen");
        call(builder, "setDescriptor", new Class<?>[] {String.class}, "bifrost-touchscreen");
        call(builder, "setSources", new Class<?>[] {int.class}, InputDevice.SOURCE_TOUCHSCREEN);
        call(builder, "setKeyboardType", new Class<?>[] {int.class}, InputDevice.KEYBOARD_TYPE_NONE);
        call(builder, "setKeyCharacterMap", new Class<?>[] {KeyCharacterMap.class}, FrameworkKeyboard.characterMap());
        android.graphics.Rect screen = displays.bounds();
        float[][] ranges = {{MotionEvent.AXIS_X, screen.width() - 1}, {MotionEvent.AXIS_Y, screen.height() - 1},
                {MotionEvent.AXIS_PRESSURE, 1}, {MotionEvent.AXIS_SIZE, 1}};
        for (float[] range : ranges)
            call(builder, "addMotionRange", new Class<?>[] {int.class, int.class, float.class, float.class, float.class,
                    float.class, float.class}, (int) range[0], InputDevice.SOURCE_TOUCHSCREEN, 0f, range[1], 0f, 0f, 0f);
        return (InputDevice) call(builder, "build", new Class<?>[0]);
    }

    // Native platform Binder services (audio policy/flinger, sensors and the
    // SurfaceFlinger display-event channel): Framework/FrameworkNativeServices.java.
    private static final Binder audioPolicy = new FrameworkNativeServices.AudioPolicy();
    private static final Binder audioFlinger = new FrameworkNativeServices.AudioFlinger();
    private static final Binder audioService = new FrameworkNativeServices.AudioService();
    private static final Binder mediaMetrics = new FrameworkNativeServices.MediaMetrics();
    private static final Binder sensorService = new FrameworkNativeServices.SensorService();
    private static boolean sensorServiceRegistered;
    private static final Binder surfaceComposer = new FrameworkNativeServices.SurfaceComposer(displays);
    private static final Binder transactionComposer = new FrameworkNativeServices.TransactionComposer();

    private static ByteBuffer readDisplayEvent(ParcelFileDescriptor channel, boolean wait) throws Exception {
        long until = System.nanoTime() + 2000000000L;
        byte[] packet = new byte[216];
        do {
            try {
                if (Os.read(channel.getFileDescriptor(), packet, 0, packet.length) != packet.length)
                    throw new AssertionError("wrong display event size");
                return ByteBuffer.wrap(packet).order(ByteOrder.LITTLE_ENDIAN);
            } catch (ErrnoException error) {
                if (error.errno != OsConstants.EAGAIN) throw error;
                if (!wait) return null;
            }
            Thread.sleep(2);
        } while (System.nanoTime() < until);
        throw new AssertionError("display channel timed out");
    }

    private static void checkDisplayConnection() throws Exception {
        Parcel data = Parcel.obtain(), reply = Parcel.obtain();
        FrameworkNativeServices.DisplayEventConnection connection = null;
        ParcelFileDescriptor receive = null, send = null;
        try {
            data.writeInterfaceToken(FrameworkNativeServices.SurfaceComposer.DESCRIPTOR);
            data.writeInt(0); data.writeInt(0); data.writeStrongBinder(null);
            if (!surfaceComposer.transact(2, data, reply, 0)) throw new AssertionError("no display connection");
            reply.readException();
            connection = (FrameworkNativeServices.DisplayEventConnection) reply.readStrongBinder();
            data.setDataSize(0); reply.setDataSize(0);
            data.setDataPosition(0); reply.setDataPosition(0);
            data.writeInterfaceToken(FrameworkNativeServices.DisplayEventConnection.DESCRIPTOR);
            connection.transact(1, data, reply, 0);
            reply.readException();
            if (reply.readInt() != 1) throw new AssertionError("null BitTube");
            receive = reply.readFileDescriptor(); send = reply.readFileDescriptor();
            ByteBuffer hotplug = readDisplayEvent(receive, true);
            if (hotplug.getInt(0) != 0x706c7567 || hotplug.getLong(8) != FrameworkNativeServices.PHYSICAL_DISPLAY_ID || hotplug.get(24) != 1)
                throw new AssertionError("missing initial hotplug");
            for (int step = 0; step < 4; step++) {
                data.setDataSize(0); reply.setDataSize(0);
                data.setDataPosition(0); reply.setDataPosition(0);
                data.writeInterfaceToken(FrameworkNativeServices.DisplayEventConnection.DESCRIPTOR);
                if (step == 0) { // query future frame timeline
                    connection.transact(4, data, reply, 0);
                    reply.readException();
                    if (reply.readInt() != 1 || reply.readLong() != FrameworkNativeServices.displayPeriodNs() ||
                            reply.readInt() != 0 || reply.readInt() != 1)
                        throw new AssertionError("invalid vsync timeline");
                    long id = reply.readLong(), deadline = reply.readLong(), presentation = reply.readLong();
                    if (id <= 0 || deadline >= presentation || presentation - deadline != 2000000)
                        throw new AssertionError("invalid frame deadline");
                    Thread.sleep(40);
                    if (readDisplayEvent(receive, false) != null) throw new AssertionError("unsolicited vsync");
                } else if (step == 1) {
                    connection.transact(3, data, null, IBinder.FLAG_ONEWAY);
                    ByteBuffer frame = readDisplayEvent(receive, true);
                    if (frame.getInt(0) != 0x7673796e || frame.getLong(32) != FrameworkNativeServices.displayPeriodNs() || frame.getInt(44) != 1)
                        throw new AssertionError("invalid one-shot vsync");
                    Thread.sleep(40);
                    if (readDisplayEvent(receive, false) != null) throw new AssertionError("one-shot repeated");
                } else {
                    data.writeInt(step == 2 ? 2 : 0);
                    connection.transact(2, data, reply, 0);
                    reply.readException();
                    if (step == 2) {
                        ByteBuffer first = readDisplayEvent(receive, true), second = readDisplayEvent(receive, true);
                        if ((first.getInt(24) & 1) != 0 || (second.getInt(24) & 1) != 0 ||
                                second.getLong(16) <= first.getLong(16))
                            throw new AssertionError("invalid periodic vsync rate");
                    } else {
                        while (readDisplayEvent(receive, false) != null) { }
                        Thread.sleep(40);
                        if (readDisplayEvent(receive, false) != null) throw new AssertionError("vsync rate zero still active");
                    }
                }
            }
        } finally {
            if (connection != null) connection.close();
            if (receive != null) receive.close();
            if (send != null) send.close();
            data.recycle(); reply.recycle();
        }
    }

    private static void checkFrameworkVsync() throws Exception {
        if (!sensorServiceRegistered) return;
        checkDisplayConnection();
        CountDownLatch done = new CountDownLatch(2);
        AtomicReference<Throwable> failure = new AtomicReference<>();
        HandlerThread[] threads = new HandlerThread[2];
        for (int i = 0; i < threads.length; i++) {
            HandlerThread owner = new HandlerThread("FrameworkVsyncProbe" + i);
            threads[i] = owner;
            owner.start();
            new Handler(owner.getLooper()).post(() -> {
                try {
                    android.view.Choreographer choreographer = android.view.Choreographer.getInstance();
                    android.view.Choreographer.FrameCallback cancelled = time -> {
                        failure.compareAndSet(null, new AssertionError("cancelled frame callback ran"));
                    };
                    choreographer.postFrameCallback(cancelled);
                    choreographer.removeFrameCallback(cancelled);
                    choreographer.postFrameCallback(new android.view.Choreographer.FrameCallback() {
                        private int count;
                        private long previous;
                        @Override public void doFrame(long time) {
                            try {
                                if (Thread.currentThread() != owner || time <= previous || time > System.nanoTime())
                                    throw new AssertionError("wrong frame owner or timestamp");
                                previous = time;
                                if (++count < 4) choreographer.postFrameCallback(this);
                                else new Handler(owner.getLooper()).post(() -> {
                                    try {
                                        android.view.Choreographer.class.getDeclaredMethod("releaseInstance")
                                                .invoke(null);
                                    } catch (Throwable error) { failure.compareAndSet(null, error); }
                                    done.countDown();
                                });
                            } catch (Throwable error) {
                                failure.compareAndSet(null, error);
                                done.countDown();
                            }
                        }
                    });
                } catch (Throwable error) {
                    failure.compareAndSet(null, error);
                    done.countDown();
                }
            });
        }
        boolean completed;
        try { completed = done.await(20, TimeUnit.SECONDS); }
        finally { for (HandlerThread thread : threads) thread.quitSafely(); }
        if (!completed) throw new AssertionError("framework vsync timed out");
        if (failure.get() != null) throw new AssertionError("framework vsync failed", failure.get());
        System.out.println("ACTIVITY_FRAMEWORK_VSYNC_OK");
    }

    private static void checkSensorService(Context context) throws Exception {
        if (!sensorServiceRegistered) return;
        IBinder binder = (IBinder) Class.forName("android.os.ServiceManager")
                .getMethod("checkService", String.class).invoke(null, "sensorservice");
        if (binder == null || !FrameworkNativeServices.SensorService.DESCRIPTOR.equals(binder.getInterfaceDescriptor()))
            throw new AssertionError("native sensor service was not published");
        // Check the raw native reply layout, including non-default device ids.
        for (int code : new int[] {1, 4, 7, 3, 8, 9, 2}) {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(FrameworkNativeServices.SensorService.DESCRIPTOR);
                if (code == 1 || code == 4 || code == 7) data.writeString(context.getPackageName());
                if (code == 7) data.writeInt(42);
                boolean handled = binder.transact(code, data, reply, 0);
                if (code == 2) {
                    if (handled) throw new AssertionError("unsupported sensor connection accepted");
                } else if (!handled || reply.dataSize() != 4 || reply.readInt() != 0) {
                    throw new AssertionError("invalid native sensor reply: " + code);
                }
            } finally { data.recycle(); reply.recycle(); }
        }
        for (boolean badToken : new boolean[] {true, false}) {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(badToken ? "invalid.sensor.interface" : FrameworkNativeServices.SensorService.DESCRIPTOR);
                if (!badToken) data.writeInt(123); // injection queries have no arguments
                try {
                    binder.transact(3, data, reply, 0);
                    reply.readException(); // remote Binder serializes the rejection
                    throw new AssertionError("malformed sensor query accepted");
                } catch (SecurityException | android.os.BadParcelableException expected) {
                    // Local Binder throws directly; remote Binder writes an exception.
                }
            } finally { data.recycle(); reply.recycle(); }
        }
        // This goes through SystemSensorManager JNI and the real libsensor
        // client, so a cache-only Java service cannot make this check pass.
        SensorManager sensors = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        if (sensors == null || !sensors.getSensorList(Sensor.TYPE_ALL).isEmpty()
                || !sensors.getDynamicSensorList(Sensor.TYPE_ALL).isEmpty()
                || sensors.getDefaultSensor(Sensor.TYPE_ACCELEROMETER) != null
                || sensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE) != null)
            throw new AssertionError("sensorless device reported sensors");
        System.out.println("ACTIVITY_SENSOR_SERVICE_OK");
    }

    // Unity's render thread loads the virtual keyboard's character map on
    // startup; without this service that lookup crashes the process.
    private static void checkInputService(Context context) throws Exception {
        InputManager inputs = (InputManager) context.getSystemService(Context.INPUT_SERVICE);
        if (inputs == null) throw new AssertionError("input service unavailable");
        boolean virtual = false;
        for (int id : inputs.getInputDeviceIds())
            virtual |= id == KeyCharacterMap.VIRTUAL_KEYBOARD;
        if (!virtual) throw new AssertionError("virtual keyboard missing from input devices");
        InputDevice device = inputs.getInputDevice(KeyCharacterMap.VIRTUAL_KEYBOARD);
        if (device == null || device.getKeyCharacterMap() == null)
            throw new AssertionError("virtual keyboard has no key character map");
        KeyCharacterMap map = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);
        if (map == null) throw new AssertionError("virtual key character map did not load");
        // Virtual.kcm: a FULL US QWERTY map. Any unknown device id falls back to it.
        if (map.getKeyboardType() != KeyCharacterMap.FULL
                || map.get(KeyEvent.KEYCODE_A, 0) != 'a'
                || map.get(KeyEvent.KEYCODE_A, KeyEvent.META_SHIFT_ON) != 'A'
                || map.get(KeyEvent.KEYCODE_1, KeyEvent.META_SHIFT_ON) != '!'
                || KeyCharacterMap.load(1).getKeyboardType() != KeyCharacterMap.FULL)
            throw new AssertionError("virtual keyboard is not the FULL US QWERTY map");
        System.out.println("ACTIVITY_INPUT_SERVICE_OK");
    }

    // Exercise the same active-network/capabilities/callback path Unity uses.
    private static void checkGameServices(Context context) throws Exception {
        GameManager games = (GameManager) context.getSystemService(Context.GAME_SERVICE);
        if (games == null || games.getGameMode() != GameManager.GAME_MODE_STANDARD)
            throw new AssertionError("game service did not report standard mode");
        connectivity.check(context);
        System.out.println("ACTIVITY_GAME_SERVICES_OK");
    }

    private static UnsupportedOperationException unsupported(String service, String method) {
        FrameworkServices.unsupported(service, method);
        return new UnsupportedOperationException(service + "." + method);
    }

    // A relaunch replaces the launcher Activity's instance; the process state follows the live one.
    static void activityReplaced(Activity old, Activity fresh) {
        if (activeActivity == old) activeActivity = fresh;
    }

    private static boolean activityResumed() throws Exception {
        Activity activity = activeActivity;
        return activity != null && (Boolean) call(activity, "isResumed", new Class<?>[0]);
    }

    private static void memoryState(ActivityManager.RunningAppProcessInfo info) throws Exception {
        if (info == null) throw new IllegalArgumentException("outState is null");
        boolean resumed = activityResumed();
        info.pid = Process.myPid();
        info.uid = Process.myUid();
        info.importance = resumed ? ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                : ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
        // One app process, no trim callbacks or OOM adjustment dependencies.
        info.lastTrimLevel = 0;
        info.lru = 0;
        info.importanceReasonCode = ActivityManager.RunningAppProcessInfo.REASON_UNKNOWN;
    }

    // What ProcessList.getMemoryInfo reports: totals from /proc/meminfo,
    // the home-app OOM level as the threshold, low-memory by comparison.
    private static void memoryInfo(ActivityManager.MemoryInfo info) throws Exception {
        if (info == null) throw new IllegalArgumentException("outInfo is null");
        long totalKb = 0, availKb = 0;
        java.io.BufferedReader reader =
                new java.io.BufferedReader(new java.io.FileReader("/proc/meminfo"));
        try {
            for (String line = reader.readLine(); line != null; line = reader.readLine()) {
                String[] parts = line.split("\\s+");
                if (parts.length == 3 && parts[2].equals("kB")) {
                    if (parts[0].equals("MemTotal:")) totalKb = Long.parseLong(parts[1]);
                    if (parts[0].equals("MemAvailable:")) availKb = Long.parseLong(parts[1]);
                }
            }
        } finally {
            reader.close();
        }
        if (totalKb <= 0 || availKb <= 0)
            throw new IllegalStateException("unreadable /proc/meminfo");
        info.totalMem = totalKb * 1024;
        info.availMem = availKb * 1024;
        info.threshold = info.totalMem / 16;
        info.lowMemory = info.availMem < info.threshold;
    }

    private static void appDirectories(String packageName, String path) throws Exception {
        if (installed == null || !installed.packageName.equals(packageName))
            throw new SecurityException("Unknown mkdirs package: " + packageName);
        File directory = new File(path).getCanonicalFile();
        String canonical = directory.getPath();
        boolean allowed = false;
        for (String type : new String[] {"data", "obb", "media"}) {
            String root = "/storage/emulated/0/Android/" + type + "/" + packageName;
            allowed |= canonical.equals(root) || canonical.startsWith(root + "/");
        }
        if (!allowed) throw new SecurityException("Invalid mkdirs path: " + path);
        if (!directory.isDirectory() && !directory.mkdirs() && !directory.isDirectory())
            throw new IllegalStateException("Failed to prepare " + path);
    }

    // Public AudioManager queries the app SDKs use; the probe starts no stream.
    static boolean hostAudioActive() {
        loadActivityLibrary();
        int active = activeAudioOutputs();
        if (active < 0) throw new IllegalStateException("host audio state unavailable: " + active);
        return active > 0;
    }

    private static void checkAudioService(Context context) throws Exception {
        AudioManager audio = (AudioManager) context.getSystemService(Context.AUDIO_SERVICE);
        if (audio == null || audio.getMode() != AudioManager.MODE_NORMAL || !audio.isVolumeFixed()
                || audio.isMusicActive() || activeAudioOutputs() != 0)
            throw new AssertionError("audio service state differs from an idle device");
        System.out.println("ACTIVITY_AUDIO_SERVICE_OK");
    }

    private static void checkRuntimeServices(Context context, boolean resumed) throws Exception {
        checkSensorService(context);
        checkAudioService(context);
        checkInputService(context);
        inputMethod.check(context);
        checkGameServices(context);
        TelephonyManager telephony = (TelephonyManager)
                context.getSystemService(Context.TELEPHONY_SERVICE);
        // A device without a radio has no country, but its per-process
        // TelephonyServiceManager must still be initialized (as in ActivityThread.main).
        if (telephony == null || !telephony.getNetworkCountryIso().isEmpty())
            throw new AssertionError("virtual device unexpectedly reports a mobile network");
        System.out.println("ACTIVITY_TELEPHONY_SERVICE_OK");
        try (android.database.CursorWindow window = new android.database.CursorWindow("bifrost-probe")) {
            if (!window.setNumColumns(1) || !window.allocRow() ||
                    !window.putLong(42, 0, 0) || window.getLong(0, 0) != 42)
                throw new AssertionError("CursorWindow shared memory round-trip failed");
        }
        System.out.println("ACTIVITY_SHARED_MEMORY_OK");
        ActivityManager activityManager = (ActivityManager)
                context.getSystemService(Context.ACTIVITY_SERVICE);
        if (!activityManager.getHistoricalProcessExitReasons(null, 0, 0).isEmpty()
                || !activityManager.getHistoricalProcessExitReasons(
                        context.getPackageName(), Process.myPid(), 1).isEmpty())
            throw new AssertionError("launcher unexpectedly reports historical exits");
        try {
            activityManager.getHistoricalProcessExitReasons("bifrost.foreign.package", 0, 0);
            throw new AssertionError("foreign exit history query was permitted");
        } catch (SecurityException expected) {
            // Only the launcher's own package/UID is available to this caller.
        }
        System.out.println("ACTIVITY_EXIT_HISTORY_OK");
        if (!activityManager.getHistoricalProcessStartReasons(0).isEmpty())
            throw new AssertionError("launcher unexpectedly reports historical starts");
        Object historyService = call(ActivityManager.class, "getService", new Class<?>[0]);
        Method historyQuery = Class.forName("android.app.IActivityManager").getMethod(
                "getHistoricalProcessStartReasons", String.class, int.class, int.class);
        Object ownHistory = historyQuery.invoke(historyService, context.getPackageName(), 1, 0);
        if (!((List<?>) call(ownHistory, "getList", new Class<?>[0])).isEmpty())
            throw new AssertionError("launcher unexpectedly reports package start history");
        try {
            historyQuery.invoke(historyService, "bifrost.foreign.package", 1, 0);
            throw new AssertionError("foreign start history query was permitted");
        } catch (java.lang.reflect.InvocationTargetException expected) {
            if (!(expected.getCause() instanceof SecurityException)) throw expected;
            // Start history follows the same package/UID boundary as exit history.
        }
        for (int user : new int[] {-1, -2, 1}) {
            try {
                historyQuery.invoke(historyService, null, 1, user);
                throw new AssertionError("invalid/foreign start history user was permitted");
            } catch (java.lang.reflect.InvocationTargetException expected) {
                Throwable cause = expected.getCause();
                if (user < 0 ? !(cause instanceof IllegalArgumentException)
                        : !(cause instanceof SecurityException))
                    throw new AssertionError("incorrect start history user exception", cause);
            }
        }
        System.out.println("ACTIVITY_START_HISTORY_OK");
        ActivityManager.RunningAppProcessInfo info = new ActivityManager.RunningAppProcessInfo();
        info.lastTrimLevel = 99;
        info.importanceReasonCode = 99;
        ActivityManager.getMyMemoryState(info);
        int importance = resumed ? ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                : ActivityManager.RunningAppProcessInfo.IMPORTANCE_CACHED;
        if (info.pid != Process.myPid() || info.uid != Process.myUid()
                || info.importance != importance || info.lastTrimLevel != 0
                || info.lru != 0 || info.importanceReasonCode != 0)
            throw new AssertionError("process memory state differs from launcher state");
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        ((ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE)).getMemoryInfo(memory);
        if (memory.totalMem <= 0 || memory.availMem <= 0 || memory.lowMemory)
            throw new AssertionError("device memory info reports pressure");
        System.out.println("APP_MEMORY_OK totalMb=" + memory.totalMem / 1048576);
        PowerManager power = (PowerManager) context.getSystemService(Context.POWER_SERVICE);
        if (power == null || power.isInteractive() != windowOpen || power.isPowerSaveMode()
                || power.isDeviceIdleMode() || power.getCurrentThermalStatus() != 0
                || !Float.isNaN(power.getThermalHeadroom(0)))
            throw new AssertionError("virtual-device power state differs from window state");
        int[] status = {-1};
        PowerManager.OnThermalStatusChangedListener listener = value -> status[0] = value;
        power.addThermalStatusListener(Runnable::run, listener);
        if (status[0] != 0) throw new AssertionError("thermal listener missed initial status");
        power.removeThermalStatusListener(listener);
        if (installed != null) {
            List<ActivityManager.RunningAppProcessInfo> processes = ((ActivityManager)
                    context.getSystemService(Context.ACTIVITY_SERVICE)).getRunningAppProcesses();
            String processName = installed.applicationInfo.processName != null
                    ? installed.applicationInfo.processName : installed.packageName;
            if (processes == null || processes.size() != 1)
                throw new AssertionError("launcher process missing from process list");
            ActivityManager.RunningAppProcessInfo process = processes.get(0);
            if (process.pid != Process.myPid() || process.uid != Process.myUid()
                    || process.importance != importance || !processName.equals(process.processName)
                    || !Arrays.equals(process.pkgList, new String[] {installed.packageName}))
                throw new AssertionError("process list differs from launcher state");
            System.out.println("APP_PROCESS_LIST_OK " + process.processName);
            boolean notify = context.checkSelfPermission("android.permission.POST_NOTIFICATIONS")
                    == PackageManager.PERMISSION_GRANTED;
            if (context.getSystemService(android.app.NotificationManager.class).areNotificationsEnabled() != notify)
                throw new AssertionError("notification enablement differs from POST_NOTIFICATIONS grant");
            // Firebase measurement verifies its caller through AppOpsManager.checkPackage.
            android.app.AppOpsManager appOps = context.getSystemService(android.app.AppOpsManager.class);
            if (appOps == null) throw new AssertionError("AppOpsManager is unavailable");
            appOps.checkPackage(Process.myUid(), installed.packageName);
            for (String foreign : new String[] {"bifrost.missing.package", "root", "com.android.shell"}) {
                try {
                    appOps.checkPackage(Process.myUid(), foreign);
                    throw new AssertionError("checkPackage accepted " + foreign + " for the app uid");
                } catch (SecurityException expected) {
                    // AppOpsService returns MODE_ERRORED for packages the uid does not own.
                }
            }
            System.out.println("APP_APP_OPS_OK");
            File cache = context.getExternalCacheDir();
            if (cache == null || !cache.isDirectory())
                throw new AssertionError("external app cache was not created");
            try {
                appDirectories(installed.packageName, "/storage/emulated/0/Android/data/"
                        + installed.packageName + "/../other-package/cache");
                throw new AssertionError("mkdirs allowed a path outside the app directory");
            } catch (SecurityException expected) {
                // Canonicalization must reject traversal before filesystem mutation.
            }
        }
        System.out.println("APP_RUNTIME_SERVICES_OK resumed=" + resumed);
    }

    private static void installServices(boolean serviceChild) throws Exception {
        jobs.install(services);
        appOps.install(services);
        services.diagnostic = diagnostic;
        connectivity.install(services);
        wifi.install(services);
        new FrameworkNsd(services).install();
        inputMethod.install(services);
        users.install(services);
        deviceIdle.install(services);
        appWidgets.install(services);
        roles.install(services);
        shortcuts.install(services);
        uriGrants.install(services);
        // The runner provisions one writable emulated volume for user 0.
        // Android 15's VolumeInfo.buildStorageVolume uses the same path for
        // both app and internal access to an emulated volume.
        File storage = new File("/storage/emulated/0");
        StorageVolume volume = StorageVolume.class.getConstructor(String.class, File.class,
                File.class, String.class, boolean.class, boolean.class, boolean.class,
                boolean.class, boolean.class, long.class, UserHandle.class, UUID.class,
                String.class, String.class).newInstance("emulated;0", storage, storage,
                        "Internal shared storage", true, false, true, false, false, 0L,
                        UserHandle.class.getConstructor(int.class).newInstance(0),
                        Class.forName("android.os.storage.StorageManager")
                                .getField("UUID_DEFAULT").get(null), null, "mounted");
        services.register("mount", "android.os.storage.IStorageManager", (method, a) -> {
            if (method.equals("getVolumeList"))
                return ((Integer) a[0]) == 0 ? new StorageVolume[] {volume} : new StorageVolume[0];
            // StorageManagerService.getAllocatableBytes: usable space beyond the low-storage reserve
            // (a twentieth of the volume, at most 500 MiB); nothing is preallocated.
            if (method.equals("getAllocatableBytes") || method.equals("allocateBytes")) {
                java.io.File data = new java.io.File("/data");
                long free = Math.max(0, data.getUsableSpace() - Math.min(data.getTotalSpace() / 20, 500L << 20));
                if (method.equals("getAllocatableBytes")) return free;
                if ((Long) a[1] > free)
                    throw (RuntimeException) Class.forName("android.os.ParcelableException")
                            .getConstructor(Throwable.class).newInstance(new java.io.IOException(
                                    "Failed to allocate " + a[1] + " because only " + free + " allocatable"));
                return null;
            }
            // StorageManagerService.fixupAppDir asks vold to reset an app directory's ownership after the app
            // changed it; the directories here are ordinary files of the one user.
            if (method.equals("fixupAppDir")) {
                java.util.Objects.requireNonNull(a[0], "path");
                return null;
            }
            if (method.equals("mkdirs")) {
                appDirectories((String) a[0], (String) a[1]);
                return null;
            }
            throw unsupported("mount", method);
        });
        displays.install(services, packages);
        // The id list holds the virtual keyboard, the touchscreen and the
        // host's gamepads. Host key/touch events do not pass through
        // this service: the play loop pumps them from the window backend and
        // dispatches them to the Activity directly, bypassing ViewRootImpl's
        // input stages (which are not attached here).
        java.util.Set<IBinder> sensorListeners = ConcurrentHashMap.newKeySet();
        services.register("input", "android.hardware.input.IInputManager", (method, a) -> {
            switch (method) {
                // DeviceConfig holds no velocity-tracker override, as on a
                // fresh device; the client falls back to its default strategy.
                case "getVelocityTrackerStrategy": return null;
                // Host gamepads come and go; the virtual keyboard and the touchscreen always stay.
                case "registerInputDevicesChangedListener": gamepads.register(a[0]); return null;
                case "getInputDeviceIds":
                    return gamepads.deviceIds(KeyCharacterMap.VIRTUAL_KEYBOARD);
                // A WebView (an ad) asks every gamepad which buttons it has; an exception here killed the app.
                case "hasKeys":
                    return gamepads.hasKeys((Integer) a[0], (int[]) a[2], (boolean[]) a[3], KeyCharacterMap.VIRTUAL_KEYBOARD);
                case "getVibratorIds": return gamepads.vibrators.ids((Integer) a[0]);
                case "isVibrating": return gamepads.vibrators.isVibrating((Integer) a[0]);
                case "vibrate": gamepads.vibrators.vibrate((Integer) a[0], a[1], (IBinder) a[2]); return null;
                case "vibrateCombined": gamepads.vibrators.vibrateCombined((Integer) a[0], a[1], (IBinder) a[2]); return null;
                case "cancelVibrate": gamepads.vibrators.cancel((Integer) a[0], (IBinder) a[1]); return null;
                case "registerVibratorStateListener": return gamepads.vibrators.register((Integer) a[0], (IInterface) a[1]);
                case "unregisterVibratorStateListener": return gamepads.vibrators.unregister((Integer) a[0], (IInterface) a[1]);
                // Host events carry no signature to verify, and the host pointer cannot be captured.
                case "verifyInputEvent": java.util.Objects.requireNonNull(a[0], "event"); return null;
                case "requestPointerCapture": java.util.Objects.requireNonNull(a[0], "channel"); return null;
                // ViewRootImpl asks for a shape after each mouse event. The host's cursor follows the hover events (FrameworkCursors).
                case "setPointerIcon": return true;
                // InputManagerService on devices without sensors: none can be enabled, and one listener per process may
                // still register.
                case "disableSensor": return null;
                case "enableSensor": return false;
                case "registerSensorListener": {
                    IBinder token = ((IInterface) java.util.Objects.requireNonNull(a[0], "listener")).asBinder();
                    synchronized (sensorListeners) {
                        return sensorListeners.isEmpty() && sensorListeners.add(token);
                    }
                }
                case "unregisterSensorListener":
                    sensorListeners.remove(((IInterface) java.util.Objects.requireNonNull(a[0], "listener")).asBinder());
                    return null;
                case "getInputDevice":
                    switch ((Integer) a[0]) {
                        case KeyCharacterMap.VIRTUAL_KEYBOARD: return virtualKeyboardDevice();
                        case FrameworkGamepads.TOUCHSCREEN: return touchscreenDevice();
                        default: return gamepads.device((Integer) a[0]);
                    }
                default: throw unsupported("input", method);
            }
        });
        // The installed package is marked as a game with no mode override;
        // the platform default is standard mode. Game-state listeners are
        // kept nowhere: nothing observes here.
        services.register("game", "android.app.IGameManagerService", (method, a) -> {
            switch (method) {
                case "getGameMode": return GameManager.GAME_MODE_STANDARD;
                case "setGameState": return null;
                default: throw unsupported("game", method);
            }
        });
        // Android 15 ViewRootImpl looks this service up for every window and logs an error without
        // it. Nothing here shares the screen, so there is nothing to protect: the one-way report
        // (window token, package, whether sensitive content is shown) is validated and dropped.
        services.register("sensitive_content_protection_service",
                "android.view.ISensitiveContentProtectionManager", (method, a) -> {
            switch (method) {
                case "setSensitiveContentProtection":
                    java.util.Objects.requireNonNull(a[0], "windowToken");
                    java.util.Objects.requireNonNull(a[1], "packageName");
                    return null;
                default: throw unsupported("sensitive_content_protection_service", method);
            }
        });
        packages.register(services);
        // Service children share the session's Binder registry. These are
        // device services (system_server/surfaceflinger on Android): a child
        // must not replace the session's entries, or their clients see a
        // death notification and an empty registry when the child exits.
        if (!serviceChild && (Boolean) Class.forName("android.os.SystemProperties")
                .getMethod("getBoolean", String.class, boolean.class)
                .invoke(null, "servicemanager.ready", false)) {
            // Register the VM before publishing Java-backed native services:
            // an SDK's own pthread may call them before an Activity opens.
            loadActivityLibrary();
            Class.forName("android.os.ServiceManager").getMethod(
                    "addService", String.class, IBinder.class)
                    .invoke(null, "sensorservice", sensorService);
            sensorServiceRegistered = true;
            Class.forName("android.os.ServiceManager").getMethod(
                    "addService", String.class, IBinder.class)
                    .invoke(null, "SurfaceFlingerAIDL", surfaceComposer);
            Class.forName("android.os.ServiceManager").getMethod(
                    "addService", String.class, IBinder.class)
                    .invoke(null, "SurfaceFlinger", transactionComposer);
            Method add = Class.forName("android.os.ServiceManager").getMethod(
                    "addService", String.class, IBinder.class);
            add.invoke(null, "media.audio_policy", audioPolicy);
            add.invoke(null, "media.audio_flinger", audioFlinger);
            add.invoke(null, "audio", audioService);
            add.invoke(null, "media.metrics", mediaMetrics);
        }
        audio.install(services);
        new FrameworkMediaRouter(packages).install(services);
        new FrameworkMediaSessions(packages).install(services);
        boolean[] masterSync = {true};
        services.register("content", "android.content.IContentService", (method, a) -> {
            // ContentService: no sync adapter is registered, so no authority is syncable, and the master
            // sync switch starts on.
            if (method.equals("getIsSyncable") || method.startsWith("getMasterSync")) {
                requirePermission("READ_SYNC_SETTINGS");
                return method.equals("getIsSyncable") ? (Object) 0 : (Object) masterSync[0];
            }
            if (method.startsWith("setMasterSync")) {
                requirePermission("WRITE_SYNC_SETTINGS");
                masterSync[0] = (Boolean) a[0];
                return null;
            }
            return content.call(method, a);
        });
        services.register("window", "android.view.IWindowManager", (method, a) -> {
            switch (method) {
                case "hasNavigationBar": return false;
                // ViewRootImpl.ensureTouchMode: a key leaves touch mode, a touch enters it (FrameworkWindows tells every window).
                case "setInTouchMode":
                case "setInTouchModeOnAllDisplays":
                    windows.setInTouchMode((Boolean) a[0]);
                    return null;
                case "isInTouchMode": return windows.inTouchMode();
                // DisplayContent.getPreferredOptionsPanelGravity without a side navigation bar.
                case "getPreferredOptionsPanelGravity": return android.view.Gravity.CENTER | android.view.Gravity.BOTTOM;
                // StrictMode's red border around the screen; there is no screen decoration here.
                case "showStrictModeViolation": return null;
                case "watchRotation": return displays.watchRotation((IInterface) a[0], (Integer) a[1]);
                case "removeRotationWatcher": displays.removeRotationWatcher((IInterface) a[0]); return null;
                case "getCurrentAnimatorScale": return 1f;
                case "getWindowInsets": return displays.windowInsets((Integer) a[0], a[2]);
                case "attachWindowContextToDisplayArea":
                    return displays.attachWindowContext(a[0], (IBinder) a[1], (Integer) a[2], (Integer) a[3]);
                case "detachWindowContext":
                    displays.detachWindowContext((IBinder) a[0]);
                    return null;
                // Dialogs and popup windows (WindowManagerGlobal.getWindowSession).
                case "openSession": return windows.openSession(services);
                default:
                    if (keyguard.handlesWindow(method)) return keyguard.window(method, a);
                    throw unsupported("window", method);
            }
        });
        power.install(services);
        notifications.install(services);
        serviceRuntime.notifications(notifications);
        permissions.install(services);
        uiMode.install(services);
        battery.install(services);
        telephony.install(services);
        vibrator.install(services);
        usageStats.install(services);
        networkStats.install(services);
        mediaMetricsManager.install(services);
        locales.install(services);
        legacyPermissions.install(services);
        auth.install(services);
        keyguard.install(services);
        keystore.install(services);
        clipboard.install(services);
        alarms.install(services);
        accounts.install(services);
        location.install(services);
        Map<IBinder, Object> thermalEvents = new ConcurrentHashMap<>();
        Map<IBinder, Object> thermalStatuses = new ConcurrentHashMap<>();
        // No virtual thermal HAL: no temperature/cooling samples and no
        // forecast. NONE is the initial status, not a host-temperature claim.
        services.register("thermalservice", "android.os.IThermalService", (method, a) -> {
            switch (method) {
                case "getCurrentThermalStatus": return 0;
                case "getThermalHeadroom": return Float.NaN;
                case "getThermalHeadroomThresholds": return new float[0];
                case "getCurrentTemperatures":
                case "getCurrentTemperaturesWithType":
                    return Array.newInstance(Class.forName("android.os.Temperature"), 0);
                case "getCurrentCoolingDevices":
                case "getCurrentCoolingDevicesWithType":
                    return Array.newInstance(Class.forName("android.os.CoolingDevice"), 0);
                case "registerThermalEventListener":
                case "registerThermalEventListenerWithType":
                    return thermalEvents.putIfAbsent(((IInterface) a[0]).asBinder(), a[0]) == null;
                case "unregisterThermalEventListener":
                    return thermalEvents.remove(((IInterface) a[0]).asBinder()) != null;
                case "registerThermalStatusListener": {
                    IBinder token = ((IInterface) a[0]).asBinder();
                    if (thermalStatuses.putIfAbsent(token, a[0]) != null) return false;
                    try {
                        call(a[0], "onStatusChange", new Class<?>[] {int.class}, 0);
                    } catch (Exception error) {
                        thermalStatuses.remove(token);
                        throw error;
                    }
                    return true;
                }
                case "unregisterThermalStatusListener":
                    return thermalStatuses.remove(((IInterface) a[0]).asBinder()) != null;
                default: throw unsupported("thermalservice", method);
            }
        });
        Object client = services.register("bifrost.activity_client",
                "android.app.IActivityClientController", (method, a) -> {
                    switch (method) {
                        case "setTaskDescription": return null;
                        // ActivityClientController.overridePendingTransition only
                        // records custom animations for the next window transition
                        // (resumed/pausing Activities; others are ignored). Window
                        // transitions are not animated here, so there is nothing to
                        // record; the synchronous call completes for any token.
                        case "overridePendingTransition": return null;
                        // Record the first completion for a known Activity;
                        // unknown tokens are ignored, like ActivityRecord lookup.
                        case "reportActivityFullyDrawn":
                            if (orientations.containsKey((IBinder) a[0]))
                                fullyDrawn.putIfAbsent((IBinder) a[0], System.nanoTime());
                            return null;
                        // ActivityClientController.onBackPressed: the launcher
                        // root (a MAIN Intent started from home) moves its task to
                        // the back instead of finishing; with no home screen here
                        // it stays in front. Other Activities are asked to finish.
                        case "onBackPressed":
                            if (orientations.containsKey((IBinder) a[0])
                                    && (!activities.isRoot((IBinder) a[0]) || activities.finishesOnBack((IBinder) a[0])))
                                Class.forName("android.app.IRequestFinishCallback")
                                        .getMethod("requestFinish").invoke(a[1]);
                            return null;
                        // ActivityClientController.moveActivityTaskToBack(token, nonRoot):
                        // a non-root Activity moves the task only with nonRoot. The
                        // task then goes where a HOME start sends it.
                        case "moveActivityTaskToBack":
                            if (!orientations.containsKey((IBinder) a[0])
                                    || (!(Boolean) a[1] && !activities.isRoot((IBinder) a[0]))) return false;
                            activities.moveTaskToBack();
                            return true;
                        // getTaskForActivity(token, onlyRoot): every Activity here
                        // belongs to the one launcher task; -1 is INVALID_TASK_ID.
                        case "getTaskForActivity":
                            if (!orientations.containsKey((IBinder) a[0])) return -1;
                            return (Boolean) a[1] && !activities.isRoot((IBinder) a[0]) ? -1 : 1;
                        // Only an Activity started for a result has a caller.
                        case "getCallingActivity":
                            return activities.callingActivity((IBinder) a[0]);
                        case "getCallingPackage": {
                            android.content.ComponentName caller = activities.callingActivity((IBinder) a[0]);
                            return caller == null ? null : caller.getPackageName();
                        }
                        case "finishActivity":
                            // Activity.finish() marks a known Activity finishing
                            // after this acknowledgement; the UI pump delivers
                            // its teardown and any result on the next turn.
                            if (!orientations.containsKey((IBinder) a[0])) return false;
                            activities.finishing((IBinder) a[0], (Integer) a[1], (Intent) a[2]);
                            return true;
                        case "getRequestedOrientation":
                            return orientations.getOrDefault((IBinder) a[0],
                                    ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
                        case "setRequestedOrientation":
                            if (orientations.containsKey((IBinder) a[0]))
                                orientations.put((IBinder) a[0], (Integer) a[1]);
                            return null;
                        // ActivityClientController only records these on a known ActivityRecord (unknown
                        // tokens are ignored). There is no lock screen and the screen never turns off
                        // here, so there is nothing for the flags to change.
                        case "setShowWhenLocked":
                        case "setInheritShowWhenLocked":
                        case "setTurnScreenOn": return null;
                        // ensureValidPictureInPictureActivityParams on a device without picture-in-picture.
                        case "setPictureInPictureParams":
                        case "enterPictureInPictureMode":
                            throw new IllegalStateException(method + ": Device doesn't support picture-in-picture mode.");
                        // Window transitions are not animated here (see overridePendingTransition).
                        case "overrideActivityTransition": return null;
                        case "isTopOfTask": return activities.isTopOfTask((IBinder) a[0]);
                        case "shouldUpRecreateTask":
                            return activities.shouldUpRecreateTask((IBinder) a[0], (String) a[1]);
                        case "finishActivityAffinity": return activities.finishAffinity((IBinder) a[0]);
                        // (token, callback, message): PhoneWindowManager answers onDismissError when no
                        // keyguard is showing; a message needs a signature permission.
                        case "dismissKeyguard":
                            if (a[2] != null && !packages.granted("android.permission.SHOW_KEYGUARD_MESSAGE"))
                                throw new SecurityException("dismissKeyguard requires SHOW_KEYGUARD_MESSAGE");
                            if (a[1] != null)
                                Class.forName("com.android.internal.policy.IKeyguardDismissCallback")
                                        .getMethod("onDismissError").invoke(a[1]);
                            return null;
                        default: throw unsupported("activity_client", method);
                    }
                });
        services.register("activity_task", "android.app.IActivityTaskManager", (method, a) -> {
            if (method.equals("getActivityClientController")) return client;
            // startActivityAsUser appends the user id to the same arguments.
            if (method.equals("startActivity") || method.equals("startActivityAsUser"))
                return activities.start(a);
            if (method.equals("getAppTasks")) return activities.appTasks((String) a[0], services);
            // Only the default display exists for an Activity to start on.
            if (method.equals("isActivityStartAllowedOnDisplay")) return (Integer) a[0] == 0;
            // StrictMode asks to hear of blocked background starts; no start is blocked that way here.
            if (method.equals("registerBackgroundActivityStartCallback")) {
                java.util.Objects.requireNonNull(a[0], "callback");
                return true;
            }
            // (maxNum, filterOnlyVisibleRecents, keepIntentExtra, displayId)
            if (method.equals("getTasks"))
                return activities.runningTasks((Integer) a[0], (Boolean) a[2], (Integer) a[3]);
            // (caller, target, allowlistToken, fillInIntent, resolvedType,
            // resultTo, resultWho, requestCode, flagsMask, flagsValues, options)
            if (method.equals("startActivityIntentSender")) {
                Intent fill = (Intent) a[3];
                if (fill != null && fill.hasFileDescriptors())
                    throw new IllegalArgumentException("File descriptors passed in Intent");
                if (!(a[1] instanceof android.os.IInterface))
                    throw new IllegalArgumentException("Bad PendingIntent object");
                return pendingIntents.startIntentSender(a[1], fill, (String) a[4], (IBinder) a[5],
                        (String) a[6], (Integer) a[7], (Integer) a[8], (Integer) a[9], (Bundle) a[10]);
            }
            if (method.equals("registerScreenCaptureObserver")
                    || method.equals("unregisterScreenCaptureObserver")) {
                if (!packages.granted("android.permission.DETECT_SCREEN_CAPTURE"))
                    throw new SecurityException("Permission Denial: " + method
                            + " requires android.permission.DETECT_SCREEN_CAPTURE");
                activities.screenCaptureObserver((IBinder) a[0], (android.os.IInterface) a[1],
                        method.equals("registerScreenCaptureObserver"));
                return null;
            }
            if (method.equals("getDeviceConfigurationInfo")) return displays.deviceConfigurationInfo();
            throw unsupported("activity_task", method);
        });
        Object provider = services.register("bifrost.settings", "android.content.IContentProvider",
                (method, a) -> {
                    if (method.equals("call") && "settings".equals(a[1])) {
                        AttributionSource caller = (AttributionSource) a[0];
                        if (caller == null || caller.getUid() != Process.myUid()
                                || (installed != null && !installed.packageName.equals(caller.getPackageName())
                                    && !"android".equals(caller.getPackageName())))
                            throw new SecurityException("Foreign settings caller");
                        return settingsCall((String) a[2], (String) a[3], (Bundle) a[4]);
                    }
                    throw unsupported("settings", method);
                });
        ProviderInfo providerInfo = new ProviderInfo();
        providerInfo.authority = "settings";
        providerInfo.name = "BifrostSettings";
        providerInfo.packageName = "android";
        providerInfo.applicationInfo = new ApplicationInfo();
        providerInfo.applicationInfo.packageName = "android";
        Class<?> holderType = Class.forName("android.app.ContentProviderHolder");
        Object holder = holderType.getConstructor(ProviderInfo.class).newInstance(providerInfo);
        holderType.getField("provider").set(holder, provider);
        holderType.getField("noReleaseNeeded").setBoolean(holder, true);
        // MediaStore's images collection, served in this process (FrameworkMediaStore).
        ProviderInfo mediaInfo = new ProviderInfo();
        mediaInfo.authority = FrameworkMediaStore.AUTHORITY;
        mediaInfo.name = "BifrostMediaStore";
        mediaInfo.packageName = "android";
        mediaInfo.applicationInfo = new ApplicationInfo();
        mediaInfo.applicationInfo.packageName = "android";
        Object mediaHolder = holderType.getConstructor(ProviderInfo.class).newInstance(mediaInfo);
        holderType.getField("provider").set(mediaHolder,
                services.local("bifrost.media", "android.content.IContentProvider", new FrameworkMediaStore()));
        holderType.getField("noReleaseNeeded").setBoolean(mediaHolder, true);
        // Files the user picks on the desktop, served in this process (FrameworkDesktopFiles).
        ProviderInfo desktopInfo = new ProviderInfo();
        desktopInfo.authority = FrameworkDesktopFiles.AUTHORITY;
        desktopInfo.name = "BifrostDesktopFiles";
        desktopInfo.packageName = "android";
        desktopInfo.applicationInfo = new ApplicationInfo();
        desktopInfo.applicationInfo.packageName = "android";
        Object desktopHolder = holderType.getConstructor(ProviderInfo.class).newInstance(desktopInfo);
        holderType.getField("provider").set(desktopHolder,
                services.local("bifrost.desktop", "android.content.IContentProvider", new FrameworkDesktopFiles()));
        holderType.getField("noReleaseNeeded").setBoolean(desktopHolder, true);
        Object documentHolder = null;
        if (FrameworkDocuments.enabled()) {
            ProviderInfo info = new ProviderInfo();
            info.authority = FrameworkDocuments.AUTHORITY;
            info.name = "BifrostDocumentExport";
            info.packageName = "android";
            info.applicationInfo = new ApplicationInfo();
            info.applicationInfo.packageName = "android";
            documentHolder = holderType.getConstructor(ProviderInfo.class).newInstance(info);
            holderType.getField("provider").set(documentHolder, services.local("bifrost.documents",
                    "android.content.IContentProvider", new FrameworkDocuments()));
            holderType.getField("noReleaseNeeded").setBoolean(documentHolder, true);
        }
        final Object documents = documentHolder;
        services.register("activity", "android.app.IActivityManager", (method, a) -> {
            if (pendingIntents.handles(method)) return pendingIntents.invoke(method, a);
            switch (method) {
                case "addPackageDependency":
                    if (packages.systemPackage((String) a[0]) == null)
                        throw new IllegalArgumentException("Unknown system package dependency: " + a[0]);
                    // Provisioned system packages are immutable for this session.
                    return null;
                case "getHistoricalProcessExitReasons": {
                    String packageName = (String) a[0];
                    String ownPackage = installed == null ? "android" : installed.packageName;
                    if ((Integer) a[3] != 0 || (packageName != null && !packageName.isEmpty()
                            && !ownPackage.equals(packageName)))
                        throw new SecurityException("Foreign process exit history");
                    // This launcher has no persistent exit-info tracker. The
                    // current live process is not a historical exit record.
                    return Class.forName("android.content.pm.ParceledListSlice")
                            .getConstructor(List.class).newInstance(java.util.Collections.emptyList());
                }
                case "getHistoricalProcessStartReasons": {
                    String packageName = (String) a[0];
                    int userId = (Integer) a[2];
                    if (userId == -1 || userId == -2)
                        throw new IllegalArgumentException("Unsupported userId");
                    String ownPackage = installed == null ? "android" : installed.packageName;
                    if (userId != 0 || (packageName != null && !packageName.isEmpty()
                            && !ownPackage.equals(packageName)))
                        throw new SecurityException("Foreign process start history");
                    // No start-info tracker is provisioned. Do not invent launch
                    // reasons or timestamps for the current or earlier processes.
                    return Class.forName("android.content.pm.ParceledListSlice")
                            .getConstructor(List.class).newInstance(java.util.Collections.emptyList());
                }
                case "startService": return serviceRuntime.start(a);
                case "stopService": return serviceRuntime.stop(a);
                case "stopServiceToken": return serviceRuntime.stopSelf(
                        (android.content.ComponentName) a[0], (IBinder) a[1], (Integer) a[2]);
                case "setServiceForeground":
                    serviceRuntime.setForeground((android.content.ComponentName) a[0], (IBinder) a[1], (Integer) a[2],
                            (android.app.Notification) a[3], (Integer) a[4], (Integer) a[5]);
                    return null;
                case "getForegroundServiceType":
                    return serviceRuntime.foregroundType((android.content.ComponentName) a[0], (IBinder) a[1]);
                case "bindService": return serviceRuntime.bind(a, false);
                case "bindServiceInstance": return serviceRuntime.bind(a, true);
                case "unbindService": return serviceRuntime.unbind(a[0]);
                case "updateServiceGroup": serviceRuntime.updateGroup(a[0]); return null;
                case "peekService": return serviceRuntime.peek((Intent) a[0], (String) a[2]);
                case "getServices": return serviceRuntime.running((Integer) a[0]);  // (maxNum, flags)
                case "publishService": serviceRuntime.publish((IBinder) a[0], (Intent) a[1], (IBinder) a[2]); return null;
                // ActivityThread sends unbindFinished only when onUnbind asked for a rebind (else serviceDoneExecuting).
                case "unbindFinished": serviceRuntime.unbindFinished((IBinder) a[0], (Intent) a[1], true); return null;
                case "serviceDoneExecuting": serviceRuntime.done((IBinder) a[0], (Integer) a[1], (Intent) a[4]); return null;
                case "publishContentProviders": content.publishProviders(a[0], (List<?>) a[1]); return null;
                case "broadcastIntentWithFeature":
                    if ((Integer) a[11] != -1 || a[12] != null)
                        throw unsupported("activity", "broadcastIntentWithFeature options/appOp");
                    return broadcasts.send((Intent) a[2], (String) a[3], a[4], (Integer) a[5], (String) a[6],
                            (Bundle) a[7], (String[]) a[8], (String[]) a[9], (String[]) a[10],
                            (Boolean) a[13], (Boolean) a[14], (Integer) a[15]);
                case "finishReceiver": broadcasts.finish(a); return null;
            }
            if (method.equals("checkPermissionForDevice"))
                return packages.checkPermission((String) a[0], (Integer) a[2], (Integer) a[3]);
            if (method.equals("checkPermission"))
                return packages.checkPermission((String) a[0], (Integer) a[2], Context.DEVICE_ID_DEFAULT);
            if (method.equals("getContentProvider") && Arrays.asList(a).contains("settings"))
                return holder;
            if (method.equals("getContentProvider") && FrameworkMediaStore.AUTHORITY.equals(a[2]))
                return mediaHolder;
            if (method.equals("getContentProvider") && FrameworkDesktopFiles.AUTHORITY.equals(a[2]))
                return desktopHolder;
            if (method.equals("getContentProvider") && FrameworkDocuments.AUTHORITY.equals(a[2]) && documents != null)
                return documents;
            if (method.equals("getContentProvider")) {
                String authority = (String) a[2];
                Object local = content.publishedProvider(authority, (String) a[1], (Integer) a[3]);
                if (local != null) return local;
                if (Process.myUid() % 100000 >= 99000)
                    throw new SecurityException("Isolated process not allowed to call getContentProvider");
                // AOSP ContentProviderHelper returns no holder when no package
                // declares an enabled provider for the authority; ActivityThread
                // then logs "Failed to find provider info" and ContentResolver
                // returns null.
                ProviderInfo info = packages.resolveProvider(authority, PackageManager.GET_SHARED_LIBRARY_FILES
                        | PackageManager.GET_URI_PERMISSION_PATTERNS, (Integer) a[3]);
                if (info == null) {
                    System.out.println("APP_PROVIDER_MISSING " + authority);
                    return null;
                }
                packages.enforceProviderPermission(info, Process.myUid());
                String process = info.processName == null ? info.packageName : info.processName;
                // canRunHere: the caller instantiates its own instance.
                if (info.applicationInfo.uid == Process.myUid()
                        && (info.multiprocess || process.equals(Application.getProcessName())))
                    return FrameworkContent.localHolder(info);
                return content.acquireRemote(info, authority, (Boolean) a[4]);
            }
            if (method.equals("refContentProvider"))
                return content.refProvider(a[0], (Integer) a[1], (Integer) a[2]);
            if (method.equals("removeContentProvider")) {
                content.removeProvider(a[0], (Boolean) a[1]);
                return null;
            }
            if (method.equals("unstableProviderDied")) {
                content.unstableProviderDied(a[0]);
                return null;
            }
            // Log.wtf report; false means "do not kill this process".
            if (method.equals("handleApplicationWtf")) return false;
            if (method.equals("handleApplicationCrash")) {
                // Record the supplied report, then let RuntimeInit perform
                // its normal fatal-process termination.
                Object crash = a[1];
                for (String field : new String[] {"exceptionClassName", "exceptionMessage", "stackTrace"})
                    System.err.println("APP_CRASH " + field + "="
                            + crash.getClass().getField(field).get(crash));
                return null;
            }
            if (method.equals("getMyMemoryState")) {
                memoryState((ActivityManager.RunningAppProcessInfo) a[0]);
                return null;
            }
            if (method.equals("getRunningAppProcesses")) {
                if (installed == null) return null;
                String name = installed.applicationInfo.processName != null
                        ? installed.applicationInfo.processName : installed.packageName;
                ActivityManager.RunningAppProcessInfo process =
                        new ActivityManager.RunningAppProcessInfo(name, Process.myPid(),
                                new String[] {installed.packageName});
                memoryState(process);
                return Arrays.asList(process);
            }
            if (method.equals("getMemoryInfo")) {
                memoryInfo((ActivityManager.MemoryInfo) a[0]);
                return null;
            }
            // ActivityManagerService.getProcessMemoryInfo: one entry per pid, left
            // empty for a process the caller may not inspect. Only this one is local.
            if (method.equals("getProcessMemoryInfo")) {
                int[] pids = (int[]) a[0];
                android.os.Debug.MemoryInfo[] infos = new android.os.Debug.MemoryInfo[pids.length];
                for (int i = 0; i < pids.length; i++) {
                    infos[i] = new android.os.Debug.MemoryInfo();
                    if (pids[i] == Process.myPid()) android.os.Debug.getMemoryInfo(infos[i]);
                }
                return infos;
            }
            // No crash or ANR dialogs exist here, so no process is ever in an error
            // state; ActivityManager documents null for that.
            if (method.equals("getProcessesInErrorState")) return null;
            // ActivityManagerService.isUserAMonkey: no monkey runs here and no controller is ever set.
            if (method.equals("isUserAMonkey")) return false;
            // ActivityManagerService.isBackgroundRestricted: the package's uid must be the caller's
            // (IllegalArgumentException otherwise); the answer is its RUN_ANY_IN_BACKGROUND app op.
            if (method.equals("isBackgroundRestricted")) {
                if (packages.packageUid((String) a[0]) != Process.myUid())
                    throw new IllegalArgumentException("Uid " + Process.myUid()
                            + " cannot query restriction state for package " + a[0]);
                return appOps.backgroundRestricted(Process.myUid(), (String) a[0]);
            }
            // ACTION_BATTERY_CHANGED is the only sticky broadcast published here.
            if (method.equals("registerReceiverWithFeature")) return broadcasts.register(a);
            if (method.equals("unregisterReceiver")) { broadcasts.unregister(a[0]); return null; }
            // Scheduling hint for HardwareRenderer's thread; no priority policy here.
            if (method.equals("setRenderThread")) return null;
            // StrictMode's reports: ActivityManagerService writes violations to DropBox, which is not kept here,
            // and calls a registered callback only for unsafe Intents, which are not detected.
            if (method.equals("handleApplicationStrictModeViolation")) return null;
            if (method.equals("registerStrictModeCallback")) {
                java.util.Objects.requireNonNull(a[0], "callback");
                return null;
            }
            // ActivityManagerService.setActivityLocusContext: the Activity's package must be the caller's. The locus
            // goes to usage statistics and the launcher, neither of which reads it here.
            if (method.equals("setActivityLocusContext")) {
                if (packages.packageUid(((ComponentName) a[0]).getPackageName()) != Process.myUid())
                    throw new SecurityException("Cannot set the locus id of another package");
                return null;
            }
            // ActivityManagerService.MAX_STATE_DATA_SIZE; the summary is only read back with a process exit
            // record, and none are kept.
            if (method.equals("setProcessStateSummary")) {
                if (a[0] != null && ((byte[]) a[0]).length > 128)
                    throw new IllegalArgumentException("Data size is too large");
                return null;
            }
            throw unsupported("activity", method);
        });
    }

    /**
     * LoadedApk skips registerAppInfoToArt on the systemMain() thread this
     * launcher uses. An app process registers its code paths and profiles so
     * ART's ProfileSaver records what background dexopt compiles.
     */
    private static void registerProfiles(Object loaded) throws Exception {
        call(loaded, "registerAppInfoToArt", new Class<?>[0]);
    }

    private static void requirePermission(String name) {
        if (!packages.granted("android.permission." + name)) throw new SecurityException("Requires " + name);
    }

    private static Object call(Object target, String name, Class<?>[] types, Object... arguments)
            throws Exception {
        Class<?> type = target instanceof Class ? (Class<?>) target : target.getClass();
        Method method = null;
        for (Class<?> c = type; method == null && c != null; c = c.getSuperclass()) {
            try {
                method = c.getDeclaredMethod(name, types);
            } catch (NoSuchMethodException next) {
                // Keep searching superclasses.
            }
        }
        if (method == null) throw new NoSuchMethodException(type.getName() + "." + name);
        method.setAccessible(true);
        return method.invoke(target instanceof Class ? null : target, arguments);
    }

    static void setField(Object target, String name, Object value) throws Exception {
        Field field = target.getClass().getDeclaredField(name);
        field.setAccessible(true);
        field.set(target, value);
    }

    // Android 15 SettingsProvider.generateSsaidLocked: HMAC the length-prefixed
    // signing certificates with a device/user key, then keep the first 64 bits.
    // Package names do not participate: apps signed alike share the scoped ID.
    private static String scopedAndroidId(byte[] key, Signature[] signatures) throws Exception {
        if (key.length != 32 || signatures == null || signatures.length == 0)
            throw new IllegalStateException("Android ID requires a user key and APK signatures");
        Mac mac = Mac.getInstance("HmacSHA256");
        mac.init(new SecretKeySpec(key, mac.getAlgorithm()));
        for (Signature signature : signatures) {
            byte[] certificate = signature.toByteArray();
            mac.update(ByteBuffer.allocate(4).putInt(certificate.length).array());
            mac.update(certificate);
        }
        byte[] digest = mac.doFinal();
        char[] hex = "0123456789abcdef".toCharArray();
        StringBuilder result = new StringBuilder(16);
        for (int i = 0; i < 8; i++)
            result.append(hex[(digest[i] & 255) >>> 4]).append(hex[digest[i] & 15]);
        return result.toString();
    }

    private static byte[] settingsKey(int user) throws IOException {
        byte[] key = new byte[32];
        try (DataInputStream input = new DataInputStream(new FileInputStream(
                "/data/system/users/" + user + "/bifrost-ssaid-key"))) {
            input.readFully(key);
            if (input.read() != -1) throw new IOException("Invalid settings user key");
        }
        return key;
    }

    private static Bundle settingsCall(String method, String name, Bundle extras) throws Exception {
        return settings.call(method, name, extras, androidId);
    }

    private static void checkSettings(Context context) throws Exception {
        String id = Settings.Secure.getString(context.getContentResolver(), Settings.Secure.ANDROID_ID);
        if (id == null || !id.matches("[0-9a-f]{16}") || !id.equals(androidId)
                || !id.equals(Settings.Secure.getString(context.getContentResolver(), Settings.Secure.ANDROID_ID)))
            throw new AssertionError("Scoped Android ID unavailable through Settings.Secure");
        for (String namespace : new String[] {"GET_secure", "GET_system", "GET_global"}) {
            if (settingsCall(namespace, "bifrost.missing", null).getString("value") != null)
                throw new AssertionError("Missing settings must stay absent");
        }
        if (settingsCall("GET_global", Settings.Secure.ANDROID_ID, null).getString("value") != null
                || settingsCall("GET_system", Settings.Secure.ANDROID_ID, null).getString("value") != null
                || Settings.Global.getInt(context.getContentResolver(), "bifrost.missing", 37) != 37)
            throw new AssertionError("Settings namespace/default mismatch");
        if (!java.util.Objects.equals(Settings.System.getString(context.getContentResolver(), Settings.System.ACCELEROMETER_ROTATION),
                settingsCall("GET_system", Settings.System.ACCELEROMETER_ROTATION, null).getString("value")))
            throw new AssertionError("System client/provider values disagree");
        Bundle other = new Bundle();
        other.putInt("_user", 1);
        try {
            settingsCall("GET_secure", Settings.Secure.ANDROID_ID, other);
            throw new AssertionError("Foreign settings user accepted");
        } catch (SecurityException expected) {}
        try {
            Settings.Secure.putString(context.getContentResolver(), Settings.Secure.ANDROID_ID, "changed");
            throw new AssertionError("Android ID write accepted");
        } catch (SecurityException expected) {}
        byte[] key = new byte[32];
        for (int i = 0; i < key.length; i++) key[i] = (byte) i;
        Signature[] first = {new Signature(new byte[] {1, 2, 3})};
        // Independent Python HMAC oracle, using AOSP's big-endian length prefix.
        if (!scopedAndroidId(key, first).equals("ea90c345cb4ad8ff"))
            throw new AssertionError("SSAID derivation differs from AOSP");
        if (scopedAndroidId(key, first).equals(scopedAndroidId(key,
                new Signature[] {new Signature(new byte[] {1, 2, 4})})))
            throw new AssertionError("Signing certificate did not scope Android ID");
        key[0] ^= 1;
        if (scopedAndroidId(key, first).equals("ea90c345cb4ad8ff"))
            throw new AssertionError("Device/user key did not scope Android ID");
        System.out.println("APP_SETTINGS_OK");
    }

    // BIFROST_ANDROID_THEME=light or dark fixes the system's night mode instead of following the desktop (null: follow it).
    private static Boolean forcedTheme() {
        String value = System.getenv("BIFROST_ANDROID_THEME");
        return "dark".equals(value) ? Boolean.TRUE : "light".equals(value) ? Boolean.FALSE : null;
    }

    // The desktop's colour scheme changed: the system's night mode follows it, as UiModeManagerService does when the night
    // mode is set. The global configuration's uiMode changes and every Resources takes it (ActivityThread applies it for
    // the process, then tells the Application and each Activity), window contexts are told, and an Activity that does not
    // declare uiMode in configChanges is relaunched (FrameworkActivities). A fixed theme ignores the desktop.
    private static void themeChanged(boolean dark) throws Exception {
        if (forcedTheme() != null || !FrameworkUiMode.setNight(dark)) return;
        System.out.println("APP_THEME " + (dark ? "dark" : "light"));
        Object activityThread = Class.forName("android.app.ActivityThread").getMethod("currentActivityThread").invoke(null);
        call(activityThread, "handleConfigurationChanged",
                new Class<?>[] {Configuration.class, int.class}, displays.processConfiguration(), 0);
        displays.uiModeChanged();
        activities.configurationChanged();
    }

    // args: --app <package> <code dir> <launcher class> [<split>=<apk>]...
    private static void bindApplicationMetadata(Object thread, Context system, ApplicationInfo app,
                                                Object loaded) throws Exception {
        FrameworkCompatibility.install(app);
        FrameworkCompatibility.installService(services, app);
        // handleBindApplication installs this before creating the Application.
        // setArgV0 alone names /proc but leaves Application.getProcessName()
        // null; Chromium records that Java name in its data-directory lock.
        Class<?> bindType = Class.forName("android.app.ActivityThread$AppBindData");
        java.lang.reflect.Constructor<?> constructor = bindType.getDeclaredConstructor();
        constructor.setAccessible(true);
        Object binding = constructor.newInstance();
        String processName = app.processName != null ? app.processName : app.packageName;
        setField(binding, "processName", processName);
        // handleBindApplication tells ART whose process this is before any app code runs. ART writes the start-up image
        // (cache/oat_primary/<isa>/base.art) below this directory; unset, that path is relative and the file lands in
        // /<isa> at the top of the guest's file system.
        Class<?> vmRuntime = Class.forName("dalvik.system.VMRuntime");
        vmRuntime.getMethod("setProcessPackageName", String.class).invoke(null, app.packageName);
        vmRuntime.getMethod("setProcessDataDirectory", String.class).invoke(null, app.dataDir);
        // The process starts with dalvik.vm.heapgrowthlimit as its Java memory limit. android:largeHeap raises it to
        // dalvik.vm.heapsize; any other app gives the unused address range back.
        vmRuntime.getMethod((app.flags & ApplicationInfo.FLAG_LARGE_HEAP) != 0 ? "clearGrowthLimit" : "clampGrowthLimit")
                .invoke(vmRuntime.getMethod("getRuntime").invoke(null));
        setField(binding, "appInfo", app);
        setField(binding, "info", loaded);
        Configuration bindConfig = new Configuration(system.getResources().getConfiguration());
        bindConfig.uiMode = FrameworkUiMode.configurationUiMode();
        setField(binding, "config", bindConfig);
        setField(binding, "compatInfo", Class.forName("android.content.res.CompatibilityInfo")
                .getField("DEFAULT_COMPATIBILITY_INFO").get(null));
        setField(thread, "mBoundApplication", binding);
        displays.attachApplicationThread(thread);
        call(Process.class, "setArgV0", new Class<?>[] {String.class}, processName);
        if (!processName.equals(Application.getProcessName()))
            throw new AssertionError("Java process identity differs from bound application");
        // handleBindApplication installs the app's network security config before its code loads.
        // Without it the default stays systemMain()'s "android" config, and makeApplicationInner
        // throws for an app that differs on cleartext and has per-domain rules (Zenless Zone Zero).
        Object appContext = call(Class.forName("android.app.ContextImpl"), "createAppContext",
                new Class<?>[] {thread.getClass(), loaded.getClass()}, thread, loaded);
        if (!Process.isIsolated()) setupGraphicsSupport((Context) appContext);
        call(Class.forName("android.security.net.config.NetworkSecurityConfigProvider"), "install",
                new Class<?>[] {Context.class}, appContext);
        // handleBindApplication then hands TrafficStats the app context (once per process, not in isolated ones).
        // Without it every counter read, such as getUidRxBytes, throws IllegalStateException.
        if (!Process.isIsolated())
            call(android.net.TrafficStats.class, "init", new Class<?>[] {Context.class}, appContext);
    }

    // ActivityThread.setupGraphicsSupport, before the Application exists. Temporary files go in the app's cache: the
    // default, /tmp, does not exist on Android, so File.createTempFile failed. RenderScript.create throws without its folder.
    private static void setupGraphicsSupport(Context appContext) throws Exception {
        String temporary = appContext.getCacheDir().getAbsolutePath();
        System.setProperty("java.io.tmpdir", temporary);
        android.system.Os.setenv("TMPDIR", temporary, true);
        Class.forName("android.renderscript.RenderScriptCacheDir").getMethod("setupDiskCache", File.class)
                .invoke(null, appContext.createDeviceProtectedStorageContext().getCodeCacheDir());
    }

    // The process and system resources use the display's size and density before the Application and Activity contexts are
    // created, as ActivityThread.handleBindApplication applies them. Bitmaps an app creates or decodes without a density carry
    // the display's (updateDefaultDensity). Without it they get DisplayMetrics.DENSITY_DEVICE (ro.sf.lcd_density, unset here:
    // 160) and an image drawable that scales by density draws them at half size on a 320 dpi window (YouTube's like, dislike
    // and comment icons).
    private static void applyDisplay() throws Exception {
        Configuration config = displays.processConfiguration();
        android.graphics.Bitmap.class.getMethod("setDefaultDensity", int.class).invoke(null, config.densityDpi);
        Object resources = Class.forName("android.app.ResourcesManager").getMethod("getInstance").invoke(null);
        call(resources, "applyConfigurationToResources",
                new Class<?>[] {Configuration.class, Class.forName("android.content.res.CompatibilityInfo")}, config, null);
    }

    // Application.onCreate, then the context handleBindApplication gives the platform's downloadable fonts: without it the first
    // one an app asks for throws on their own thread and ends the app.
    private static void startApplication(Instrumentation instrumentation, Application application) throws Exception {
        instrumentation.callApplicationOnCreate(application);
        call(Class.forName("android.provider.FontsContract"), "setApplicationContextForResources",
                new Class<?>[] {Context.class}, application);
    }

    // The bound app's config answers for TLS and cleartext, and its trust managers reach the CA store.
    private static void checkNetworkSecurity() throws Exception {
        if (!"AndroidNSSP".equals(java.security.Security.getProviders()[0].getName()))
            throw new AssertionError("network security provider is not the highest priority");
        Object policy = call(Class.forName("libcore.net.NetworkSecurityPolicy"), "getInstance", new Class<?>[0]);
        if (!policy.getClass().getName().equals("android.security.net.config.ConfigNetworkSecurityPolicy"))
            throw new AssertionError("network security policy was not installed");
        javax.net.ssl.TrustManagerFactory factory = javax.net.ssl.TrustManagerFactory.getInstance(
                javax.net.ssl.TrustManagerFactory.getDefaultAlgorithm());
        factory.init((java.security.KeyStore) null);
        for (javax.net.ssl.TrustManager manager : factory.getTrustManagers())
            if (manager instanceof javax.net.ssl.X509TrustManager
                    && ((javax.net.ssl.X509TrustManager) manager).getAcceptedIssuers().length != 0) {
                System.out.println("ACTIVITY_NETWORK_SECURITY_OK");
                return;
            }
        throw new AssertionError("default trust manager has no system CA certificates");
    }

    private static void checkApplicationRestrictions(Context context) {
        android.os.UserManager manager = context.getSystemService(android.os.UserManager.class);
        Bundle restrictions = manager.getApplicationRestrictions(context.getPackageName());
        if (!restrictions.isEmpty()) throw new AssertionError("unexpected application restrictions");
        restrictions.putString("local", "mutation");
        if (!manager.getApplicationRestrictions(context.getPackageName()).isEmpty())
            throw new AssertionError("application restrictions leaked caller mutation");
        try {
            manager.getApplicationRestrictions("org.bifrost.foreign");
            throw new AssertionError("foreign application restrictions allowed");
        } catch (SecurityException expected) {}
        System.out.println("ACTIVITY_APPLICATION_RESTRICTIONS_OK");
    }

    private static void runApp(Object thread, Context system, String[] args) throws Exception {
        String packageName = args[1], code = args[2], launcher = args[3];
        // A provisioned system package (microG's Play services) runs as the
        // session app from its priv-app directory: already parsed with its UID.
        PackageInfo provisioned = packages.systemPackage(packageName);
        PackageInfo packageInfo = provisioned != null ? provisioned : FrameworkParseCache.archiveInfo(
                system.getPackageManager(), code + "/base.apk", PackageManager.GET_ACTIVITIES | PackageManager.GET_RECEIVERS
                        | PackageManager.GET_SERVICES | PackageManager.GET_PROVIDERS | PackageManager.GET_META_DATA
                        | PackageManager.GET_CONFIGURATIONS | PackageManager.GET_INSTRUMENTATION
                        | PackageManager.GET_URI_PERMISSION_PATTERNS
                        | PackageManager.GET_PERMISSIONS
                        | PackageManager.GET_SIGNATURES | PackageManager.GET_SIGNING_CERTIFICATES
                        | PackageManager.MATCH_DISABLED_COMPONENTS
                        | PackageManager.MATCH_DIRECT_BOOT_AWARE | PackageManager.MATCH_DIRECT_BOOT_UNAWARE);
        if (packageInfo == null || !packageName.equals(packageInfo.packageName))
            throw new IllegalStateException("Cannot parse " + code + "/base.apk");
        ApplicationInfo app = packageInfo.applicationInfo;
        if (provisioned != null && app.uid != Process.myUid())
            throw new IllegalStateException("System package " + packageName + " runs as uid " + app.uid);
        ActivityInfo activity = null;
        for (ActivityInfo candidate : packageInfo.activities)
            if (candidate.name.equals(launcher)) activity = candidate;
        if (activity == null) throw new IllegalStateException("No activity " + launcher);
        if (provisioned == null) {
            String[] splitNames = new String[args.length - 4];
            String[] splitPaths = new String[args.length - 4];
            for (int i = 4; i < args.length; i++) {
                String[] split = args[i].split("=", 2);
                splitNames[i - 4] = split[0];
                splitPaths[i - 4] = code + "/" + split[1];
            }
            // What PackageManagerService records for an installed arm64 package.
            app.sourceDir = app.publicSourceDir = code + "/base.apk";
            app.splitNames = splitNames;
            app.splitSourceDirs = app.splitPublicSourceDirs = splitPaths;
            // The installed PackageInfo lists the same sorted splits; Play Asset
            // Delivery finds install-time asset packs through it.
            packageInfo.splitNames = splitNames;
            packageInfo.splitRevisionCodes = new int[splitNames.length];
            app.nativeLibraryDir = code + "/lib/arm64";
            setField(app, "nativeLibraryRootDir", code + "/lib");
            setField(app, "primaryCpuAbi", "arm64-v8a");
            app.dataDir = "/data/user/0/" + packageName;
            setField(app, "credentialProtectedDataDir", app.dataDir);
            setField(app, "deviceProtectedDataDir", "/data/user_de/0/" + packageName);
            app.uid = Process.myUid();
            // The installed ApplicationInfo marks a base APK with classes.dex as
            // code; the archive-parsed one here does not, and LoadedApk then builds
            // a class loader without the APK's dex files.
            app.flags |= ApplicationInfo.FLAG_HAS_CODE;
        }
        packages.install(system, packageInfo);
        installed = packageInfo;
        // What the pm command reports (Launchers/am.c). A run without a supervisor has no such command.
        if (System.getenv("ASGARD_PROCESS_TOKEN") != null)
            FrameworkProcessRuntime.host(new org.json.JSONObject().put("operation", "packages")
                    .put("packages", packages.commandList()));
        androidId = scopedAndroidId(settingsKey(app.uid / 100000), packageInfo.signatures);
        settings.identityChanged();
        if (diagnostic) {
            packages.checkPackageServices(system);
            checkSettings(system);
        }
        System.out.println("APP_PARSED " + app.className + " " + activity.name);
        int width = 0, height = 0;
        boolean fixedWindow = false;
        if (play) {
            // Only an Activity that asks for portrait opens a portrait window. One with no preference (Roblox's
            // splash, YouTube) gets the desktop's landscape shape: a game then turns it with its own request, and
            // a portrait window cut to the work area is a narrow phone nobody asked for.
            boolean portrait = Arrays.asList(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT,
                    ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT,
                    ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT,
                    ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT)
                    .contains(activity.screenOrientation);
            // The window opens at 1280x720 desktop units; on a scaled host
            // display its native buffer has more pixels at a higher density.
            loadActivityLibrary();
            int error = openWindow(portrait ? 720 : 1280, portrait ? 1280 : 720);
            if (error != 0) throw new IllegalStateException("host window: " + error);
            // Games are made for fingers, and few know a mouse wheel: there it zooms. Other apps scroll with it, as on Android.
            setWheelScrolls(!isGame(app));
            // The display clock follows the display the window opened on, before the app reads the display or draws.
            FrameworkNativeServices.setDisplayPeriod(displayPeriod());
            long[] metrics = new long[3];
            error = windowMetrics(metrics);
            if (error != 0) throw new IllegalStateException("host window metrics: " + error);
            width = (int) metrics[0];
            height = (int) metrics[1];
            displays.setMetrics(width, height, (int) metrics[2]);
            // The system's night mode starts as the desktop's colour scheme: uiMode is part of every configuration built
            // below, so an app starts in the theme it will keep (a change afterwards restarts or reconfigures its Activities).
            Boolean forced = forcedTheme();
            int scheme = systemTheme();
            FrameworkUiMode.setNight(forced != null ? forced : scheme == 2);
            System.out.println("APP_THEME " + (FrameworkUiMode.night() ? "dark" : "light")
                    + (forced != null ? " (fixed by BIFROST_ANDROID_THEME)" : scheme == 0 ? " (the host cannot tell)" : ""));
            // Controllers connected before the app runs belong to InputManager's first device list, as on a device.
            // Reported later as added, Godot looked one up before its engine existed and crashed.
            long[] connected = new long[55];
            for (int i = 0; i < 16 && connectedGamepad(connected) == 0 && connected[0] == 0x101; i++)
                gamepads.deviceEvent(connected, KeyCharacterMap.VIRTUAL_KEYBOARD);
            // resizeableActivity=false: Android keeps such an app's window at its size and scales it
            // (size compatibility mode) instead of resizing it, so a maximized host window must not
            // grow the app's surface (the game would keep drawing its first, smaller scene in a corner).
            // The per-app Window setting "Keep the app's shape" makes any app such an app: a game that declares nothing
            // (Android reads that as resizable) can draw wrongly in a window of another shape. The default stays
            // resizable, so an app such as YouTube is told the window's shape.
            boolean keepShape = "keep".equals(System.getenv("BIFROST_ANDROID_WINDOW_MODE"));
            // The per-app Resolution setting is a fixed panel too: the app draws at the chosen size and the host scales it
            // to the window, so an app that keeps the size it started with (Unity) is not left at the first, small window.
            int resolution = resolutionSetting();
            boolean unresizeable = ActivityInfo.class.getField("resizeMode").getInt(activity) == 0; // RESIZE_MODE_UNRESIZEABLE
            if (keepShape || resolution > 0 || unresizeable) {
                // An unresizeable app's bounds also stop at the aspect ratio its manifest allows (ActivityRecord
                // .applyAspectRatio): a maximised ultra-wide window is wider than any phone such a game was drawn for.
                float widest = unresizeable ? (Float) call(activity, "getMaxAspectRatio", new Class<?>[0]) : 0;
                if (widest >= 1 && Math.max(width, height) > Math.min(width, height) * widest) {
                    if (width > height) width = Math.round(height * widest); else height = Math.round(width * widest);
                    displays.setMetrics(width, height, (int) metrics[2]);
                    System.out.println("APP_MAX_ASPECT " + widest);
                }
                error = fixWindow(width, height);
                fixedWindow = error == 0;
                fixedWindowSize = fixedWindow;
                System.out.println("APP_WINDOW_FIXED " + width + "x" + height + " status=" + error);
                if (fixedWindow && resolution > 0) {
                    // The host scaled the panel to that short side; the density follows, so layouts keep their dp sizes.
                    long[] panel = new long[3];
                    if (windowMetrics(panel) == 0 && panel[0] > 0 && panel[1] > 0) {
                        metrics[2] = Math.max(1, Math.round(metrics[2] * (double) Math.min(panel[0], panel[1])
                                / Math.min(width, height)));
                        width = (int) panel[0];
                        height = (int) panel[1];
                        displays.setMetrics(width, height, (int) metrics[2]);
                        System.out.println("APP_RESOLUTION " + width + "x" + height + " density=" + metrics[2]);
                    }
                }
            }
            long[] display = new long[2];
            error = displaySize(display);
            if (error != 0) throw new IllegalStateException("host display size: " + error);
            // A scaled non-resizable app's maximum bounds are its own (size compatibility mode), not
            // the display's: Battle Cats sizes its WebView from getMaximumWindowMetrics().
            if (fixedWindow) displays.setMaxBounds(width, height);
            else displays.setMaxBounds((int) display[0], (int) display[1]);
            applyDisplay();
            windowOpen = true;
            System.out.println("APP_WINDOW_OPEN " + width + "x" + height + " density=" + metrics[2]
                    + " max=" + display[0] + "x" + display[1]);
        }

        Class<?> compatibility = Class.forName("android.content.res.CompatibilityInfo");
        Object loaded = call(thread, "getPackageInfoNoCheck",
                new Class<?>[] {ApplicationInfo.class, compatibility}, app,
                compatibility.getField("DEFAULT_COMPATIBILITY_INFO").get(null));
        ClassLoader loader = (ClassLoader) call(loaded, "getClassLoader", new Class<?>[0]);
        registerProfiles(loaded);
        // An Activity another app started (FrameworkRemoteActivities): the
        // system app opens it with that app's Intent and knows the caller.
        remoteRequest = play && provisioned != null ? FrameworkRemoteActivities.load(loader) : null;
        if (remoteRequest != null) {
            if (remoteRequest.intent.getComponent() == null
                    || !launcher.equals(remoteRequest.intent.getComponent().getClassName()))
                throw new IllegalStateException("Staged request is for another Activity");
            packages.installPeer(remoteRequest.caller);
            System.out.println("APP_REMOTE_REQUEST " + launcher + " from " + remoteRequest.callingActivity);
        }

        bindApplicationMetadata(thread, system, app, loaded);
        Instrumentation instrumentation =
                (Instrumentation) call(thread, "getInstrumentation", new Class<?>[0]);
        Application application = (Application) call(loaded, "makeApplicationInner",
                new Class<?>[] {boolean.class, Instrumentation.class}, false, null);
        setField(thread, "mInitialApplication", application);
        if (diagnostic) checkApplicationRestrictions(application);
        System.out.println("APP_APPLICATION_CREATED " + application.getClass().getName());
        if (play) {
            PackageManager pm = application.getPackageManager();
            String label = activity.loadLabel(pm).toString();
            android.graphics.drawable.Drawable icon = pm.getDrawable(packageName, activity.getIconResource(), app);
            if (icon == null) icon = pm.getDefaultActivityIcon();
            android.graphics.Bitmap bitmap = android.graphics.Bitmap.createBitmap(
                    128, 128, android.graphics.Bitmap.Config.ARGB_8888);
            icon.setBounds(0, 0, 128, 128);
            icon.draw(new android.graphics.Canvas(bitmap));
            int[] pixels = new int[128 * 128];
            bitmap.getPixels(pixels, 0, 128, 0, 0, 128, 128);
            byte[] titleUtf8 = label.getBytes(java.nio.charset.StandardCharsets.UTF_8);
            if (titleUtf8.length >= 1024)
                titleUtf8 = packageName.getBytes(java.nio.charset.StandardCharsets.UTF_8);
            int result = setWindowIdentity(titleUtf8, pixels, 128, 128);
            bitmap.recycle();
            if (result != 0 && result != -95) // Unsupported compositor/backend icon API.
                throw new IllegalStateException("window identity: " + result);
            System.out.println("APP_WINDOW_IDENTITY " + label + " icon=" + (result == 0));
        }
        // Exercise the framework path Unity uses, including volume lookup
        // and creation of the installed package's external files directory.
        File external = application.getExternalFilesDir(null);
        File expected = new File("/storage/emulated/0/Android/data/" + packageName + "/files");
        if (!expected.equals(external) || !external.isDirectory() || !external.canWrite())
            throw new IllegalStateException("external files directory unavailable: " + external);
        System.out.println("APP_STORAGE_READY " + external);
        // SharedPreferences goes through UserManager's credential-storage
        // check on Android 15. Verify the real framework persistence path.
        if (diagnostic) {
        android.content.SharedPreferences preferences = application.getSharedPreferences(
                "bifrost_probe", Context.MODE_PRIVATE);
        if (!preferences.edit().putString("storage", "ready").commit() ||
                !"ready".equals(preferences.getString("storage", null)))
            throw new IllegalStateException("SharedPreferences storage unavailable");
        System.out.println("APP_PREFERENCES_READY");
        }
        if (play) {
            android.media.AudioManager audio = (android.media.AudioManager)
                    application.getSystemService(Context.AUDIO_SERVICE);
            if (audio.getDevices(android.media.AudioManager.GET_DEVICES_ALL).length != 0)
                throw new AssertionError("unexpected Android HAL audio ports");
            long[] config = new long[3];
            if (audioConfig(config) != 0 ||
                    Integer.parseInt(audio.getProperty(android.media.AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)) != config[0] ||
                    Integer.parseInt(audio.getProperty(android.media.AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER)) != config[1])
                throw new AssertionError("AudioFlinger output differs from host backend");
            System.out.println("APP_AUDIO_ROUTING_READY " + config[0] + " " + config[1]);
        }
        serviceRuntime.attach(thread, app);
        broadcasts.attach(thread, app.packageName);
        battery.watch(broadcasts::sendSystem);
        accounts.attach(application, broadcasts::sendSystem);
        jobs.attach(application);
        // handleBindApplication installs this process's manifest providers
        // before Application.onCreate (SDK startup providers depend on it).
        content.installProviders(thread, application, packageInfo);
        startApplication(instrumentation, application);
        System.out.println("APP_APPLICATION_STARTED");
        if (isGame(app)) hideFocusHighlight(application);

        Binder token = new Binder();
        orientations.put(token, activity.screenOrientation);
        Context activityContext = (Context) call(Class.forName("android.app.ContextImpl"),
                "createActivityContext", new Class<?>[] {thread.getClass(), loaded.getClass(),
                        ActivityInfo.class, IBinder.class, int.class, Configuration.class},
                thread, loaded, activity, token, 0, displays.activityOverride());
        Intent intent = remoteRequest != null ? remoteRequest.intent
                : new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER).setClassName(packageName, launcher);
        // Loaded only now, as ActivityThread.performLaunchActivity does: a packed app's Application unpacks
        // the app's own classes first, and may have put another class loader in the LoadedApk.
        // An <activity-alias> (microG's SettingsActivity) is a name for another Activity's class.
        Class<?> launcherClass = ((ClassLoader) call(loaded, "getClassLoader", new Class<?>[0]))
                .loadClass(activity.targetActivity != null ? activity.targetActivity : launcher);
        System.out.println("APP_CLASSLOADER_OK " + launcherClass.getName());
        Activity instance = instrumentation.newActivity(launcherClass, activityContext, token,
                application, intent, activity, activity.loadLabel(system.getPackageManager()),
                null, null, null);
        FrameworkActivities.attachThread(instance, thread);
        activeActivity = instance;
        call(activityContext, "setOuterContext", new Class<?>[] {Context.class}, instance);
        if (activity.getThemeResource() != 0) instance.setTheme(activity.getThemeResource());
        if (instance.getRequestedOrientation() != activity.screenOrientation)
            throw new IllegalStateException("Activity orientation differs from its manifest");
        System.out.println("APP_ACTIVITY_ATTACHED");
        // An Activity may start another from onCreate (a splash opening the
        // game Activity). The launch is posted to the main looper, so it runs
        // after this Activity is created, started and resumed, as on Android.
        if (play) activities.attach(thread, loaded, instrumentation, application, instance, activity, intent, token);
        if (remoteRequest != null) activities.remoteRoot(remoteRequest.callingActivity);
        instrumentation.callActivityOnCreate(instance, null);
        System.out.println("APP_ACTIVITY_CREATED");
        System.out.println("FRAMEWORK_OK");
        if (play) {
            play(instrumentation, instance, width, height);
            return;
        }
        System.exit(0);
    }

    private static boolean textInputOn;

    // Runs on the thread that polls the window. The host's text input follows
    // the focused editor: on while one has a live InputConnection, so typed
    // text reaches it as committed text and composition. The composition
    // anchors at the bottom of the window until apps report a caret position.
    private static void syncTextInput(int width, int height) {
        boolean wanted = inputMethod.textActive();
        if (wanted == textInputOn) return;
        textInputOn = wanted;
        int error = setTextInput(wanted, width / 4, Math.max(0, height - 96), width / 2, 48);
        if (error != 0 && wanted) System.out.println("APP_TEXT_INPUT_UNAVAILABLE " + error);
    }

    // A press, a key or typed text. A pointer that only crosses the window, or a stick that drifts, is not the user asking for
    // something: it must not let the app open the desktop's file window or browser.
    private static boolean deliberate(long[] e) {
        if (e[0] == 1 || e[0] == 0x100) return true;
        if (e[0] != 2 || (e[5] & InputDevice.SOURCE_CLASS_POINTER) == 0) return false;
        switch ((int) e[4] & MotionEvent.ACTION_MASK) {
            case MotionEvent.ACTION_DOWN: case MotionEvent.ACTION_MOVE: case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_DOWN: case MotionEvent.ACTION_POINTER_UP: return true;
            default: return false;  // hovering, the wheel
        }
    }

    // Converts one op-3 event record (activity_window.c) into a framework input event and hands it to the
    // window InputDispatcher would choose (FrameworkWindows), whose ViewRootImpl runs its input stages; the
    // Activity gets it directly only when no window takes it.
    private static void dispatch(Activity activity, long[] e) throws Exception {
        final long ms = 1000000;
        if (deliberate(e)) activities.userInput();
        if (e[0] == 0x100) {  // host text input: committed text or the composition in progress
            byte[] bytes = new byte[(int) Math.max(0, Math.min(e[13], 255))];
            for (int i = 0; i < bytes.length; i++) bytes[i] = (byte) (e[14 + i / 8] >>> (8 * (i % 8)));
            String text = new String(bytes, java.nio.charset.StandardCharsets.UTF_8);
            if (e[4] == 1) inputMethod.commit(text); else inputMethod.compose(text);
            return;
        }
        FrameworkGamepads.KeyTarget keys = (key, finished) -> {
            if (!windows.dispatchKey(key, finished)) finished.accept(activity.dispatchKeyEvent(key));
        };
        if (e[0] == 1) {  // AINPUT_EVENT_TYPE_KEY
            KeyEvent event = new KeyEvent(e[11] / ms, e[12] / ms, (int) e[4],
                    (int) e[8], (int) e[10], (int) e[7], (int) e[6], (int) e[9],
                    (int) e[19], (int) e[5]);
            // A host gamepad's button (enter_key's BUTTON_A is a plain gamepad-source key of device 1).
            if (e[5] == (InputDevice.SOURCE_KEYBOARD | InputDevice.SOURCE_GAMEPAD) && e[6] > 1) gamepads.key(event, keys);
            else if (!inputMethod.enterAsAction(event)) keys.dispatch(event, handled -> {});
        } else if (e[0] == 2 && (e[5] & InputDevice.SOURCE_CLASS_JOYSTICK) != 0) {  // a gamepad's axes
            MotionEvent event = FrameworkGamepads.motion(e);
            if (!windows.dispatchMotion(event)) activity.dispatchGenericMotionEvent(event);
            event.recycle();
        } else if (e[0] == 2) {  // AINPUT_EVENT_TYPE_MOTION
            // Pointer 0 is at words 14..18, pointer i > 0 at 15 + 5i: x, y,
            // pressure, size, id. A mouse wheel's step is in words 28 and 29.
            boolean scroll = e[4] == MotionEvent.ACTION_SCROLL;
            int count = (int) Math.max(1, Math.min(e[13], 8));
            MotionEvent.PointerProperties[] properties = new MotionEvent.PointerProperties[count];
            MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[count];
            for (int i = 0; i < count; i++) {
                int base = i == 0 ? 14 : 15 + 5 * i;
                properties[i] = new MotionEvent.PointerProperties();
                properties[i].id = (int) e[base + 4];
                properties[i].toolType = scroll ? MotionEvent.TOOL_TYPE_MOUSE : MotionEvent.TOOL_TYPE_FINGER;
                coords[i] = new MotionEvent.PointerCoords();
                coords[i].x = Float.intBitsToFloat((int) e[base]);
                coords[i].y = Float.intBitsToFloat((int) e[base + 1]);
                coords[i].pressure = Float.intBitsToFloat((int) e[base + 2]);
                coords[i].size = Float.intBitsToFloat((int) e[base + 3]);
                if (scroll) {
                    coords[i].setAxisValue(MotionEvent.AXIS_HSCROLL, Float.intBitsToFloat((int) e[28]));
                    coords[i].setAxisValue(MotionEvent.AXIS_VSCROLL, Float.intBitsToFloat((int) e[29]));
                }
            }
            MotionEvent event = MotionEvent.obtain(e[11] / ms, e[12] / ms, (int) e[4], count,
                    properties, coords, 0, 0, 1f, 1f, (int) e[6], 0, (int) e[5], 0);
            if ((e[5] & InputDevice.SOURCE_CLASS_POINTER) != 0) {
                if (!windows.dispatchPointer(event)) {
                    if (scroll) activity.dispatchGenericMotionEvent(event); else activity.dispatchTouchEvent(event);
                    if (event.getActionMasked() == MotionEvent.ACTION_HOVER_MOVE)
                        cursors.hover(activity.getWindow().peekDecorView(), event);
                }
            } else if (!windows.dispatchMotion(event)) {
                activity.dispatchGenericMotionEvent(event);
            }
            event.recycle();
        }
    }

    private static void closeActivity(Activity activity) throws Exception {
        windowOpen = false;
        activity.onWindowFocusChanged(false);
        // Already paused (and stopped) when another Activity covered it.
        if (FrameworkActivities.resumedState(activity)) call(activity, "performPause", new Class<?>[0]);
        reportProcessState(19); // PROCESS_STATE_CACHED_EMPTY
        System.out.println("APP_PAUSED");
        windows.stop();
        call(activity, "performStop", new Class<?>[] {boolean.class, String.class}, false, "bifrost");
        System.out.println("APP_STOPPED");
        call(Class.forName("android.app.QueuedWork"), "waitToFinish", new Class<?>[0]);
        call(activity, "performDestroy", new Class<?>[0]);
        FrameworkActivities.removeWindow(activity);
        FrameworkActivities.finalCleanup(activity);
        System.out.println("APP_DESTROYED");
        System.out.println("APP_WINDOW_CLOSED");
    }

    // APP_VIEW_DUMP on demand: while the file /data/local/tmp/bifrost-dump-views exists (the app's own root), one dump of every
    // visible ImageView in the Activities' windows (id, size, place, drawable class and intrinsic size, scale, the density and
    // screen size its Resources see), then the file is removed. For icons that draw at unexpected sizes.
    private static long viewDumpMs;
    private static void dumpViews(Iterable<Activity> all) {
        long now = android.os.SystemClock.uptimeMillis();
        if (now - viewDumpMs < 500) return;
        viewDumpMs = now;
        java.io.File request = new java.io.File("/data/local/tmp/bifrost-dump-views");
        if (!request.exists()) return;
        request.delete();
        int lines = 0;
        for (Activity activity : all) {
            java.util.ArrayDeque<View> pending = new java.util.ArrayDeque<>();
            pending.add(activity.getWindow().getDecorView());
            while (!pending.isEmpty() && lines < 400) {
                View view = pending.poll();
                if (view instanceof android.view.ViewGroup) {
                    android.view.ViewGroup group = (android.view.ViewGroup) view;
                    for (int i = 0; i < group.getChildCount(); i++) pending.add(group.getChildAt(i));
                }
                if (!(view instanceof android.widget.ImageView) || view.getVisibility() != View.VISIBLE || view.getWidth() <= 0) continue;
                android.graphics.drawable.Drawable drawable = ((android.widget.ImageView) view).getDrawable();
                String id;
                try { id = view.getId() == View.NO_ID ? "-" : view.getResources().getResourceEntryName(view.getId()); }
                catch (RuntimeException unnamed) { id = "?"; }
                int[] location = new int[2];
                view.getLocationInWindow(location);
                Configuration configuration = view.getResources().getConfiguration();
                // A custom drawable of an unknown class: the Bitmap it holds (an app's own image drawable), if any.
                String bitmap = "";
                if (drawable != null && !drawable.getClass().getName().startsWith("android.")) {
                    for (java.lang.reflect.Field field : drawable.getClass().getDeclaredFields()) {
                        if (field.getType() != android.graphics.Bitmap.class) continue;
                        try {
                            field.setAccessible(true);
                            android.graphics.Bitmap held = (android.graphics.Bitmap) field.get(drawable);
                            if (held != null) bitmap = " bitmap=" + held.getWidth() + "x" + held.getHeight() + " " + held.getConfig()
                                    + " density=" + held.getDensity();
                        } catch (ReflectiveOperationException | RuntimeException unreadable) { bitmap = " bitmap=?"; }
                        break;
                    }
                }
                System.out.println("APP_VIEW_DUMP " + view.getClass().getSimpleName() + " id=" + id + " " + view.getWidth() + "x"
                        + view.getHeight() + "@" + location[0] + "," + location[1] + " scale=" + view.getScaleX() + "," + view.getScaleY()
                        + " drawable=" + (drawable == null ? "null" : drawable.getClass().getSimpleName() + " "
                        + drawable.getIntrinsicWidth() + "x" + drawable.getIntrinsicHeight() + " bounds=" + drawable.getBounds().flattenToString())
                        + bitmap + " scaleType=" + ((android.widget.ImageView) view).getScaleType() + " dpi=" + configuration.densityDpi
                        + " dm=" + view.getResources().getDisplayMetrics().densityDpi + " w=" + configuration.screenWidthDp + "dp sw="
                        + configuration.smallestScreenWidthDp + "dp");
                lines++;
            }
        }
        System.out.println("APP_VIEW_DUMP_END " + lines);
    }

    private static final java.util.Map<View, String> webViewReports = new java.util.WeakHashMap<>();
    private static long webViewTraceMs;

    // APP_WEBVIEW: a WebView's size, position, layout params and parent chain, when they change,
    // to see what an app asked for when a page draws at an unexpected size.
    private static void traceWebViews(Iterable<Activity> all) {
        long now = android.os.SystemClock.uptimeMillis();
        if (now - webViewTraceMs < 500) return;
        webViewTraceMs = now;
        for (Activity activity : all) {
            java.util.ArrayDeque<View> pending = new java.util.ArrayDeque<>();
            pending.add(activity.getWindow().getDecorView());
            while (!pending.isEmpty()) {
                View view = pending.poll();
                if (view instanceof android.view.ViewGroup) {
                    android.view.ViewGroup group = (android.view.ViewGroup) view;
                    for (int i = 0; i < group.getChildCount(); i++) pending.add(group.getChildAt(i));
                }
                if (!view.getClass().getName().endsWith("WebView")) continue;
                StringBuilder chain = new StringBuilder();
                for (android.view.ViewParent parent = view.getParent(); parent instanceof View; parent = parent.getParent()) {
                    View each = (View) parent;
                    chain.append(' ').append(each.getClass().getSimpleName()).append('[').append(each.getWidth())
                            .append('x').append(each.getHeight()).append(']');
                }
                int[] location = new int[2];
                view.getLocationOnScreen(location);
                android.view.ViewGroup.LayoutParams params = view.getLayoutParams();
                String report = view.getClass().getName() + " " + view.getWidth() + "x" + view.getHeight() + "@" + location[0]
                        + "," + location[1] + " scale=" + view.getScaleX() + "," + view.getScaleY() + " params="
                        + (params == null ? "null" : params.width + "x" + params.height + " " + params.getClass().getSimpleName())
                        + " visibility=" + view.getVisibility() + " parents:" + chain;
                if (!report.equals(webViewReports.put(view, report))) System.out.println("APP_WEBVIEW " + report);
            }
        }
    }

    // Rotation is relative to the managed display's natural portrait orientation.
    static int orientationRotation(int request, int current) {
        switch (request) {
            case ActivityInfo.SCREEN_ORIENTATION_PORTRAIT: return 0;
            case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE: return 1;
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT: return 2;
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE: return 3;
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT: return current & 2;
            case ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE: return (current & 2) | 1;
            case ActivityInfo.SCREEN_ORIENTATION_NOSENSOR:
            case ActivityInfo.SCREEN_ORIENTATION_LOCKED: return current;
            default: return -1;
        }
    }

    private static void applyRequestedOrientation() throws Exception {
        int request = activities.requestedOrientation();
        if (request == appliedOrientation) return;
        int rotation = orientationRotation(request, displays.rotation());
        int error = orientWindow(rotation < 0 ? 0 : (rotation % 2 == 0 ? 1 : 2));
        appliedOrientation = request;
        if (error != 0) {
            System.out.println("APP_ORIENTATION_UNSUPPORTED request=" + request + " status=" + error);
            return;
        }
        if (rotation >= 0) displays.setRotation(rotation);
        System.out.println("APP_ORIENTATION request=" + request + " rotation=" + displays.rotation());
    }

    private static void play(Instrumentation instrumentation, Activity activity, int width,
            int height) throws Exception {
        // ActivityThread.handleStartActivity, then handleResumeActivity.
        call(activity, "performStart", new Class<?>[] {String.class}, "bifrost");
        instrumentation.callActivityOnPostCreate(activity, null);
        call(activity, "performResume", new Class<?>[] {boolean.class, String.class},
                false, "bifrost");
        reportProcessState(2); // PROCESS_STATE_TOP
        if (diagnostic) checkRuntimeServices(activity, true);
        System.out.println("APP_RESUMED");
        // The decor becomes a window like any other Activity's; ViewRootImpl
        // lays it out and FrameworkWindows draws it and its SurfaceViews.
        FrameworkActivities.show(activity);
        System.out.println("APP_WINDOW_ADDED");
        FrameworkNotificationConsent.activityResumed();   // the question of an app that targets below Android 13
        Handler handler = new Handler(Looper.getMainLooper());
        long[] event = new long[55];
        int[] size = {width, height};
        int[] rotation = {displays.rotation()};
        final FrameworkStallWatch stall = FrameworkStallWatch.start();
        handler.post(new Runnable() {
            @Override
            public void run() {
                try {
                    stall.beat();
                    applyRequestedOrientation();
                    syncTextInput(size[0], size[1]);
                    for (int i = 0; i < 64; i++) {
                        int error = pollWindow(event);
                        if (error != 0) throw new IllegalStateException("window poll: " + error);
                        // The task ends with its last Activity; an earlier
                        // root (a splash screen) finishing is not the app's end.
                        Activity root = activities.root();
                        if (event[1] != 0 || (root.isFinishing() && activities.size() == 1)) {
                            boolean hostClosed = event[1] != 0;
                            // Apps may kill their own process during teardown
                            // (Process.killProcess); the session reports this
                            // marker plus SIGKILL as a user close.
                            if (hostClosed) System.out.println("APP_HOST_CLOSED");
                            if (remoteRequest != null)
                                FrameworkRemoteActivities.writeResult(remoteRequest,
                                        hostClosed ? Activity.RESULT_CANCELED : activities.rootResultCode(),
                                        hostClosed ? null : activities.rootResultData());
                            activities.closeAll();
                            closeActivity(root);
                            jobs.close();
                            stall.stop();
                            // The result belongs to the Activity lifetime, not the
                            // service VM's. microG may keep services bound after
                            // its last Activity finishes.
                            if (remoteRequest != null)
                                FrameworkProcessRuntime.host(new org.json.JSONObject()
                                        .put("operation", "activity_finished"));
                            if (hostClosed || remoteRequest != null) serviceRuntime.shutdown(() -> System.exit(0));
                            else serviceRuntime.whenIdle(() -> System.exit(0));
                            return;
                        }
                        if (event[2] != size[0] || event[3] != size[1] || rotation[0] != displays.rotation()) {
                            size[0] = (int) event[2];
                            size[1] = (int) event[3];
                            rotation[0] = displays.rotation();
                            if (fixedWindowSize) displays.setMaxBounds(size[0], size[1]);
                            displays.setSize(size[0], size[1]);
                            gamepads.touchscreenResized(KeyCharacterMap.VIRTUAL_KEYBOARD);
                            // ActivityThread applies a WMS bounds change this way.
                            Object resources = Class.forName("android.app.ResourcesManager")
                                    .getMethod("getInstance").invoke(null);
                            for (Activity each : activities.all())
                                call(resources, "updateResourcesForActivity",
                                        new Class<?>[] {IBinder.class, Configuration.class, int.class},
                                        call(each, "getActivityToken", new Class<?>[0]),
                                        displays.activityOverride(), 0);
                            // ViewConfiguration caches 4 * maxBounds area as the
                            // software drawing-cache limit, per density, forever
                            // (a phone display never grows). Rebuild it from the
                            // new bounds, or full-window software layers such as
                            // ad WebViews stop drawing after the window grows.
                            Class.forName("android.view.ViewConfiguration")
                                    .getMethod("resetCacheForTesting").invoke(null);
                            windows.displayChanged();
                            // ActivityThread.handleConfigurationChanged for the process (Application and
                            // component callbacks), then each Activity's onConfigurationChanged, which
                            // an Activity that declares configChanges (a game) expects instead of a
                            // restart. Without it an app keeps its first window size and draws a
                            // scene of that size inside the larger surface.
                            Object activityThread = Class.forName("android.app.ActivityThread")
                                    .getMethod("currentActivityThread").invoke(null);
                            call(activityThread, "handleConfigurationChanged",
                                    new Class<?>[] {Configuration.class, int.class}, displays.processConfiguration(), 0);
                            // An Activity that does not handle the change is relaunched, as Android does (FrameworkActivities).
                            activities.configurationChanged();
                        }
                        if (event[0] == 0) break;
                        // A gamepad connected or removed while the task is hidden still changes the device list.
                        if (event[0] == 0x101) gamepads.deviceEvent(event, KeyCharacterMap.VIRTUAL_KEYBOARD);
                        else if (event[0] == 0x102) activities.windowVisible(event[4] != 0, event[12]);
                        else if (event[0] == 0x103) themeChanged(event[4] != 0);
                        else if (event[0] == 0x104) desktopClipboardChanged(event[4] != 0);
                        else if (!activities.isBackground()) dispatch(root, event);
                    }
                    activities.update();
                    activities.pollTask();
                    traceWebViews(activities.all());
                    dumpViews(activities.all());
                    syncAwake();
                    windows.render();
                } catch (Exception error) {
                    error.printStackTrace();
                    System.exit(1);
                }
                handler.postDelayed(this, 4);
            }
        });
        Looper.loop();
    }

    private static void run(String[] args) throws Exception {
        boolean inventory = args.length == 1 && args[0].equals("--service-inventory");
        if (inventory) args = new String[0];
        boolean nativeChoreographer = diagnostic && args.length == 1
                && args[0].equals("--native-choreographer");
        if (nativeChoreographer) args = new String[0];
        boolean gralloc = diagnostic && (args.length == 1 || args.length == 2) && args[0].equals("--gralloc");
        int grallocDelay = gralloc && args.length == 2 ? Integer.parseInt(args[1]) : 0;
        if (grallocDelay < 0 || grallocDelay > 30) throw new IllegalArgumentException("Gralloc repeat delay");
        if (gralloc) args = new String[0];
        boolean probeRenderer = diagnostic && args.length == 1 && args[0].equals("--webview-renderer");
        boolean probeWebView = probeRenderer || (diagnostic && args.length == 1 && args[0].equals("--webview"));
        if (probeWebView) args = new String[0];
        if (args.length > 0 && args[0].equals("--play")) {
            play = true;
            args = Arrays.copyOfRange(args, 1, args.length);
        }
        Class<?> threadType = Class.forName("android.app.ActivityThread");
        // Match ActivityThread.main before any SDK can access mainline APIs.
        // systemMain() alone does not initialize their per-process service managers.
        threadType.getMethod("initializeMainlineModules").invoke(null);
        // ActivityThread.main turns CloseGuard off too: it records a stack for every file and cursor opened. A process forked
        // from the Zygote starts with it on.
        Class.forName("dalvik.system.CloseGuard").getMethod("setEnabled", boolean.class).invoke(null, false);
        Looper.prepareMainLooper();
        boolean serviceChild = args.length == 3 && args[0].equals("--service-child");
        if (diagnostic) checkServiceRegistration();
        installServices(serviceChild || inventory);
        serviceRuntime.processes().content(content);
        serviceRuntime.processes().displays(displays);
        broadcasts.processes(serviceRuntime.processes());
        // Only the session's supervisor capability can start provider processes.
        if (!serviceChild) content.processes(serviceRuntime.processes());
        if (!inventory) {
            reportProcessState(serviceChild ? 10 : 19);
            loadActivityLibrary();
            FrameworkMagnifier.disable();
        }
        if (gralloc) {
            ActivityProbe.GrallocProbe.checkDeclarations();
            int line = ActivityProbe.GrallocProbe.check();
            if (line != 0) throw new AssertionError("Gralloc contract failed at gralloc_probe.c:" + line);
            if (grallocDelay != 0) {
                System.out.println("ANDROID_GRALLOC_CLIENT_READY");
                Thread.sleep(grallocDelay * 1000L);
                line = ActivityProbe.GrallocProbe.check();
                if (line != 0) throw new AssertionError("Gralloc after peer exit failed at gralloc_probe.c:" + line);
                System.out.println("ANDROID_GRALLOC_PEER_EXIT_OK");
            }
            System.out.println("ANDROID_GRALLOC_OK");
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
            return;
        }
        if (inventory) {
            System.out.println(services.inventory());
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
            return;
        }
        if (nativeChoreographer) {
            loadActivityLibrary();
            ActivityProbe.NativeLooperProbe.checkNativeFrames();
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
            return;
        }
        if (diagnostic && !play) checkFrameworkVsync();
        System.out.println("ACTIVITY_BOOTSTRAP_BEGIN");
        Object thread = threadType.getMethod("systemMain").invoke(null);
        // ActivityThread.main publishes the main thread's handler after attach;
        // SharedPreferences commits from other threads notify listeners through it.
        Field mainHandler = threadType.getDeclaredField("sMainThreadHandler");
        mainHandler.setAccessible(true);
        if (mainHandler.get(null) == null) {
            Method getHandler = threadType.getDeclaredMethod("getHandler");
            getHandler.setAccessible(true);
            mainHandler.set(null, getHandler.invoke(thread));
        }
        Context context = (Context) threadType.getMethod("getSystemContext").invoke(thread);
        System.out.println("ACTIVITY_CONTEXT_OK " + context);
        FrameworkProcessRuntime.Remote parent = serviceChild
                ? new FrameworkProcessRuntime.Remote(args[1], args[2]) : null;
        PackageInfo childPackage = parent == null ? null : parent.bootstrap();
        // The parent already parsed and validated the immutable provider APK.
        // Reuse its parcel snapshot so cold child startup fits Chromium's bind deadline.
        if (parent == null) installWebView(context);
        else if (parent.webViewProvider != null) installWebView(context, parent.webViewProvider);
        if (parent != null) for (PackageInfo system : parent.systemPackages) packages.installSystem(system);
        if (parent != null && parent.session != null) packages.installPeer(parent.session);
        installMicroG(context);
        if (diagnostic) checkRuntimeServices(context, false);
        // ActivityThread.handleBindApplication's fallback when no serialized
        // font map arrives (lazy Typeface initialization). This probe has
        // no bindApplication, and a TextView needs the default typefaces.
        // A Zygote child has them already: the load has no guard and would parse fonts.xml again.
        if (!ManagedZygote.fontsLoaded) Class.forName("android.graphics.Typeface")
                .getMethod("loadPreinstalledSystemFontMap").invoke(null);
        System.out.println("ACTIVITY_FONTS_OK");
        if (serviceChild) {
            PackageInfo pkg = childPackage;
            ApplicationInfo app = pkg.applicationInfo;
            new File(app.dataDir).mkdirs();
            packages.install(context, pkg); installed = pkg;
            // The session's display and night mode, as bindApplication carries the global configuration.
            FrameworkUiMode.setNight(parent.night);
            displays.adopt(parent.display);
            applyDisplay();
            Class<?> compat = Class.forName("android.content.res.CompatibilityInfo");
            Object loaded = call(thread, "getPackageInfoNoCheck", new Class<?>[] {ApplicationInfo.class, compat},
                    app, compat.getField("DEFAULT_COMPATIBILITY_INFO").get(null));
            registerProfiles(loaded);
            bindApplicationMetadata(thread, context, app, loaded);
            Application application = (Application) call(loaded, "makeApplicationInner",
                    new Class<?>[] {boolean.class, Instrumentation.class}, false, null);
            setField(thread, "mInitialApplication", application);
            serviceRuntime.attach(thread, app); serviceRuntime.remote(parent);
            broadcasts.attach(thread, app.packageName);
            accounts.attach(application, broadcasts::sendSystem);
            jobs.attach(application);
            // handleBindApplication: this process's providers, published to
            // the session, then Application.onCreate.
            content.remote(parent);
            content.installProviders(thread, application, pkg);
            startApplication((Instrumentation) call(thread, "getInstrumentation", new Class<?>[0]), application);
            parent.ready(call(thread, "getApplicationThread", new Class<?>[0]));
            Looper.loop();
            return;
        }
        if (args.length >= 4 && args[0].equals("--app")) {
            runApp(thread, context, args);
            return;
        }
        if (args.length != 0) throw new IllegalArgumentException("unexpected arguments");

        if (probeWebView) {
            // The system context uses Resources.getSystem(), which is outside
            // ResourcesManager's app-resource tracking. WebView appends its
            // shared assets to an application's tracked Resources instead.
            // Give this resource-only probe the same LoadedApk context path as
            // runApp, using the image's existing framework resources.
            ApplicationInfo probeInfo = new ApplicationInfo(context.getApplicationInfo());
            probeInfo.packageName = "org.bifrost.activity";
            probeInfo.processName = probeInfo.packageName;
            probeInfo.uid = Process.myUid();
            probeInfo.sourceDir = probeInfo.publicSourceDir = "/system/framework/framework-res.apk";
            probeInfo.nativeLibraryDir = "/data/local/tmp";
            probeInfo.dataDir = "/data/user/0/" + probeInfo.packageName;
            if (!new File(probeInfo.dataDir).isDirectory())
                throw new IllegalStateException("The probe's data directory is missing");
            setField(probeInfo, "credentialProtectedDataDir", probeInfo.dataDir);
            setField(probeInfo, "deviceProtectedDataDir", "/data/user_de/0/" + probeInfo.packageName);
            probeInfo.flags &= ~(ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_HAS_CODE);
            PackageInfo probePackage = new PackageInfo();
            probePackage.packageName = probeInfo.packageName;
            probePackage.applicationInfo = probeInfo;
            packages.install(context, probePackage);
            installed = probePackage;
            Class<?> compatibility = Class.forName("android.content.res.CompatibilityInfo");
            Object loaded = call(thread, "getPackageInfoNoCheck",
                    new Class<?>[] {ApplicationInfo.class, compatibility}, probeInfo,
                    compatibility.getField("DEFAULT_COMPATIBILITY_INFO").get(null));
            bindApplicationMetadata(thread, context, probeInfo, loaded);
            Application application = (Application) call(loaded, "makeApplicationInner",
                    new Class<?>[] {boolean.class, Instrumentation.class}, false, null);
            setField(thread, "mInitialApplication", application);
            serviceRuntime.attach(thread, probeInfo);
            broadcasts.attach(thread, probeInfo.packageName);
            accounts.attach(application, broadcasts::sendSystem);
            jobs.attach(application);
            context = application;
            checkNetworkSecurity();
            checkApplicationRestrictions(context);
            android.view.Display display = context.getSystemService(android.hardware.display.DisplayManager.class)
                    .getDisplay(0);
            Context windowContext = context.createWindowContext(display,
                    android.view.WindowManager.LayoutParams.TYPE_APPLICATION, null);
            Configuration windowConfig = windowContext.getResources().getConfiguration();
            if (windowContext.getDisplay().getDisplayId() != 0 || windowConfig.densityDpi != 160
                    || windowConfig.screenWidthDp != display.getWidth()
                    || windowConfig.screenHeightDp != display.getHeight())
                throw new AssertionError("window context display/configuration mismatch");
            windowContext.getClass().getMethod("release").invoke(windowContext);
            System.out.println("ACTIVITY_WINDOW_CONTEXT_OK");
        }

        ActivityInfo info = new ActivityInfo();
        info.applicationInfo = context.getApplicationInfo();
        info.packageName = "org.bifrost.activity";
        info.name = ProbeActivity.class.getName();
        Intent intent = new Intent().setClassName(info.packageName, info.name);
        Instrumentation instrumentation = new Instrumentation();
        Binder token = new Binder();
        orientations.put(token, info.screenOrientation);
        Activity activity = instrumentation.newActivity(ProbeActivity.class, context,
                token, new Application(), intent, info, "Bifrost Activity",
                null, null, null);
        activeActivity = activity;
        if (activity.getRequestedOrientation() != info.screenOrientation)
            throw new IllegalStateException("initial Activity orientation differs from its manifest");
        activity.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE);
        if (activity.getRequestedOrientation() != ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE)
            throw new IllegalStateException("requested Activity orientation was not retained");
        activity.setRequestedOrientation(info.screenOrientation);
        instrumentation.callActivityOnCreate(activity, null);
        if (!created || activity.getWindow() == null ||
                activity.getWindow().peekDecorView() == null)
            throw new IllegalStateException("onCreate did not complete with a decor view");
        System.out.println("FRAMEWORK_OK");
        if (probeWebView) {
            if (probeRenderer) {
                loadActivityLibrary();
                int error = openWindow(640, 480);
                if (error != 0) throw new IllegalStateException("renderer probe window: " + error);
                FrameworkNativeServices.setDisplayPeriod(displayPeriod());
            }
            System.out.println("ACTIVITY_HEAP_POLICY maxMb=" + Runtime.getRuntime().maxMemory() / 1048576);
            if (android.webkit.WebView.getWebViewClassLoader() == null)
                throw new AssertionError("real WebView provider startup failed");
            if (android.webkit.CookieManager.getInstance() == null)
                throw new AssertionError("real WebView cookie manager unavailable");
            if (android.webkit.WebSettings.getDefaultUserAgent(context).isEmpty())
                throw new AssertionError("real WebView user agent unavailable");
            android.webkit.WebView view = new android.webkit.WebView(activity);
            if (view.getSettings() == null) throw new AssertionError("WebView settings unavailable");
            if (probeRenderer) {
                Handler timeout = new Handler(Looper.getMainLooper());
                timeout.postDelayed(() -> {
                    System.err.println("WebView renderer did not finish the local page: url="
                            + view.getUrl() + " progress=" + view.getProgress()
                            + " height=" + view.getContentHeight());
                    System.exit(1);
                }, 60000);
                view.getSettings().setJavaScriptEnabled(true);
                view.setWebViewClient(new android.webkit.WebViewClient() {
                    @Override public void onPageStarted(android.webkit.WebView page, String url,
                            android.graphics.Bitmap favicon) {
                        System.out.println("ACTIVITY_WEBVIEW_PAGE_STARTED " + url);
                        timeout.postDelayed(() -> page.evaluateJavascript(
                                "JSON.stringify({state:document.readyState,url:location.href,"
                                + "html:document.documentElement&&document.documentElement.outerHTML})",
                                value -> System.out.println("ACTIVITY_WEBVIEW_DOCUMENT_STATE " + value)), 2000);
                    }
                    @Override public void onReceivedError(android.webkit.WebView page,
                            android.webkit.WebResourceRequest request,
                            android.webkit.WebResourceError error) {
                        System.err.println("ACTIVITY_WEBVIEW_PAGE_ERROR " + error.getErrorCode()
                                + " " + error.getDescription());
                    }
                    @Override public boolean onRenderProcessGone(android.webkit.WebView page,
                            android.webkit.RenderProcessGoneDetail detail) {
                        System.err.println("ACTIVITY_WEBVIEW_RENDERER_GONE crashed=" + detail.didCrash());
                        System.exit(1);
                        return true;
                    }
                    @Override public void onPageFinished(android.webkit.WebView page, String url) {
                        System.out.println("ACTIVITY_WEBVIEW_PAGE_FINISHED " + url);
                        page.evaluateJavascript("document.getElementById('probe').textContent + ':' + (6 * 7)", value -> {
                            if (!"\"asgard:42\"".equals(value)) {
                                System.err.println("Unexpected WebView DOM result: " + value);
                                System.exit(1);
                            }
                            System.out.println("ACTIVITY_WEBVIEW_RENDERER_DOM_OK " + value);
                            page.postVisualStateCallback(1, new android.webkit.WebView.VisualStateCallback() {
                                @Override public void onComplete(long requestId) {
                                    android.graphics.Bitmap bitmap = android.graphics.Bitmap.createBitmap(
                                            640, 480, android.graphics.Bitmap.Config.ARGB_8888);
                                    page.draw(new android.graphics.Canvas(bitmap));
                                    int foreground = bitmap.getPixel(40, 40);
                                    int background = bitmap.getPixel(500, 400);
                                    if (foreground != 0xffe63946 || background != 0xff1d3557) {
                                        System.err.println("Unexpected WebView pixels: "
                                                + Integer.toHexString(foreground) + " "
                                                + Integer.toHexString(background));
                                        System.exit(1);
                                    }
                                    System.out.println("ACTIVITY_WEBVIEW_RENDERER_PIXELS_OK");
                                    bitmap.recycle();
                                    page.destroy();
                                    System.exit(0);
                                }
                            });
                        });
                    }
                });
                view.measure(android.view.View.MeasureSpec.makeMeasureSpec(640,
                                android.view.View.MeasureSpec.EXACTLY),
                        android.view.View.MeasureSpec.makeMeasureSpec(480,
                                android.view.View.MeasureSpec.EXACTLY));
                view.layout(0, 0, 640, 480);
                view.loadDataWithBaseURL("https://asgard.invalid/", "<!doctype html><html><head>"
                        + "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                        + "<style>html,body{margin:0;background:#1d3557}"
                        + "#probe{width:120px;height:120px;background:#e63946;color:#e63946}</style>"
                        + "</head><body>"
                        + "<div id='probe'>asgard</div><input id='editor'></body></html>",
                        "text/html", "UTF-8", null);
                System.out.println("ACTIVITY_WEBVIEW_CONSTRUCTION_OK");
                System.out.println("ACTIVITY_WEBVIEW_OK heapMaxMb=" + Runtime.getRuntime().maxMemory() / 1048576);
                Looper.loop();
                return;
            }
            view.destroy();
            System.out.println("ACTIVITY_WEBVIEW_CONSTRUCTION_OK");
            System.out.println("ACTIVITY_WEBVIEW_OK heapMaxMb=" + Runtime.getRuntime().maxMemory() / 1048576);
        }
        // Exercise the report transport without invoking RuntimeInit's
        // uncaught-exception handler (which would correctly kill the process).
        Object manager = call(ActivityManager.class, "getService", new Class<?>[0]);
        Class<?> crashType = Class.forName("android.app.ApplicationErrorReport$ParcelableCrashInfo");
        Object crash = crashType.getConstructor(Throwable.class)
                .newInstance(new IllegalStateException("intentional service-report check"));
        call(manager, "handleApplicationCrash", new Class<?>[] {IBinder.class, crashType}, null, crash);
        System.out.println("ACTIVITY_CRASH_REPORTING_OK");
        System.exit(0);
    }

    private static void installWebView(Context system) throws Exception {
        String apk = "/product/app/webview/webview.apk";
        if (!new File(apk).isFile()) return;
        PackageInfo pkg = FrameworkParseCache.archiveInfo(system.getPackageManager(), apk,
                PackageManager.GET_META_DATA | PackageManager.GET_SIGNATURES
                        | PackageManager.GET_SIGNING_CERTIFICATES | PackageManager.GET_SERVICES
                        | PackageManager.MATCH_DISABLED_COMPONENTS);
        if (pkg == null || !"com.android.webview".equals(pkg.packageName)
                || pkg.applicationInfo.metaData == null
                || pkg.applicationInfo.metaData.getString("com.android.webview.WebViewLibrary") == null)
            throw new IllegalStateException("Invalid same-image WebView provider");
        installWebView(system, pkg);
    }

    private static void installWebView(Context system, PackageInfo pkg) throws Exception {
        String apk = "/product/app/webview/webview.apk";
        ApplicationInfo app = pkg.applicationInfo;
        app.sourceDir = app.publicSourceDir = apk;
        app.nativeLibraryDir = "/product/app/webview/lib/arm64";
        setField(app, "nativeLibraryRootDir", "/product/app/webview/lib");
        setField(app, "primaryCpuAbi", "arm64-v8a");
        app.dataDir = "/data/user/0/" + pkg.packageName;
        setField(app, "credentialProtectedDataDir", app.dataDir);
        setField(app, "deviceProtectedDataDir", "/data/user_de/0/" + pkg.packageName);
        app.uid = 10001;
        app.flags |= ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_HAS_CODE | ApplicationInfo.FLAG_INSTALLED;
        if (pkg.services != null)
            for (android.content.pm.ServiceInfo service : pkg.services) service.applicationInfo = app;
        packages.installSystem(pkg);
        services.register("webviewupdate", "android.webkit.IWebViewUpdateService", (method, a) -> {
            switch (method) {
                case "waitForAndGetProvider":
                    // No zygote-created RELRO: AOSP accepts this status and
                    // loads the real provider library without shared RELRO.
                    return Class.forName("android.webkit.WebViewProviderResponse")
                            .getConstructor(PackageInfo.class, int.class)
                            .newInstance(packages.systemPackage(pkg.packageName), 3);
                case "getCurrentWebViewPackage": return packages.systemPackage(pkg.packageName);
                case "getCurrentWebViewPackageName": return pkg.packageName;
                default: throw unsupported("webviewupdate", method);
            }
        });
        if (diagnostic) {
            PackageInfo lookup = system.getPackageManager().getPackageInfo(pkg.packageName,
                    PackageManager.GET_META_DATA | PackageManager.GET_SIGNATURES);
            if (!system.getPackageManager().hasSystemFeature(PackageManager.FEATURE_WEBVIEW)
                    || system.getPackageManager().hasSystemFeature(PackageManager.FEATURE_WEBVIEW, 1)
                    || lookup.signatures == null || lookup.signatures.length == 0
                    || !apk.equals(lookup.applicationInfo.sourceDir))
                throw new AssertionError("WebView provider package contract failed");
            boolean listed = false;
            for (android.content.pm.FeatureInfo feature : system.getPackageManager().getSystemAvailableFeatures())
                if (PackageManager.FEATURE_WEBVIEW.equals(feature.name) && feature.version == 0) listed = true;
            if (!listed) throw new AssertionError("WebView feature missing from feature list");
            ComponentName component = new ComponentName(pkg.packageName,
                    "org.chromium.android_webview.devui.DeveloperModeState");
            if (system.getPackageManager().getComponentEnabledSetting(component)
                    != PackageManager.COMPONENT_ENABLED_STATE_DEFAULT)
                throw new AssertionError("unexpected system component override");
            try {
                system.getPackageManager().setComponentEnabledSetting(component,
                        PackageManager.COMPONENT_ENABLED_STATE_DISABLED, PackageManager.DONT_KILL_APP);
                throw new AssertionError("foreign component mutation allowed");
            } catch (IllegalArgumentException expected) {
                // This app may read the system provider, but does not own it.
            }
            System.out.println("ACTIVITY_WEBVIEW_PACKAGE_OK " + pkg.versionName);
        }
    }

    // microG Services and its Play Store companion, provisioned by
    // Tools/Android/android_microg.py; UIDs are reserved in android_sessions.
    private static final String[][] MICROG = {
            {"com.google.android.gms", "/system/priv-app/GmsCore", "19998"},
            {"com.android.vending", "/system/priv-app/Phonesky", "19999"}};

    // Registered lazily: the archive is parsed on the first lookup that needs it.
    private static void installMicroG(Context system) throws Exception {
        boolean provisioned = false;
        for (String[] entry : MICROG) {
            String directory = entry[1];
            String apk = directory + "/" + new File(directory).getName() + ".apk";
            if (!new File(apk).isFile()) continue;
            provisioned = true;
            packages.installSystemLazily(entry[0], Integer.parseInt(entry[2]), apk,
                    () -> parseMicroG(system, entry[0], directory, apk, Integer.parseInt(entry[2])));
        }
        if (diagnostic && provisioned) packages.checkMicroG(system);
    }

    private static PackageInfo parseMicroG(Context system, String name, String directory, String apk, int uid)
            throws Exception {
        PackageInfo pkg = FrameworkParseCache.archiveInfo(system.getPackageManager(), apk,
                PackageManager.GET_ACTIVITIES | PackageManager.GET_RECEIVERS | PackageManager.GET_SERVICES
                        | PackageManager.GET_PROVIDERS | PackageManager.GET_META_DATA
                        | PackageManager.GET_PERMISSIONS | PackageManager.GET_SIGNATURES
                        | PackageManager.GET_SIGNING_CERTIFICATES | PackageManager.MATCH_DISABLED_COMPONENTS);
        if (pkg == null || !name.equals(pkg.packageName))
            throw new IllegalStateException("Invalid microG package: " + apk);
        ApplicationInfo app = pkg.applicationInfo;
        app.sourceDir = app.publicSourceDir = apk;
        app.nativeLibraryDir = directory + "/lib/arm64";
        setField(app, "nativeLibraryRootDir", directory + "/lib");
        setField(app, "primaryCpuAbi", "arm64-v8a");
        app.dataDir = "/data/user/0/" + pkg.packageName;
        setField(app, "credentialProtectedDataDir", app.dataDir);
        setField(app, "deviceProtectedDataDir", "/data/user_de/0/" + pkg.packageName);
        app.uid = uid;
        app.flags |= ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_HAS_CODE | ApplicationInfo.FLAG_INSTALLED;
        for (android.content.pm.ComponentInfo[] group : new android.content.pm.ComponentInfo[][] {
                pkg.activities, pkg.receivers, pkg.services, pkg.providers})
            if (group != null) for (android.content.pm.ComponentInfo component : group) component.applicationInfo = app;
        return pkg;
    }

    public static void main(String[] args) {
        if (args.length == 1 && args[0].equals("--service-inventory")) {
            execute(args);
            return;
        }
        if (args.length == 3 && args[0].equals("--service-child")) {
            execute(args);
            return;
        }
        if (args.length < 4 || !args[0].equals("--app")) {
            System.err.println("ManagedLauncher requires --app <package> <code> <activity> [split=apk]...");
            System.exit(2);
        }
        String[] playArgs = new String[args.length + 1];
        playArgs[0] = "--play";
        System.arraycopy(args, 0, playArgs, 1, args.length);
        execute(playArgs);
    }

    public static void probe(String[] args) {
        diagnostic = true;
        execute(args);
    }

    private static void execute(String[] args) {
        try {
            FrameworkTrace.start();
            run(args);
        } catch (Throwable error) {
            error.printStackTrace();
            System.exit(1);
        }
    }
}

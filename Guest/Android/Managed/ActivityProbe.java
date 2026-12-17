import android.os.Binder;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Looper;
import android.os.ResultReceiver;
import android.view.KeyEvent;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

// Diagnostic compatibility entry point; the managed launcher owns the runtime.
public final class ActivityProbe {
    public static void main(String[] args) {
        ManagedLauncher.probe(args);
    }

    // Exercise the image's JNI registration and a service-independent native
    // media operation. This deliberately does not claim codec/playback support.
    public static final class MediaJniProbe {
        public static void main(String[] args) throws Exception {
            Looper.prepareMainLooper();
            Class.forName("android.app.ActivityThread")
                    .getMethod("initializeMainlineModules").invoke(null);
            for (String name : new String[] {"MediaCodec", "MediaCodecList", "MediaExtractor",
                    "MediaMetadataRetriever", "MediaPlayer", "MediaMuxer", "MediaCrypto"})
                Class.forName("android.media." + name);
            System.out.println("ANDROID_MEDIA_JNI_OK");
            java.io.File output = new java.io.File("/data/local/tmp/media-jni.mp4");
            android.media.MediaMuxer muxer = new android.media.MediaMuxer(output.getPath(),
                    android.media.MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            try {
                android.media.MediaFormat format = android.media.MediaFormat.createAudioFormat(
                        "audio/mp4a-latm", 8000, 1);
                // AAC-LC, 8 kHz, mono; one raw AAC silence access unit generated
                // by FFmpeg. MP4 samples exclude the ADTS transport header.
                format.setByteBuffer("csd-0", java.nio.ByteBuffer.wrap(new byte[] {0x15, (byte) 0x88}));
                int track = muxer.addTrack(format);
                muxer.start();
                java.nio.ByteBuffer sample = java.nio.ByteBuffer.wrap(new byte[] {1, 0x18, 0x20, 7});
                android.media.MediaCodec.BufferInfo info = new android.media.MediaCodec.BufferInfo();
                for (int i = 0; i < 3; i++) {
                    info.set(0, sample.capacity(), i * 128000L, 0);
                    muxer.writeSampleData(track, sample, info);
                }
                muxer.stop();
            } finally { muxer.release(); }
            byte[] bytes = java.nio.file.Files.readAllBytes(output.toPath());
            if (bytes.length < 32 || bytes[4] != 'f' || bytes[5] != 't'
                    || bytes[6] != 'y' || bytes[7] != 'p')
                throw new AssertionError("Native muxer did not write an MP4 container");
            System.out.println("ANDROID_MEDIA_MUXER_MP4 " + android.util.Base64.encodeToString(bytes,
                    android.util.Base64.NO_WRAP));
            System.out.println("ANDROID_MEDIA_MUXER_OK");
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
        }
    }

    // A native eventfd callback must run when JAVA polls its MessageQueue.
    // Polling ALooper explicitly would hide a split Java/native looper bug.
    public static final class NativeLooperProbe {
        private static native long arm();
        private static native int finish(long registration);
        private static native int nativeFrames();
        private static native int nativeJavaBinder(android.os.Binder binder);
        static void checkNativeFrames() {
            int result = nativeFrames();
            if (result != 1) throw new AssertionError("native Choreographer worker: " + result);
            System.out.println("ANDROID_NATIVE_CHOREOGRAPHER_OK");
            int[] transactions = new int[1];
            android.os.Binder binder = new android.os.Binder() {
                @Override protected boolean onTransact(int code, android.os.Parcel data, android.os.Parcel reply, int flags) {
                    transactions[0]++;
                    return code == 1;
                }
            };
            binder.attachInterface(null, "org.bifrost.probe");
            result = nativeJavaBinder(binder);
            if (result != 1 || transactions[0] != 2)
                throw new AssertionError("native Java Binder worker: " + result + ", " + transactions[0] + " transactions");
            System.out.println("ANDROID_NATIVE_JAVA_BINDER_OK");
        }
        private static void check(android.os.Handler handler, Runnable next) {
            long registration = arm();
            if (registration == 0) throw new AssertionError("native looper registration failed");
            handler.postDelayed(() -> {
                int result = finish(registration);
                if (result != 1) throw new AssertionError("Java/native looper callback: " + result);
                next.run();
            }, 1000);
        }
        public static void main(String[] args) {
            System.load("/data/local/tmp/libbifrost-activity.so");
            Looper.prepareMainLooper();
            android.os.Handler main = new android.os.Handler(Looper.getMainLooper());
            check(main, () -> {
                android.os.HandlerThread worker = new android.os.HandlerThread("NativeLooperOwner");
                worker.start();
                android.os.Handler owner = new android.os.Handler(worker.getLooper());
                owner.post(() -> check(owner, () -> {
                    worker.quitSafely();
                    main.post(() -> {
                        System.out.println("ANDROID_JAVA_NATIVE_LOOPER_OK");
                        System.out.println("FRAMEWORK_OK");
                        System.exit(0);
                    });
                }));
            });
            Looper.loop();
        }
    }

    // Uses the launcher's real Java display service with initially unattached
    // pthreads, as a native frame-pacing library does.
    public static final class NativeChoreographerProbe {
        public static void main(String[] args) {
            ManagedLauncher.probe(new String[] {"--native-choreographer"});
        }
    }

    public static final class EglProbe {
        private static native int check();
        private static native long prepare(android.view.Surface surface);
        private static native void release(long window);
        private static native boolean attached(long window);
        private static native int hwuiSurface(android.view.Surface surface);
        public static void main(String[] args) {
            System.load("/data/local/tmp/libbifrost-activity.so");
            int line = check();
            if (line != 0) throw new AssertionError("EGL contract failed at activity_window.c:" + line);
            System.out.println("ANDROID_EGL_CONTRACT_OK");
            // HWUI's setSurface takes its window through libandroid's
            // ANativeWindow_fromSurface and releases it through
            // libnativewindow. The host layer of a framework window must
            // still go once its preparation is released.
            android.media.ImageReader reader = android.media.ImageReader.newInstance(
                    64, 64, android.graphics.PixelFormat.RGBA_8888, 3);
            long window = prepare(reader.getSurface());
            if (window <= 0) throw new AssertionError("surface preparation: " + window);
            line = hwuiSurface(reader.getSurface());
            if (line != 0) throw new AssertionError("HWUI window pattern failed at activity_window.c:" + line);
            if (!attached(window)) throw new AssertionError("host layer released before its window");
            release(window);
            if (attached(window)) throw new AssertionError("host layer outlived its window");
            reader.close();
            System.out.println("ANDROID_SURFACE_RELEASE_OK");
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
        }
    }

    public static final class GrallocProbe {
        static native int check();
        // A Java Parcel client independently checks the frozen V2 shape.
        // Request packed 1x1 RGB888 pixels plus a 64-byte reserved region.
        private static int[] allocateReserved() throws Exception {
            IBinder allocator = (IBinder) Class.forName("android.os.ServiceManager")
                    .getMethod("checkService", String.class).invoke(null,
                            "android.hardware.graphics.allocator.IAllocator/default");
            android.os.Parcel data = android.os.Parcel.obtain(), reply = android.os.Parcel.obtain();
            try {
                data.writeInterfaceToken("android.hardware.graphics.allocator.IAllocator");
                data.writeInt(1);
                int start = data.dataPosition(); data.writeInt(0);
                data.writeByteArray(new byte[128]);
                data.writeInt(1); data.writeInt(1); data.writeInt(1); data.writeInt(3);
                data.writeLong(0x2433); data.writeLong(64); data.writeInt(0); // CPU plus libui's retained legacy hints
                int end = data.dataPosition(); data.setDataPosition(start);
                data.writeInt(end - start); data.setDataPosition(end); data.writeInt(1);
                if (!allocator.transact(2, data, reply, 0)) throw new AssertionError("allocate2 transaction");
                reply.readException();
                if (reply.readInt() != 1) throw new AssertionError("AllocationResult presence");
                reply.readInt();
                if (reply.readInt() != 1 || reply.readInt() != 1 || reply.readInt() != 1)
                    throw new AssertionError("AllocationResult stride/count/handle");
                reply.readInt();
                if (reply.readInt() != 1 || reply.readInt() != 1) throw new AssertionError("NativeHandle fds");
                try (android.os.ParcelFileDescriptor fd = android.os.ParcelFileDescriptor.CREATOR.createFromParcel(reply)) {
                    int[] info = reply.createIntArray();
                    if (info == null || info.length != 12) throw new AssertionError("NativeHandle ints");
                    int[] transport = new int[13];
                    System.arraycopy(info, 0, transport, 1, 12);
                    transport[0] = fd.detachFd();
                    return transport;
                }
            } finally { data.recycle(); reply.recycle(); }
        }
        static void checkDeclarations() throws Exception {
            Class<?> manager = Class.forName("android.os.ServiceManager");
            String iface = "android.hardware.graphics.allocator.IAllocator";
            if (!(Boolean) manager.getMethod("isDeclared", String.class).invoke(null, iface + "/default")
                    || (Boolean) manager.getMethod("isDeclared", String.class).invoke(null, iface + "/missing"))
                throw new AssertionError("HAL declaration filtering");
            String[] instances = (String[]) manager.getMethod("getDeclaredInstances", String.class).invoke(null, iface);
            String[] missing = (String[]) manager.getMethod("getDeclaredInstances", String.class).invoke(null, "bifrost.missing.IHal");
            if (!Arrays.equals(instances, new String[] {"default"}) || missing.length != 0)
                throw new AssertionError("HAL instance enumeration");
        }
        public static void main(String[] args) {
            ManagedLauncher.probe(args.length == 0 ? new String[] {"--gralloc"}
                    : new String[] {"--gralloc", args[0]});
        }
    }

    // Standalone real-ART contract probe; runs without starting an Activity.
    public static final class InputMethodProbe {
        static Object invoke(Object endpoint, String name, Object... args) throws Exception {
            Class<?> iface = endpoint.getClass().getInterfaces()[0];
            for (Method method : iface.getMethods()) if (method.getName().equals(name)) {
                try { return method.invoke(endpoint, args); }
                catch (InvocationTargetException error) {
                    if (error.getCause() instanceof Exception) throw (Exception) error.getCause();
                    throw error;
                }
            }
            throw new AssertionError(name);
        }
        static int result(Object value) throws Exception {
            return value.getClass().getField("result").getInt(value);
        }
        static void check(boolean value, String message) {
            if (!value) throw new AssertionError(message);
        }
        public static void main(String[] args) throws Exception {
            Looper.prepareMainLooper();
            FrameworkServices services = new FrameworkServices();
            FrameworkInputMethod input = new FrameworkInputMethod((name, uid) ->
                "org.asgard.ime".equals(name) && uid == android.os.Process.myUid());
            input.install(services);
            IBinder binder = (IBinder) Class.forName("android.os.ServiceManager")
                    .getMethod("getService", String.class).invoke(null, "input_method");
            Object manager = binder.queryLocalInterface("com.android.internal.view.IInputMethodManager");
            check(manager != null, "service publication");
            CountDownLatch callback = new CountDownLatch(1);
            AtomicInteger asyncResult = new AtomicInteger(-1), asyncSequence = new AtomicInteger(-1);
            Object client = services.local("ime-probe",
                    "com.android.internal.inputmethod.IInputMethodClient", (method, a) -> {
                if (!method.equals("onStartInputResult")) throw new AssertionError(method);
                asyncResult.set(result(a[0]));
                asyncSequence.set((Integer) a[1]);
                callback.countDown();
                return null;
            });
            invoke(manager, "addClient", client, null, 0);
            try { invoke(manager, "addClient", client, null, 0); throw new AssertionError("duplicate client accepted"); }
            catch (SecurityException expected) {}
            Object badClient = services.local("ime-bad-client",
                    "com.android.internal.inputmethod.IInputMethodClient", (m, a) -> null);
            try { invoke(manager, "addClient", badClient, null, 0); throw new AssertionError("duplicate process/display accepted"); }
            catch (SecurityException expected) {}
            invoke(manager, "addClient", badClient, null, 1);
            try { invoke(manager, "getEnabledInputMethodList", 1); throw new AssertionError("cross-user query accepted"); }
            catch (SecurityException expected) {}
            List<?> list = (List<?>) invoke(manager, "getInputMethodListLegacy", 0, 0);
            check(list.isEmpty(), "IME inventory");
            list.add(null);
            check(((List<?>)invoke(manager, "getInputMethodListLegacy", 0, 0)).isEmpty(), "copy isolation");
            Object safeList = invoke(manager, "getEnabledInputMethodList", 0);
            check(((List<?>) safeList.getClass().getMethod("extractFrom", safeList.getClass())
                    .invoke(null, safeList)).isEmpty(), "safe-list inventory");
            check(invoke(manager, "getCurrentInputMethodInfoAsUser", 0) == null, "selected IME");
            EditorInfo editor = new EditorInfo(); editor.packageName = "org.asgard.ime"; editor.inputType = 1;
            Object[] start = {1, client, new Binder(), 0, 0, 0, editor, null, null, 35, 0, null};
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 6, "NO_IME result");
            editor.packageName = "spoofed.package";
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 7, "invalid package result");
            editor.packageName = "org.asgard.ime";
            start[6] = null;
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 11, "null editor result");
            start[6] = editor; start[2] = null;
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 5, "null window result");
            start[2] = new Binder();
            start[1] = badClient;
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 15,
                    "invalid display result");
            start[1] = client;
            Object[] async = Arrays.copyOf(start, 14); async[12] = 73; async[13] = false;
            invoke(manager, "startInputOrWindowGainedFocusAsync", async);
            check(callback.await(2, TimeUnit.SECONDS) && asyncResult.get() == 6
                    && asyncSequence.get() == 73, "async result/sequence");
            start[1] = services.local("ime-unknown-client",
                    "com.android.internal.inputmethod.IInputMethodClient", (m, a) -> null);
            try { invoke(manager, "startInputOrWindowGainedFocus", start); throw new AssertionError("unknown client accepted"); }
            catch (IllegalArgumentException expected) {}
            AtomicInteger visibility = new AtomicInteger(-1);
            ResultReceiver receiver = new ResultReceiver(null) {
                protected void onReceiveResult(int code, Bundle data) { visibility.set(code); }
            };
            Object tracker = invoke(manager, "getImeTrackerService");
            Object token = invoke(tracker, "onStart", "ime-probe", android.os.Process.myUid(), 1, 1, 1, false);
            check(!(Boolean)invoke(manager, "showSoftInput", client, start[2], token, 0, 0, receiver, 0, false), "show fabricated keyboard");
            check(visibility.get() == InputMethodManager.RESULT_UNCHANGED_HIDDEN, "show visibility result");
            visibility.set(-1);
            check(!(Boolean)invoke(manager, "hideSoftInput", client, start[2], null, 0, receiver, 0, false), "hide return");
            check(visibility.get() == InputMethodManager.RESULT_UNCHANGED_HIDDEN, "hide visibility result");
            check((Integer)invoke(manager, "getInputMethodWindowVisibleHeight", client) == 0, "IME inset height");
            try { invoke(manager, "removeImeSurface", 0); throw new AssertionError("privileged method accepted"); }
            catch (SecurityException expected) {}
            System.out.println("INPUT_METHOD_PROTOCOL_OK");
            // Host text input: an editor with a live InputConnection is bound to a host
            // session, and committed text and composition reach it under its session id.
            List<String> delivered = new ArrayList<>();
            Object connection = services.local("ime-probe-connection",
                    "com.android.internal.inputmethod.IRemoteInputConnection", (method, a) -> {
                int id = a[0].getClass().getField("mSessionId").getInt(a[0]);
                delivered.add(method + ":" + id + ":" + a[1] + (a.length > 2 ? ":" + a[2] : ""));
                return null;
            });
            check(!input.textActive(), "text input starts inactive");
            start[1] = client; start[2] = new Binder(); start[6] = editor; start[7] = connection;
            Object bound = invoke(manager, "startInputOrWindowGainedFocus", start);
            Object session = bound.getClass().getField("method").get(bound);
            check(result(bound) == 0 && session != null && bound.getClass().getField("id").get(bound) != null
                    && bound.getClass().getField("channel").get(bound) == null, "host session bind");
            check(input.textActive(), "text input active");
            check(input.compose("ni") && input.commit("é"), "text delivery");
            check(delivered.equals(Arrays.asList("setComposingText:0:ni:1", "commitText:0:é:1")),
                    "delivered " + delivered);
            invoke(session, "invalidateInput", editor, connection, 5);
            check(input.commit("x") && delivered.get(2).equals("commitText:5:x:1"),
                    "session id follows invalidateInput");
            editor.inputType = 0;  // TYPE_NULL: a non-editor has no text input
            check(result(invoke(manager, "startInputOrWindowGainedFocus", start)) == 6
                    && !input.textActive() && !input.commit("y"), "non-editor start ends text input");
            editor.inputType = 1;
            invoke(manager, "startInputOrWindowGainedFocus", start);
            check(input.textActive(), "text input restarts");
            invoke(session, "finishInput");
            check(!input.textActive() && !input.commit("z") && delivered.size() == 3,
                    "finishInput ends text input");
            // Enter: an editor with an action performs it once; otherwise Enter stays a key.
            KeyEvent down = new KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_ENTER);
            KeyEvent up = new KeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_ENTER);
            check(!input.enterAsAction(down) && !input.enterAsAction(up), "Enter without an editor is a key");
            delivered.clear();
            editor.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_ACTION_DONE;
            invoke(manager, "startInputOrWindowGainedFocus", start);
            check(input.enterAsAction(down) && input.enterAsAction(KeyEvent.changeTimeRepeat(down, 0, 1))
                    && input.enterAsAction(up) && delivered.equals(Arrays.asList("performEditorAction:0:6")),
                    "Done editor " + delivered);
            check(!input.enterAsAction(new KeyEvent(0, 0, KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_ENTER, 0,
                    KeyEvent.META_SHIFT_ON)), "Shift+Enter is a key");
            for (int options : new int[] {EditorInfo.IME_FLAG_NO_ENTER_ACTION | EditorInfo.IME_ACTION_DONE,
                    EditorInfo.IME_ACTION_NONE, EditorInfo.IME_ACTION_UNSPECIFIED}) {
                editor.imeOptions = options;
                invoke(manager, "startInputOrWindowGainedFocus", start);
                check(!input.enterAsAction(down) && !input.enterAsAction(up), "Enter is a key for options " + options);
            }
            editor.imeOptions = 0;
            editor.actionLabel = "Join"; editor.actionId = 1234;
            invoke(session, "invalidateInput", editor, connection, 7);  // the editor and session id both move on
            check(input.enterAsAction(down) && input.enterAsAction(up)
                    && delivered.equals(Arrays.asList("performEditorAction:0:6", "performEditorAction:7:1234")),
                    "labelled action " + delivered);
            System.out.println("INPUT_METHOD_HOST_TEXT_OK");
            System.out.println("FRAMEWORK_OK");
            System.exit(0);
        }
    }
}

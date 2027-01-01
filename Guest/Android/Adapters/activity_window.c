#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <android/looper.h>
#include <android/choreographer.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    // The managed adapter can call in-process Java services from native
    // workers. The standalone NativeActivity adapter has no such boundary.
    void (*set_vm)(JavaVM *) = dlsym(RTLD_DEFAULT, "bifrost_managed_set_java_vm");
    if (set_vm) set_vm(vm);
    return JNI_VERSION_1_6;
}

struct native_frame_probe {
    JavaVM *vm;
    pthread_t owner;
    AChoreographer *choreographer;
    int result, frames;
    int64_t previous;
};
static void native_frame_ready(int64_t time, void *data) {
    struct native_frame_probe *probe = data;
    if (!pthread_equal(pthread_self(), probe->owner) || time <= probe->previous) {
        probe->result = -4;
        return;
    }
    probe->previous = time;
    if (++probe->frames < 3)
        AChoreographer_postFrameCallback64(probe->choreographer, native_frame_ready, probe);
}
static void *native_frame_worker(void *data) {
    struct native_frame_probe *probe = data;
    JNIEnv *env;
    probe->owner = pthread_self();
    if ((*probe->vm)->GetEnv(probe->vm, (void **)&env, JNI_VERSION_1_6) != JNI_EDETACHED) {
        probe->result = -1;
        return NULL;
    }
    if (!ALooper_prepare(0) || !(probe->choreographer = AChoreographer_getInstance())) {
        probe->result = -2;
        return NULL;
    }
    if ((*probe->vm)->GetEnv(probe->vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        probe->result = -3;
        return NULL;
    }
    AChoreographer_postFrameCallback64(probe->choreographer, native_frame_ready, probe);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        ALooper_pollOnce(100, NULL, NULL, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (!probe->result && probe->frames < 3 && now.tv_sec - start.tv_sec < 10);
    if (!probe->result) probe->result = probe->frames == 3 ? 1 : -5;
    return NULL;
}
JNIEXPORT jint JNICALL Java_ActivityProbe_00024NativeLooperProbe_nativeFrames(JNIEnv *env,
        jclass type) {
    (void)type;
    // Exercise thread exit and a second independent native owner as well as
    // the service call. ART aborts on exit if an attached pthread is not detached.
    for (int i = 0; i < 2; ++i) {
        struct native_frame_probe probe = {0};
        if ((*env)->GetJavaVM(env, &probe.vm) != JNI_OK) return -6;
        pthread_t worker;
        if (pthread_create(&worker, NULL, native_frame_worker, &probe)) return -7;
        if (pthread_join(worker, NULL)) return -8;
        if (probe.result != 1) return probe.result;
    }
    return 1;
}

// An unattached pthread transacting on a Java Binder in this process, as native code reaches the launcher's Java-hosted
// services (the NDK's AIBinder ends in the same JavaBBinder::onTransact). libbifrost-binder-attach.so must attach it, or
// that aborts the process.
struct native_java_binder_probe {
    JavaVM *vm;
    void *binder;
    int result;
    int32_t (*prepare)(void *, void **);
    int32_t (*transact)(void *, uint32_t, void **, void **, uint32_t);
    void (*delete_parcel)(void *);
};
static void *native_java_binder_worker(void *data) {
    struct native_java_binder_probe *probe = data;
    JNIEnv *env;
    if ((*probe->vm)->GetEnv(probe->vm, (void **)&env, JNI_VERSION_1_6) != JNI_EDETACHED) { probe->result = -1; return NULL; }
    void *request = NULL, *reply = NULL;
    if (probe->prepare(probe->binder, &request)) { probe->result = -2; return NULL; }
    const int32_t status = probe->transact(probe->binder, 1, &request, &reply, 0);  // FIRST_CALL_TRANSACTION
    if (reply) probe->delete_parcel(reply);
    if (status) { probe->result = -3; return NULL; }
    probe->result = (*probe->vm)->GetEnv(probe->vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK ? 1 : -4;
    return NULL;
}
static void *native_java_binder_create(void *arguments) { return arguments; }
static void native_java_binder_destroy(void *data) { (void)data; }
static int32_t native_java_binder_transact(void *binder, uint32_t code, const void *in, void *out) {
    (void)binder; (void)code; (void)in; (void)out;
    return 0;
}
JNIEXPORT jint JNICALL Java_ActivityProbe_00024NativeLooperProbe_nativeJavaBinder(JNIEnv *env, jclass type, jobject binder) {
    (void)type;
    struct native_java_binder_probe probe = {0};
    if ((*env)->GetJavaVM(env, &probe.vm) != JNI_OK) return -6;
    void *ndk = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!ndk) return -7;
    void *(*from_java)(JNIEnv *, jobject) = dlsym(ndk, "AIBinder_fromJavaBinder");
    void *(*define)(const char *, void *(*)(void *), void (*)(void *),
                    int32_t (*)(void *, uint32_t, const void *, void *)) = dlsym(ndk, "AIBinder_Class_define");
    bool (*associate)(void *, const void *) = dlsym(ndk, "AIBinder_associateClass");
    probe.prepare = dlsym(ndk, "AIBinder_prepareTransaction");
    probe.transact = dlsym(ndk, "AIBinder_transact");
    probe.delete_parcel = dlsym(ndk, "AParcel_delete");
    if (!from_java || !define || !associate || !probe.prepare || !probe.transact || !probe.delete_parcel) return -8;
    // This thread is attached: associating a class asks the Java object for its descriptor.
    probe.binder = from_java(env, binder);
    const void *binder_class = define("org.bifrost.probe", native_java_binder_create, native_java_binder_destroy,
                                      native_java_binder_transact);
    if (!probe.binder || !binder_class || !associate(probe.binder, binder_class)) return -9;
    // Two threads: ART aborts at thread exit if the first was left attached.
    for (int i = 0; i < 2; ++i) {
        pthread_t worker;
        probe.result = 0;
        if (pthread_create(&worker, NULL, native_java_binder_worker, &probe) || pthread_join(worker, NULL)) return -10;
        if (probe.result != 1) return probe.result;
    }
    return 1;
}

struct native_looper_registration { ALooper *looper; int fd, result; };
static int native_looper_ready(int fd, int events, void *data) {
    struct native_looper_registration *registration = data;
    uint64_t value;
    registration->result = ALooper_forThread() == registration->looper
            && (events & ALOOPER_EVENT_INPUT) && read(fd, &value, sizeof(value)) == sizeof(value)
            && value == 1 ? 1 : -1;
    return 0; // one-shot registration
}
JNIEXPORT jlong JNICALL Java_ActivityProbe_00024NativeLooperProbe_arm(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    struct native_looper_registration *registration = calloc(1, sizeof(*registration));
    if (!registration) return 0;
    registration->looper = ALooper_prepare(0);
    registration->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (!registration->looper || registration->fd < 0) goto failed;
    if (ALooper_addFd(registration->looper, registration->fd, 0, ALOOPER_EVENT_INPUT,
            native_looper_ready, registration) != 1) goto failed;
    uint64_t value = 1;
    if (write(registration->fd, &value, sizeof(value)) != sizeof(value)) {
        ALooper_removeFd(registration->looper, registration->fd);
        goto failed;
    }
    ALooper_acquire(registration->looper);
    return (jlong)(uintptr_t)registration;
failed:
    if (registration->fd >= 0) close(registration->fd);
    free(registration);
    return 0;
}
JNIEXPORT jint JNICALL Java_ActivityProbe_00024NativeLooperProbe_finish(JNIEnv *env, jclass type,
        jlong handle) {
    (void)env; (void)type;
    struct native_looper_registration *registration = (void *)(uintptr_t)handle;
    int result = ALooper_forThread() == registration->looper ? registration->result : -2;
    ALooper_removeFd(registration->looper, registration->fd);
    ALooper_release(registration->looper);
    close(registration->fd);
    free(registration);
    return result;
}

void *ANativeWindow_fromSurface(JNIEnv *, jobject);
void *bifrost_surface_prepare(JNIEnv *, jobject) __attribute__((weak));
void bifrost_surface_release(void *) __attribute__((weak));
void ANativeWindow_release(void *);

static void release_surface(void *window) {
    if (bifrost_surface_release) bifrost_surface_release(window);
    else ANativeWindow_release(window);
}

// ActivityProbe's JNI bridge to the managed-window ops of Bifrost's private
// Android syscall 0x100E. Op 2 opens the host window and prepares this
// thread's adapter looper; op 3 pumps host events and returns 55 words (up to
// eight touch pointers, a joystick's axes in words 20..27, a mouse wheel's step in 28 and 29, or a text or gamepad
// device payload: kind or action in word 4, UTF-8 length in word 13, bytes from
// word 14).

static long bifrost_window(long op, long a, long b) {
    register long x0 __asm__("x0") = op;
    register long x1 __asm__("x1") = a;
    register long x2 __asm__("x2") = b;
    register long x8 __asm__("x8") = 0x100E;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}
JNIEXPORT jint JNICALL Java_ManagedLauncher_processState(JNIEnv *env, jclass type, jint state) {
    (void)env; (void)type;
    return (jint)bifrost_window(14, state, 0);
}

// Starts or stops the host's text input (op 20); `x`, `y`, `width`, `height` anchor
// its composition in window pixels. Text then arrives as op 3 events.
JNIEXPORT jint JNICALL Java_ManagedLauncher_setTextInput(JNIEnv *env, jclass type, jboolean active,
                                                         jint x, jint y, jint width, jint height) {
    (void)env; (void)type;
    int64_t record[5] = {active ? 1 : 0, x, y, width, height};
    return (jint)bifrost_window(20, (long)record, 0);
}

JNIEXPORT jint JNICALL Java_ActivityProbe_openWindow(JNIEnv *env, jclass type, jint width,
                                                     jint height) {
    (void)env;
    (void)type;
    return (jint)bifrost_window(2, width, height);
}

// `activation`, or null: the desktop's token that lets the window come to the front.
JNIEXPORT jint JNICALL Java_ManagedLauncher_setTaskVisible(JNIEnv *env, jclass type, jboolean visible, jstring activation) {
    (void)type;
    const char *token = activation ? (*env)->GetStringUTFChars(env, activation, NULL) : NULL;
    long result = bifrost_window(22, visible != JNI_FALSE, (long)token);
    if (token) (*env)->ReleaseStringUTFChars(env, activation, token);
    return (jint)result;
}

// The pointer shape over the window (op 24): a BIFROST_WINDOW_CURSOR_* value.
JNIEXPORT jint JNICALL Java_ManagedLauncher_setCursor(JNIEnv *env, jclass type, jint cursor) {
    (void)env; (void)type;
    return (jint)bifrost_window(24, cursor, 0);
}

JNIEXPORT jint JNICALL Java_ActivityProbe_pollWindow(JNIEnv *env, jclass type, jlongArray out) {
    (void)type;
    uint64_t data[55];
    if ((*env)->GetArrayLength(env, out) != 55)
        return -22; // EINVAL
    long result = bifrost_window(3, (long)data, 0);
    if (result == 0)
        (*env)->SetLongArrayRegion(env, out, 0, 55, (const jlong *)data);
    return (jint)result;
}

JNIEXPORT jint JNICALL Java_ActivityProbe_audioConfig(JNIEnv *env, jclass type, jlongArray out) {
    (void)type;
    uint64_t data[3];
    if ((*env)->GetArrayLength(env, out) != 3) return -22;
    long result = bifrost_window(4, (long)data, 0);
    if (result == 0)
        (*env)->SetLongArrayRegion(env, out, 0, 3, (const jlong *)data);
    return (jint)result;
}

JNIEXPORT jlong JNICALL Java_ActivityProbe_prepareSurface(JNIEnv *env, jclass type,
                                                         jobject surface, jboolean opaque) {
    (void)type;
    void *window = bifrost_surface_prepare ? bifrost_surface_prepare(env, surface) : ANativeWindow_fromSurface(env, surface);
    if (!window) return -19; // ENODEV
    long result = bifrost_window(5, (long)window, opaque != JNI_FALSE);
    if (result) { release_surface(window); return result; }
    // The Activity owns this reference until its window closes. EGL surfaces
    // take their own host references to the same JNI Surface identity.
    return (jlong)(uintptr_t)window;
}

JNIEXPORT void JNICALL Java_ActivityProbe_releaseSurface(JNIEnv *env, jclass type, jlong window) {
    (void)env;
    (void)type;
    release_surface((void *)(uintptr_t)window);
}

// The Image owns the direct RGBA plane for the duration of this synchronous call.
// Return a negative errno or the visible pixel hint and optional count (op 34).
JNIEXPORT jlong JNICALL Java_FrameworkWindows_showImage(JNIEnv *env, jclass type, jint id, jint x, jint y,
        jint width, jint height, jobject plane, jint row_bytes, jint left, jint top, jint w, jint h,
        jint previous, jboolean count) {
    (void)type;
    if (!plane || width <= 0 || height <= 0 || row_bytes < 4LL * width || row_bytes % 4) return -22;
    void *pixels = (*env)->GetDirectBufferAddress(env, plane);
    if (!pixels || (*env)->GetDirectBufferCapacity(env, plane) < (height - 1LL) * row_bytes + 4LL * width)
        return -22;
    int64_t record[7] = {id, x, y, width, height, (int64_t)(uintptr_t)pixels, row_bytes / 4};
    int64_t changed[6] = {left, top, w, h, previous, count};
    return bifrost_window(34, (long)record, (long)changed);
}

// Solid dim layers still use straight-alpha ARGB rows (op 9).
JNIEXPORT jint JNICALL Java_FrameworkWindows_showPopup(JNIEnv *env, jclass type, jint id, jint x,
        jint y, jint width, jint height, jintArray pixels, jint changed_x, jint changed_y,
        jint changed_width, jint changed_height) {
    (void)type;
    if (width <= 0 || height <= 0 ||
        (*env)->GetArrayLength(env, pixels) < (jsize)((int64_t)width * height))
        return -22; // EINVAL
    jint *argb = (*env)->GetPrimitiveArrayCritical(env, pixels, NULL);
    if (!argb) return -12; // ENOMEM
    int64_t record[6] = {id, x, y, width, height, (int64_t)(uintptr_t)argb};
    int64_t changed[4] = {changed_x, changed_y, changed_width, changed_height};
    long result = bifrost_window(9, (long)record, (long)changed);
    (*env)->ReleasePrimitiveArrayCritical(env, pixels, argb, JNI_ABORT);
    return (jint)result;
}

JNIEXPORT jint JNICALL Java_FrameworkWindows_removePopup(JNIEnv *env, jclass type, jint id) {
    (void)env;
    (void)type;
    return (jint)bifrost_window(10, id, 0);
}

// The diagnostic entry point and the managed launcher share the bridge.
JNIEXPORT jint JNICALL Java_ManagedLauncher_openWindow(JNIEnv *e, jclass c, jint w, jint h) {
    return Java_ActivityProbe_openWindow(e, c, w, h);
}
JNIEXPORT jint JNICALL Java_ManagedLauncher_pollWindow(JNIEnv *e, jclass c, jlongArray a) {
    return Java_ActivityProbe_pollWindow(e, c, a);
}
// One gamepad already connected as an op-3 device record, or a record whose first word is 0.
JNIEXPORT jint JNICALL Java_ManagedLauncher_connectedGamepad(JNIEnv *env, jclass type, jlongArray out) {
    (void)type;
    uint64_t data[55];
    if ((*env)->GetArrayLength(env, out) != 55) return -22; // EINVAL
    long result = bifrost_window(33, (long)data, 0);
    if (result == 0) (*env)->SetLongArrayRegion(env, out, 0, 55, (const jlong *)data);
    return (jint)result;
}
// Runs a gamepad's strong and weak motor (0..255 each) for some milliseconds, or stops them (op 42).
JNIEXPORT jint JNICALL Java_FrameworkGamepadVibrators_rumble(JNIEnv *env, jclass type, jint device, jint strong, jint weak,
                                                             jint milliseconds) {
    (void)env; (void)type;
    return (jint)bifrost_window(42, device, (long)(uint32_t)milliseconds << 16 | (strong & 255) << 8 | (weak & 255));
}
// The open window's display: pixel width, pixel height and density dpi.
JNIEXPORT jint JNICALL Java_ManagedLauncher_windowMetrics(JNIEnv *env, jclass type, jlongArray out) {
    (void)type;
    uint64_t data[3];
    if ((*env)->GetArrayLength(env, out) != 3) return -22; // EINVAL
    long result = bifrost_window(11, (long)data, 0);
    if (result == 0)
        (*env)->SetLongArrayRegion(env, out, 0, 3, (const jlong *)data);
    return (jint)result;
}
// The display holding the open window: pixel width and height (max bounds).
JNIEXPORT jint JNICALL Java_ManagedLauncher_displaySize(JNIEnv *env, jclass type, jlongArray out) {
    (void)type;
    uint64_t data[2];
    if ((*env)->GetArrayLength(env, out) != 2) return -22; // EINVAL
    long result = bifrost_window(12, (long)data, 0);
    if (result == 0)
        (*env)->SetLongArrayRegion(env, out, 0, 2, (const jlong *)data);
    return (jint)result;
}
// The display clock's period in nanoseconds: the refresh of the display holding the open window, up to 240 Hz, or the
// Frame rate setting (op 30). A negative errno without a window.
JNIEXPORT jlong JNICALL Java_ManagedLauncher_displayPeriod(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    return (jlong)bifrost_window(30, 0, 0);
}
// New desktop clipboard text into `out`, which holds BIFROST_WINDOW_CLIPBOARD_MAX bytes (op 31): its length, 0 for
// none, or a negative errno.
JNIEXPORT jint JNICALL Java_ManagedLauncher_takeClipboard(JNIEnv *env, jclass type, jbyteArray out) {
    (void)type;
    const jsize capacity = (*env)->GetArrayLength(env, out);
    jbyte *bytes = (*env)->GetByteArrayElements(env, out, 0);
    if (!bytes) return -12; // ENOMEM
    long result = bifrost_window(31, (long)bytes, capacity);
    (*env)->ReleaseByteArrayElements(env, out, bytes, result > 0 ? 0 : JNI_ABORT);
    return (jint)result;
}
// The app's copy for the desktop clipboard, UTF-8 (op 32); empty takes back what the app put there.
JNIEXPORT jint JNICALL Java_ManagedLauncher_shareClipboard(JNIEnv *env, jclass type, jbyteArray utf8) {
    (void)type;
    const jsize length = (*env)->GetArrayLength(env, utf8);
    jbyte *bytes = (*env)->GetByteArrayElements(env, utf8, 0);
    if (!bytes) return -12; // ENOMEM
    long result = bifrost_window(32, (long)bytes, length);
    (*env)->ReleaseByteArrayElements(env, utf8, bytes, JNI_ABORT);
    return (jint)result;
}
// The desktop clipboard's picture, a PNG, into the file `fd` (op 37): its size, or a negative errno. Waits for the window
// thread unless this is it.
JNIEXPORT jint JNICALL Java_ManagedLauncher_readClipboardImage(JNIEnv *env, jclass type, jint fd) {
    (void)env; (void)type;
    return (jint)bifrost_window(37, fd, 0);
}
// The app's copied picture, the PNG in the file `fd`, for the desktop clipboard (op 38).
JNIEXPORT jint JNICALL Java_ManagedLauncher_shareClipboardImage(JNIEnv *env, jclass type, jint fd) {
    (void)env; (void)type;
    return (jint)bifrost_window(38, fd, 0);
}
// Whether the desktop's screen must stay on (op 43): a BIFROST_WINDOW_AWAKE_* value.
JNIEXPORT jint JNICALL Java_ManagedLauncher_setAwake(JNIEnv *env, jclass type, jint reason) {
    (void)env; (void)type;
    return (jint)bifrost_window(43, reason, 0);
}
// Whether the mouse wheel scrolls in this app rather than zooms (op 44).
JNIEXPORT void JNICALL Java_ManagedLauncher_setWheelScrolls(JNIEnv *env, jclass type, jboolean scrolls) {
    (void)env; (void)type;
    bifrost_window(44, scrolls != JNI_FALSE, 0);
}
// The desktop's colour scheme: 2 dark, 1 light, 0 when the host cannot tell (op 27).
JNIEXPORT jint JNICALL Java_ManagedLauncher_systemTheme(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    return (jint)bifrost_window(27, 0, 0);
}
// A non-resizable app keeps this pixel size; the host window is scaled to fit (op 21).
JNIEXPORT jint JNICALL Java_ManagedLauncher_fixWindow(JNIEnv *env, jclass type, jint width, jint height) {
    (void)env; (void)type;
    return (jint)bifrost_window(21, width, height);
}
JNIEXPORT jint JNICALL Java_ManagedLauncher_orientWindow(JNIEnv *env, jclass type, jint axis) {
    (void)env; (void)type;
    return (jint)bifrost_window(23, axis, 0);
}
JNIEXPORT jint JNICALL Java_ManagedLauncher_audioConfig(JNIEnv *e, jclass c, jlongArray a) {
    return Java_ActivityProbe_audioConfig(e, c, a);
}
// Started (unpaused) host output streams; AAudio starts/stops map onto these.
JNIEXPORT jint JNICALL Java_ManagedLauncher_activeAudioOutputs(JNIEnv *e, jclass c) {
    (void)e;
    (void)c;
    return (jint)bifrost_window(8, 0, 0);
}
JNIEXPORT jlong JNICALL Java_ManagedLauncher_prepareSurface(JNIEnv *e, jclass c, jobject s, jboolean o) {
    return Java_ActivityProbe_prepareSurface(e, c, s, o);
}
JNIEXPORT void JNICALL Java_ManagedLauncher_releaseSurface(JNIEnv *e, jclass c, jlong w) {
    Java_ActivityProbe_releaseSurface(e, c, w);
}

JNIEXPORT jint JNICALL Java_FrameworkSurfaces_present(JNIEnv *env, jclass type, jlong window,
        jint x, jint y, jint width, jint height, jintArray pixels) {
    (void)type;
    if (!pixels || width <= 0 || height <= 0 || width > 4096 || height > 4096 ||
            (*env)->GetArrayLength(env, pixels) != (int64_t)width * height) return -22;
    jint *argb = (*env)->GetPrimitiveArrayCritical(env, pixels, NULL);
    if (!argb) return -12;
    int64_t record[] = {window, x, y, width, height, (intptr_t)argb};
    long result = bifrost_window(16, (long)record, 0);
    (*env)->ReleasePrimitiveArrayCritical(env, pixels, argb, JNI_ABORT);
    return result;
}
// A frame's locked planes (FrameworkSurfaces.lockBuffer's result array: format, width, height, plane count, then per plane
// the address, row stride, pixel stride and readable bytes) go to the host, which converts or swizzles the visible region of
// the layer and presents it. One RGBA plane is op 26; three YUV 4:2:0 planes (Y, U, V) are op 25, with the matrix and range
// from the image's dataspace, and both with the buffer's transform (a video that is stored turned). One call per frame: no pixel array crosses the guest.
JNIEXPORT jint JNICALL Java_FrameworkSurfaces_presentPlanes(JNIEnv *env, jclass type, jlong window, jint x, jint y,
        jint width, jint height, jint layerWidth, jint layerHeight, jint left, jint top,
        jint cropLeft, jint cropTop, jint cropWidth, jint cropHeight, jlongArray planes, jint matrix, jint fullRange,
        jint transform) {
    (void)type;
    jlong v[16];
    if (!planes || (*env)->GetArrayLength(env, planes) != 16) return -22;
    (*env)->GetLongArrayRegion(env, planes, 0, 16, v);
    for (int i = 0, count = (int)v[3]; i < count && i < 3; ++i)
        if (!v[4 + i * 4] || v[7 + i * 4] <= 0) return -22;
    if (v[3] == 1) {
        int64_t record[18] = {window, x, y, width, height, layerWidth, layerHeight, left, top,
                cropLeft, cropTop, cropWidth, cropHeight, v[4], v[7], v[5], v[6], transform};
        return (jint)bifrost_window(26, (long)record, 0);
    }
    if (v[3] == 3) {
        int64_t record[28] = {window, x, y, width, height, layerWidth, layerHeight, left, top,
                cropLeft, cropTop, cropWidth, cropHeight, v[4], v[8], v[12], v[7], v[11], v[15],
                v[5], v[9], v[13], v[6], v[10], v[14], matrix, fullRange, transform};
        return (jint)bifrost_window(25, (long)record, 0);
    }
    return -22;
}
JNIEXPORT jint JNICALL Java_FrameworkSurfaces_geometry(JNIEnv *env, jclass type, jlong window,
        jint x, jint y, jint width, jint height) {
    (void)env; (void)type;
    int64_t record[] = {window, x, y, width, height};
    return bifrost_window(18, (long)record, 0);
}
// SurfaceHolder.setFixedSize: a bufferWidth x bufferHeight buffer scaled to the frame (op 28). Op 18 stays for a buffer
// of the frame's size, so a host without op 28 only misses the scaling.
JNIEXPORT jint JNICALL Java_FrameworkSurfaces_scaledGeometry(JNIEnv *env, jclass type, jlong window,
        jint x, jint y, jint width, jint height, jint bufferWidth, jint bufferHeight) {
    (void)env; (void)type;
    int64_t record[] = {window, x, y, width, height, bufferWidth, bufferHeight};
    return bifrost_window(28, (long)record, 0);
}

// Window order: host surface `window` directly below `sibling` (op 19).
JNIEXPORT jint JNICALL Java_FrameworkSurfaces_placeBelow(JNIEnv *env, jclass type, jlong window, jlong sibling) {
    (void)env; (void)type;
    return bifrost_window(19, (long)window, (long)sibling);
}

JNIEXPORT jint JNICALL Java_ManagedLauncher_setWindowIdentity(JNIEnv *env, jclass type,
        jbyteArray title, jintArray argb, jint width, jint height) {
    (void)type;
    if (!title || width < 0 || height < 0 || width > 256 || height > 256 ||
            (argb && (!width || !height || (*env)->GetArrayLength(env, argb) != width * height)))
        return -22;
    jsize length = (*env)->GetArrayLength(env, title);
    if (length >= 1024) return -22;
    char *text = calloc((size_t)length + 1, 1);
    if (!text) return -12;
    (*env)->GetByteArrayRegion(env, title, 0, length, (jbyte *)text);
    if ((*env)->ExceptionCheck(env)) { free(text); return -12; }
    uint8_t *rgba = NULL;
    if (argb) {
        rgba = malloc((size_t)width * height * 4);
        if (!rgba) { free(text); return -12; }
        jint *pixels = (*env)->GetIntArrayElements(env, argb, NULL);
        if (!pixels) { free(rgba); free(text); return -12; }
        for (int i = 0; i < width * height; ++i) {
            uint32_t p = (uint32_t)pixels[i];
            rgba[i * 4] = p >> 16; rgba[i * 4 + 1] = p >> 8;
            rgba[i * 4 + 2] = p; rgba[i * 4 + 3] = p >> 24;
        }
        (*env)->ReleaseIntArrayElements(env, argb, pixels, JNI_ABORT);
    }
    uint64_t record[] = {(uintptr_t)text, (uintptr_t)rgba, width, height};
    long result = bifrost_window(6, (long)record, 0);
    free(rgba);
    free(text);
    return result;
}

static void cache_set(const void *key, intptr_t key_size, const void *value, intptr_t value_size) {
    (void)key; (void)key_size; (void)value; (void)value_size;
}
static intptr_t cache_get(const void *key, intptr_t key_size, void *value, intptr_t value_size) {
    (void)key; (void)key_size; (void)value; (void)value_size; return 0;
}
JNIEXPORT jint JNICALL Java_ActivityProbe_00024EglProbe_check(JNIEnv *env, jclass type) {
    (void)env; (void)type;
    if (bifrost_window(2, 320, 240)) return __LINE__;
    void *lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return __LINE__;
#define FN(result, name, args) result (*name) args = (result (*) args)dlsym(lib, #name); if (!name) return __LINE__
#define CHECK(test) if (!(test)) return __LINE__
    FN(void *, eglGetDisplay, (void *));
    FN(unsigned, eglInitialize, (void *, int *, int *));
    FN(unsigned, eglTerminate, (void *));
    FN(int, eglGetError, (void));
    FN(const char *, eglQueryString, (void *, int));
    FN(void *, eglGetProcAddress, (const char *));
    FN(void, eglSetBlobCacheFuncsANDROID, (void *, void *, void *));
    FN(void *, eglGetPlatformDisplay, (unsigned, void *, const intptr_t *));
    FN(uint64_t, eglGetSystemTimeNV, (void));
    FN(uint64_t, eglGetSystemTimeFrequencyNV, (void));
    void *display = eglGetDisplay(NULL);
    CHECK(display && eglInitialize(display, NULL, NULL));
    (void)eglGetError();
    const char *extensions = eglQueryString(display, 0x3055);
    CHECK(extensions && strstr(extensions, "EGL_ANDROID_blob_cache"));
    CHECK(!strstr(extensions, "EGL_ANDROID_native_fence_sync") && !strstr(extensions, "EGL_KHR_stream"));
    CHECK(eglGetProcAddress("eglSetBlobCacheFuncsANDROID") == (void *)eglSetBlobCacheFuncsANDROID);
    eglSetBlobCacheFuncsANDROID(display, NULL, (void *)cache_get);
    CHECK(eglGetError() == 0x300C && eglGetError() == 0x3000);
    eglSetBlobCacheFuncsANDROID(display, (void *)cache_set, (void *)cache_get);
    CHECK(eglGetError() == 0x3000);
    eglSetBlobCacheFuncsANDROID(display, (void *)cache_set, (void *)cache_get);
    CHECK(eglGetError() == 0x300C);
    CHECK(eglGetPlatformDisplay(0x3141, NULL, NULL) == display);
    const intptr_t invalid[] = {123, 0, 0x3038};
    CHECK(!eglGetPlatformDisplay(0x3141, NULL, invalid) && eglGetError() == 0x3004);
    CHECK(eglGetSystemTimeFrequencyNV() == 1000000000 && eglGetSystemTimeNV() > 0);
    CHECK(eglTerminate(display) && eglInitialize(display, NULL, NULL));
    eglSetBlobCacheFuncsANDROID(display, (void *)cache_set, (void *)cache_get);
    CHECK(eglGetError() == 0x3000);
    // Android ref-counts initialization: another user's terminate leaves the
    // display initialized; the last one terminates it (EGL_NOT_INITIALIZED).
    CHECK(eglInitialize(display, NULL, NULL) && eglTerminate(display));
    CHECK(eglQueryString(display, 0x3054) && eglGetError() == 0x3000);  // EGL_VERSION
    CHECK(eglTerminate(display));
    CHECK(!eglQueryString(display, 0x3054) && eglGetError() == 0x3001);
    CHECK(eglTerminate(display));
#undef CHECK
#undef FN
    dlclose(lib);
    return 0;
}
JNIEXPORT jlong JNICALL Java_ActivityProbe_00024EglProbe_prepare(JNIEnv *env, jclass type, jobject surface) {
    return Java_ActivityProbe_prepareSurface(env, type, surface, JNI_TRUE);
}
JNIEXPORT void JNICALL Java_ActivityProbe_00024EglProbe_release(JNIEnv *env, jclass type, jlong window) {
    Java_ActivityProbe_releaseSurface(env, type, window);
}
// HWUI's setSurface (android_graphics_HardwareRenderer.cpp): the window
// comes from libandroid's ANativeWindow_fromSurface and goes back through
// libnativewindow's ANativeWindow_release.
JNIEXPORT jint JNICALL Java_ActivityProbe_00024EglProbe_hwuiSurface(JNIEnv *env, jclass type, jobject surface) {
    (void)type;
    void *android = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    void *nativewindow = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
    void *(*from)(JNIEnv *, jobject) = android ? (void *(*)(JNIEnv *, jobject))dlsym(android, "ANativeWindow_fromSurface") : NULL;
    void (*release)(void *) = nativewindow ? (void (*)(void *))dlsym(nativewindow, "ANativeWindow_release") : NULL;
    void *window = from && release ? from(env, surface) : NULL;
    if (window) release(window);
    if (android) dlclose(android);
    if (nativewindow) dlclose(nativewindow);
    return window ? 0 : __LINE__;
}
// Whether a prepared window still has its host backing (op 17 query).
JNIEXPORT jboolean JNICALL Java_ActivityProbe_00024EglProbe_attached(JNIEnv *env, jclass type, jlong window) {
    (void)env; (void)type;
    return bifrost_window(17, (long)window, 0) > 0;
}
// FrameworkMagnifier: makes a method of the framework do nothing, by giving it the native code of one that does.
// ArtMethod of the pinned image (Android 15, 64-bit): the class, the access flags, two indexes, then the native
// function and the entry point. A wrong guess must change nothing, so the function that RegisterNatives stores and the
// Java modifiers of both methods have to be where this expects them.
struct art_method {
    uint32_t declaring_class, access_flags, dex_method_index;
    uint16_t method_index, hotness;
    void *data, *entry_point;
};
_Static_assert(sizeof(struct art_method) == 32, "ArtMethod layout");
static void magnifier_stays_away(JNIEnv *env, jobject self, jfloat a, jfloat b, jfloat c, jfloat d) {
    (void)env; (void)self; (void)a; (void)b; (void)c; (void)d;
}
static jint java_modifiers(JNIEnv *env, jobject method) {
    jclass type = (*env)->GetObjectClass(env, method);
    jmethodID get = (*env)->GetMethodID(env, type, "getModifiers", "()I");
    return get ? (*env)->CallIntMethod(env, method, get) : -1;
}
JNIEXPORT jboolean JNICALL Java_FrameworkMagnifier_replace(JNIEnv *env, jclass type, jobject replacement,
                                                           jlong replacement_method, jobject method, jlong art_method) {
    enum { NATIVE = 0x100, MODIFIERS = 0xffff, HIDDEN_API = 0x30000000 };
    const JNINativeMethod nothing = {"stayAway", "(FFFF)V", (void *)magnifier_stays_away};
    if ((*env)->RegisterNatives(env, type, &nothing, 1)) return JNI_FALSE;
    struct art_method *from = (struct art_method *)replacement_method, *to = (struct art_method *)art_method;
    jint from_modifiers = java_modifiers(env, replacement), to_modifiers = java_modifiers(env, method);
    if ((*env)->ExceptionCheck(env)) return JNI_FALSE;
    if (!from || !to || from->data != (void *)magnifier_stays_away || !from->entry_point || !to->entry_point ||
        (jint)(from->access_flags & MODIFIERS) != from_modifiers || !(from_modifiers & NATIVE) ||
        (jint)(to->access_flags & MODIFIERS) != to_modifiers || (to_modifiers & NATIVE))
        return JNI_FALSE;
    // The bits above the Java modifiers mean other things for a native method (one says @FastNative), so they come from
    // the native one, except for whether an app may see the method.
    uint32_t flags = (to->access_flags & (MODIFIERS | HIDDEN_API)) | NATIVE |
                     (from->access_flags & ~(uint32_t)(MODIFIERS | HIDDEN_API));
    to->data = from->data;
    to->access_flags = flags;
    __atomic_store_n(&to->entry_point, from->entry_point, __ATOMIC_RELEASE);
    return JNI_TRUE;
}

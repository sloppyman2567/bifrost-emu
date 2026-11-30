// In-process Binder services that native (C++) platform clients reach
// directly: IAudioPolicyService, IAudioFlingerService, ISensorServer and
// ISurfaceComposer with its IDisplayEventConnection vsync channel.
// ManagedLauncher owns the instances and registers them with ServiceManager.

import android.os.Binder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import java.io.FileDescriptor;
import java.io.IOException;
import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

final class FrameworkNativeServices {
    private FrameworkNativeServices() { }

    // Native AudioSystem clients use Binder, not ServiceManager's Java cache.
    // This profile has no Android HAL ports/patches; host audio is a separate backend.
    static final class AudioPolicy extends Binder {
        static final String DESCRIPTOR = "android.media.IAudioPolicyService";
        // Transaction ids of IAudioPolicyService.aidl: the pinned LineageOS 22.2 image numbers these as
        // Android 15 r1 did (checked against BpAudioPolicyService in audiopolicy-aidl-cpp.so).
        private static final int GET_DEVICE_CONNECTION_STATE = 3, GET_OUTPUT = 8, PRODUCT_STRATEGIES = 80,
                VOLUME_GROUPS = 82;
        private final List<IBinder> clients = new ArrayList<>();
        private boolean portCallbacks, volumeCallbacks;
        private void readCount(Parcel data) {
            if (data.readInt() != 1) throw new IllegalArgumentException("null port count");
            int start = data.dataPosition(), size = data.readInt();
            if (size < 8 || size > data.dataSize() - start || data.readInt() < 0)
                throw new IllegalArgumentException("invalid port count");
            data.setDataPosition(start + size);
        }
        // A nonnull marker, then a size-prefixed parcelable the caller's fields do not matter for.
        private void skipParcelable(Parcel data) {
            if (data.readInt() != 1) throw new IllegalArgumentException("null parcelable");
            int start = data.dataPosition(), size = data.readInt();
            if (size < 4 || size > data.dataSize() - start) throw new IllegalArgumentException("invalid parcelable size");
            data.setDataPosition(start + size);
        }
        @Override protected synchronized boolean onTransact(int code, Parcel data,
                Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code != GET_DEVICE_CONNECTION_STATE && code != GET_OUTPUT && code != PRODUCT_STRATEGIES
                    && code != VOLUME_GROUPS && code != 44 && code != 49 && code != 51 && code != 52
                    && code != 53)
                return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            data.enforceInterface(DESCRIPTOR);
            if (code == GET_DEVICE_CONNECTION_STATE) {
                // AudioSystem.getDeviceConnectionState(device, address): the profile has no
                // ports (listAudioPorts is empty), so no device is connected.
                skipParcelable(data);
                data.enforceNoDataAvail(); reply.writeNoException();
                reply.writeInt(0); // AudioPolicyDeviceState.UNAVAILABLE
                return true;
            }
            if (code == GET_OUTPUT) {
                int stream = data.readInt();
                data.enforceNoDataAvail(); reply.writeNoException();
                reply.writeInt(stream >= 0 && stream < 12 ? 1 : 0);
                return true;
            } else if (code == PRODUCT_STRATEGIES || code == VOLUME_GROUPS) {
                data.enforceNoDataAvail(); reply.writeNoException(); reply.writeInt(0);
                return true;
            } else if (code == 51) {
                IBinder client = data.readStrongBinder();
                if (client == null) throw new IllegalArgumentException("null audio client");
                if (!clients.contains(client)) clients.add(client);
            } else if (code == 52 || code == 53) {
                boolean enabled = data.readBoolean();
                if (code == 52) portCallbacks = enabled; else volumeCallbacks = enabled;
            } else {
                if (code == 44) {
                    int role = data.readInt(), type = data.readInt();
                    if (role < 0 || role > 2 || type < 0 || type > 3)
                        throw new IllegalArgumentException("invalid audio port filter");
                }
                readCount(data);
                // C++ AIDL sends the capacity of an out array after inout count.
                int capacity = data.readInt();
                if (capacity < 0 || capacity > 4096)
                    throw new IllegalArgumentException("invalid audio array capacity");
            }
            data.enforceNoDataAvail();
            reply.writeNoException();
            if (code == 44 || code == 49) {
                reply.writeInt(1); // stable generation for the empty topology
                reply.writeInt(1); // nonnull android.media.audio.common.Int
                reply.writeInt(8); // parcelable size, including size field
                reply.writeInt(0); // count.value
                reply.writeInt(0); // empty ports/patches vector
            }
            return true;
        }
    }

    // The "audio" service as native clients see it. Native AudioTrack finds IAudioService through
    // ServiceManager (not the Java cache) to report its port id with the oneway playerEvent, and
    // logged "binding to audio service failed" without one. Only the calls of native IAudioManager
    // (frameworks/native services/audiomanager, android-15.0.0_r1) are answered: ids are handed
    // out and state reports are accepted without being kept, as FrameworkAudio does. The codes
    // come from the framework's own IAudioService.Stub, so they follow its AIDL.
    static final class AudioService extends Binder {
        static final String DESCRIPTOR = "android.media.IAudioService";
        private static final String[] ONEWAY = {"playerAttributes", "playerEvent", "releasePlayer",
                "recorderEvent", "releaseRecorder", "playerSessionId", "portEvent"};
        private final int trackPlayer = code("trackPlayer"), trackRecorder = code("trackRecorder");
        private final java.util.Set<Integer> oneway = new java.util.HashSet<>();
        private final java.util.concurrent.atomic.AtomicInteger players = new java.util.concurrent.atomic.AtomicInteger();
        private final java.util.concurrent.atomic.AtomicInteger recorders = new java.util.concurrent.atomic.AtomicInteger();
        AudioService() { for (String name : ONEWAY) oneway.add(code(name)); }
        private static int code(String method) {
            try {
                java.lang.reflect.Field field = Class.forName("android.media.IAudioService$Stub")
                        .getDeclaredField("TRANSACTION_" + method);
                field.setAccessible(true);
                return field.getInt(null);
            } catch (ReflectiveOperationException e) {
                throw new IllegalStateException("IAudioService." + method + " is absent from the framework", e);
            }
        }
        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code == trackPlayer || code == trackRecorder) {
                data.enforceInterface(DESCRIPTOR);
                reply.writeNoException();
                reply.writeInt((code == trackPlayer ? players : recorders).incrementAndGet());
                return true;
            }
            if (oneway.contains(code)) {
                data.enforceInterface(DESCRIPTOR);
                return true;  // one-way state reports: nothing observes them here
            }
            return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
        }
    }

    // IAudioFlingerService of the pinned image: the queries used by this profile and createTrack for
    // linear PCM streaming tracks. Playback goes through the managed AAudio adapter and
    // Bifrost's host Audio engine (FrameworkAudioTracks).
    static final class AudioFlinger extends Binder {
        static final String DESCRIPTOR = "android.media.IAudioFlingerService";
        // Transaction codes are the method order in the image's IAudioFlingerService.aidl, which
        // has no Java stub to look them up in: LineageOS 22.2's, read from BpAudioFlingerService in
        // audioflinger-aidl-cpp.so (Android 15 r1 numbered registerClient and later one higher).
        private static final int SAMPLE_RATE = 3, FRAME_COUNT = 5, LATENCY = 6, REGISTER_CLIENT = 22,
                NEW_AUDIO_UNIQUE_ID = 34, ACQUIRE_AUDIO_SESSION_ID = 35, RELEASE_AUDIO_SESSION_ID = 36,
                QUERY_NUMBER_EFFECTS = 37, PRIMARY_OUTPUT_SAMPLING_RATE = 44, PRIMARY_OUTPUT_FRAME_COUNT = 45;
        private final FrameworkAudioTracks tracks = new FrameworkAudioTracks();
        private IBinder client;
        @Override protected synchronized boolean onTransact(int code, Parcel data,
                Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code == FrameworkAudioTracks.CREATE_TRACK) {
                data.enforceInterface(DESCRIPTOR);
                long[] config = new long[3];
                if (ManagedLauncher.audioConfig(config) != 0)
                    throw new IllegalStateException("host audio configuration unavailable");
                tracks.createTrack(data, reply, config);
                return true;
            }
            if (code == NEW_AUDIO_UNIQUE_ID) {
                data.enforceInterface(DESCRIPTOR);
                data.readInt(); // AudioUniqueIdUse: one counter serves every use
                reply.writeNoException();
                reply.writeInt(tracks.newUniqueId());
                return true;
            }
            // No effect engine sits in front of the host's audio. The JNI turns a count of 0 into a null
            // AudioEffect.queryEffects, which isEffectTypeAvailable expects, as on a device without one.
            if (code == QUERY_NUMBER_EFFECTS) {
                data.enforceInterface(DESCRIPTOR);
                reply.writeNoException();
                reply.writeInt(0);
                return true;
            }
            if (code == ACQUIRE_AUDIO_SESSION_ID || code == RELEASE_AUDIO_SESSION_ID) {
                data.enforceInterface(DESCRIPTOR); // (session, pid, uid): sessions hold no per-session state here
                reply.writeNoException();
                return true;
            }
            if (code != SAMPLE_RATE && code != FRAME_COUNT && code != LATENCY && code != REGISTER_CLIENT
                    && code != PRIMARY_OUTPUT_SAMPLING_RATE && code != PRIMARY_OUTPUT_FRAME_COUNT)
                return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            data.enforceInterface(DESCRIPTOR);
            int output = 1;
            if (code == REGISTER_CLIENT) {
                IBinder incoming = data.readStrongBinder();
                if (incoming == null) throw new IllegalArgumentException("null audio client");
                if (client == null) client = incoming; // AudioFlinger keeps the first per process.
            } else if (code == SAMPLE_RATE || code == FRAME_COUNT || code == LATENCY) output = data.readInt();
            data.enforceNoDataAvail();
            long[] config = new long[3];
            if (code != REGISTER_CLIENT && ManagedLauncher.audioConfig(config) != 0)
                throw new IllegalStateException("host audio configuration unavailable");
            reply.writeNoException();
            if (code == PRIMARY_OUTPUT_SAMPLING_RATE || code == SAMPLE_RATE) reply.writeInt(output == 1 ? (int) config[0] : 0);
            if (code == PRIMARY_OUTPUT_FRAME_COUNT || code == FRAME_COUNT) reply.writeLong(output == 1 ? config[1] : 0);
            // Estimated duration of one host output quantum. This is not a
            // claim to have hardware presentation timestamps.
            if (code == LATENCY) reply.writeInt(output == 1 && config[0] > 0
                    ? (int) ((config[1] * 1000 + config[0] - 1) / config[0]) : 0);
            return true;
        }
    }

    // Native mediametrics::LogItem::record() (AudioTrack logs a creation event) submits to
    // "media.metrics" and waits 5 s for it to appear. There is no metrics sink: submissions
    // are accepted and dropped, as a device with the service disabled would.
    static final class MediaMetrics extends Binder {
        static final String DESCRIPTOR = "android.media.IMediaMetricsService";
        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if ((flags & FLAG_ONEWAY) == 0) reply.writeNoException();
            return true;
        }
    }

    // Native libsensor uses the hand-written ISensorServer protocol, not AIDL:
    // replies start with the count/bool itself, with no exception header.
    // This virtual device exposes no physical, dynamic or virtual-device sensors.
    static final class SensorService extends Binder {
        static final String DESCRIPTOR = "android.gui.SensorServer";
        SensorService() { attachInterface(null, DESCRIPTOR); }
        @Override protected boolean onTransact(int code, Parcel data,
                Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            switch (code) {
                case 1: // GET_SENSOR_LIST
                case 4: // GET_DYNAMIC_SENSOR_LIST
                case 7: // GET_RUNTIME_SENSOR_LIST
                case 3: // ENABLE_DATA_INJECTION (query, not a setter)
                case 8: // ENABLE_REPLAY_DATA_INJECTION
                case 9: // ENABLE_HAL_BYPASS_REPLAY_DATA_INJECTION
                    break;
                default: return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            }
            data.enforceInterface(DESCRIPTOR);
            if (code == 1 || code == 4 || code == 7) {
                if (data.dataAvail() < 4 || data.readString() == null)
                    throw new IllegalArgumentException("missing sensor package name");
                if (code == 7) {
                    if (data.dataAvail() < 4)
                        throw new IllegalArgumentException("missing sensor device id");
                    data.readInt();
                }
            }
            data.enforceNoDataAvail();
            System.out.println("SENSOR_SERVICE_TRANSACTION " + code);
            reply.writeInt(0); // empty list, or injection disabled
            return true;
        }
    }

    // Android 15 ISurfaceComposer / IDisplayEventConnection and BitTube wire
    // formats. This virtual display uses a monotonic clock at the host display's
    // rate, as does the NDK adapter. Real libgui/libandroid_runtime own the receiver and deliver
    // callbacks on the client's MessageQueue; no Java Choreographer override.
    // The display clock's period: the refresh rate of the host display holding the window, up to 240 Hz, or the Frame
    // rate setting. ManagedLauncher sets it from window op 30 once the window is open, before the app starts; 60 Hz until
    // then. The NDK adapter's AChoreographer and present pacing use the same period on the same CLOCK_MONOTONIC grid.
    private static volatile long displayPeriodNs = (1000000000L + 30) / 60;  // 60 Hz, rounded as the host rounds it
    static long displayPeriodNs() { return displayPeriodNs; }
    static void setDisplayPeriod(long periodNs) { if (periodNs > 0) displayPeriodNs = periodNs; }
    static float displayRefreshRate() { return 1e9f / displayPeriodNs; }
    static final long PHYSICAL_DISPLAY_ID = 1;
    static final class DisplayClock implements Runnable {
        private final Handler handler;
        private static final class ConnectionRef extends WeakReference<DisplayEventConnection> {
            // Keep the resources alive until this clock observes client disposal,
            // then close explicitly rather than leaving them to PFD finalizers.
            private final ParcelFileDescriptor receive, send;
            ConnectionRef(DisplayEventConnection connection) {
                super(connection);
                receive = connection.receive;
                send = connection.send;
            }
            void close() {
                for (ParcelFileDescriptor fd : new ParcelFileDescriptor[] {receive, send})
                    try { fd.close(); } catch (IOException ignored) { }
            }
        }
        private final List<ConnectionRef> connections = new ArrayList<>();
        DisplayClock() {
            HandlerThread thread = new HandlerThread("BifrostDisplayEvents");
            thread.setDaemon(true);
            thread.start();
            handler = new Handler(thread.getLooper());
            handler.post(this);
        }
        synchronized void add(DisplayEventConnection connection) {
            connections.removeIf(ref -> {
                if (ref.get() != null) return false;
                ref.close();
                return true;
            });
            if (connections.size() >= 256) throw new IllegalStateException("display connection limit");
            connections.add(new ConnectionRef(connection));
        }
        @Override public synchronized void run() {
            long now = System.nanoTime(), period = displayPeriodNs;
            long tick = now / period;
            for (int i = connections.size() - 1; i >= 0; i--) {
                DisplayEventConnection connection = connections.get(i).get();
                if (connection == null || !connection.tick(tick, period)) {
                    connections.remove(i).close();
                }
            }
            long delay = ((tick + 1) * period - System.nanoTime() + 999999) / 1000000;
            handler.postAtTime(this, SystemClock.uptimeMillis() + Math.max(1, delay));
        }
    }
    static final class DisplayEventConnection extends Binder {
        static final String DESCRIPTOR = "android.gui.IDisplayEventConnection";
        private ParcelFileDescriptor receive, send;
        private boolean requested, closed;
        private int rate;
        private long lastTick = -1;
        DisplayEventConnection() throws Exception {
            attachInterface(null, DESCRIPTOR);
            FileDescriptor read = new FileDescriptor(), write = new FileDescriptor();
            Os.socketpair(OsConstants.AF_UNIX, OsConstants.SOCK_SEQPACKET, 0, read, write);
            try {
                Os.fcntlInt(read, OsConstants.F_SETFL, OsConstants.O_NONBLOCK);
                Os.fcntlInt(write, OsConstants.F_SETFL, OsConstants.O_NONBLOCK);
                receive = ParcelFileDescriptor.dup(read);
                send = ParcelFileDescriptor.dup(write);
            } catch (Exception error) {
                close();
                throw error;
            } finally {
                Os.close(read);
                Os.close(write);
            }
        }
        synchronized void close() {
            closed = true;
            for (ParcelFileDescriptor fd : new ParcelFileDescriptor[] {receive, send}) {
                if (fd != null) try { fd.close(); } catch (IOException ignored) { }
            }
            receive = send = null;
        }
        private boolean sendEvent(byte[] packet) {
            try {
                int size = Os.sendto(send.getFileDescriptor(), packet, 0, packet.length,
                        0x40 | 0x4000, null, 0); // Linux MSG_DONTWAIT | MSG_NOSIGNAL (hidden SDK)
                if (size != packet.length) throw new IllegalStateException("partial display event");
                return true;
            } catch (ErrnoException error) {
                if (error.errno == OsConstants.EAGAIN || error.errno == OsConstants.EINTR) return false;
                close(); // Peer gone: stop ticking and release the service's endpoint.
                return false;
            } catch (java.net.SocketException error) {
                close();
                return false;
            }
        }
        private ByteBuffer event(int type, long timestamp) {
            // DisplayEventReceiver::Event is 224 bytes in the pinned image (LineageOS 22.2's
            // static_assert; Android 15 r1 had 216): Header's displayId/timestamp and VSync::vsyncData
            // are 8-aligned, and VsyncEventData has numberQueuedBuffers before its frame timelines.
            ByteBuffer packet = ByteBuffer.allocate(224).order(ByteOrder.LITTLE_ENDIAN);
            packet.putInt(0, type);
            packet.putLong(8, PHYSICAL_DISPLAY_ID);
            packet.putLong(16, timestamp);
            return packet;
        }
        synchronized boolean tick(long tick, long period) {
            if (closed) return false;
            if (receive != null || tick == lastTick) return true;
            lastTick = tick;
            if (rate == 0 ? !requested : tick % rate != 0) return true;
            long timestamp = tick * period;
            ByteBuffer packet = event(0x7673796e, timestamp); // fourcc('v','s','y','n')
            packet.putInt(24, (int) tick);
            packet.putLong(32, period);
            packet.putInt(40, 0); // preferred timeline
            packet.putInt(44, 1); // one valid timeline, capacity seven
            packet.putInt(48, 0); // numberQueuedBuffers: SurfaceFlinger's count; none are queued here
            packet.putLong(56, tick);
            packet.putLong(64, timestamp + period - 2000000);
            packet.putLong(72, timestamp + period);
            if (sendEvent(packet.array())) requested = false;
            return !closed;
        }
        @Override protected synchronized boolean onTransact(int code, Parcel data,
                Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code < 1 || code > 4) return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            data.enforceInterface(DESCRIPTOR);
            int count = code == 2 ? data.readInt() : 0;
            data.enforceNoDataAvail();
            if (closed) throw new IllegalStateException("display event connection closed");
            if (code == 1) {
                if (receive == null) throw new IllegalStateException("channel already stolen");
                ByteBuffer hotplug = event(0x706c7567, System.nanoTime());
                hotplug.put(24, (byte) 1);
                if (!sendEvent(hotplug.array())) throw new IllegalStateException("initial hotplug failed");
                reply.writeNoException();
                reply.writeInt(1); // nonnull native BitTube parcelable
                reply.writeFileDescriptor(receive.getFileDescriptor());
                reply.writeFileDescriptor(send.getFileDescriptor());
                try { receive.close(); } catch (IOException error) { throw new IllegalStateException(error); }
                receive = null;
            } else if (code == 2) {
                if (count < 0) throw new IllegalArgumentException("negative vsync rate");
                rate = count;
                requested = false;
                reply.writeNoException();
            } else if (code == 3) {
                if (rate == 0) requested = true; // oneway, repeated requests coalesce
            } else {
                long period = displayPeriodNs;
                long tick = System.nanoTime() / period;
                long presentation = (tick + 1) * period;
                reply.writeNoException();
                reply.writeInt(1); // nonnull native ParcelableVsyncEventData
                reply.writeLong(period);
                reply.writeInt(0);
                reply.writeInt(1);
                reply.writeLong(tick);
                reply.writeLong(presentation - 2000000);
                reply.writeLong(presentation);
            }
            return true;
        }
    }
    // libgui's ComposerService ("SurfaceFlinger", android.ui.ISurfaceComposer)
    // carries SurfaceControl transactions. No SurfaceControl layer exists
    // here: SurfaceView.updateSurface applies an empty transaction from
    // releaseSurfaces whenever its window has no SurfaceFlinger surface.
    // Only empty transactions are accepted (AOSP 15 ISurfaceComposer.cpp:
    // FrameTimelineInfo parcelable, then the layer and display state counts).
    static final class TransactionComposer extends Binder {
        static final String DESCRIPTOR = "android.ui.ISurfaceComposer";
        static final int SET_TRANSACTION_STATE = FIRST_CALL_TRANSACTION + 7;
        TransactionComposer() { attachInterface(null, DESCRIPTOR); }
        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code != SET_TRANSACTION_STATE) return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            data.enforceInterface(DESCRIPTOR);
            int start = data.dataPosition(), size = data.readInt();
            if (size < 4 || size > data.dataSize() - start)
                throw new IllegalArgumentException("invalid FrameTimelineInfo");
            data.setDataPosition(start + size);
            int layers = data.readInt(), displays = data.readInt();
            if (layers != 0 || displays != 0)
                throw new UnsupportedOperationException("SurfaceFlinger transaction with "
                        + layers + " layer and " + displays + " display states");
            return true;
        }
    }

    // android.gui.ISurfaceComposer (the pinned image's ISurfaceComposer.aidl; codes are
    // FIRST_CALL_TRANSACTION + declaration index, read from libgui's BpSurfaceComposer: LineageOS 22.2
    // adds getMaxLayerPictureProfiles at 25, so getCompositionPreference is 34, not r1's 33). The physical display is
    // FrameworkDisplay's: libnativedisplay (HWUI's DeviceInfo) and Java see
    // the same pixel size, density and refresh rate.
    static final class SurfaceComposer extends Binder {
        static final String DESCRIPTOR = "android.gui.ISurfaceComposer";
        static final int CREATE_DISPLAY_EVENT_CONNECTION = 2, GET_PHYSICAL_DISPLAY_IDS = 6,
                GET_DISPLAY_STATS = 10, GET_STATIC_DISPLAY_INFO = 12,
                GET_DYNAMIC_DISPLAY_INFO_FROM_ID = 13, GET_COMPOSITION_PREFERENCE = 34;
        private static final int DISPLAY_MODE_ID = 1;  // Display.Mode id in FrameworkDisplay
        private static final int DATASPACE_V0_SRGB = 142671872, PIXEL_FORMAT_RGBA_8888 = 1;
        private final FrameworkDisplay display;
        private DisplayClock clock;
        SurfaceComposer(FrameworkDisplay display) { this.display = display; attachInterface(null, DESCRIPTOR); }

        // Stable AIDL parcelable framing: a non-null marker, then the body
        // prefixed by its total size (generated writeToParcel).
        private static int begin(Parcel reply) { reply.writeInt(1); int start = reply.dataPosition(); reply.writeInt(0); return start; }
        private static void end(Parcel reply, int start) {
            int end = reply.dataPosition();
            reply.setDataPosition(start); reply.writeInt(end - start); reply.setDataPosition(end);
        }

        private void displayQuery(int code, Parcel data, Parcel reply) {
            if (code != GET_PHYSICAL_DISPLAY_IDS && code != GET_COMPOSITION_PREFERENCE && data.readLong() != PHYSICAL_DISPLAY_ID)
                throw new IllegalArgumentException("unknown physical display");
            data.enforceNoDataAvail();
            int[] metrics = display.metrics();
            reply.writeNoException();
            switch (code) {
                case GET_PHYSICAL_DISPLAY_IDS: reply.writeLongArray(new long[] {PHYSICAL_DISPLAY_ID}); return;
                case GET_STATIC_DISPLAY_INFO: {
                    int start = begin(reply);
                    reply.writeInt(0);                        // DisplayConnectionType.Internal
                    reply.writeFloat(metrics[2] / 160f);      // density
                    reply.writeBoolean(true);                 // secure
                    reply.writeInt(0);                        // deviceProductInfo: null
                    reply.writeInt(0);                        // Rotation.Rotation0
                    end(reply, start);
                    return;
                }
                case GET_DYNAMIC_DISPLAY_INFO_FROM_ID: {
                    long period = displayPeriodNs;
                    float rate = 1e9f / period;
                    int start = begin(reply);
                    reply.writeInt(1);                        // supportedDisplayModes
                    int mode = begin(reply);
                    reply.writeInt(DISPLAY_MODE_ID);
                    int size = begin(reply); reply.writeInt(metrics[0]); reply.writeInt(metrics[1]); end(reply, size);
                    reply.writeFloat(metrics[2]); reply.writeFloat(metrics[2]);  // x/y dpi
                    reply.writeIntArray(new int[0]);          // supportedHdrTypes
                    reply.writeFloat(rate); reply.writeFloat(rate);  // peak refresh, vsync rate
                    reply.writeLong(0); reply.writeLong(0);   // app/sf vsync offsets
                    reply.writeLong(period);                  // presentation deadline
                    reply.writeInt(0);                        // group
                    end(reply, mode);
                    reply.writeInt(DISPLAY_MODE_ID);          // activeDisplayModeId
                    reply.writeFloat(rate);                   // renderFrameRate
                    reply.writeIntArray(new int[] {0});       // ColorMode.NATIVE
                    reply.writeInt(0);                        // activeColorMode
                    int hdr = begin(reply);
                    reply.writeIntArray(new int[0]); reply.writeFloat(0); reply.writeFloat(0); reply.writeFloat(0);
                    end(reply, hdr);
                    reply.writeBoolean(false); reply.writeBoolean(false);  // ALLM, game content type
                    reply.writeInt(-1);                       // preferredBootDisplayMode
                    end(reply, start);
                    return;
                }
                default: {  // GET_COMPOSITION_PREFERENCE: sRGB only, no wide color gamut
                    int start = begin(reply);
                    reply.writeInt(DATASPACE_V0_SRGB); reply.writeInt(PIXEL_FORMAT_RGBA_8888);
                    reply.writeInt(DATASPACE_V0_SRGB); reply.writeInt(PIXEL_FORMAT_RGBA_8888);
                    end(reply, start);
                }
            }
        }

        @Override protected synchronized boolean onTransact(int code, Parcel data,
                Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) { reply.writeString(DESCRIPTOR); return true; }
            if (code == GET_PHYSICAL_DISPLAY_IDS || code == GET_STATIC_DISPLAY_INFO
                    || code == GET_DYNAMIC_DISPLAY_INFO_FROM_ID || code == GET_COMPOSITION_PREFERENCE) {
                data.enforceInterface(DESCRIPTOR);
                displayQuery(code, data, reply);
                return true;
            }
            if (code == GET_DISPLAY_STATS) {
                // Unity asks libgui for the refresh cycle duration while it
                // sets up its surface; libgui reads it from here. The token is
                // @nullable and this display is the only one, so any handle
                // (including none) is this display. DisplayStatInfo is two
                // nsecs_t fields (AOSP 15 DisplayStatInfo.aidl).
                data.enforceInterface(DESCRIPTOR);
                data.readStrongBinder();
                data.enforceNoDataAvail();
                reply.writeNoException();
                int start = begin(reply);
                reply.writeLong(System.nanoTime());
                reply.writeLong(displayPeriodNs);
                end(reply, start);
                return true;
            }
            if (code != CREATE_DISPLAY_EVENT_CONNECTION) return FrameworkServices.unknownTransaction(DESCRIPTOR, code, super.onTransact(code, data, reply, flags));
            data.enforceInterface(DESCRIPTOR);
            int source = data.readInt(), registration = data.readInt();
            IBinder layer = data.readStrongBinder();
            data.enforceNoDataAvail();
            if (source < 0 || source > 1 || (registration & ~3) != 0 || layer != null)
                throw new IllegalArgumentException("unsupported display connection options");
            DisplayEventConnection connection = null;
            try {
                connection = new DisplayEventConnection();
                if (clock == null) clock = new DisplayClock();
                clock.add(connection);
            } catch (Exception error) {
                if (connection != null) connection.close();
                throw new IllegalStateException("display channel creation failed", error);
            }
            reply.writeNoException();
            reply.writeStrongBinder(connection);
            return true;
        }
    }
}

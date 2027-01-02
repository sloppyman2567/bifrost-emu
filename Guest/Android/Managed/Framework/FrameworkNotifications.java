// App-owned Android 15 notification channels/groups. Keep deleted channels:
// recreating an id restores its settings instead of resetting user choices.
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationChannelGroup;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.Parcelable;
import android.os.Process;
import android.os.UserHandle;
import android.service.notification.StatusBarNotification;
import android.util.AtomicFile;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.RandomAccessFile;
import java.nio.channels.FileLock;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import org.json.JSONObject;

final class FrameworkNotifications implements FrameworkServices.Call {
    private enum Contract {
        areNotificationsEnabled,
        isNotificationPolicyAccessGranted,
        setNotificationDelegate,
        getNotificationDelegate,
        canNotifyAsPackage,
        createNotificationChannels,
        createNotificationChannelGroups,
        getNotificationChannel,
        getConversationNotificationChannel,
        getNotificationChannels,
        deleteNotificationChannel,
        getNotificationChannelGroup,
        getNotificationChannelGroups,
        deleteNotificationChannelGroup,
        cancelAllNotifications,
        enqueueNotificationWithTag,
        cancelNotificationWithTag,
        getAppActiveNotifications,
        enqueueTextToast,
        enqueueToast,
        cancelToast,
        finishToken,
        getZenMode,
        getPackageImportance,
        canUseFullScreenIntent,
        canBePromoted
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;
    private final Map<String, NotificationChannel> channels = new LinkedHashMap<>();
    private final Map<String, NotificationChannelGroup> groups = new LinkedHashMap<>();
    private static final int MAX_PACKAGE_NOTIFICATIONS = 50;  // NotificationManagerService's
    private static final int MAGIC = 0x41534e32, MAX_BYTES = 8 * 1024 * 1024;
    private final FrameworkToasts toasts = new FrameworkToasts();
    // Posted notifications of this process, by pkg|id|tag: listed (getAppActiveNotifications) and cancelled here.
    // FrameworkNotificationRelay also sends the ones that belong on the desktop to the supervisor; `relayed` holds their
    // keys, so a cancel or an update that makes one ongoing takes it off the desktop. `foreground` holds the keys a
    // foreground service owns.
    private final Map<String, StatusBarNotification> posted = new LinkedHashMap<>();
    private final Set<String> relayed = new HashSet<>();
    private final Set<String> foreground = new HashSet<>();
    private Handler timer;  // of those with a time limit, by StatusBarNotification; made when one is posted
    private String delegate;
    private int delegateUid = -1;
    // FileChannel.lock does not wait for overlapping locks held by another
    // instance in this JVM. Serialize those before taking the process lock.
    private static final Object STORE_LOCK = new Object();

    FrameworkNotifications(FrameworkPackages packages) { this.packages = packages; }

    void install(FrameworkServices services) throws Exception {
        services.register("notification", "android.app.INotificationManager", this);
    }

    private PackageInfo owner(String name) {
        PackageInfo pkg = packages.processPackage(Objects.requireNonNull(name, "package"));
        if (pkg == null || pkg.applicationInfo.uid != Process.myUid())
            throw new SecurityException("Notification package does not belong to caller");
        return pkg;
    }

    private void user(int user) {
        if (user != Process.myUid() / 100000)
            throw new SecurityException("Notification access to another user");
    }

    private static <T extends Parcelable> T copy(T value, Parcelable.Creator<T> creator) {
        if (value == null) return null;
        Parcel parcel = Parcel.obtain();
        try {
            value.writeToParcel(parcel, 0); parcel.setDataPosition(0);
            return creator.createFromParcel(parcel);
        } finally { parcel.recycle(); }
    }

    private static Object slice(List<?> list) throws Exception {
        return Class.forName("android.content.pm.ParceledListSlice")
                .getConstructor(List.class).newInstance(list);
    }

    private static List<?> list(Object slice) throws Exception {
        return (List<?>) slice.getClass().getMethod("getList").invoke(slice);
    }

    // The store holds the image's own Parcel layout, which another Android image can change (LineageOS 22.2 put a type number in
    // front of a channel's VibrationEffect). One this image cannot read is set aside and the app starts with no channels, as
    // after an install: apps create theirs again when they start, and an error here would end the app at every start.
    private void read(AtomicFile file) throws Exception {
        try { load(file); }
        catch (RuntimeException unreadable) {
            clear();
            File store = file.getBaseFile(), aside = new File(store + ".unreadable");
            Log.w("FrameworkNotifications", "Cannot read " + store + "; moved to " + aside.getName(), unreadable);
            if (!store.renameTo(aside)) throw new java.io.IOException("Cannot set aside " + store, unreadable);
        }
    }

    private void clear() { channels.clear(); groups.clear(); delegate = null; delegateUid = -1; }

    private void load(AtomicFile file) throws Exception {
        clear();
        if (!file.getBaseFile().exists() && !new File(file.getBaseFile() + ".bak").exists()) return;
        byte[] bytes;
        try (java.io.FileInputStream input = file.openRead()) {
            if (input.getChannel().size() > MAX_BYTES) throw new IllegalStateException("Notification store too large");
            java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
            byte[] block = new byte[8192];
            for (int size; (size = input.read(block)) != -1;) {
                if (out.size() + size > MAX_BYTES) throw new IllegalStateException("Notification store too large");
                out.write(block, 0, size);
            }
            bytes = out.toByteArray();
        }
        Parcel p = Parcel.obtain();
        try {
            p.unmarshall(bytes, 0, bytes.length); p.setDataPosition(0);
            if (p.readInt() != MAGIC) throw new IllegalStateException("Unknown notification store");
            int count = p.readInt();
            if (count < 0 || count > 6000) throw new IllegalStateException("Invalid notification groups");
            for (int i = 0; i < count; i++) {
                NotificationChannelGroup group = NotificationChannelGroup.CREATOR.createFromParcel(p);
                groups.put(group.getId(), group);
            }
            count = p.readInt();
            if (count < 0 || count > 5000) throw new IllegalStateException("Invalid notification channels");
            for (int i = 0; i < count; i++) {
                NotificationChannel channel = NotificationChannel.CREATOR.createFromParcel(p);
                channels.put(channel.getId(), channel);
            }
            delegate = p.readString(); delegateUid = p.readInt();
            p.enforceNoDataAvail();
        } finally { p.recycle(); }
    }

    private void write(AtomicFile file) throws Exception {
        Parcel p = Parcel.obtain();
        try {
            p.writeInt(MAGIC); p.writeInt(groups.size());
            for (NotificationChannelGroup group : groups.values()) group.writeToParcel(p, 0);
            p.writeInt(channels.size());
            for (NotificationChannel channel : channels.values()) channel.writeToParcel(p, 0);
            p.writeString(delegate); p.writeInt(delegateUid);
            byte[] bytes = p.marshall();
            if (bytes.length > MAX_BYTES) throw new IllegalStateException("Notification store too large");
            FileOutputStream output = file.startWrite();
            try { output.write(bytes); file.finishWrite(output); }
            catch (Exception error) { file.failWrite(output); throw error; }
        } finally { p.recycle(); }
    }

    private static boolean deleted(NotificationChannel channel) throws Exception {
        return (Boolean) NotificationChannel.class.getMethod("isDeleted").invoke(channel);
    }

    private static void deletion(NotificationChannel channel, boolean deleted) throws Exception {
        NotificationChannel.class.getMethod("setDeleted", boolean.class).invoke(channel, deleted);
        NotificationChannel.class.getMethod("setDeletedTimeMs", long.class)
                .invoke(channel, deleted ? System.currentTimeMillis() : -1L);
    }

    private NotificationChannel channel(String id) throws Exception {
        NotificationChannel value = channels.get(id);
        return value == null || deleted(value) ? null : copy(value, NotificationChannel.CREATOR);
    }

    private List<NotificationChannel> channels(String group, boolean filterGroup) throws Exception {
        List<NotificationChannel> result = new ArrayList<>();
        for (NotificationChannel value : channels.values())
            if (!deleted(value) && (!filterGroup || Objects.equals(group, value.getGroup())))
                result.add(copy(value, NotificationChannel.CREATOR));
        return result;
    }

    private NotificationChannelGroup group(String id) throws Exception {
        NotificationChannelGroup value = groups.get(id);
        if (value == null) return null;
        NotificationChannelGroup result = copy(value, NotificationChannelGroup.CREATOR);
        NotificationChannelGroup.class.getMethod("setChannels", List.class).invoke(result, channels(id, true));
        return result;
    }

    // PreferencesHelper.createNotificationChannel: app updates may lower
    // importance, rename and describe, but cannot reset sound/vibration or
    // move a channel out of an existing group. No DND privilege is granted.
    private void create(NotificationChannel supplied) throws Exception {
        NotificationChannel value = copy(Objects.requireNonNull(supplied), NotificationChannel.CREATOR);
        Objects.requireNonNull(value.getId(), "channel id");
        if (value.getName() == null || value.getName().length() == 0
                || value.getImportance() < NotificationManager.IMPORTANCE_NONE
                || value.getImportance() > NotificationManager.IMPORTANCE_MAX
                || "miscellaneous".equals(value.getId()))
            throw new IllegalArgumentException("Invalid notification channel");
        if (value.getGroup() != null && !groups.containsKey(value.getGroup()))
            throw new IllegalArgumentException("Notification channel group does not exist");
        NotificationChannel existing = channels.get(value.getId());
        if (existing != null) {
            deletion(existing, false);
            existing.setName(value.getName()); existing.setDescription(value.getDescription());
            existing.setBlockable(value.isBlockable());
            if (existing.getGroup() == null && value.getGroup() != null) existing.setGroup(value.getGroup());
            int locked = (Integer) NotificationChannel.class.getMethod("getUserLockedFields").invoke(existing);
            if (locked == 0 && value.getImportance() < existing.getImportance())
                existing.setImportance(value.getImportance());
            return;
        }
        if (channels.size() >= 5000) throw new IllegalStateException("Notification channel limit");
        if (value.getParentChannelId() != null && !channels.containsKey(value.getParentChannelId()))
            throw new IllegalArgumentException("Conversation parent does not exist");
        deletion(value, false);
        value.setBypassDnd(false); value.setLockscreenVisibility(-1000);
        NotificationChannel.class.getMethod("setAllowBubbles", int.class).invoke(value, -1);
        NotificationChannel.class.getMethod("setImportantConversation", boolean.class).invoke(value, false);
        int locked = (Integer) NotificationChannel.class.getMethod("getUserLockedFields").invoke(value);
        NotificationChannel.class.getMethod("unlockFields", int.class).invoke(value, locked);
        NotificationChannel.class.getMethod("setOriginalImportance", int.class).invoke(value, value.getImportance());
        channels.put(value.getId(), value);
    }

    private void create(NotificationChannelGroup supplied) throws Exception {
        NotificationChannelGroup value = copy(Objects.requireNonNull(supplied), NotificationChannelGroup.CREATOR);
        Objects.requireNonNull(value.getId(), "group id");
        if (value.getName() == null || value.getName().length() == 0)
            throw new IllegalArgumentException("Notification group name is empty");
        NotificationChannelGroup existing = groups.get(value.getId());
        if (existing == null && groups.size() >= 6000) throw new IllegalStateException("Notification group limit");
        NotificationChannelGroup.class.getMethod("setBlocked", boolean.class)
                .invoke(value, existing != null && existing.isBlocked());
        NotificationChannelGroup.class.getMethod("setChannels", List.class).invoke(value, new ArrayList<>());
        groups.put(value.getId(), value);
    }

    @Override public synchronized Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("notification." + method); }
        // NotificationManager.getCurrentInterruptionFilter: Do Not Disturb is off, as on a fresh device
        // (Settings.Global.ZEN_MODE_OFF); it takes no package and needs no permission.
        if (contract == Contract.getZenMode) return 0;
        // NotificationManagerService.canUseFullScreenIntent: the caller's USE_FULL_SCREEN_INTENT.
        if (contract == Contract.canUseFullScreenIntent)
            return packages.granted("android.permission.USE_FULL_SCREEN_INTENT");
        // These are app APIs. Administrative ForPackage/listener operations
        // remain unavailable; POST_NOTIFICATIONS never gates channel creation.
        PackageInfo pkg = owner((String) a[0]);
        if (method.equals("areNotificationsEnabled"))
            return packages.checkPermission("android.permission.POST_NOTIFICATIONS", pkg.applicationInfo.uid,
                    android.content.Context.DEVICE_ID_DEFAULT) == PackageManager.PERMISSION_GRANTED;
        if (method.equals("isNotificationPolicyAccessGranted")) return false;
        if (contract == Contract.getPackageImportance)
            return packages.granted("android.permission.POST_NOTIFICATIONS")
                    ? android.app.NotificationManager.IMPORTANCE_DEFAULT : android.app.NotificationManager.IMPORTANCE_NONE;
        // Promoted ongoing notifications are not offered (no Flags.apiRichOngoing here).
        if (contract == Contract.canBePromoted) return false;
        if (contract == Contract.canNotifyAsPackage) {
            user((Integer) a[2]);
            if (pkg.packageName.equals(a[1])) return true;
            pkg = packages.processPackage((String) a[1]);
            if (pkg == null || pkg.applicationInfo.dataDir == null) return false;
        }
        if (method.equals("getNotificationChannel") || method.equals("getConversationNotificationChannel")) {
            user((Integer) a[1]); owner((String) a[2]);
            if (!pkg.packageName.equals(a[2])) throw new SecurityException("Foreign notification package");
        }
        if (method.equals("getNotificationChannels")) {
            owner((String) a[1]); user((Integer) a[2]);
            if (!pkg.packageName.equals(a[1])) throw new SecurityException("Foreign notification package");
        }
        switch (contract) {
            case cancelAllNotifications: user((Integer) a[1]); cancelAll(pkg.packageName); return null;
            case cancelNotificationWithTag:
                owner((String) a[1]); user((Integer) a[4]);
                cancel(pkg.packageName, (String) a[2], (Integer) a[3]);
                return null;
            case getAppActiveNotifications: {
                user((Integer) a[1]);
                List<StatusBarNotification> active = new ArrayList<>();
                for (StatusBarNotification value : posted.values())
                    if (value.getPackageName().equals(pkg.packageName)) active.add(copy(value, StatusBarNotification.CREATOR));
                return slice(active);
            }
            // NotificationManagerService queues a toast from the caller's own
            // package for SystemUI; FrameworkToasts shows it in this process.
            case enqueueTextToast:
                Objects.requireNonNull(a[2], "text");
                if (!pkg.packageName.equals(a[0])) throw new SecurityException("Foreign toast package");
                return toasts.enqueue((IBinder) a[1], null, (CharSequence) a[2], a[6], (Integer) a[3]);
            case enqueueToast:
                Objects.requireNonNull(a[2], "callback");
                if (!pkg.packageName.equals(a[0])) throw new SecurityException("Foreign toast package");
                return toasts.enqueue((IBinder) a[1], a[2], null, null, (Integer) a[3]);
            case cancelToast:
                if (!pkg.packageName.equals(a[0])) throw new SecurityException("Foreign toast package");
                toasts.cancel((IBinder) a[1]);
                return null;
            // NotificationManagerService.finishToken, called by ToastPresenter.hide (Toast$TN: a custom toast, or any
            // toast of an app without CHANGE_TEXT_TOASTS_IN_THE_SYSTEM) after it removed its view. The service only
            // releases the record's window token and leaves the queue alone (FrameworkToasts.finish).
            case finishToken:
                if (!pkg.packageName.equals(a[0])) throw new SecurityException("Foreign toast package");
                toasts.finish(pkg.packageName, (IBinder) a[1]);
                return null;
            default: break;
        }
        final PackageInfo owner = pkg;
        return withStore(owner, file -> {
                switch (contract) {
                    case setNotificationDelegate: {
                        String requested = (String) a[1];
                        int uid = requested == null ? -1 : packages.packageUid(requested);
                        // NMS ignores a request naming an uninstalled delegate.
                        // In particular, Firebase cannot invent a GMS package.
                        if (requested == null || uid >= 0) {
                            delegate = requested; delegateUid = uid; write(file);
                        }
                        return null;
                    }
                    case getNotificationDelegate:
                        return delegate != null && packages.packageUid(delegate) == delegateUid ? delegate : null;
                    case canNotifyAsPackage:
                        return Objects.equals(delegate, a[0]) && delegateUid == Process.myUid();
                    case createNotificationChannels:
                        for (Object value : list(a[1])) create((NotificationChannel) value);
                        write(file);
                        // An app that targets below Android 13 is asked once it has channels and an Activity on screen.
                        if (owner.applicationInfo.uid == Process.myUid()) FrameworkNotificationConsent.channelsCreated(owner);
                        return null;
                    case createNotificationChannelGroups:
                        for (Object value : list(a[1])) create((NotificationChannelGroup) value);
                        write(file); return null;
                    case enqueueNotificationWithTag:
                        user((Integer) a[5]);
                        if (!owner.packageName.equals(a[1])) throw new SecurityException("Foreign notification package");
                        post(owner, (String) a[2], (Integer) a[3], (Notification) a[4], false);
                        return null;
                    case getNotificationChannel: return channel((String) a[3]);
                    case getConversationNotificationChannel: {
                        String parent = (String) a[3], conversation = (String) a[5];
                        if (conversation != null) for (NotificationChannel value : channels.values())
                            if (!deleted(value) && parent.equals(value.getParentChannelId())
                                    && conversation.equals(value.getConversationId()))
                                return copy(value, NotificationChannel.CREATOR);
                        return conversation == null || (Boolean) a[4] ? channel(parent) : null;
                    }
                    case getNotificationChannels: return slice(channels(null, false));
                    case deleteNotificationChannel: {
                        if ("miscellaneous".equals(a[1])) throw new IllegalArgumentException("Reserved channel id");
                        keepsService(owner.packageName, (String) a[1]);
                        cancelChannel(owner.packageName, (String) a[1]);
                        NotificationChannel value = channels.get(a[1]);
                        if (value != null) { deletion(value, true); write(file); }
                        return null;
                    }
                    case getNotificationChannelGroup: return group((String) a[1]);
                    case getNotificationChannelGroups: {
                        List<NotificationChannelGroup> result = new ArrayList<>();
                        for (String id : groups.keySet()) result.add(group(id));
                        return slice(result);
                    }
                    case deleteNotificationChannelGroup: {
                        if (!groups.containsKey(a[1])) return null;
                        List<NotificationChannel> removed = new ArrayList<>();
                        for (NotificationChannel value : channels.values())
                            if (!deleted(value) && a[1].equals(value.getGroup())) removed.add(value);
                        for (NotificationChannel value : removed) keepsService(owner.packageName, value.getId());
                        groups.remove(a[1]);
                        for (NotificationChannel value : removed) {
                            deletion(value, true);
                            cancelChannel(owner.packageName, value.getId());
                        }
                        write(file); return null;
                    }
                    default: throw new UnsupportedOperationException("notification." + method);
                }
        });
    }

    private interface StoreBody { Object run(AtomicFile file) throws Exception; }

    // Service children open the same app's metadata. Reload under a cross-process lock, then atomically publish
    // changes.
    private Object withStore(PackageInfo pkg, StoreBody body) throws Exception {
        File directory = new File(pkg.applicationInfo.dataDir, ".asgard-notifications");
        if (!directory.isDirectory() && !directory.mkdirs()) throw new IllegalStateException("Notification storage unavailable");
        synchronized (STORE_LOCK) {
            try (RandomAccessFile lock = new RandomAccessFile(new File(directory, "lock"), "rw");
                    FileLock held = lock.getChannel().lock()) {
                AtomicFile file = new AtomicFile(new File(directory, "channels"));
                read(file);
                return body.run(file);
            }
        }
    }

    private static String key(String packageName, String tag, int id) { return packageName + "|" + id + "|" + tag; }

    // NotificationManagerService.enqueueNotificationInternal for one user: a missing channel (target O+ has no
    // implicit one), a blocked channel, or notifications turned off for a non-foreground-service post drop the
    // notification without an error, as NMS does. Must run inside withStore (the channels are loaded).
    private boolean post(PackageInfo pkg, String tag, int id, Notification supplied, boolean byForegroundService)
            throws Exception {
        Notification notification = copy(Objects.requireNonNull(supplied, "null not allowed: notification"),
                Notification.CREATOR);
        String key = key(pkg.packageName, tag, id);
        // fixNotification: only a service's own notification keeps FLAG_FOREGROUND_SERVICE (the flag is stripped
        // when ActiveServices reports NOT_FOREGROUND_SERVICE), and such a notification is not auto-cancelled.
        if (byForegroundService) notification.flags |= Notification.FLAG_FOREGROUND_SERVICE;
        else if (!foreground.contains(key)) notification.flags &= ~Notification.FLAG_FOREGROUND_SERVICE;
        if ((notification.flags & Notification.FLAG_FOREGROUND_SERVICE) != 0)
            notification.flags &= ~Notification.FLAG_AUTO_CANCEL;
        String channelId = notification.getChannelId();
        NotificationChannel channel = channelId != null ? channel(channelId)
                : pkg.applicationInfo.targetSdkVersion < Build.VERSION_CODES.O
                        ? new NotificationChannel("miscellaneous", "Miscellaneous", NotificationManager.IMPORTANCE_DEFAULT) : null;
        if (channel == null) {
            Log.e("FrameworkNotifications", "No Channel found for pkg=" + pkg.packageName + ", channelId=" + channelId
                    + ", id=" + id + ", tag=" + tag);
            return false;
        }
        boolean enabled = packages.checkPermission("android.permission.POST_NOTIFICATIONS", pkg.applicationInfo.uid,
                android.content.Context.DEVICE_ID_DEFAULT) == PackageManager.PERMISSION_GRANTED
                || (notification.flags & Notification.FLAG_FOREGROUND_SERVICE) != 0;
        if (!enabled || channel.getImportance() == NotificationManager.IMPORTANCE_NONE) return false;
        // checkDisqualifyingFeatures, without the one on how often an app updates
        if ((notification.flags & Notification.FLAG_FOREGROUND_SERVICE) == 0) {
            int others = 0;
            for (Map.Entry<String, StatusBarNotification> each : posted.entrySet())
                if (each.getValue().getPackageName().equals(pkg.packageName) && !each.getKey().equals(key)) others++;
            if (others >= MAX_PACKAGE_NOTIFICATIONS) {
                Log.e("FrameworkNotifications", "Package has already posted " + others + " notifications.  Not showing more.  package="
                        + pkg.packageName);
                return false;
            }
        }
        StatusBarNotification value = new StatusBarNotification(pkg.packageName, pkg.packageName, id, tag, pkg.applicationInfo.uid,
                Process.myPid(), 0, notification, (UserHandle) UserHandle.class.getMethod("of", int.class).invoke(null, Process.myUid() / 100000), System.currentTimeMillis());
        StatusBarNotification before = posted.put(key, value);
        if (before != null && timer != null) timer.removeCallbacksAndMessages(before);
        expires(key, value);
        if (FrameworkNotificationRelay.skipped(notification)) {
            if (relayed.remove(key)) FrameworkNotificationRelay.cancel(pkg.packageName, id, tag);
        } else {
            relayed.add(key);
            FrameworkNotificationRelay.post(pkg.packageName, id, tag, notification, channel.getImportance());
        }
        return true;
    }

    private static boolean ofService(StatusBarNotification value) {
        return (value.getNotification().flags & Notification.FLAG_FOREGROUND_SERVICE) != 0;
    }

    // Takes one notification away, from the desktop too. Returns it, or null.
    private StatusBarNotification take(String key) {
        StatusBarNotification value = posted.remove(key);
        if (value == null) return null;
        if (timer != null) timer.removeCallbacksAndMessages(value);
        if (relayed.remove(key)) FrameworkNotificationRelay.cancel(value.getPackageName(), value.getId(), value.getTag());
        return value;
    }

    // NMS refuses to let an app cancel a foreground service's notification. A group goes with its summary
    // (cancelGroupChildrenLocked). Returns what was taken away.
    private List<StatusBarNotification> cancel(String packageName, String tag, int id) {
        List<StatusBarNotification> gone = new ArrayList<>();
        String key = key(packageName, tag, id);
        StatusBarNotification value = posted.get(key);
        if (value == null || ofService(value)) return gone;
        gone.add(take(key));
        Notification summary = value.getNotification();
        if (summary.getGroup() == null || (summary.flags & Notification.FLAG_GROUP_SUMMARY) == 0) return gone;
        for (Map.Entry<String, StatusBarNotification> each : new ArrayList<>(posted.entrySet())) {
            StatusBarNotification child = each.getValue();
            if (child.getPackageName().equals(packageName) && summary.getGroup().equals(child.getNotification().getGroup())
                    && (child.getNotification().flags & Notification.FLAG_GROUP_SUMMARY) == 0 && !ofService(child))
                gone.add(take(each.getKey()));
        }
        return gone;
    }

    // NMS.deleteNotificationChannel: what was posted to the channel goes with it, and a channel that a foreground service's
    // notification is in can't be deleted.
    private void cancelChannel(String packageName, String channel) {
        for (Map.Entry<String, StatusBarNotification> each : new ArrayList<>(posted.entrySet()))
            if (each.getValue().getPackageName().equals(packageName) && channel.equals(each.getValue().getNotification().getChannelId()))
                take(each.getKey());
    }

    private void keepsService(String packageName, String channel) {
        for (StatusBarNotification each : posted.values())
            if (each.getPackageName().equals(packageName) && ofService(each) && channel.equals(each.getNotification().getChannelId()))
                throw new SecurityException("Not allowed to delete channel " + channel + " with a foreground service");
    }

    // Notification.Builder.setTimeoutAfter (mNotificationTimeoutReceiver): it goes by itself, and the app is told.
    private void expires(String key, StatusBarNotification value) {
        long after = value.getNotification().getTimeoutAfter();
        if (after <= 0) return;
        if (timer == null) timer = new Handler(Looper.getMainLooper());
        timer.postDelayed(() -> {
            List<StatusBarNotification> gone;
            synchronized (this) {
                if (posted.get(key) != value) return;
                gone = cancel(value.getPackageName(), value.getTag(), value.getId());
            }
            for (StatusBarNotification each : gone) {
                PendingIntent told = each.getNotification().deleteIntent;
                try { if (told != null) told.send(); }
                catch (PendingIntent.CanceledException canceled) { }
            }
        }, value, after);
    }

    // What the user did with a notification on the desktop (ProcessHost `poll_task`), as NotificationManagerService handles
    // its shade: a click sends the content intent and takes away only an auto-cancel notification, a button sends its own
    // intent and takes nothing away, and a dismissal sends the delete intent. Runs on the main thread, and never throws: it
    // is the desktop's request, not the app's.
    void fromDesktop(JSONObject answer, FrameworkActivities activities) {
        try {
            String packageName = answer.getString("package"), sent = answer.isNull("tag") ? null : answer.getString("tag");
            String did = answer.getString("action"), key = null;
            int id = answer.getInt("id");
            PendingIntent intent = null;
            boolean opens = false;
            synchronized (this) {
                for (Map.Entry<String, StatusBarNotification> each : posted.entrySet())
                    if (each.getValue().getPackageName().equals(packageName) && each.getValue().getId() == id
                            && Objects.equals(FrameworkNotificationRelay.tag(each.getValue().getTag()), sent)) key = each.getKey();
                if (key == null) return;   // the app took it back meanwhile
                StatusBarNotification value = posted.get(key);
                Notification notification = value.getNotification();
                if (did.equals("dismiss")) {
                    relayed.remove(key);   // the desktop has closed it
                    take(key);
                    intent = notification.deleteIntent;
                } else if (did.equals("open")) {
                    intent = notification.contentIntent;
                    opens = true;   // also for a broadcast or a service, which may start an Activity itself
                    if ((notification.flags & Notification.FLAG_AUTO_CANCEL) != 0) cancel(packageName, value.getTag(), id);
                } else {
                    List<Notification.Action> buttons = FrameworkNotificationRelay.buttons(notification);
                    int index = answer.getInt("index");
                    // An update may have changed the buttons since the desktop drew them.
                    if (index >= buttons.size() || !FrameworkNotificationRelay.label(buttons.get(index)).equals(answer.getString("label")))
                        return;
                    intent = buttons.get(index).actionIntent;
                    opens = intent.isActivity();
                }
            }
            System.out.println("APP_NOTIFICATION_" + did.toUpperCase(java.util.Locale.ROOT));
            if (opens) activities.openFromDesktop(intent, answer.optString("activation", null));
            else if (intent != null) intent.send();
        } catch (Exception failure) {
            System.out.println("APP_NOTIFICATION_ANSWER_FAILED " + failure);
        }
    }

    private void cancelAll(String packageName) {
        if (relayed.removeIf(key -> key.startsWith(packageName + "|"))) FrameworkNotificationRelay.cancelAll(packageName);
        for (Map.Entry<String, StatusBarNotification> each : new ArrayList<>(posted.entrySet()))
            if (each.getValue().getPackageName().equals(packageName) && !ofService(each.getValue())) take(each.getKey());
    }

    // ActiveServices -> NMS for a foreground service's notification (id != 0, no tag). Returns whether it is
    // showing; a notification NMS drops (no channel) does not stop the service from being foreground.
    synchronized boolean postForeground(String packageName, int id, Notification notification) throws Exception {
        PackageInfo pkg = Objects.requireNonNull(packages.processPackage(packageName), "service package");
        foreground.add(key(packageName, null, id));
        return (Boolean) withStore(pkg, file -> post(pkg, null, id, notification, true));
    }

    // cancelForegroundNotificationLocked: the service stopped, or stopped being foreground with STOP_FOREGROUND_REMOVE.
    synchronized void cancelForeground(String packageName, int id) {
        String key = key(packageName, null, id);
        foreground.remove(key);
        take(key);
    }

    // stopForeground() without REMOVE: the notification stays, but is no longer a foreground service's, so the
    // user (and the app) can dismiss it.
    synchronized void detachForeground(String packageName, int id) {
        String key = key(packageName, null, id);
        foreground.remove(key);
        StatusBarNotification value = posted.get(key);
        if (value != null) value.getNotification().flags &= ~Notification.FLAG_FOREGROUND_SERVICE;
    }
}

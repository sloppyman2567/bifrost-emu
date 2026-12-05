// ClipboardService ("clipboard") for user 0 on the default device. Clips live
// in this process; their text is shared with the desktop clipboard: what the app
// copies goes there, and text the desktop offers the focused window becomes the
// app's clip (the host does both only with focus, and not at all with the
// Clipboard setting off). Reads require window focus (clipboardAccessAllowed's
// OP_READ_CLIPBOARD rule for apps), which the play window holds while open.
// AOSP's auto-clear removes a clip
// an hour after it was last written or read. ClipData crosses the local
// Binder by object reference, so it is copied through a Parcel both ways.
import android.content.ClipData;
import android.content.ClipDescription;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;

final class FrameworkClipboard implements FrameworkServices.Call {
    private static final long AUTO_CLEAR_MILLIS = 3600000;  // DEFAULT_CLIPBOARD_TIMEOUT_MILLIS

    private enum Contract {
        setPrimaryClip,
        clearPrimaryClip,
        getPrimaryClip,
        getPrimaryClipDescription,
        hasPrimaryClip,
        hasClipboardText,
        addPrimaryClipChangedListener,
        removePrimaryClipChangedListener
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;
    private final BooleanSupplier focused;
    private final Consumer<String> desktop;  // the app's copied text for the desktop; "" takes it back
    private final Map<IBinder, Object> listeners = new LinkedHashMap<>();
    private ClipData clip;
    private long expires;

    FrameworkClipboard(FrameworkPackages packages, BooleanSupplier focused, Consumer<String> desktop) {
        this.packages = packages; this.focused = focused; this.desktop = desktop;
    }

    void install(FrameworkServices services) throws Exception {
        services.register("clipboard", "android.content.IClipboard", this);
    }

    private static ClipData copy(ClipData value) {
        if (value == null) return null;
        Parcel parcel = Parcel.obtain();
        try {
            value.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            return ClipData.CREATOR.createFromParcel(parcel);
        } finally { parcel.recycle(); }
    }

    // getIntendingUid: the package must be the caller's and the user its own.
    private void caller(Object pkg, Object userId) {
        if (pkg == null || packages.packageUid((String) pkg) != Process.myUid())
            throw new SecurityException("Package " + pkg + " does not belong to " + Process.myUid());
        if ((Integer) userId != 0) throw new SecurityException("Clipboard of another user");
    }

    private ClipData current() {
        if (clip != null && System.currentTimeMillis() >= expires) clip = null;
        return clip;
    }

    private void set(ClipData value) throws Exception {
        clip = value;
        expires = System.currentTimeMillis() + AUTO_CLEAR_MILLIS;
        for (Object listener : listeners.values().toArray()) {
            try { listener.getClass().getMethod("dispatchPrimaryClipChanged").invoke(listener); }
            catch (java.lang.reflect.InvocationTargetException error) {
                if (!(error.getCause() instanceof android.os.RemoteException)) throw error;
            }
        }
    }

    private static void stamp(ClipData value) throws Exception {
        value.getDescription().getClass().getMethod("setTimestamp", long.class)
                .invoke(value.getDescription(), System.currentTimeMillis());
    }

    // The desktop clipboard changed: its text becomes the clip, as a copy in another app would. Never throws, because
    // the launcher's loop calls it.
    synchronized void fromDesktop(String text) {
        try {
            ClipData value = ClipData.newPlainText(null, text);
            stamp(value);
            set(value);
        } catch (Exception error) {
            System.out.println("APP_CLIPBOARD_UNAVAILABLE " + error);
        }
    }

    @Override public synchronized Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("clipboard." + method); }
        switch (contract) {
            case setPrimaryClip: {
                ClipData value = (ClipData) a[0];
                if (value == null || value.getItemCount() <= 0) throw new IllegalArgumentException("No items");
                caller(a[1], a[3]);
                ClipData stored = copy(value);
                stamp(stored);
                set(stored);
                CharSequence text = stored.getItemAt(0).getText();
                if (text != null) desktop.accept(text.toString());
                return null;
            }
            case clearPrimaryClip: caller(a[0], a[2]); set(null); desktop.accept(""); return null;
            case getPrimaryClip: {
                caller(a[0], a[2]);
                if (!focused.getAsBoolean() || current() == null) return null;
                expires = System.currentTimeMillis() + AUTO_CLEAR_MILLIS;
                return copy(clip);
            }
            case getPrimaryClipDescription: {
                caller(a[0], a[2]);
                if (!focused.getAsBoolean() || current() == null) return null;
                return new ClipDescription(clip.getDescription());
            }
            case hasPrimaryClip: caller(a[0], a[2]); return focused.getAsBoolean() && current() != null;
            case hasClipboardText: {
                caller(a[0], a[2]);
                if (!focused.getAsBoolean() || current() == null) return false;
                CharSequence text = clip.getItemAt(0).getText();
                return text != null && text.length() > 0;
            }
            case addPrimaryClipChangedListener: {
                caller(a[1], a[3]);
                IBinder binder = (IBinder) a[0].getClass().getMethod("asBinder").invoke(a[0]);
                if (listeners.size() >= 256 && !listeners.containsKey(binder))
                    throw new IllegalStateException("Clipboard listener limit");
                listeners.put(binder, a[0]);
                return null;
            }
            case removePrimaryClipChangedListener: {
                caller(a[1], a[3]);
                listeners.remove(a[0].getClass().getMethod("asBinder").invoke(a[0]));
                return null;
            }
            // Source attribution and access-notification settings are
            // privileged (SET_CLIP_SOURCE, MANAGE_CLIPBOARD_ACCESS_NOTIFICATION).
            default: throw new UnsupportedOperationException("clipboard." + method);
        }
    }
}

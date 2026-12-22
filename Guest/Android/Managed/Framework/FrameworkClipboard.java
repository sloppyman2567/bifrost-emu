// ClipboardService ("clipboard") for user 0 on the default device. Clips live
// in this process; their text or picture is shared with the desktop clipboard:
// what the app copies goes there (a picture as a PNG, which every desktop program
// reads), and what the desktop offers the focused window becomes the app's clip,
// a picture as a Uri whose bytes are read when the app opens it (the host does
// both only with focus, and not at all with the Clipboard setting off). Reads require window focus (clipboardAccessAllowed's
// OP_READ_CLIPBOARD rule for apps), which the play window holds while open.
// AOSP's auto-clear removes a clip
// an hour after it was last written or read. ClipData crosses the local
// Binder by object reference, so it is copied through a Parcel both ways.
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ContentResolver;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.Uri;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.system.Os;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.function.BooleanSupplier;

final class FrameworkClipboard implements FrameworkServices.Call {
    private static final long AUTO_CLEAR_MILLIS = 3600000;  // DEFAULT_CLIPBOARD_TIMEOUT_MILLIS
    private static final int PICTURE_MAX = 64 << 20;  // BIFROST_WINDOW_CLIPBOARD_IMAGE_MAX

    /** The desktop's clipboard, for the process that has the play window. */
    interface Desktop {
        void text(String text);  // the app's copied text; "" takes the app's copy back
        default void picture(FileDescriptor png) throws Exception { }  // the app's copied picture
    }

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
    private final Desktop desktop;
    private final Map<IBinder, Object> listeners = new LinkedHashMap<>();
    private ClipData clip;
    private long expires;

    FrameworkClipboard(FrameworkPackages packages, BooleanSupplier focused, Desktop desktop) {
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

    // The desktop clipboard changed: its text becomes the clip, as a copy in another app would.
    void fromDesktop(String text) { fromDesktop(ClipData.newPlainText(null, text)); }

    // The desktop clipboard has a picture. `png` reads the one that is there when the app opens the clip's Uri.
    void fromDesktop(FrameworkDesktopFiles.Source png) {
        fromDesktop(new ClipData(new ClipDescription(null, new String[] {"image/png"}),
                new ClipData.Item(FrameworkDesktopFiles.add("clipboard.png", "image/png", -1, png))));
    }

    // Never throws, because the launcher's loop calls it.
    private synchronized void fromDesktop(ClipData value) {
        try {
            stamp(value);
            set(value);
        } catch (Exception error) {
            System.out.println("APP_CLIPBOARD_UNAVAILABLE " + error);
        }
    }

    // Shares the picture behind the clip's Uri. On a worker: the app's provider may need the app's main thread, and a large
    // picture takes a while to convert.
    private void sharePicture(ClipData stored) {
        Uri uri = stored.getItemAt(0).getUri();
        if (uri == null || !ContentResolver.SCHEME_CONTENT.equals(uri.getScheme())) return;
        Thread worker = new Thread(() -> {
            FileDescriptor png = null;
            try {
                Context application = (Context) Class.forName("android.app.ActivityThread").getMethod("currentApplication").invoke(null);
                String type = application.getContentResolver().getType(uri);
                if (type == null ? !stored.getDescription().hasMimeType("image/*") : !type.startsWith("image/")) return;
                png = Os.memfd_create("clipboard", 0);
                writePng(application.getContentResolver(), uri, "image/png".equals(type), png);
                synchronized (this) { if (clip == stored) desktop.picture(png); }  // else the app copied something newer
            } catch (Exception | OutOfMemoryError error) {
                System.out.println("APP_CLIPBOARD_PICTURE_UNAVAILABLE " + error);
            } finally {
                if (png != null) try { Os.close(png); } catch (android.system.ErrnoException ignored) { }
            }
        }, "AsgardClipboard");
        worker.setDaemon(true);
        worker.start();
    }

    private static void writePng(ContentResolver resolver, Uri uri, boolean already, FileDescriptor png) throws IOException {
        try (InputStream in = resolver.openInputStream(uri); OutputStream out = new FileOutputStream(png)) {
            if (in == null) throw new IOException("No picture behind " + uri);
            if (already) {
                byte[] buffer = new byte[65536];
                for (int read, total = 0; (read = in.read(buffer)) > 0; out.write(buffer, 0, read))
                    if ((total += read) > PICTURE_MAX) throw new IOException("The picture is over " + PICTURE_MAX + " bytes");
                return;
            }
            Bitmap picture = BitmapFactory.decodeStream(in);
            if (picture == null) throw new IOException("Android cannot read this picture");
            try { picture.compress(Bitmap.CompressFormat.PNG, 100, out); }
            finally { picture.recycle(); }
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
                if (text != null) desktop.text(text.toString());
                else sharePicture(stored);
                return null;
            }
            case clearPrimaryClip: caller(a[0], a[2]); set(null); desktop.text(""); return null;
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

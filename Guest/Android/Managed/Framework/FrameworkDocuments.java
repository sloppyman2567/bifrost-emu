import android.content.AttributionSource;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.function.BooleanSupplier;
import org.json.JSONObject;

/** A write-only descriptor for the one new host file selected in Asgard. */
final class FrameworkDocuments implements FrameworkServices.Call {
    static final String AUTHORITY = "org.bifrost.linux-export";

    static boolean enabled() {
        return "1".equals(System.getenv("ASGARD_DOCUMENT_EXPORT"));
    }

    static boolean requested(Intent intent) {
        return enabled() && Intent.ACTION_CREATE_DOCUMENT.equals(intent.getAction())
                && intent.hasCategory(Intent.CATEGORY_OPENABLE)
                && intent.getPackage() == null && intent.getComponent() == null && intent.getData() == null;
    }

    static Intent select(Intent request, BooleanSupplier waiting) throws Exception {
        JSONObject reply = FrameworkProcessRuntime.host(new JSONObject().put("operation", "document_begin")
                .put("name", request.getCharSequenceExtra(Intent.EXTRA_TITLE))
                .put("mime", request.getType()));
        String selection = reply.optString("request");
        if (!selection.matches("[0-9a-f]{32}")) return null;
        boolean complete = false;
        try {
            while (waiting.getAsBoolean()) {
                reply = FrameworkProcessRuntime.host(request("document_poll", selection));
                if (reply.optBoolean("pending")) {
                    Thread.sleep(100);
                    continue;
                }
                complete = true;
                String id = reply.optString("id");
                if (!id.matches("[0-9a-f]{32}")) return null;
                Uri uri = new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath("document").appendPath(id).build();
                return new Intent().setData(uri).addFlags(Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            }
            return null;
        } finally {
            if (!complete) {
                try { action("document_abandon", selection); }
                catch (Exception ignored) { } // Session exit also revokes the pending selection.
            }
        }
    }

    static void abandon(Intent result) {
        try { action("document_cancel", key(result.getData())); }
        catch (Exception ignored) { } // End of the app/host session also revokes the grant.
    }

    private static String key(Uri uri) {
        if (uri == null || !uri.toString().matches("content://org\\.bifrost\\.linux-export/document/[0-9a-f]{32}"))
            throw new SecurityException("Unknown document grant");
        return uri.getLastPathSegment();
    }

    private static JSONObject request(String operation, String key) throws Exception {
        return new JSONObject().put("operation", operation).put("id", key);
    }

    private static void action(String operation, String key) throws Exception {
        FrameworkProcessRuntime.host(request(operation, key));
    }

    private static void commit(String key) throws IOException {
        try {
            String status = FrameworkProcessRuntime.host(request("document_commit", key)).optString("status");
            long deadline = android.os.SystemClock.elapsedRealtime() + 8000;
            while (("staging".equals(status) || "finalizing".equals(status))
                    && android.os.SystemClock.elapsedRealtime() < deadline) {
                Thread.sleep(80);
                status = FrameworkProcessRuntime.host(request("document_poll_commit", key)).optString("status");
            }
            if ("staging".equals(status) || "finalizing".equals(status))
                status = FrameworkProcessRuntime.host(request("document_cancel_commit", key)).optString("status");
            if ("saved".equals(status)) return;
            if ("finalizing".equals(status))
                throw new IOException("The save is still finishing on Linux; check the selected folder");
            throw new IOException("The document could not be saved");
        } catch (IOException error) {
            throw error;
        } catch (Exception error) {
            throw new IOException("The Linux save result is unknown; check the selected folder");
        }
    }

    @Override public String[] methods() {
        return new String[]{"openFile", "openAssetFile", "openTypedAssetFile", "createCancellationSignal"};
    }

    @Override public Object invoke(String method, Object[] args) throws Exception {
        if ("createCancellationSignal".equals(method))
            return Class.forName("android.os.CancellationSignal").getMethod("createTransport").invoke(null);
        if (!enabled() || !(args[0] instanceof AttributionSource)
                || ((AttributionSource) args[0]).getUid() != Process.myUid())
            throw new SecurityException("Foreign document caller");
        if ("openTypedAssetFile".equals(method)) throw new FileNotFoundException("The export cannot be read");
        String key = key((Uri) args[1]), mode = (String) args[2];
        if (!"w".equals(mode) && !"wt".equals(mode))
            throw new FileNotFoundException("The export is writable once; it cannot be read or appended");
        ParcelFileDescriptor fd;
        try { fd = FrameworkProcessRuntime.hostDescriptor(request("document_open", key)); }
        catch (Exception error) { throw new FileNotFoundException("The document grant is no longer available"); }
        ParcelFileDescriptor stream = new ParcelFileDescriptor(fd) {
            private boolean closed;

            @Override public synchronized void close() throws IOException {
                if (closed) return;
                closed = true;
                super.close();
                commit(key);
            }
        };
        if ("openFile".equals(method)) return stream;
        if ("openAssetFile".equals(method))
            return new AssetFileDescriptor(stream, 0, AssetFileDescriptor.UNKNOWN_LENGTH);
        throw new UnsupportedOperationException(method);
    }
}

// Files the desktop hands to the app, served as content Uris by one private provider ("org.bifrost.desktop"): what the user
// chooses in the desktop's file window, which answers Android's photo picker (ACTION_PICK_IMAGES), ACTION_GET_CONTENT,
// ACTION_OPEN_DOCUMENT and a gallery's ACTION_PICK, also inside a chooser, and a picture on the desktop's clipboard
// (FrameworkClipboard). For a picked file the supervisor (android_document_import.py) opens
// the window and keeps a private copy of each file, so the app never sees a host path and cannot change the original.
// The results have the shape of Android 15's MediaProvider PickerResult and DocumentsUI's ActionHandler. The files are
// readable while the process runs, and only in it.
import android.content.AttributionSource;
import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.content.pm.ResolveInfo;
import android.content.res.AssetFileDescriptor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import java.io.FileNotFoundException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.function.BooleanSupplier;
import org.json.JSONArray;
import org.json.JSONObject;

final class FrameworkDesktopFiles implements FrameworkServices.Call {
    static final String AUTHORITY = "org.bifrost.desktop";
    // The Activity the package manager names for a picker request: DocumentsUI's, which every device has.
    private static final ComponentName PICKER =
            new ComponentName("com.android.documentsui", "com.android.documentsui.picker.PickActivity");
    private static final int MAX_FILES = 100;      // MediaStore.getPickImagesMaxLimit()
    private static final int REMEMBERED = 1000;

    interface Source { ParcelFileDescriptor open() throws Exception; }

    private static final class Held {
        final String name, type;
        final long size;
        final Source source;
        Held(String name, String type, long size, Source source) {
            this.name = name; this.type = type; this.size = size; this.source = source;
        }
    }

    private static final Map<String, Held> files = new LinkedHashMap<String, Held>() {
        @Override protected boolean removeEldestEntry(Map.Entry<String, Held> eldest) { return size() > REMEMBERED; }
    };

    /** A readable file for the app; `source` opens it anew for each reader. */
    static Uri add(String name, String type, long size, Source source) {
        String id = UUID.randomUUID().toString();
        synchronized (files) { files.put(id, new Held(name, type, size, source)); }
        return new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath("file").appendPath(id).build();
    }

    private static Held find(Uri uri) {
        if (uri == null || !AUTHORITY.equals(uri.getAuthority()) || uri.getPathSegments().size() != 2) return null;
        synchronized (files) { return files.get(uri.getLastPathSegment()); }
    }

    /** Whether the app holds this file, whose permission it may then keep (takePersistableUriPermission). */
    static boolean holds(Uri uri) { return find(uri) != null; }

    /** What a picker Intent asks for. */
    static final class Request {
        final String action;
        final List<String> types;
        final int maximum;  // 0: an invalid count, which the photo picker answers with RESULT_CANCELED
        Request(String action, List<String> types, int maximum) {
            this.action = action; this.types = types; this.maximum = maximum;
        }
    }

    /** The picker request in `intent`, or null when it asks for something else or for another app's picker. */
    static Request request(Intent intent) {
        if (Intent.ACTION_CHOOSER.equals(intent.getAction()) && intent.getComponent() == null) {
            Intent target = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            return target == null || Intent.ACTION_CHOOSER.equals(target.getAction()) ? null : request(target);
        }
        if (intent.getPackage() != null || intent.getComponent() != null && !PICKER.equals(intent.getComponent()))
            return null;
        String action = intent.getAction();
        if (MediaStore.ACTION_PICK_IMAGES.equals(action)) {
            int maximum = 1;
            if (intent.hasExtra(MediaStore.EXTRA_PICK_IMAGES_MAX)) {
                maximum = intent.getIntExtra(MediaStore.EXTRA_PICK_IMAGES_MAX, 0);
                if (maximum <= 1 || maximum > MAX_FILES) maximum = 0;
            }
            return new Request(action, types(intent, "image/*", "video/*"), maximum);
        }
        if (Intent.ACTION_GET_CONTENT.equals(action) || Intent.ACTION_OPEN_DOCUMENT.equals(action))
            return new Request(action, types(intent, "*/*"),
                    intent.getBooleanExtra(Intent.EXTRA_ALLOW_MULTIPLE, false) ? MAX_FILES : 1);
        if (Intent.ACTION_PICK.equals(action)) {
            // A gallery: "image/*", "vnd.android.cursor.dir/image", or MediaStore's own collection as the data.
            String asked = intent.getType() != null ? intent.getType() : intent.getData() != null
                    && MediaStore.AUTHORITY.equals(intent.getData().getAuthority()) ? intent.getData().getPath() : "";
            for (String kind : new String[] {"image", "video", "audio"})
                if (asked.startsWith(kind + "/") || asked.endsWith("dir/" + kind) || asked.contains("/" + kind))
                    return new Request(action, Collections.singletonList(kind + "/*"),
                            intent.getBooleanExtra(Intent.EXTRA_ALLOW_MULTIPLE, false) ? MAX_FILES : 1);
        }
        return null;
    }

    private static List<String> types(Intent intent, String... any) {
        String[] listed = intent.getStringArrayExtra(Intent.EXTRA_MIME_TYPES);
        List<String> types = new ArrayList<>();
        for (String type : listed != null && listed.length > 0 ? listed : new String[] {intent.getType()})
            if (type != null && type.matches("[\\w*][\\w!#$&^.+*-]{0,59}/[\\w*][\\w!#$&^.+*-]{0,59}") && types.size() < 50) types.add(type);
        return types.isEmpty() ? Arrays.asList(any) : types;
    }

    /** The package manager's answer for a picker request no installed app handles. */
    static ResolveInfo resolve(Intent intent) {
        if (request(intent) == null) return null;
        ResolveInfo result = new ResolveInfo();
        result.activityInfo = new ActivityInfo();
        result.activityInfo.packageName = PICKER.getPackageName();
        result.activityInfo.name = PICKER.getClassName();
        result.activityInfo.exported = true;
        result.activityInfo.nonLocalizedLabel = result.nonLocalizedLabel = "Files";
        result.activityInfo.applicationInfo = new ApplicationInfo();
        result.activityInfo.applicationInfo.packageName = PICKER.getPackageName();
        result.activityInfo.applicationInfo.flags = ApplicationInfo.FLAG_SYSTEM;
        result.isDefault = true;
        return result;
    }

    /** Waits for the user's choice, off the main thread: the result Intent, or null after Cancel. */
    static Intent pick(Request request, BooleanSupplier waiting) throws Exception {
        if (request.maximum == 0) return null;
        String key = FrameworkProcessRuntime.host(new JSONObject().put("operation", "import_begin")
                .put("types", new JSONArray(request.types)).put("maximum", request.maximum)).optString("request");
        if (key.isEmpty()) return null;
        while (waiting.getAsBoolean()) {
            JSONObject reply = FrameworkProcessRuntime.host(operation("import_poll", key));
            if (reply.optBoolean("pending")) { Thread.sleep(100); continue; }
            if (reply.has("failure")) System.out.println("APP_FILE_PICK_FAILED " + reply.getString("failure"));
            List<Uri> uris = new ArrayList<>();
            for (int i = 0; i < reply.getInt("files"); i++) {
                final int index = i;
                JSONObject file = FrameworkProcessRuntime.host(operation("import_describe", key).put("index", index));
                uris.add(add(file.getString("name"), file.getString("mime"), file.getLong("size"),
                        () -> FrameworkProcessRuntime.hostDescriptor(operation("import_open", key).put("index", index))));
            }
            System.out.println("APP_FILES_PICKED " + uris.size());
            return uris.isEmpty() ? null : result(request, uris);
        }
        FrameworkProcessRuntime.host(operation("import_abandon", key));
        return null;
    }

    private static JSONObject operation(String name, String key) throws Exception {
        return new JSONObject().put("operation", name).put("id", key);
    }

    // PickerResult.getPickerResponseIntent for the photo picker, ActionHandler.onPickFinished for the others.
    private static Intent result(Request request, List<Uri> uris) {
        boolean photos = MediaStore.ACTION_PICK_IMAGES.equals(request.action);
        Intent result = new Intent().addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        if (photos ? request.maximum == 1 : uris.size() == 1) result.setData(uris.get(0));
        if (photos || uris.size() > 1) {
            String[] types = photos ? new String[] {"image/*", "video/*"} : request.types.toArray(new String[0]);
            ClipData clip = new ClipData(new ClipDescription(null, types), new ClipData.Item(uris.get(0)));
            for (Uri uri : uris.subList(1, uris.size())) clip.addItem(new ClipData.Item(uri));
            result.setClipData(clip);
        }
        if (photos || Intent.ACTION_OPEN_DOCUMENT.equals(request.action))
            result.addFlags(Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        return result;
    }

    private enum Contract {
        query, getType, getTypeAsync, getTypeAnonymousAsync, getStreamTypes, canonicalizeAsync, uncanonicalizeAsync,
        openFile, openAssetFile, openTypedAssetFile, createCancellationSignal, insert, update, delete, call, refresh
    }

    @Override public String[] methods() { return FrameworkMediaStore.names(Contract.values()); }

    @Override public Object invoke(String method, Object[] a) throws Exception {
        Contract call;
        try { call = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException(AUTHORITY + "." + method); }
        if (call == Contract.createCancellationSignal)
            return Class.forName("android.os.CancellationSignal").getMethod("createTransport").invoke(null);
        Uri uri = null;
        for (Object argument : a) {
            if (argument instanceof AttributionSource && ((AttributionSource) argument).getUid() != Process.myUid())
                throw new SecurityException("Foreign desktop file caller");
            if (argument instanceof Uri && uri == null) uri = (Uri) argument;
        }
        Held file = find(uri);
        switch (call) {
            case query: return file == null ? null : row(file, (String[]) a[2]);
            case getType: return file == null ? null : file.type;
            case getTypeAsync: case getTypeAnonymousAsync:
                return FrameworkMediaStore.reply(a[a.length - 1], true, () -> file == null ? null : file.type);
            case canonicalizeAsync: case uncanonicalizeAsync:
                return FrameworkMediaStore.reply(a[a.length - 1], false, () -> null);
            case getStreamTypes: {
                Object filter = a[a.length - 1];
                return file != null && filter instanceof String && ClipDescription.compareMimeTypes(file.type, (String) filter)
                        ? new String[] {file.type} : null;
            }
            case openFile: return open(file, uri, (String) a[2]);
            case openAssetFile: return asset(open(file, uri, (String) a[2]));
            case openTypedAssetFile:
                if (file != null && !ClipDescription.compareMimeTypes(file.type, (String) a[2]))
                    throw new FileNotFoundException("Can't open " + uri + " as type " + a[2]);
                return asset(open(file, uri, "r"));
            case update: case delete: return 0;
            case refresh: return false;
            case call: return null;
            default: throw new UnsupportedOperationException("The desktop's files are read-only");
        }
    }

    // The columns of OpenableColumns and MediaStore this provider knows; any other one is null.
    private static MatrixCursor row(Held file, String[] projection) {
        String[] columns = projection != null ? projection
                : new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE, MediaStore.MediaColumns.MIME_TYPE};
        Object[] row = new Object[columns.length];
        for (int i = 0; i < columns.length; i++) {
            if (columns[i].equals(OpenableColumns.DISPLAY_NAME)) row[i] = file.name;
            else if (columns[i].equals(OpenableColumns.SIZE)) row[i] = file.size < 0 ? null : file.size;
            else if (columns[i].equals(MediaStore.MediaColumns.MIME_TYPE)) row[i] = file.type;
        }
        MatrixCursor cursor = new MatrixCursor(columns, 1);
        cursor.addRow(row);
        return cursor;
    }

    // As ContentProvider.openAssetFile: with a declared length, openFileDescriptor refuses it as "Not a whole file".
    private static AssetFileDescriptor asset(ParcelFileDescriptor descriptor) {
        return new AssetFileDescriptor(descriptor, 0, AssetFileDescriptor.UNKNOWN_LENGTH);
    }

    private static ParcelFileDescriptor open(Held file, Uri uri, String mode) throws FileNotFoundException {
        if (file == null) throw new FileNotFoundException("No desktop file " + uri);
        if (!"r".equals(mode)) throw new FileNotFoundException("The desktop's files are read-only: " + uri);
        try {
            return file.source.open();
        } catch (Exception error) {
            throw (FileNotFoundException) new FileNotFoundException("The desktop file is no longer available").initCause(error);
        }
    }
}

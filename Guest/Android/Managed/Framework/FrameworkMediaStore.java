// The "media" provider's images and downloads collections (MediaStore.Images and MediaStore.Downloads,
// content://media/{external,external_primary}/{images/media,downloads}) for the app's own process, as Android 15's
// MediaProvider answers an app that saves a picture or a download: insert creates the file under DCIM/ or Pictures/, or
// under Download/, in the app's shared storage (/storage/emulated/0), named as FileUtils.splitFileName and
// buildUniqueFile name it, and returns the item's Uri; the app writes it through openAssetFile/openFile; an item is
// published when its IS_PENDING is cleared, or, inserted without IS_PENDING, when a writable descriptor of it closes.
// Publishing asks the supervisor (`publish_media`) to hard-link the finished file into the host's shared folder
// (~/Bifrost/Pictures/<app>/, ~/Bifrost/Downloads/<app>/), or to copy it there; deleting the item takes the linked file away
// there too (`remove_media`). A collection answers one search, by display name. The files of earlier launches are items as
// well: an item's id is its file's inode number, the same in every process and launch.
//
// Everything else (other collections, other selections, extras, unknown columns, renames, call, batch
// operations) is answered exactly as ContentResolver answers when no "media" provider exists, which is what every app
// saw before this provider: ad SDKs ask for other collections and survive a missing provider, so a strict refusal here
// would end them. Those requests log SERVICE_CALL_UNSUPPORTED media <call>.
import android.content.AttributionSource;
import android.content.ClipDescription;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.MediaStore;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.webkit.MimeTypeMap;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.regex.Pattern;
import org.json.JSONObject;

final class FrameworkMediaStore implements FrameworkServices.Call {
    private enum Contract {
        insert, update, delete, query, getType, getTypeAsync, getTypeAnonymousAsync, canonicalizeAsync,
        uncanonicalizeAsync, openFile, openAssetFile, openTypedAssetFile, createCancellationSignal
    }

    static final String AUTHORITY = "media";
    private static final File STORAGE = new File("/storage/emulated/0");
    // The supervisor answers when the copy is done, and a download can be gigabytes on a slow disk.
    private static final int PUBLISH_TIMEOUT_MS = 10 * 60 * 1000;
    // ContentResolver.MIME_TYPE_DEFAULT: a file of no known type.
    private static final String UNKNOWN_TYPE = "application/octet-stream";

    // A collection's path after the volume, its MIME type and MediaProvider's allowed primary directories for it; the
    // first is where an insert without RELATIVE_PATH goes.
    private enum Collection {
        IMAGES("images/media", MediaStore.Images.Media.CONTENT_TYPE, "Pictures", "DCIM"),
        DOWNLOADS("downloads", MediaStore.Downloads.CONTENT_TYPE, "Download");

        final List<String> path, directories;
        final String type;
        Collection(String path, String type, String... directories) {
            this.path = Arrays.asList(path.split("/")); this.type = type; this.directories = Arrays.asList(directories);
        }
    }

    private static final Set<String> VOLUMES = new HashSet<>(Arrays.asList(MediaStore.VOLUME_EXTERNAL,
            MediaStore.VOLUME_EXTERNAL_PRIMARY));
    // Provider-owned columns: an app's value is replaced, as MediaProvider recomputes them.
    private static final Set<String> OWNED = new HashSet<>(Arrays.asList(MediaStore.MediaColumns._ID,
            MediaStore.MediaColumns.SIZE, MediaStore.MediaColumns.DATE_ADDED, MediaStore.MediaColumns.DATE_MODIFIED,
            MediaStore.MediaColumns.VOLUME_NAME, MediaStore.MediaColumns.OWNER_PACKAGE_NAME));
    // Descriptive columns an app may set; they are kept and returned, and change nothing on disk.
    private static final Set<String> METADATA = metadataColumns();

    private final Map<Long, Item> items = new HashMap<>();
    // The one search of a collection that is answered: how Firefox looks up a download it saved.
    private static final Pattern BY_NAME = Pattern.compile("\\s*" + MediaStore.MediaColumns.DISPLAY_NAME + "\\s*=\\s*\\?\\s*");
    private static final int MAX_DEPTH = 8;   // folders below a primary directory that are searched for files

    private static final class Item {
        final long id;
        final Collection collection;
        final String volume, displayName, mimeType, relativePath, owner;
        final File file;
        long added = System.currentTimeMillis() / 1000;
        final Map<String, Object> metadata = new HashMap<>();
        boolean pending, published;
        Long expires;
        Item(long id, Collection collection, String volume, File file, String displayName, String mimeType,
                String relativePath, String owner) {
            this.id = id; this.collection = collection; this.volume = volume; this.file = file; this.displayName = displayName;
            this.mimeType = mimeType; this.relativePath = relativePath; this.owner = owner;
        }
    }

    // A request this provider does not model; invoke answers it as a missing provider would.
    private static final class Unmodelled extends RuntimeException {
        Unmodelled(String detail) { super(detail, null, false, false); }
    }

    private static volatile FrameworkMediaStore installed;

    FrameworkMediaStore() { installed = this; }

    // The file of a saved item that the app asks another app to show (ACTION_VIEW of its content Uri), or null.
    static File shown(Intent intent) {
        Uri uri = intent.getData();
        FrameworkMediaStore media = installed;
        if (media == null || uri == null || !Intent.ACTION_VIEW.equals(intent.getAction()) || intent.getComponent() != null
                || intent.getPackage() != null) return null;
        synchronized (media) {
            Item item = media.find(uri);
            return item != null && item.published && item.file.exists() ? item.file : null;
        }
    }

    @Override public String[] methods() { return names(Contract.values()); }

    @Override public Object invoke(String method, Object[] a) throws Exception {
        Object[] arguments = a == null ? new Object[0] : a;
        Uri found = null;
        for (Object argument : arguments) if (argument instanceof Uri) { found = (Uri) argument; break; }
        final Uri uri = found;
        Contract call = null;
        try { call = Contract.valueOf(method); } catch (IllegalArgumentException other) { }
        try {
            if (call == null) throw new Unmodelled(method);
            if (call == Contract.createCancellationSignal)
                return Class.forName("android.os.CancellationSignal").getMethod("createTransport").invoke(null);
            if (call == Contract.getTypeAnonymousAsync) return reply(arguments[1], true, () -> type(uri));
            // The deprecated overloads without an AttributionSource come here too; ContentResolver does not use them.
            if (!(arguments[0] instanceof AttributionSource) || uri == null || collection(uri) == null)
                throw new Unmodelled(method + (uri == null ? "" : " " + uri.getPath()));
            AttributionSource caller = (AttributionSource) arguments[0];
            if (caller.getUid() != Process.myUid()) throw new SecurityException("Foreign media caller");
            switch (call) {
                case insert: return insert(uri, (ContentValues) arguments[2], (Bundle) arguments[3],
                        caller.getPackageName());
                case update: return update(uri, (ContentValues) arguments[2], (Bundle) arguments[3]);
                case delete: return delete(uri, (Bundle) arguments[2]);
                case query: return isCollection(uri)
                        ? search(uri, (String[]) arguments[2], (Bundle) arguments[3], caller.getPackageName())
                        : query(uri, (String[]) arguments[2], (Bundle) arguments[3]);
                case getType: return type(uri);
                case getTypeAsync: return reply(arguments[2], true, () -> type(uri));
                // MediaProvider has canonical forms; without one, ContentResolver.canonicalize answers null.
                case canonicalizeAsync: case uncanonicalizeAsync:
                    return reply(arguments[2], false, () -> null);
                case openFile: return open(uri, (String) arguments[2]);
                case openAssetFile:
                    return new AssetFileDescriptor(open(uri, (String) arguments[2]), 0, AssetFileDescriptor.UNKNOWN_LENGTH);
                case openTypedAssetFile: {
                    Item item;
                    synchronized (this) { item = item(uri, "openTypedAssetFile"); }
                    if (!ClipDescription.compareMimeTypes(item.mimeType, (String) arguments[2]))
                        throw new FileNotFoundException("Can't open " + uri + " as type " + arguments[2]);
                    return new AssetFileDescriptor(open(uri, "r"), 0, AssetFileDescriptor.UNKNOWN_LENGTH);
                }
                default: throw new Unmodelled(method);
            }
        } catch (Unmodelled unmodelled) {
            return absent(method, uri, arguments, unmodelled.getMessage());
        }
    }

    // ContentResolver's answer when acquireProvider finds no provider for the authority (Android 15).
    private static Object absent(String method, Uri uri, Object[] arguments, String detail) throws Exception {
        FrameworkServices.unsupported(AUTHORITY, detail);
        switch (method) {
            case "query": case "getType": case "canonicalize": case "uncanonicalize": case "getStreamTypes":
                return null;
            case "getTypeAsync": case "getTypeAnonymousAsync": case "canonicalizeAsync": case "uncanonicalizeAsync":
                return reply(arguments[arguments.length - 1], method.startsWith("getType"), () -> null);
            case "refresh": return false;
            case "openFile": case "openAssetFile": case "openTypedAssetFile":
                throw new FileNotFoundException("No content provider: " + uri);
            case "call": case "applyBatch": throw new IllegalArgumentException("Unknown authority " + AUTHORITY);
            default: throw new IllegalArgumentException("Unknown URL " + uri);
        }
    }

    interface Answer { Object get() throws Exception; }

    // ContentProvider.Transport's async replies: the result, or the exception, in one Bundle. RemoteCallback and
    // ParcelableException are hidden, so they are reached by reflection.
    static Object reply(Object callback, boolean string, Answer answer) throws Exception {
        Bundle result = new Bundle();
        try {
            Object value = answer.get();
            if (string) result.putString(callbackKey("REMOTE_CALLBACK_RESULT"), (String) value);
            else result.putParcelable(callbackKey("REMOTE_CALLBACK_RESULT"), (Uri) value);
        } catch (Unmodelled unmodelled) {
            throw unmodelled;
        } catch (Exception error) {
            result.putParcelable(callbackKey("REMOTE_CALLBACK_ERROR"), (android.os.Parcelable) Class
                    .forName("android.os.ParcelableException").getConstructor(Throwable.class).newInstance(error));
        }
        Class.forName("android.os.RemoteCallback").getMethod("sendResult", Bundle.class).invoke(callback, result);
        return null;
    }

    private static String callbackKey(String name) throws ReflectiveOperationException {
        return (String) ContentResolver.class.getField(name).get(null);
    }

    private synchronized Uri insert(Uri uri, ContentValues values, Bundle extras, String owner) throws IOException {
        if (!isCollection(uri)) throw new Unmodelled("insert " + uri.getPath());
        if (extras != null && !extras.isEmpty()) throw new Unmodelled("insert extras");
        ContentValues own = values == null ? new ContentValues() : values;
        Map<String, Object> metadata = new HashMap<>();
        for (String key : own.keySet()) {
            if (METADATA.contains(key)) metadata.put(key, own.get(key));
            else if (!OWNED.contains(key) && !isInsertColumn(key)) throw new Unmodelled("insert column " + key);
        }
        String displayName = own.getAsString(MediaStore.MediaColumns.DISPLAY_NAME);
        if (displayName == null || displayName.isEmpty()) displayName = String.valueOf(System.currentTimeMillis());
        displayName = displayName.replace('/', '_').replace('\0', '_');
        Collection collection = collection(uri);
        String mimeType = own.getAsString(MediaStore.MediaColumns.MIME_TYPE);
        if (mimeType == null) mimeType = mimeFromName(displayName);
        if (mimeType == null && collection == Collection.DOWNLOADS) mimeType = UNKNOWN_TYPE;
        if (collection == Collection.IMAGES && (mimeType == null || !mimeType.startsWith("image/")))
            throw new IllegalArgumentException("MIME type " + mimeType + " cannot be inserted into " + uri
                    + "; expected MIME type under image/*");
        String relativePath = relativePath(own.getAsString(MediaStore.MediaColumns.RELATIVE_PATH), uri, collection);
        File directory = new File(STORAGE, relativePath);
        if (!directory.isDirectory() && !directory.mkdirs())
            throw new IllegalStateException("Failed to create directory " + directory);
        File file = uniqueFile(directory, displayName, mimeType);
        String volume = uri.getPathSegments().get(0);
        Item item = new Item(inode(file), collection, volume, file, file.getName(), mimeType, relativePath, owner);
        Integer pending = own.getAsInteger(MediaStore.MediaColumns.IS_PENDING);
        item.pending = pending != null && pending != 0;
        item.expires = own.getAsLong(MediaStore.MediaColumns.DATE_EXPIRES);
        item.metadata.putAll(metadata);
        items.put(item.id, item);
        return itemUri(item);
    }

    private int update(Uri uri, ContentValues values, Bundle extras) {
        Item item;
        boolean publish = false;
        synchronized (this) {
            item = item(uri, "update");
            if (extras != null && !extras.isEmpty()) throw new Unmodelled("update extras");
            for (String key : values.keySet())
                if (!key.equals(MediaStore.MediaColumns.IS_PENDING) && !key.equals(MediaStore.MediaColumns.DATE_EXPIRES)
                        && !METADATA.contains(key) && !OWNED.contains(key))
                    throw new Unmodelled("update column " + key);
            for (String key : values.keySet()) {
                if (key.equals(MediaStore.MediaColumns.IS_PENDING)) {
                    Integer pending = values.getAsInteger(key);
                    boolean now = pending != null && pending != 0;
                    publish = item.pending && !now;
                    item.pending = now;
                } else if (key.equals(MediaStore.MediaColumns.DATE_EXPIRES)) {
                    item.expires = values.getAsLong(key);
                } else if (METADATA.contains(key)) {
                    item.metadata.put(key, values.get(key));
                }
            }
        }
        if (publish) publish(item);
        return 1;
    }

    private int delete(Uri uri, Bundle extras) {
        Item item;
        synchronized (this) {
            item = item(uri, "delete");
            if (extras != null && !extras.isEmpty()) throw new Unmodelled("delete extras");
            items.remove(item.id);
        }
        // First, while the app's file still says which one is meant. An app has one file on a phone, so it goes everywhere.
        if (item.published) {
            try {
                JSONObject response = FrameworkProcessRuntime.host(new JSONObject().put("operation", "remove_media")
                        .put("path", item.file.getPath()));
                System.out.println("APP_MEDIA_REMOVED " + response.optInt("removed"));
            } catch (Exception error) {
                System.out.println("APP_MEDIA_REMOVE_FAILED " + item.displayName + ": " + error.getMessage());
            }
        }
        item.file.delete();
        return 1;
    }

    private static long inode(File file) throws IOException {
        try { return Os.stat(file.getPath()).st_ino; }
        catch (ErrnoException error) { throw new IOException(error); }
    }

    // The collection's files that no item of this process stands for: from an earlier launch, or saved without the provider.
    private void adopt(Collection collection, String volume, String owner) {
        items.values().removeIf(item -> !item.file.exists());
        for (String directory : collection.directories) adopt(collection, volume, owner, new File(STORAGE, directory), directory + "/", 0);
    }

    private void adopt(Collection collection, String volume, String owner, File directory, String relativePath, int depth) {
        File[] files = directory.listFiles();
        if (files == null) return;
        for (File file : files) {
            String name = file.getName();
            if (name.startsWith(".")) continue;
            try {
                StructStat stat = Os.lstat(file.getPath());
                if (OsConstants.S_ISDIR(stat.st_mode) && depth < MAX_DEPTH)
                    adopt(collection, volume, owner, file, relativePath + name + "/", depth + 1);
                if (!OsConstants.S_ISREG(stat.st_mode) || items.containsKey(stat.st_ino)) continue;
                String mimeType = mimeFromName(name);
                if (mimeType == null) mimeType = UNKNOWN_TYPE;
                if (collection == Collection.IMAGES && !mimeType.startsWith("image/")) continue;
                Item item = new Item(stat.st_ino, collection, volume, file, name, mimeType, relativePath, owner);
                item.added = stat.st_mtime;
                item.published = true;     // when it was saved, if at all: what is written to it now shows on both sides
                items.put(item.id, item);
            } catch (ErrnoException gone) { }
        }
    }

    // The items of a collection with one display name. A pending one is left out unless the app asks for it (MATCH_DEFAULT).
    private synchronized MatrixCursor search(Uri uri, String[] projection, Bundle queryArgs, String owner) {
        Bundle left = queryArgs == null ? new Bundle() : new Bundle(queryArgs);
        String selection = left.getString(ContentResolver.QUERY_ARG_SQL_SELECTION);
        String[] arguments = left.getStringArray(ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS);
        int pending = left.getInt(MediaStore.QUERY_ARG_MATCH_PENDING, MediaStore.MATCH_DEFAULT);
        for (String known : new String[] {ContentResolver.QUERY_ARG_SQL_SELECTION, ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS,
                MediaStore.QUERY_ARG_MATCH_PENDING}) left.remove(known);
        if (!left.isEmpty() || selection == null || !BY_NAME.matcher(selection).matches() || arguments == null || arguments.length != 1)
            throw new Unmodelled("query " + uri.getPath());
        Collection collection = collection(uri);
        adopt(collection, uri.getPathSegments().get(0), owner);
        String[] columns = columns(projection);
        MatrixCursor cursor = new MatrixCursor(columns);
        for (Item item : items.values())
            if (item.collection == collection && item.displayName.equals(arguments[0])
                    && (item.pending ? pending == MediaStore.MATCH_INCLUDE || pending == MediaStore.MATCH_ONLY : pending != MediaStore.MATCH_ONLY))
                cursor.addRow(row(item, columns));
        return cursor;
    }

    private static String[] columns(String[] projection) {
        return projection != null ? projection : new String[] {
                MediaStore.MediaColumns._ID, MediaStore.MediaColumns.DISPLAY_NAME, MediaStore.MediaColumns.MIME_TYPE,
                MediaStore.MediaColumns.RELATIVE_PATH, MediaStore.MediaColumns.IS_PENDING,
                MediaStore.MediaColumns.SIZE, MediaStore.MediaColumns.DATE_ADDED,
                MediaStore.MediaColumns.DATE_MODIFIED, MediaStore.MediaColumns.VOLUME_NAME };
    }

    private Object[] row(Item item, String[] columns) {
        Object[] row = new Object[columns.length];
        for (int i = 0; i < columns.length; i++) row[i] = column(item, columns[i]);
        return row;
    }

    private MatrixCursor query(Uri uri, String[] projection, Bundle queryArgs) {
        Item item;
        synchronized (this) {
            item = item(uri, "query");
            if (queryArgs != null && !queryArgs.isEmpty()) throw new Unmodelled("query arguments");
        }
        String[] columns = columns(projection);
        MatrixCursor cursor = new MatrixCursor(columns, 1);
        synchronized (this) { cursor.addRow(row(item, columns)); }
        return cursor;
    }

    private Object column(Item item, String name) {
        switch (name) {
            case MediaStore.MediaColumns._ID: return item.id;
            case MediaStore.MediaColumns.DISPLAY_NAME: return item.displayName;
            case MediaStore.MediaColumns.MIME_TYPE: return item.mimeType;
            case MediaStore.MediaColumns.RELATIVE_PATH: return item.relativePath;
            case MediaStore.MediaColumns.IS_PENDING: return item.pending ? 1 : 0;
            case MediaStore.MediaColumns.DATE_EXPIRES: return item.expires;
            case MediaStore.MediaColumns.SIZE: return item.file.length();
            case MediaStore.MediaColumns.DATE_ADDED: return item.added;
            case MediaStore.MediaColumns.DATE_MODIFIED: return item.file.lastModified() / 1000;
            case MediaStore.MediaColumns.VOLUME_NAME: return MediaStore.VOLUME_EXTERNAL_PRIMARY;
            case MediaStore.MediaColumns.OWNER_PACKAGE_NAME: return item.owner;
            case MediaStore.MediaColumns.DATA: return item.file.getPath();
        }
        if (METADATA.contains(name)) return item.metadata.get(name);
        throw new IllegalArgumentException("Invalid column " + name);
    }

    private synchronized String type(Uri uri) {
        if (uri == null || collection(uri) == null) throw new Unmodelled("getType " + (uri == null ? "" : uri.getPath()));
        if (isCollection(uri)) return collection(uri).type;
        Item item = find(uri);
        return item == null ? null : item.mimeType;
    }

    private ParcelFileDescriptor open(Uri uri, String mode) throws FileNotFoundException {
        Item item;
        synchronized (this) { item = item(uri, "open"); }
        int flags = ParcelFileDescriptor.parseMode(mode);
        ParcelFileDescriptor descriptor = ParcelFileDescriptor.open(item.file, flags);
        // MODE_READ_WRITE includes the write bit.
        if ((flags & ParcelFileDescriptor.MODE_WRITE_ONLY) == 0) return descriptor;
        // The app's process holds this very object (ContentResolver wraps it, and a wrapper's close closes what it
        // wraps), so its close runs here, on the app's thread, before the app's own close returns.
        return new ParcelFileDescriptor(descriptor) {
            @Override public void close() throws IOException {
                try { super.close(); } finally { closed(item); }
            }
        };
    }

    // A writable descriptor closed: an item inserted without IS_PENDING is finished now.
    private void closed(Item item) {
        synchronized (this) {
            if (item.pending || item.published || !items.containsKey(item.id)) return;
        }
        publish(item);
    }

    private void publish(Item item) {
        synchronized (this) {
            if (item.published || item.file.length() == 0) return;
            item.published = true;
        }
        try {
            JSONObject response = FrameworkProcessRuntime.host(new JSONObject().put("operation", "publish_media")
                    .put("path", item.file.getPath()), PUBLISH_TIMEOUT_MS);
            System.out.println("APP_MEDIA_PUBLISHED " + response.optString("name"));
        } catch (Exception error) {
            // The item stays in the app's storage; only its place on the host is missing.
            System.out.println("APP_MEDIA_PUBLISH_FAILED " + item.displayName + ": " + error.getMessage());
        }
    }

    // RELATIVE_PATH as MediaProvider accepts it: one of the collection's primary directories, then plain segments, with a
    // trailing slash; null places the item in the first of them.
    private static String relativePath(String requested, Uri uri, Collection collection) {
        if (requested == null || requested.isEmpty()) return collection.directories.get(0) + "/";
        String path = requested.endsWith("/") ? requested : requested + "/";
        String[] segments = path.substring(0, path.length() - 1).split("/", -1);
        for (String segment : segments)
            if (segment.isEmpty() || segment.equals(".") || segment.equals("..") || segment.indexOf('\0') >= 0)
                throw new IllegalArgumentException("Invalid path " + requested);
        if (!collection.directories.contains(segments[0]))
            throw new IllegalArgumentException("Primary directory " + segments[0] + " not allowed for " + uri
                    + "; allowed directories are " + new java.util.TreeSet<>(collection.directories));
        return path;
    }

    // FileUtils.splitFileName keeps the display name's extension only if it maps to the MIME type or is the type's own, else
    // appends the type's own, which the unknown type has none of ("game.zip" stays); buildUniqueFile then tries "name (1).ext" .. "name (31).ext".
    private static File uniqueFile(File directory, String displayName, String mimeType) throws IOException {
        String extension = mimeType.equalsIgnoreCase(UNKNOWN_TYPE) ? null
                : MimeTypeMap.getSingleton().getExtensionFromMimeType(mimeType);
        String base = displayName, suffix = "";
        int dot = displayName.lastIndexOf('.');
        String own = dot > 0 ? displayName.substring(dot + 1) : null;
        if (own != null && (own.equals(extension)
                || mimeType.equals(MimeTypeMap.getSingleton().getMimeTypeFromExtension(own.toLowerCase())))) {
            base = displayName.substring(0, dot); suffix = "." + own;
        } else if (extension != null) {
            suffix = "." + extension;
        }
        for (int i = 0; i < 32; i++) {
            File candidate = new File(directory, i == 0 ? base + suffix : base + " (" + i + ")" + suffix);
            if (candidate.createNewFile()) return candidate;
        }
        throw new FileNotFoundException("Failed to create unique file");
    }

    private static String mimeFromName(String name) {
        int dot = name.lastIndexOf('.');
        return dot < 0 ? null : MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase());
    }

    private static boolean isInsertColumn(String key) {
        return key.equals(MediaStore.MediaColumns.DISPLAY_NAME) || key.equals(MediaStore.MediaColumns.MIME_TYPE)
                || key.equals(MediaStore.MediaColumns.RELATIVE_PATH) || key.equals(MediaStore.MediaColumns.IS_PENDING)
                || key.equals(MediaStore.MediaColumns.DATE_EXPIRES);
    }

    // The collection of content://media/<external|external_primary>/<its path>[/<id>], or null for any other Uri.
    private static Collection collection(Uri uri) {
        List<String> path = uri.getPathSegments();
        if (!AUTHORITY.equals(uri.getAuthority()) || path.isEmpty() || !VOLUMES.contains(path.get(0))) return null;
        for (Collection collection : Collection.values()) {
            int end = 1 + collection.path.size();
            if ((path.size() == end || path.size() == end + 1) && path.subList(1, end).equals(collection.path))
                return collection;
        }
        return null;
    }

    private static boolean isCollection(Uri uri) {
        Collection collection = collection(uri);
        return collection != null && uri.getPathSegments().size() == 1 + collection.path.size();
    }

    private Item find(Uri uri) {
        if (collection(uri) == null || isCollection(uri)) return null;
        try {
            Item item = items.get(Long.parseLong(uri.getLastPathSegment()));
            return item != null && item.collection == collection(uri) ? item : null;
        } catch (NumberFormatException error) {
            return null;
        }
    }

    // An item this process inserted or a search found. Another id is answered as a missing provider would answer it.
    private Item item(Uri uri, String call) {
        Item item = find(uri);
        if (item == null) throw new Unmodelled(call + " " + uri.getPath());
        return item;
    }

    private static Uri itemUri(Item item) {
        Uri.Builder uri = new Uri.Builder().scheme("content").authority(AUTHORITY).appendPath(item.volume);
        for (String segment : item.collection.path) uri.appendPath(segment);
        return uri.appendPath(String.valueOf(item.id)).build();
    }

    // The String constants of the column classes that describe an item, minus the ones handled above.
    private static Set<String> metadataColumns() {
        Set<String> columns = new HashSet<>();
        for (Class<?> type : new Class<?>[] { MediaStore.MediaColumns.class, MediaStore.Images.ImageColumns.class,
                MediaStore.DownloadColumns.class })
            for (Field field : type.getFields())
                if (field.getType() == String.class && Modifier.isStatic(field.getModifiers()))
                    try { columns.add((String) field.get(null)); } catch (IllegalAccessException ignored) { }
        columns.removeAll(OWNED);
        columns.removeAll(Arrays.asList(MediaStore.MediaColumns.DISPLAY_NAME, MediaStore.MediaColumns.MIME_TYPE,
                MediaStore.MediaColumns.RELATIVE_PATH, MediaStore.MediaColumns.IS_PENDING,
                MediaStore.MediaColumns.DATE_EXPIRES, MediaStore.MediaColumns.DATA));
        return columns;
    }

    static String[] names(Enum<?>[] values) {
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }
}

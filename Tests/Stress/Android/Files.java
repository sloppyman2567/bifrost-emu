package org.bifrost.stress;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.database.Cursor;
import android.database.sqlite.SQLiteDatabase;
import android.net.Uri;
import android.os.Environment;
import android.provider.MediaStore;
import java.io.File;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.TreeMap;

/**
 * What an app saves: its folders (Tree), a database and downloads.
 */
final class Files {
    private static int runs;  // sequences of this launch: a name of a download starts with its number

    static List<Parts.Part> all(Context app) throws Exception {
        if (runs == 0) Tree.delete(new File(Environment.getExternalStorageDirectory(), Downloads.FOLDER));
        String data = app.getDataDir().getPath(), shared = Environment.getExternalStorageDirectory().getPath();
        String[] own = {data, "/data/data/" + app.getPackageName(), "/data/user/0/" + app.getPackageName()};
        String[] sdcard = {shared, "/sdcard", "/storage/self/primary"};
        return Arrays.asList(new Tree(app.getFilesDir(), true, own), new Tree(app.getCacheDir(), true, own),
                new Tree(app.getNoBackupFilesDir(), true, own), new Tree(app.getExternalFilesDir(null), false, sdcard),
                new Database(app), new Downloads(app.getContentResolver(), runs++));
    }

    /** One table, changed in transactions that are kept or dropped, by a database that is closed and opened again. */
    private static final class Database implements Parts.Part {
        private final File file;
        private SQLiteDatabase open;
        private TreeMap<Integer, String> rows = new TreeMap<>();

        Database(Context app) {
            file = app.getDatabasePath("stress.db");
            file.getParentFile().mkdirs();
            SQLiteDatabase.deleteDatabase(file);
            open();
            open.execSQL("CREATE TABLE t (k INTEGER PRIMARY KEY, v BLOB)");
        }

        private void open() { open = SQLiteDatabase.openOrCreateDatabase(file, null); }

        @Override public String toString() { return "database"; }

        @Override public String step(Random random) {
            int kind = random.nextInt(10);
            if (kind == 0) { open.close(); open(); return "close and open"; }
            if (kind == 1) { open.enableWriteAheadLogging(); return "write ahead"; }
            if (kind == 2) { open.disableWriteAheadLogging(); return "no write ahead"; }
            if (kind == 3) { open.execSQL("VACUUM"); return "VACUUM"; }
            boolean keep = random.nextInt(3) > 0;
            TreeMap<Integer, String> after = new TreeMap<>(rows);
            int count = 1 + random.nextInt(30);
            open.beginTransaction();
            try {
                for (int i = 0; i < count; i++) {
                    int key = random.nextInt(40);
                    if (random.nextInt(4) == 0) { open.delete("t", "k=?", new String[] {"" + key}); after.remove(key); continue; }
                    byte[] value = Parts.bytes(random);
                    ContentValues row = new ContentValues();
                    row.put("k", key);
                    row.put("v", value);
                    open.replaceOrThrow("t", null, row);
                    after.put(key, Parts.sum(value));
                }
                if (keep) open.setTransactionSuccessful();
            } finally { open.endTransaction(); }
            if (keep) rows = after;
            return count + " changes, " + (keep ? "kept" : "dropped");
        }

        @Override public void check() throws Parts.Wrong {
            TreeMap<Integer, String> here = new TreeMap<>();
            try (Cursor cursor = open.rawQuery("SELECT k, v FROM t", null)) {
                while (cursor.moveToNext()) here.put(cursor.getInt(0), Parts.sum(cursor.getBlob(1)));
            }
            Parts.same("rows", rows, here);
            try (Cursor cursor = open.rawQuery("PRAGMA integrity_check", null)) { cursor.moveToFirst(); Parts.same("integrity", "ok", cursor.getString(0)); }
        }

        @Override public void close() { open.close(); SQLiteDatabase.deleteDatabase(file); }
    }

    /** MediaStore's downloads, which the person finds on the PC once they are finished. */
    private static final class Downloads implements Parts.Part {
        static final String FOLDER = "Download/stress";
        private static final class Item { Uri uri; String name; byte[] data = {}; boolean pending, published; }
        private final ContentResolver resolver;
        private final int run;
        private final List<Item> items = new ArrayList<>();

        Downloads(ContentResolver resolver, int run) { this.resolver = resolver; this.run = run; }

        @Override public String toString() { return "downloads"; }

        /** Asgard's own rule: a download that is empty when it is finished isn't put on the PC until something is written to it. */
        private static void finish(Item item) { item.published |= item.data.length > 0; }

        private boolean taken(String name) {
            for (Item item : items) if (item.name.equals(name)) return true;
            return false;
        }

        @Override public String step(Random random) throws Exception {
            Item item = items.isEmpty() ? null : items.get(random.nextInt(items.size()));
            int kind = random.nextInt(10);
            if (kind < 3 || item == null) {
                if (items.size() > 8) return null;
                item = new Item();
                String base = run + "-" + "abcd".charAt(random.nextInt(4)), suffix = random.nextBoolean() ? ".txt" : ".zip";
                item.pending = random.nextBoolean();
                // MediaProvider: "name (1).txt" for the second of a name.
                item.name = base + suffix;
                for (int i = 1; taken(item.name); i++) item.name = base + " (" + i + ")" + suffix;
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.DISPLAY_NAME, base + suffix);
                values.put(MediaStore.MediaColumns.MIME_TYPE, suffix.equals(".txt") ? "text/plain" : "application/zip");
                values.put(MediaStore.MediaColumns.RELATIVE_PATH, FOLDER);
                if (item.pending) values.put(MediaStore.MediaColumns.IS_PENDING, 1);
                item.uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                items.add(item);
                return "insert " + item.name + (item.pending ? " pending" : "");
            }
            if (kind < 6) {
                item.data = Parts.bytes(random);
                try (OutputStream out = resolver.openOutputStream(item.uri, "wt")) {
                    int half = item.data.length / 2;
                    out.write(item.data, 0, half);
                    out.write(item.data, half, item.data.length - half);
                }
                if (!item.pending) finish(item);
                return "write " + Parts.sum(item.data) + " to " + item.name;
            }
            if (kind < 8) {
                if (!item.pending) return null;
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.IS_PENDING, 0);
                Parts.same("updated", 1, resolver.update(item.uri, values, null, null));
                item.pending = false;
                finish(item);
                return "publish " + item.name;
            }
            items.remove(item);
            Parts.same("deleted", 1, resolver.delete(item.uri, null, null));
            return "delete " + item.name;
        }

        @Override public void check() throws Exception {
            List<String> android = new ArrayList<>(), here = new ArrayList<>();
            String[] columns = {MediaStore.MediaColumns.DISPLAY_NAME, MediaStore.MediaColumns.SIZE, MediaStore.MediaColumns.IS_PENDING};
            for (Item item : items) {
                android.add(item.name + " " + item.data.length + (item.pending ? " pending " : " ") + Parts.sum(item.data) + " found " + (item.pending ? 0 : 1));
                try (Cursor row = resolver.query(item.uri, columns, null, null, null); InputStream in = resolver.openInputStream(item.uri);
                     Cursor found = resolver.query(MediaStore.Downloads.EXTERNAL_CONTENT_URI, columns, MediaStore.MediaColumns.DISPLAY_NAME + "=?",
                             new String[] {item.name}, null)) {
                    row.moveToFirst();
                    here.add(row.getString(0) + " " + row.getLong(1) + (row.getInt(2) != 0 ? " pending " : " ") + Parts.sum(Parts.all(in)) + " found " + found.getCount());
                }
            }
            Parts.same("downloads", android, here);
            List<String> names = new ArrayList<>(), files = new ArrayList<>();
            for (Item item : items) names.add(item.name);
            String[] there = new File(Environment.getExternalStorageDirectory(), FOLDER).list();
            if (there != null) for (String name : there) if (name.startsWith(run + "-")) files.add(name);
            names.sort(null);
            files.sort(null);
            Parts.same("files", names, files);
        }

        /** What has to be on the PC now, a line each. */
        @Override public String end() {
            StringBuilder text = new StringBuilder();
            for (Item item : items) if (item.published) text.append("saved ").append(Parts.sum(item.data)).append(' ').append(item.name).append('\n');
            return text.toString();
        }

        @Override public void close() { }  // the finished ones stay, for android_stress.py to find on the PC
    }
}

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
import java.util.zip.CRC32;

/**
 * Random steps with what an app saves: its folders (Tree), a database and downloads, one at a time or all at once from threads of
 * their own. Each part knows what has to be there and looks after each step.
 */
final class Files {
    /** One thing that saves. A step answers what it did, or null when it makes no sense now, and throws Wrong. */
    interface Part {
        String step(Random random) throws Exception;
        void check() throws Exception;
        void close() throws Exception;
    }

    static final class Wrong extends Exception {
        Wrong(String text) { super(text); }
    }

    static void same(String what, Object android, Object here) throws Wrong {
        if (!String.valueOf(android).equals(String.valueOf(here))) throw new Wrong("Android: " + what + " " + android + "\nhere:    " + what + " " + here);
    }

    static byte[] bytes(Random random) {
        int kind = random.nextInt(10);
        byte[] data = new byte[kind == 0 ? 0 : kind < 7 ? random.nextInt(300) : kind < 9 ? random.nextInt(20000) : random.nextInt(300000)];
        random.nextBytes(data);
        return data;
    }

    static String sum(byte[] data) {
        CRC32 crc = new CRC32();
        crc.update(data);
        return data.length + "/" + Long.toHexString(crc.getValue());
    }

    static byte[] all(InputStream in) throws java.io.IOException {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] buffer = new byte[8192];
        for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
        return out.toByteArray();
    }

    private static int runs;  // sequences of this launch: a name of a download starts with its number
    private final List<Part> parts = new ArrayList<>();
    private final Downloads downloads;

    Files(Context app) throws Exception {
        if (runs == 0) Tree.delete(new File(Environment.getExternalStorageDirectory(), Downloads.FOLDER));
        String data = app.getDataDir().getPath(), shared = Environment.getExternalStorageDirectory().getPath();
        String[] own = {data, "/data/data/" + app.getPackageName(), "/data/user/0/" + app.getPackageName()};
        String[] sdcard = {shared, "/sdcard", "/storage/self/primary"};
        parts.add(new Tree(app.getFilesDir(), true, own));
        parts.add(new Tree(app.getCacheDir(), true, own));
        parts.add(new Tree(app.getNoBackupFilesDir(), true, own));
        parts.add(new Tree(app.getExternalFilesDir(null), false, sdcard));
        parts.add(new Database(app));
        parts.add(downloads = new Downloads(app.getContentResolver(), runs++));
    }

    String step(Random random) throws Exception {
        if (random.nextInt(100) < 70) {
            Part part = parts.get(random.nextInt(parts.size()));
            String text = null;
            try { text = part.step(random); part.check(); }
            catch (Exception error) { throw new Exception((text == null ? "" : text + "\n") + part + ": " + tell(error)); }
            return text == null ? null : part + ": " + text;
        }
        String[] texts = new String[parts.size()], wrong = new String[parts.size()];
        List<Thread> threads = new ArrayList<>();
        for (int i = 0; i < parts.size(); i++) {
            int index = i, count = random.nextInt(4);
            Random own = new Random(random.nextLong());
            Thread thread = new Thread(() -> {
                StringBuilder text = new StringBuilder();
                try {
                    for (int n = 0; n < count; n++) { String each = parts.get(index).step(own); if (each != null) text.append(each).append("; "); }
                    parts.get(index).check();
                } catch (Throwable error) { wrong[index] = tell(error); }
                texts[index] = text.length() == 0 ? null : parts.get(index) + ": " + text;
            });
            threads.add(thread);
            thread.start();
        }
        for (Thread thread : threads) thread.join();
        StringBuilder text = new StringBuilder("at once"), errors = new StringBuilder();
        for (int i = 0; i < texts.length; i++) {
            if (texts[i] != null) text.append("\n       ").append(texts[i]);
            if (wrong[i] != null) errors.append('\n').append(parts.get(i)).append(": ").append(wrong[i]);
        }
        if (errors.length() > 0) throw new Exception(text + errors.toString());
        return text.toString();
    }

    private static String tell(Throwable error) {
        return error instanceof Wrong ? error.getMessage() : android.util.Log.getStackTraceString(error).trim();
    }

    /** What has to be on the PC now, a line each. */
    String end() throws Exception {
        for (Part part : parts) part.check();
        return downloads.published();
    }

    void close() {
        for (Part part : parts) try { part.close(); } catch (Exception error) { System.out.println("STRESS not closed: " + error); }
    }

    /** One table, changed in transactions that are kept or dropped, by a database that is closed and opened again. */
    private static final class Database implements Part {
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
                    byte[] value = bytes(random);
                    ContentValues row = new ContentValues();
                    row.put("k", key);
                    row.put("v", value);
                    open.replaceOrThrow("t", null, row);
                    after.put(key, sum(value));
                }
                if (keep) open.setTransactionSuccessful();
            } finally { open.endTransaction(); }
            if (keep) rows = after;
            return count + " changes, " + (keep ? "kept" : "dropped");
        }

        @Override public void check() throws Wrong {
            TreeMap<Integer, String> here = new TreeMap<>();
            try (Cursor cursor = open.rawQuery("SELECT k, v FROM t", null)) {
                while (cursor.moveToNext()) here.put(cursor.getInt(0), sum(cursor.getBlob(1)));
            }
            same("rows", rows, here);
            try (Cursor cursor = open.rawQuery("PRAGMA integrity_check", null)) { cursor.moveToFirst(); same("integrity", "ok", cursor.getString(0)); }
        }

        @Override public void close() { open.close(); SQLiteDatabase.deleteDatabase(file); }
    }

    /** MediaStore's downloads, which the person finds on the PC once they are finished. */
    private static final class Downloads implements Part {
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
                item.data = bytes(random);
                try (OutputStream out = resolver.openOutputStream(item.uri, "wt")) {
                    int half = item.data.length / 2;
                    out.write(item.data, 0, half);
                    out.write(item.data, half, item.data.length - half);
                }
                if (!item.pending) finish(item);
                return "write " + sum(item.data) + " to " + item.name;
            }
            if (kind < 8) {
                if (!item.pending) return null;
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.IS_PENDING, 0);
                same("updated", 1, resolver.update(item.uri, values, null, null));
                item.pending = false;
                finish(item);
                return "publish " + item.name;
            }
            items.remove(item);
            same("deleted", 1, resolver.delete(item.uri, null, null));
            return "delete " + item.name;
        }

        @Override public void check() throws Exception {
            List<String> android = new ArrayList<>(), here = new ArrayList<>();
            String[] columns = {MediaStore.MediaColumns.DISPLAY_NAME, MediaStore.MediaColumns.SIZE, MediaStore.MediaColumns.IS_PENDING};
            for (Item item : items) {
                android.add(item.name + " " + item.data.length + (item.pending ? " pending " : " ") + sum(item.data) + " found " + (item.pending ? 0 : 1));
                try (Cursor row = resolver.query(item.uri, columns, null, null, null); InputStream in = resolver.openInputStream(item.uri);
                     Cursor found = resolver.query(MediaStore.Downloads.EXTERNAL_CONTENT_URI, columns, MediaStore.MediaColumns.DISPLAY_NAME + "=?",
                             new String[] {item.name}, null)) {
                    row.moveToFirst();
                    here.add(row.getString(0) + " " + row.getLong(1) + (row.getInt(2) != 0 ? " pending " : " ") + sum(all(in)) + " found " + found.getCount());
                }
            }
            same("downloads", android, here);
            List<String> names = new ArrayList<>(), files = new ArrayList<>();
            for (Item item : items) names.add(item.name);
            String[] there = new File(Environment.getExternalStorageDirectory(), FOLDER).list();
            if (there != null) for (String name : there) if (name.startsWith(run + "-")) files.add(name);
            names.sort(null);
            files.sort(null);
            same("files", names, files);
        }

        String published() {
            StringBuilder text = new StringBuilder();
            for (Item item : items) if (item.published) text.append("saved ").append(sum(item.data)).append(' ').append(item.name).append('\n');
            return text.toString();
        }

        @Override public void close() { }  // the finished ones stay, for android_stress.py to find on the PC
    }
}

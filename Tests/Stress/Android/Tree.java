package org.bifrost.stress;

import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.AtomicFile;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;
import java.util.TreeMap;

/**
 * One folder of the app with everything in it, as Linux keeps it: files, folders, links, and files that are open while they are
 * renamed, replaced or deleted. Paths are written in every way that means the same place.
 */
final class Tree implements Files.Part {
    private static final String[] NAMES = {"a", "b", "c.txt", "with space", ".hidden", "ümläut 日本", "x%20y", new String(new char[200]).replace('\0', 'l')};
    private static final String LOOP = "?ELOOP", MISSING = "?ENOENT", NO_FOLDER = "?ENOTDIR";

    private static final class Node {
        byte[] data;  // a file
        String link;  // the path below the root that a link names
        boolean relative;  // from the link's own folder, so it means another place once it is moved
        boolean folder() { return data == null && link == null; }
    }
    private static final class Open {
        RandomAccessFile file;
        Node node;
        String name;
    }

    private final File root;
    private final boolean links;  // shared storage has none
    private final String[] spellings;  // names of the same folder, the first one is how `root` begins
    private final TreeMap<String, Node> nodes = new TreeMap<>();  // by path below the root, which is ""
    private final List<Open> opened = new ArrayList<>();
    private Random random;

    Tree(File parent, boolean links, String... spellings) throws Exception {
        root = new File(parent, "stress");
        this.links = links;
        this.spellings = spellings;
        delete(root);
        if (!root.mkdirs()) throw new Files.Wrong("no folder " + root);
        nodes.put("", new Node());
    }

    static void delete(File file) throws Exception {
        try { if (!OsConstants.S_ISLNK(Os.lstat(file.getPath()).st_mode)) for (File each : files(file)) delete(each); }
        catch (ErrnoException gone) { return; }
        if (!file.delete()) throw new Files.Wrong("can't delete " + file);
    }
    private static File[] files(File folder) { File[] all = folder.listFiles(); return all == null ? new File[0] : all; }

    @Override public String toString() { return root.getParentFile().getName() + (links ? "" : " in shared storage"); }

    // ── What Linux makes of a path ──────────────────────────────────────────

    private static String join(String folder, String name) { return folder.isEmpty() ? name : folder + "/" + name; }
    private static String parent(String path) { return path.contains("/") ? path.substring(0, path.lastIndexOf('/')) : ""; }
    private static String name(String path) { return path.substring(path.lastIndexOf('/') + 1); }

    /** The place a path leads to, whose last part may not exist, or an error. `last`: whether a link at the end is followed. */
    private String real(String path, boolean last) {
        String at = "";
        List<String> rest = new ArrayList<>(Arrays.asList(path.split("/")));
        if (path.isEmpty()) return "";
        for (int followed = 0; !rest.isEmpty(); ) {
            String next = join(at, rest.remove(0));
            Node node = nodes.get(next);
            if (node == null) return rest.isEmpty() ? next : MISSING;
            if (node.link != null && (last || !rest.isEmpty())) {
                if (++followed > 40) return LOOP;
                at = "";
                if (!node.link.isEmpty()) rest.addAll(0, Arrays.asList(node.link.split("/")));
                continue;
            }
            if (node.data != null && !rest.isEmpty()) return NO_FOLDER;
            at = next;
        }
        return at;
    }
    private static boolean error(String path) { return path.startsWith("?"); }
    private boolean children(String folder) { String next = nodes.higherKey(folder + "/"); return next != null && next.startsWith(folder + "/"); }

    // ── Steps ───────────────────────────────────────────────────────────────

    private int pick(int count) { return random.nextInt(count); }
    private boolean chance(int percent) { return pick(100) < percent; }
    private String any(List<String> paths) { return paths.get(pick(paths.size())); }

    private String folder() {  // one that is there, perhaps through a link
        List<String> all = new ArrayList<>();
        for (String path : nodes.keySet()) { String real = real(path, true); if (!error(real) && nodes.get(real) != null && nodes.get(real).folder()) all.add(path); }
        return any(all);
    }
    private String somewhere() {  // what is there already half of the time
        if (chance(50) && nodes.size() > 1) return any(new ArrayList<>(nodes.keySet()).subList(1, nodes.size()));
        return join(folder(), NAMES[pick(NAMES.length)]);
    }

    /** A way to write the path that leads to the same place. */
    private String spell(String path) {
        StringBuilder text = new StringBuilder(spellings[chance(40) ? pick(spellings.length) : 0]).append(root.getPath().substring(spellings[0].length()));
        String at = "";
        for (String part : path.isEmpty() ? new String[0] : path.split("/")) {
            String here = real(at, true), inside = join(here, NAMES[pick(NAMES.length)]);
            text.append(chance(8) ? "//" : chance(8) ? "/./" : "/");
            if (chance(15) && !error(here) && nodes.get(inside) != null && nodes.get(inside).folder()) text.append(name(inside)).append("/../");
            text.append(part);
            at = join(at, part);
        }
        return text.toString();
    }

    private interface Work { void run() throws Exception; }
    /** Runs it and compares how it ends: "ok", "failed", or the name of the error where Android tells it. */
    private static String end(Work work) throws Exception {
        try { work.run(); return "ok"; }
        catch (ErrnoException error) { return OsConstants.errnoName(error.errno); }
        catch (IOException error) { return "failed"; }
    }

    @Override public String step(Random with) throws Exception {
        random = with;
        int kind = pick(100);
        if (kind < 32) return write();
        if (kind < 40) return copy();
        if (kind < 55) return rename();
        if (kind < 67) return remove();
        if (kind < 79) return folders();
        if (kind < 85) return links ? link() : null;
        return hold();
    }

    private String write() throws Exception {
        String path = somewhere(), at = real(path, true), file = spell(path);
        int way = pick(7);
        byte[] data = Files.bytes(random);
        Node node = error(at) ? null : nodes.get(at);
        byte[] old = node == null || node.data == null ? new byte[0] : node.data;
        boolean works = !error(at) && (node == null || node.data != null);
        int offset = old.length == 0 || chance(20) ? pick(5000) : pick(old.length);
        byte[] after = data;
        Work work;
        String text;
        switch (way) {
            case 0:
                text = "append " + Files.sum(data) + " to ";
                after = put(old, old.length, data);
                work = () -> { try (OutputStream out = new FileOutputStream(file, true)) { out.write(data); } };
                break;
            case 1:
                text = "write " + Files.sum(data) + " at " + offset + " of ";
                after = put(old, offset, data);
                work = () -> { try (RandomAccessFile out = new RandomAccessFile(file, "rw")) { out.seek(offset); out.write(data); } };
                break;
            case 2:
                text = "cut at " + offset + " ";
                after = Arrays.copyOf(old, offset);
                work = () -> { try (RandomAccessFile out = new RandomAccessFile(file, "rw")) { out.setLength(offset); } };
                break;
            case 3:
                if (data.length == 0) return null;
                text = "map " + Files.sum(data) + " at " + offset + " of ";
                after = put(old, offset, data);
                boolean force = chance(50);
                work = () -> {
                    try (RandomAccessFile out = new RandomAccessFile(file, "rw")) {
                        MappedByteBuffer map = out.getChannel().map(FileChannel.MapMode.READ_WRITE, offset, data.length);
                        map.put(data);
                        if (force) map.force();
                        byte[] read = new byte[data.length];  // the file shows at once what was written to its mapping
                        out.seek(offset);
                        out.readFully(read);
                        Files.same("read beside the mapping", Files.sum(data), Files.sum(read));
                    }
                };
                break;
            case 4:
                text = "channel " + Files.sum(data) + " to ";
                work = () -> {
                    try (FileOutputStream out = new FileOutputStream(file)) {
                        ByteBuffer[] halves = {ByteBuffer.wrap(data, 0, data.length / 2), ByteBuffer.allocateDirect(data.length - data.length / 2)};
                        halves[1].put(data, data.length / 2, data.length - data.length / 2).flip();
                        while (halves[0].hasRemaining() || halves[1].hasRemaining()) out.getChannel().write(halves);
                    }
                };
                break;
            case 5: {
                // AtomicFile replaces the file by a new one, so a file that is still open keeps the old content.
                if (real(path, false).equals(at) ? !works : true) return null;
                if (name(path).length() > 190 || nodes.get(at + ".new") != null || nodes.get(at + ".bak") != null) return null;
                boolean fail = chance(30);
                new Object() { void run() throws Exception {
                    AtomicFile atomic = new AtomicFile(new File(file));
                    FileOutputStream out = atomic.startWrite();
                    out.write(data);
                    if (fail) atomic.failWrite(out); else atomic.finishWrite(out);
                } }.run();
                if (!fail) { Node next = new Node(); next.data = data; nodes.put(at, next); }
                return "atomic " + Files.sum(data) + (fail ? " given up " : " ") + file;
            }
            default:
                text = "write " + Files.sum(data) + " to ";
                work = () -> { try (OutputStream out = new FileOutputStream(file)) { out.write(data); } };
        }
        Files.same(text + file, works ? "ok" : "failed", end(work));
        if (works) {
            if (node == null) nodes.put(at, node = new Node());
            node.data = after;
        }
        return text + file + (works ? "" : ", refused");
    }

    private static byte[] put(byte[] old, int offset, byte[] data) {
        if (data.length == 0) return old;
        byte[] all = Arrays.copyOf(old, Math.max(old.length, offset + data.length));
        System.arraycopy(data, 0, all, offset, data.length);
        return all;
    }

    private String copy() throws Exception {
        String from = somewhere(), to = somewhere(), source = real(from, true), target = real(to, true), in = spell(from), out = spell(to);
        Node one = error(source) ? null : nodes.get(source), two = error(target) ? null : nodes.get(target);
        boolean reads = one != null && one.data != null, works = reads && !error(target) && (two == null || two.data != null);
        String text = "copy " + in + " to " + out;
        Files.same(text, works ? "ok" : "failed", end(() -> {
            try (FileInputStream read = new FileInputStream(in); FileOutputStream write = new FileOutputStream(out)) {
                FileChannel channel = read.getChannel();
                for (long at = 0, size = channel.size(); at < size; ) at += channel.transferTo(at, size - at, write.getChannel());
            }
        }));
        if (works) {
            byte[] data = one == two ? new byte[0] : one.data;  // emptied before it is read
            if (two == null) nodes.put(target, two = new Node());
            two.data = data;
        }
        return text + (works ? "" : ", refused");
    }

    private String rename() throws Exception {
        String from = somewhere(), to = somewhere(), source = real(from, false), target = real(to, false), old = spell(from), now = spell(to);
        Node one = error(source) ? null : nodes.get(source), two = error(target) ? null : nodes.get(target);
        String expected = error(source) ? source.substring(1) : error(target) ? target.substring(1) : one == null ? "ENOENT"
                : target.startsWith(source + "/") ? "EINVAL" : source.startsWith(target + "/") ? "ENOTEMPTY"
                : one == two || two == null ? "ok" : one.folder() && !two.folder() ? "ENOTDIR" : !one.folder() && two.folder() ? "EISDIR"
                : two.folder() && children(target) ? "ENOTEMPTY" : "ok";
        String text = "rename " + old + " to " + now;
        if (one != null) for (String path : nodes.tailMap(source, true).keySet())
            if ((path.equals(source) || path.startsWith(source + "/")) && nodes.get(path).relative) return null;
        if (chance(50)) Files.same(text, expected, end(() -> Os.rename(old, now)));
        else Files.same(text, expected.equals("ok"), new File(old).renameTo(new File(now)));
        if (expected.equals("ok") && one != two) {
            TreeMap<String, Node> moved = new TreeMap<>();
            for (String path : new ArrayList<>(nodes.tailMap(source, true).keySet()))
                if (path.equals(source) || path.startsWith(source + "/")) moved.put(target + path.substring(source.length()), nodes.remove(path));
            nodes.putAll(moved);
        }
        return text + (expected.equals("ok") ? "" : ", " + expected);
    }

    private String remove() throws Exception {
        String path = somewhere(), at = real(path, false), file = spell(path);
        Node node = error(at) ? null : nodes.get(at);
        boolean works = node != null && !(node.folder() && children(at));
        if (chance(50)) Files.same("delete " + file, works, new File(file).delete());
        else if (node == null || node.folder()) {
            String expected = node != null ? works ? "ok" : "ENOTEMPTY" : error(at) ? at.substring(1) : "ENOENT";
            Files.same("rmdir " + file, expected, end(() -> Os.remove(file)));
        } else Files.same("unlink " + file, "ok", end(() -> java.nio.file.Files.delete(new File(file).toPath())));
        if (works) nodes.remove(at);
        return "delete " + file + (works ? "" : ", refused");
    }

    private String folders() throws Exception {
        String path = somewhere(), at = real(path, false), file = spell(path);
        if (chance(30)) {  // two levels, of which neither is there
            if (error(at) || nodes.get(at) != null) return null;
            String name = NAMES[pick(NAMES.length)];
            Files.same("mkdirs " + file + "/" + name, true, new File(file, name).mkdirs());
            nodes.put(at, new Node());
            nodes.put(join(at, name), new Node());
            return "mkdirs " + file + "/" + name;
        }
        String expected = error(at) ? at.substring(1) : nodes.get(at) != null ? "EEXIST" : "ok";
        if (chance(50)) Files.same("mkdir " + file, expected, end(() -> Os.mkdir(file, 0700)));
        else Files.same("mkdir " + file, expected.equals("ok"), new File(file).mkdir());
        if (expected.equals("ok")) nodes.put(at, new Node());
        return "mkdir " + file + (expected.equals("ok") ? "" : ", " + expected);
    }

    private String link() throws Exception {
        String path = somewhere(), at = real(path, false), file = spell(path), target = chance(80) ? somewhere() : folder();
        String text = root.getPath() + (target.isEmpty() ? "" : "/" + target);
        boolean relative = !error(at) && chance(40);
        if (relative) {
            StringBuilder up = new StringBuilder();
            for (int i = 0; i < at.length(); i++) if (at.charAt(i) == '/') up.append("../");
            text = target.isEmpty() ? (up.length() == 0 ? "." : up.toString()) : up + target;
        }
        String name = text, expected = error(at) ? at.substring(1) : nodes.get(at) != null ? "EEXIST" : "ok";
        Files.same("link " + file + " to " + name, expected, end(() -> Os.symlink(name, file)));
        if (expected.equals("ok")) {
            Node node = new Node();
            node.link = target;
            node.relative = relative;
            nodes.put(at, node);
            Files.same("the link " + file, name, Os.readlink(file));
        }
        return "link " + file + " to " + name + (expected.equals("ok") ? "" : ", " + expected);
    }

    private String hold() throws Exception {
        if (opened.size() < 3 && (opened.isEmpty() || chance(35))) {
            String path = somewhere(), at = real(path, true);
            Node node = error(at) ? null : nodes.get(at);
            if (node == null || node.data == null) return null;
            Open open = new Open();
            open.file = new RandomAccessFile(spell(path), "rw");
            open.node = node;
            open.name = path;
            opened.add(open);
            return "open " + path;
        }
        Open open = opened.get(pick(opened.size()));
        int kind = pick(4);
        if (kind == 0) { opened.remove(open); open.file.close(); return "close " + open.name; }
        if (kind == 1) {
            byte[] data = Files.bytes(random);
            int offset = pick(open.node.data.length + 100);
            open.file.seek(offset);
            open.file.write(data);
            open.node.data = put(open.node.data, offset, data);
            return "write " + Files.sum(data) + " at " + offset + " to the open " + open.name;
        }
        if (kind == 2) {  // the open file by its descriptor's name; only when it still has one
            String there = null;
            for (String path : nodes.keySet()) if (nodes.get(path) == open.node) there = path;
            int number = (int) java.io.FileDescriptor.class.getMethod("getInt$").invoke(open.file.getFD());
            String name = Os.readlink("/proc/self/fd/" + number);
            if (there != null) Files.same("the open file's name", root.getCanonicalPath() + "/" + there, new File(name).getCanonicalPath());
            try (InputStream in = new FileInputStream("/proc/self/fd/" + number)) { Files.same("read by descriptor", Files.sum(open.node.data), Files.sum(Files.all(in))); }
            return "read the open " + open.name + " by its descriptor";
        }
        int size = pick(3000);
        Os.ftruncate(open.file.getFD(), size);
        open.node.data = Arrays.copyOf(open.node.data, size);
        return "cut the open " + open.name + " at " + size;
    }

    // ── What is there ───────────────────────────────────────────────────────

    @Override public void check() throws Exception {
        for (Open open : opened) {
            byte[] here = new byte[(int) open.file.length()];
            open.file.seek(0);
            open.file.readFully(here);
            Files.same("the open " + open.name, Files.sum(open.node.data), Files.sum(here));
        }
        List<String> android = new ArrayList<>(), here = new ArrayList<>();
        for (String path : nodes.keySet()) {
            Node node = nodes.get(path);
            String real = node.link == null ? "" : real(path, true);
            Node end = error(real) ? null : nodes.get(real);
            android.add(path + (node.link != null ? " link " + (end == null ? "to nothing" : end.folder() ? "to a folder" : Files.sum(end.data))
                    : node.folder() ? " folder" : " " + Files.sum(node.data)));
        }
        walk(root, "", here);
        android.sort(null);
        here.sort(null);
        List<String> missing = new ArrayList<>(android), extra = new ArrayList<>(here);
        missing.removeAll(here);
        extra.removeAll(android);
        if (!missing.isEmpty() || !extra.isEmpty() || android.size() != here.size()) throw new Files.Wrong("Android: " + missing + "\nhere:    " + extra);
    }

    private static void walk(File file, String path, List<String> lines) throws Exception {
        int mode = Os.lstat(file.getPath()).st_mode;
        if (OsConstants.S_ISLNK(mode)) {
            lines.add(path + " link " + (!file.exists() ? "to nothing" : file.isDirectory() ? "to a folder" : read(file)));
        } else if (OsConstants.S_ISDIR(mode)) {
            lines.add(path + " folder");
            for (File each : files(file)) walk(each, join(path, each.getName()), lines);
        } else {
            lines.add(path + " " + read(file));
        }
    }
    private static String read(File file) throws Exception {
        try (InputStream in = new FileInputStream(file)) {
            byte[] data = Files.all(in);
            Files.same("length of " + file, data.length, file.length());
            return Files.sum(data);
        }
    }

    @Override public void close() throws Exception {
        for (Open open : opened) open.file.close();
        opened.clear();
        delete(root);
    }
}

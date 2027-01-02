package org.bifrost.stress;

import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;
import java.util.zip.CRC32;

/**
 * Random steps with several things (Files, Media), one at a time or all at once from threads of their own. They share nothing. Each
 * knows what has to be there and looks after each step.
 */
final class Parts {
    /** One thing an app works with. A step answers what it did, or null when it makes no sense now, and throws Wrong. */
    interface Part {
        String step(Random random) throws Exception;
        void check() throws Exception;
        void close() throws Exception;
        default String alone(Random random) throws Exception { return null; }  // a step that no other may run beside
        default String end() throws Exception { return ""; }  // lines for android_stress.py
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

    private final List<Part> parts;

    Parts(List<Part> parts) { this.parts = parts; }

    String step(Random random) throws Exception {
        if (random.nextInt(100) < 70) {
            Part part = parts.get(random.nextInt(parts.size()));
            String text = null;
            try {
                text = part.alone(random);
                if (text == null) text = part.step(random);
                part.check();
            }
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

    String end() throws Exception {
        StringBuilder text = new StringBuilder();
        for (Part part : parts) { part.check(); text.append(part.end()); }
        return text.toString();
    }

    void close() {
        for (Part part : parts) try { part.close(); } catch (Exception error) { System.out.println("STRESS not closed: " + error); }
    }
}

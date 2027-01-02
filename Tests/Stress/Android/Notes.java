package org.bifrost.stress;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationChannelGroup;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.RemoteInput;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.service.notification.StatusBarNotification;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Random;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Notifications, their channels and groups, as Android 15's NotificationManagerService and PreferencesHelper keep them, and what
 * the desktop shows of them. The desktop is android_stress.py's: it tells what it shows, and clicks, presses and dismisses.
 * Left out: Android drops updates of an app that sends more than five a second, and adds a summary to four loose notifications.
 */
final class Notes implements Parts.Part {
    private static final String ACTION = "org.bifrost.stress.NOTE";
    private static final int MOST = 50;  // MAX_PACKAGE_NOTIFICATIONS
    private static final int[] IDS = {0, 1, -1};
    private static final String[] TAGS = {null, "", "a tag", longTag('1'), longTag('2')};
    private static final ConcurrentHashMap<String, AtomicInteger> SENT = new ConcurrentHashMap<>();
    private static final AtomicInteger SERIAL = new AtomicInteger();
    private static boolean listening;
    private static int runs;  // a deleted channel keeps its settings for the next of its name: each sequence has names of its own

    private static String longTag(char last) { return new String(new char[150]).replace('\0', 'l') + last; }

    private static final class Channel { String name, about, group; int importance; boolean badge, deleted; }
    private static final class Note {
        String tag, title, text, channel, group, open, gone;
        int id;
        boolean summary, ongoing, auto;
        long until;  // elapsed nanoseconds, or 0
        final List<String> buttons = new ArrayList<>(), presses = new ArrayList<>();
    }

    private final Context app;
    private final File desk;
    private final String mark;
    private final boolean first;  // the only part that posts without a tag
    private final List<Notes> all;
    private final NotificationManager manager;
    private final Map<String, Channel> channels = new TreeMap<>();
    private final Map<String, String> groups = new TreeMap<>();
    private final Map<String, Note> posted = new TreeMap<>();
    private final List<String> owed = new ArrayList<>();  // delete intents that have to arrive

    static List<Parts.Part> all(Context app) {
        List<Notes> all = new ArrayList<>();
        runs++;
        for (int i = 0; i < 3; i++) all.add(new Notes(app, "s" + runs + "n" + i, i == 0, all));
        if (!listening) {
            listening = true;
            app.registerReceiver(new BroadcastReceiver() {
                @Override public void onReceive(Context context, Intent intent) { SENT.computeIfAbsent(intent.getStringExtra("what"), each -> new AtomicInteger()).incrementAndGet(); }
            }, new IntentFilter(ACTION), Context.RECEIVER_NOT_EXPORTED);
        }
        return new ArrayList<>(all);
    }

    private Notes(Context app, String mark, boolean first, List<Notes> all) {
        this.first = first;
        this.app = app;
        this.mark = mark;
        this.all = all;
        manager = app.getSystemService(NotificationManager.class);
        desk = new File(app.getFilesDir(), "desk");
        desk.mkdirs();
        clear();
    }

    private void clear() {
        for (StatusBarNotification each : manager.getActiveNotifications()) if (mine(each)) manager.cancel(each.getTag(), each.getId());
        for (NotificationChannel each : manager.getNotificationChannels()) if (each.getId().startsWith(mark)) manager.deleteNotificationChannel(each.getId());
        for (NotificationChannelGroup each : manager.getNotificationChannelGroups()) if (each.getId().startsWith(mark)) manager.deleteNotificationChannelGroup(each.getId());
        channels.clear();
        groups.clear();
        posted.clear();
        owed.clear();
        SENT.keySet().removeIf(each -> each.startsWith(mark));
    }

    private boolean mine(StatusBarNotification each) { return String.valueOf(each.getTag()).startsWith(mark) || each.getTag() == null && first; }
    private String tag(String tag) { return tag == null ? first ? null : mark : mark + tag; }

    @Override public String toString() { return "notifications " + mark; }

    /** What the desktop does when it is asked: "state", or "open", "dismiss" or "button N" and a title. */
    private String desktop(String request) throws Exception {
        String name = mark + SERIAL.incrementAndGet();
        File made = new File(desk, name + ".new"), answer = new File(desk, name + ".answer");
        try (FileOutputStream out = new FileOutputStream(made)) { out.write(request.getBytes("UTF-8")); }
        made.renameTo(new File(desk, name + ".ask"));
        if (!Sounds.within(8000, answer::exists)) throw new Parts.Wrong("Android: a desktop\nhere:    it doesn't answer");
        try (FileInputStream in = new FileInputStream(answer)) { return new String(Parts.all(in), "UTF-8"); }
        finally { answer.delete(); }
    }

    private PendingIntent intent(String what, boolean mutable) {
        return PendingIntent.getBroadcast(app, SERIAL.incrementAndGet(), new Intent(ACTION).setPackage(app.getPackageName()).putExtra("what", what),
                mutable ? PendingIntent.FLAG_MUTABLE : PendingIntent.FLAG_IMMUTABLE);
    }

    private static void sent(String what) throws Exception {
        boolean there = Sounds.within(8000, () -> SENT.containsKey(what));
        Thread.sleep(30);
        AtomicInteger times = SENT.remove(what);
        Parts.same("times that " + what + " was sent", 1, there && times != null ? times.get() : 0);
    }

    // ── Steps ───────────────────────────────────────────────────────────────

    @Override public String step(Random random) throws Exception {
        still();
        int kind = random.nextInt(100);
        if (kind < 12) return channel(random);
        if (kind < 17) return group(random);
        if (kind < 24) return delete(random);
        if (kind < 62) return post(random);
        if (kind < 75) {
            Note note = any(random);
            int id = note == null || random.nextInt(4) == 0 ? IDS[random.nextInt(IDS.length)] : note.id;
            String tag = note == null || random.nextInt(4) == 0 ? tag(TAGS[random.nextInt(TAGS.length)]) : note.tag;
            manager.cancel(tag, id);
            cancelled(key(tag, id));
            return "cancel " + name(tag, id);
        }
        return answer(random);
    }

    /** Steps that reach the notifications of every part. */
    @Override public String alone(Random random) throws Exception {
        int kind = random.nextInt(20);
        if (kind == 0) {
            for (Notes each : all) each.still();
            for (Notes each : all) each.expire();
            manager.cancelAll();
            for (Notes each : all) each.posted.clear();
            return "cancel all";
        }
        if (kind == 2) {  // more at once than the way to the desktop takes: what is gone has to go there too, and the last has to show
            Channel channel = channels.get(mark + "hurry");
            if (channel == null) { manager.createNotificationChannel(new NotificationChannel(mark + "hurry", "hurry", 2)); channels.put(mark + "hurry", made("hurry", null, null, 2, true)); }
            for (int i = 0; i < 300; i++) {
                int id = 200 + i % 10;
                if (i % 20 < 10) manager.notify(mark + "hurry", id, new Notification.Builder(app, mark + "hurry").setSmallIcon(android.R.drawable.ic_dialog_info).setContentTitle(mark + " hurry " + i).build());
                else manager.cancel(mark + "hurry", id);
            }
            return "300 in a hurry, all cancelled";
        }
        if (kind > 2) return null;
        if (!usable("flood")) { manager.createNotificationChannel(new NotificationChannel(mark + "flood", "flood", 2)); channels.put(mark + "flood", made("flood", null, null, 2, true)); }
        int room = MOST;
        long now = System.nanoTime();
        for (Notes each : all) for (Note note : each.posted.values()) if (note.until == 0 || note.until > now) room--;
        for (int i = 0; i < 60; i++) manager.notify(mark + "flood", 100 + i, new Notification.Builder(app, mark + "flood").setSmallIcon(android.R.drawable.ic_dialog_info).setContentTitle("flood " + i).setOngoing(true).build());
        int here = 0;
        for (StatusBarNotification each : manager.getActiveNotifications()) if ((mark + "flood").equals(each.getTag())) here++;
        for (int i = 0; i < 60; i++) manager.cancel(mark + "flood", 100 + i);
        Parts.same("of 60 more, there is room for", room, here);
        return "60 more than there is room for";
    }

    private static Channel made(String name, String about, String group, int importance, boolean badge) {
        Channel channel = new Channel();
        channel.name = name; channel.about = about; channel.group = group; channel.importance = importance; channel.badge = badge;
        return channel;
    }
    private boolean usable(String id) { Channel channel = channels.get(mark + id); return channel != null && !channel.deleted; }

    private String channel(Random random) throws Exception {
        String id = mark + "c" + random.nextInt(4), name = "name " + random.nextInt(50), about = random.nextBoolean() ? null : "about " + random.nextInt(50);
        String group = random.nextBoolean() ? null : mark + "g" + random.nextInt(2);
        int importance = random.nextInt(8) == 0 ? 0 : 1 + random.nextInt(4);
        boolean badge = random.nextBoolean();
        NotificationChannel channel = new NotificationChannel(id, name, importance);
        channel.setDescription(about);
        channel.setGroup(group);
        channel.setShowBadge(badge);
        boolean works = group == null || groups.containsKey(group);
        String text = "channel " + id + " \"" + name + "\" " + about + " in " + group + ", importance " + importance, end = "ok";
        try { manager.createNotificationChannel(channel); } catch (IllegalArgumentException refused) { end = "refused"; }
        Parts.same(text, works ? "ok" : "refused", end);
        if (!works) return text + ", refused";
        Channel old = channels.get(id);
        if (old == null) channels.put(id, made(name, about, group, importance, badge));
        else {  // PreferencesHelper.createNotificationChannel
            old.deleted = false;
            old.name = name;
            old.about = about;
            if (old.group == null) old.group = group;
            old.importance = Math.min(old.importance, importance);
        }
        return text;
    }

    private String group(Random random) {
        String id = mark + "g" + random.nextInt(2), name = "group " + random.nextInt(50);
        manager.createNotificationChannelGroup(new NotificationChannelGroup(id, name));
        groups.put(id, name);
        return "group " + id + " \"" + name + "\"";
    }

    private String delete(Random random) {
        if (random.nextInt(3) == 0) {
            String id = mark + "g" + random.nextInt(2);
            manager.deleteNotificationChannelGroup(id);
            if (groups.remove(id) != null) for (String channel : channels.keySet()) if (id.equals(channels.get(channel).group)) deleted(channel);
            return "delete group " + id;
        }
        String id = mark + "c" + random.nextInt(4);
        manager.deleteNotificationChannel(id);
        if (channels.containsKey(id)) deleted(id);
        return "delete channel " + id;
    }
    private void deleted(String id) {
        channels.get(id).deleted = true;
        posted.values().removeIf(note -> note.channel.equals(id));  // REASON_CHANNEL_REMOVED
    }

    private static String key(String tag, int id) { return tag + " / " + id; }
    private static String name(String tag, int id) { return (tag != null && tag.length() > 100 ? "LONG" + tag.charAt(tag.length() - 1) : String.valueOf(tag)) + " / " + id; }
    private Note any(Random random) {
        expire();
        return posted.isEmpty() ? null : new ArrayList<>(posted.values()).get(random.nextInt(posted.size()));
    }
    /** Waits until none is about to run out, so that a step can't meet one that is half gone, and takes away those that have. */
    private void still() throws Exception {
        for (Note note : new ArrayList<>(posted.values())) {
            long left = (note.until - System.nanoTime()) / 1_000_000;
            if (note.until != 0 && left > -100 && left < 100) Thread.sleep(left + 101);
        }
        expire();
    }

    /** mNotificationTimeoutReceiver: takes away what has run out, a summary with its group, and tells the app. */
    private void expire() {
        while (true) {
            Note first = null;
            for (Note note : posted.values()) if (note.until != 0 && note.until < System.nanoTime() && (first == null || note.until < first.until)) first = note;
            if (first == null) return;
            String key = key(first.tag, first.id);
            Map<String, Note> before = new TreeMap<>(posted);
            remove(key);
            for (String each : before.keySet()) if (!posted.containsKey(each) && before.get(each).gone != null) owed.add(before.get(each).gone);
        }
    }

    private void cancelled(String key) {
        expire();
        remove(key);
    }
    private void remove(String key) {
        Note note = posted.remove(key);
        if (note != null && note.summary) posted.values().removeIf(each -> !each.summary && note.group.equals(each.group));  // cancelGroupChildrenLocked
    }

    private String post(Random random) {
        Note note = new Note(), old = random.nextInt(3) == 0 ? any(random) : null;
        note.id = old != null ? old.id : IDS[random.nextInt(IDS.length)];
        note.tag = old != null ? old.tag : tag(TAGS[random.nextInt(TAGS.length)]);
        int serial = SERIAL.incrementAndGet();
        note.title = mark + " #" + serial;
        note.text = random.nextInt(3) == 0 ? "<b>&amp;</b> \"" + serial + "\"\nsecond line" : "text " + serial;
        note.channel = mark + "c" + random.nextInt(4);
        note.group = random.nextInt(3) == 0 ? mark + "-bundle" + random.nextInt(2) : null;
        note.summary = note.group != null && random.nextInt(3) == 0;
        note.ongoing = random.nextInt(6) == 0;
        note.auto = random.nextBoolean();
        Notification.Builder builder = new Notification.Builder(app, note.channel).setSmallIcon(android.R.drawable.ic_dialog_info).setContentTitle(note.title)
                .setContentText(note.text).setOngoing(note.ongoing).setAutoCancel(note.auto).setGroup(note.group).setGroupSummary(note.summary);
        Note before = posted.get(key(note.tag, note.id));
        // Android 15 leaves the alarm of a notification that is updated without a limit, so that isn't done here.
        if (random.nextInt(5) == 0 || before != null && before.until != 0) {
            int after = 100 + random.nextInt(700);
            builder.setTimeoutAfter(after);
            note.until = System.nanoTime() + after * 1_000_000L;
        }
        if (random.nextInt(4) > 0) builder.setContentIntent(intent(note.open = mark + " open " + serial, false));
        if (random.nextBoolean()) builder.setDeleteIntent(intent(note.gone = mark + " gone " + serial, false));
        for (int i = random.nextInt(4); i > 0; i--) {
            String press = mark + " press " + serial + "." + i, label = random.nextInt(4) == 0 ? "a label that is far too long for any button " + i : "button " + i;
            if (random.nextInt(4) == 0) {  // one that wants an answer typed, which the desktop can't show
                builder.addAction(new Notification.Action.Builder(null, "reply", intent(press, true)).addRemoteInput(new RemoteInput.Builder("reply").build()).build());
                continue;
            }
            builder.addAction(new Notification.Action.Builder(null, label, intent(press, false)).build());
            note.buttons.add(label.substring(0, Math.min(40, label.length())));
            note.presses.add(press);
        }
        manager.notify(note.tag, note.id, builder.build());
        Channel channel = channels.get(note.channel);
        boolean shown = channel != null && !channel.deleted && channel.importance > 0;
        if (shown) posted.put(key(note.tag, note.id), note);
        return "post " + name(note.tag, note.id) + " " + note.title + " in " + note.channel + (note.group == null ? "" : (note.summary ? ", summary of " : ", one of ") + note.group)
                + (note.ongoing ? ", ongoing" : "") + (note.auto ? ", goes when opened" : "") + (note.until != 0 ? ", for a moment" : "") + ", " + note.buttons.size() + " buttons" + (shown ? "" : ", not shown");
    }

    private String answer(Random random) throws Exception {
        Note note = any(random);
        if (note == null || note.ongoing || note.summary || note.until != 0) return null;
        check();  // the desktop has the latest of it
        int kind = random.nextInt(3);
        if (kind == 0) {
            if (note.open == null) return null;
            desktop("open " + note.title);
            sent(note.open);
            if (note.auto) posted.remove(key(note.tag, note.id));
            return "open " + note.title;
        }
        if (kind == 1) {
            if (note.buttons.isEmpty()) return null;
            int index = random.nextInt(note.buttons.size());
            desktop("button " + index + " " + note.title);
            sent(note.presses.get(index));
            return "press button " + index + " of " + note.title;
        }
        desktop("dismiss " + note.title);
        if (note.gone != null) sent(note.gone);
        posted.remove(key(note.tag, note.id));
        return "dismiss " + note.title;
    }

    // ── What is there ───────────────────────────────────────────────────────

    private interface Look { List<String> lines() throws Exception; }
    /** Posting and cancelling take a moment on Android too. */
    private static void settled(String what, Look android, Look here) throws Exception {
        List<List<String>> both = new ArrayList<>(Arrays.asList(null, null));
        if (Sounds.within(5000, () -> {
            both.set(0, android.lines());
            both.set(1, here.lines());
            for (List<String> each : both) each.sort(null);
            return both.get(0).equals(both.get(1));
        })) return;
        List<String> missing = new ArrayList<>(both.get(0)), extra = new ArrayList<>(both.get(1));
        missing.removeAll(both.get(1));
        extra.removeAll(both.get(0));
        throw new Parts.Wrong("Android: " + what + " " + missing + "\nhere:    " + what + " " + extra);
    }

    private static String line(String tag, int id, String title, String text, String channel, String group, boolean summary, boolean ongoing, boolean auto, int actions) {
        return name(tag, id) + " " + title + " " + text + " " + channel + " " + group + (summary ? " summary" : "") + (ongoing ? " ongoing" : "") + (auto ? " auto" : "") + " " + (actions < 0 ? "" : actions);
    }

    @Override public void check() throws Exception {
        expire();
        for (String each : owed) sent(each);
        owed.clear();
        List<String> android = new ArrayList<>(), here = new ArrayList<>();
        for (String id : channels.keySet()) {
            Channel each = channels.get(id);
            if (!each.deleted) android.add(id + " " + each.name + " " + each.about + " " + each.group + " " + each.importance + " " + each.badge);
        }
        for (NotificationChannel each : manager.getNotificationChannels())
            if (each.getId().startsWith(mark)) here.add(each.getId() + " " + each.getName() + " " + each.getDescription() + " " + each.getGroup() + " " + each.getImportance() + " " + each.canShowBadge());
        here.sort(null);
        android.sort(null);
        Parts.same("channels", android, here);
        List<String> now = new ArrayList<>();
        for (NotificationChannelGroup each : manager.getNotificationChannelGroups()) if (each.getId().startsWith(mark)) now.add(each.getId() + "=" + each.getName());
        now.sort(null);
        List<String> names = new ArrayList<>();
        for (Map.Entry<String, String> each : groups.entrySet()) names.add(each.getKey() + "=" + each.getValue());
        Parts.same("groups", names, now);
        settled("posted", () -> {
            expire();
            List<String> lines = new ArrayList<>();
            for (Note each : posted.values()) lines.add(line(each.tag, each.id, each.title, each.text, each.channel, each.group, each.summary, each.ongoing, each.auto, -1));
            return lines;
        }, () -> {
            List<String> lines = new ArrayList<>();
            for (StatusBarNotification each : manager.getActiveNotifications()) {
                Notification n = each.getNotification();
                if (mine(each)) lines.add(line(each.getTag(), each.getId(), n.extras.getString(Notification.EXTRA_TITLE), n.extras.getString(Notification.EXTRA_TEXT), n.getChannelId(), n.getGroup(),
                        (n.flags & Notification.FLAG_GROUP_SUMMARY) != 0, (n.flags & Notification.FLAG_ONGOING_EVENT) != 0, (n.flags & Notification.FLAG_AUTO_CANCEL) != 0, -1));
            }
            return lines;
        });
        settled("on the desktop", () -> {
            expire();
            List<String> lines = new ArrayList<>();
            for (Note each : posted.values()) if (!each.ongoing && !each.summary) lines.add(each.title + "\t" + each.text.replace('\n', ' ') + "\t" + String.join(",", each.buttons));
            return lines;
        }, () -> {
            List<String> lines = new ArrayList<>();
            for (String each : desktop("state " + mark + " ").split("\n")) if (!each.isEmpty()) lines.add(each);
            return lines;
        });
    }

    @Override public String end() throws Exception {
        List<String> more = new ArrayList<>();
        for (String each : SENT.keySet()) if (each.startsWith(mark)) more.add(each);
        expire();  // what ran out since the check may have been told already
        more.removeAll(owed);
        Parts.same("sent for no reason", "[]", more);
        return "";
    }

    @Override public void close() { clear(); }
}

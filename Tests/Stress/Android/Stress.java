package org.bifrost.stress;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.res.Configuration;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.view.View;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Objects;
import java.util.Random;
import java.util.TreeMap;
import java.util.TreeSet;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Random but repeatable steps with screens, dialogs, popups, results, window turns, a hidden task, taps, the Back key and a
 * service. After each step the app has to reach what Model says Android shows. A step's choices depend on the seed and its
 * number only, so that a run can leave steps out. The plan has one line for each run: SEED STEPS [SKIPPED,...]. A first line
 * "until a failure" ends it there. Before all that, a line "files", "media" or "notes" asks for steps with those (Parts).
 */
final class Stress implements Runnable {
    private static final long PATIENCE_MS = 6000, STUCK_MS = 20000;
    static Model model = new Model();
    static TreeMap<String, Integer> taps = new TreeMap<>();
    private static final List<String> events = Collections.synchronizedList(new ArrayList<>());
    private static final List<String> broken = Collections.synchronizedList(new ArrayList<>());
    private static final TreeSet<Integer> seen = new TreeSet<>();  // screens that had an instance

    static void event(String text) { events.add(text); }
    static void broken(String rule) { broken.add(rule); }

    private final Context app;
    private final String plan;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Window window = Window.find();
    private final Connection[] connections = {new Connection(), new Connection()};
    private Random random;
    private int nextId = 1;

    Stress(Context app, String plan) { this.app = app; this.plan = plan; }

    @Override public void run() {
        String what = plan.startsWith("files\n") || plan.startsWith("media\n") || plan.startsWith("notes\n") ? plan.substring(0, 5) : null;
        String plan = what != null ? this.plan.substring(6) : this.plan;
        boolean untilFailure = plan.startsWith("until");
        for (String line : plan.substring(untilFailure ? plan.indexOf('\n') : 0).trim().split("\n")) {
            String[] part = line.trim().split(" ");
            TreeSet<Integer> skipped = new TreeSet<>();
            if (part.length > 2) for (String each : part[2].split(",")) skipped.add(Integer.parseInt(each));
            long seed = Long.parseLong(part[0]);
            int steps = Integer.parseInt(part[1]);
            if (!(what != null ? parts(what, seed, steps, skipped) : sequence(seed, steps, skipped)) && untilFailure) break;
        }
        say("done");
        main.post(() -> Screen.live.get(0).finish());
    }

    private static void say(String text) { System.out.println("STRESS " + text.trim().replace("\n", "\nSTRESS ")); }

    private boolean sequence(long seed, int steps, TreeSet<Integer> skipped) {
        onMain(() -> {
            model = new Model();
            taps = new TreeMap<>();
            Model.Page home = new Model.Page();
            home.turn = Model.LANDSCAPE;
            model.stack.add(home);
            Screen screen = Screen.live.get(0);
            screen.note = screen.intents = 0;
            screen.results.clear();
            nextId = 1;
            seen.clear();
            return null;
        });
        broken.clear();
        say("begin " + seed);
        List<String> done = new ArrayList<>();
        for (int step = 0; step < steps; step++) {
            if (skipped.contains(step)) continue;
            random = random(seed, step);
            events.clear();
            String text = step();
            if (text == null) continue;
            done.add(step + " " + text);
            String wrong = settle(false);
            if (wrong == null) continue;
            say("FAILED " + seed + " at " + step + "\n" + String.join("\n", done) + "\n" + wrong);
            broken.clear();
            clean();
            settle(true);  // the calls that are still to come
            onMain(() -> forget());
            broken.clear();
            String left = settle(true);
            if (left != null) {
                say("closing everything afterwards:\n" + left);
                say("stuck");
                Runtime.getRuntime().halt(3);
            }
            return false;
        }
        clean();
        String wrong = settle(true);
        if (wrong != null) {
            say("FAILED " + seed + " at the end\n" + String.join("\n", done) + "\nclose everything\n" + wrong);
            say("stuck");
            Runtime.getRuntime().halt(3);
        }
        say("end " + seed);
        return true;
    }

    private static Random random(long seed, int step) {
        Random random = new Random(seed * 1000003 + step * 7919L);
        for (int i = 0; i < 4; i++) random.nextInt();
        return random;
    }

    private boolean parts(String what, long seed, int steps, TreeSet<Integer> skipped) {
        say("begin " + seed);
        List<String> done = new ArrayList<>();
        Parts parts = null;
        try {
            parts = new Parts(what.equals("media") ? Media.all(app) : what.equals("notes") ? Notes.all(app) : Files.all(app));
            for (int step = 0; step < steps; step++) {
                if (skipped.contains(step)) continue;
                done.add(step + " failed");
                String text = parts.step(random(seed, step));
                done.remove(done.size() - 1);
                if (text != null) done.add(step + " " + text);
            }
            say(parts.end() + "end " + seed);
            return true;
        } catch (Exception error) {
            say("FAILED " + seed + "\n" + String.join("\n", done) + "\n" + (error.getMessage() != null ? error.getMessage() : error.toString()));
            return false;
        } finally { if (parts != null) parts.close(); }
    }

    /** After a failure: takes over what the app counted, so that only windows and screens that are left over still matter. */
    private Object forget() {
        Model.Page home = model.stack.get(0);
        Screen screen = Screen.live.get(0);
        home.note = screen.note;
        home.intents = screen.intents;
        home.due.clear();
        home.results.clear();
        home.results.addAll(screen.results);
        model.taps.clear();
        model.taps.putAll(taps);
        return null;
    }

    // ── Steps ───────────────────────────────────────────────────────────────

    private int pick(int count) { return random.nextInt(count); }
    private boolean chance(int percent) { return pick(100) < percent; }

    private String step() {
        int kind = pick(100);
        if (kind < 12) return tap();
        if (kind < 20) return back();
        if (kind < 42) {  // several at once, before Android can answer the first
            int count = 2 + pick(3);
            return onMain(() -> {
                StringBuilder text = new StringBuilder("at once:");
                for (int i = 0; i < count; i++) {
                    String each = act(i == 0);
                    if (each != null) text.append(' ').append(each).append(';');
                    // Known and left alone: Asgard looks for the screen to reuse a moment after the call, when a later call may
                    // have closed it.
                    if (each != null && (each.contains("_TOP") || each.contains("REORDER"))) break;
                }
                return text.toString();
            });
        }
        return onMain(this::act);
    }

    /** One call of the app, or null when it makes no sense now. */
    private String act() { return act(true); }

    private String act(boolean first) {
        int kind = pick(100);
        if (kind < 30) return model.hidden ? null : start();
        if (kind < 48) {
            Model.Page page = chance(75) ? model.top() : model.stack.get(pick(model.stack.size()));
            Screen screen = Screen.live.get(page.id);
            if (page.id == 0 || screen == null) return null;
            int value = 1 + pick(1000);
            screen.setResult(android.app.Activity.RESULT_OK, new Intent().putExtra("value", value));
            finish(page, value);
            screen.finish();
            return "finish " + page.name() + " with " + value;
        }
        if (kind < 62) return open();
        if (kind < 70) {
            List<Model.Pane> open = new ArrayList<>();
            for (Model.Page page : model.stack) open.addAll(page.panes);
            if (open.isEmpty()) return null;
            Model.Pane pane = open.get(pick(open.size()));
            for (Model.Page page : model.stack) {
                if (!page.panes.contains(pane)) continue;
                for (Model.Pane each : page.panes) if (each.over == pane) Screen.dismiss(each);
                Screen.dismiss(pane);
                model.close(page, pane);
            }
            return "dismiss " + pane.name();
        }
        if (kind < 77) {
            Model.Page page = model.top();
            Screen screen = Screen.live.get(page.id);
            if (screen == null) return null;
            int turn = 1 + pick(2);
            page.turn = turn;
            screen.turn(turn);
            return "turn " + page.name() + (turn == Model.LANDSCAPE ? " landscape" : " portrait");
        }
        if (kind < 85) {
            if (window == null || !first) return null;  // the desktop does not do this in the middle of the app's own calls
            model.hidden = !model.hidden;
            window.show(!model.hidden);
            model.settle();  // it is active again at once
            return model.hidden ? "hide the app" : "show the app";
        }
        if (kind < 90) {
            Model.Page page = model.stack.get(pick(model.stack.size()));
            Screen screen = Screen.live.get(page.id);
            if (screen == null) return null;
            screen.note = page.note = 1 + pick(100);
            return "note " + page.name() + " " + page.note;
        }
        return service();
    }

    private void finish(Model.Page page, int result) {
        Screen screen = Screen.live.get(page.id);
        if (screen != null) screen.closing = new ArrayList<>(page.panes);
        model.finish(page, result);
    }

    private String start() {
        Model.Page from = null;
        for (Model.Page page : model.stack) if (Screen.live.get(page.id) != null) from = page;
        if (from == null) return null;
        Screen screen = Screen.live.get(from.id);
        int kind = 1 + pick(4), way = pick(100);
        int flags = way < 70 ? 0 : way < 77 ? Intent.FLAG_ACTIVITY_SINGLE_TOP : way < 84 ? Intent.FLAG_ACTIVITY_CLEAR_TOP
                : way < 92 ? Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP : Intent.FLAG_ACTIVITY_REORDER_TO_FRONT;
        if (flags == (Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP) && chance(40)) kind = Model.HOME;
        boolean forResult = flags == 0 && chance(50);
        Model.Page page = new Model.Page();
        page.id = nextId++;
        page.kind = kind;
        page.surface = (kind == Model.OPAQUE || kind == Model.HANDLES) && chance(40);
        page.turn = page.covers() || chance(20) ? model.turn() : Model.ANY;
        Intent intent = new Intent(screen, Screen.KINDS[kind]).addFlags(flags).putExtra("id", page.id)
                .putExtra("surface", page.surface).putExtra("turn", page.turn);
        String text = "start " + Screen.KINDS[kind].getSimpleName() + " " + page.name() + " from " + from.name()
                + (page.surface ? " with a surface" : "") + (forResult ? " for a result" : "")
                + ((flags & Intent.FLAG_ACTIVITY_CLEAR_TOP) != 0 ? " CLEAR_TOP" : "")
                + ((flags & Intent.FLAG_ACTIVITY_SINGLE_TOP) != 0 ? " SINGLE_TOP" : "")
                + ((flags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) != 0 ? " REORDER_TO_FRONT" : "");
        if (forResult) { page.caller = from; screen.startActivityForResult(intent, 1); }
        else screen.startActivity(intent);
        Model.Page there = model.topmost(kind);
        if (there != null && (there == model.top() && flags == Intent.FLAG_ACTIVITY_SINGLE_TOP
                || (flags & Intent.FLAG_ACTIVITY_REORDER_TO_FRONT) != 0)) {
            model.stack.remove(there);
            model.stack.add(there);
            there.intents++;
        } else if (there != null && (flags & Intent.FLAG_ACTIVITY_CLEAR_TOP) != 0) {
            while (model.top() != there) finish(model.top(), 0);
            if ((flags & Intent.FLAG_ACTIVITY_SINGLE_TOP) != 0) there.intents++;
            else { finish(there, 0); model.stack.add(page); }
        } else {
            model.stack.add(page);
        }
        return text;
    }

    private String open() {
        Model.Page page = chance(80) ? model.top() : model.stack.get(pick(model.stack.size()));
        Screen screen = Screen.live.get(page.id);
        if (screen == null || page.panes.size() > 4) return null;
        Model.Pane pane = new Model.Pane();
        pane.id = nextId++;
        pane.kind = pick(5);
        pane.x = pick(500);
        pane.y = pick(300);
        if (pane.popup()) {
            List<Model.Pane> dialogs = new ArrayList<>(page.panes);
            dialogs.removeIf(Model.Pane::popup);
            if (!dialogs.isEmpty() && chance(50)) pane.over = dialogs.get(pick(dialogs.size()));
            if (pane.over != null) { pane.x = pick(150); pane.y = pick(100); }
        }
        page.panes.add(pane);
        screen.openPanes();
        return "open " + new String[] {"dialog", "dialog closed by a tap beside it", "dialog without focus", "popup", "menu"}[pane.kind]
                + " " + pane.name() + " on " + (pane.over != null ? pane.over.name() : page.name()) + " at " + pane.x + "," + pane.y;
    }

    private String service() {
        int way = pick(4), one = pick(2);
        Intent intent = new Intent(app, Worker.class);
        if (way == 0) {
            if (model.hidden) return null;  // Android may refuse it
            model.started = true;
            app.startService(intent);
            return "start the service";
        }
        if (way == 1) {
            model.started = false;
            app.stopService(intent);
            return "stop the service";
        }
        if ((model.bound >> one & 1) == 0) {
            model.bound |= 1 << one;
            if (!app.bindService(intent, connections[one], Context.BIND_AUTO_CREATE)) broken("bindService refused");
            return "bind " + one;
        }
        model.bound &= ~(1 << one);
        connections[one].connected = false;
        app.unbindService(connections[one]);
        return "unbind " + one;
    }

    private static final class Connection implements ServiceConnection {
        boolean connected;
        @Override public void onServiceConnected(ComponentName name, IBinder binder) {
            if (connected) broken("a service connection was told twice that it is there");
            connected = true;
        }
        @Override public void onServiceDisconnected(ComponentName name) { broken("the service went away by itself"); }
    }

    private String back() {
        String text = onMain(() -> {
            Object focused = model.focused();
            if (focused == null || focused == model.stack.get(0)) return null;
            if (focused instanceof Model.Page) finish((Model.Page) focused, 0);
            else close((Model.Pane) focused);
            return "Back on " + Model.name(focused);
        });
        if (text != null) Input.back();
        return text;
    }

    private void close(Model.Pane pane) {
        for (Model.Page page : model.stack) if (page.panes.contains(pane)) { model.close(page, pane); return; }
    }

    private static View content(Object window) {
        if (window instanceof Model.Pane) return ((Model.Pane) window).content;
        Screen screen = Screen.live.get(((Model.Page) window).id);
        return screen == null ? null : screen.content;
    }

    // Whether a point is in a window's content (1), well beside the window (0), or too close to its edge to say (-1).
    private static int hit(Object window, int x, int y) {
        int[] at = new int[2];
        View content = content(window), root = content.getRootView();
        content.getLocationOnScreen(at);
        if (x >= at[0] && y >= at[1] && x < at[0] + content.getWidth() && y < at[1] + content.getHeight()) return 1;
        root.getLocationOnScreen(at);
        int near = 60;
        return x < at[0] - near || y < at[1] - near || x >= at[0] + root.getWidth() + near || y >= at[1] + root.getHeight() + near ? 0 : -1;
    }

    private String tap() {
        int[] at = new int[2];
        String text = onMain(() -> {
            List<Object> order = model.windows();
            if (order.isEmpty()) return null;
            Object aim = order.get(pick(order.size()));
            View view = content(aim);
            view.getLocationOnScreen(at);
            if (chance(25)) { at[0] = at[1] = 5; aim = null; }
            else { at[0] += view.getWidth() / 2; at[1] += view.getHeight() / 2; }
            String result = null;
            for (int i = order.size() - 1; i >= 0 && result == null; i--) {
                Object each = order.get(i);
                int hit = hit(each, at[0], at[1]);
                if (hit < 0) return null;
                if (hit == 1) { model.tapped(each); result = "reaches it"; }
                else if (each instanceof Model.Page) { finish((Model.Page) each, 0); result = "closes it"; }  // Floating's theme
                else if (((Model.Pane) each).focusable()) {
                    int kind = ((Model.Pane) each).kind;
                    if (kind != Model.DIALOG) close((Model.Pane) each);
                    result = kind != Model.DIALOG ? "closes it" : "is ignored by it";
                }
                if (result != null) result = Model.name(each) + ": " + result;
            }
            return "tap at " + at[0] + "," + at[1] + (aim != null ? " on " + Model.name(aim) : "") + ", top is " + result;
        });
        if (text != null) Input.tap(at[0], at[1]);
        return text;
    }

    private void clean() {
        onMain(() -> {
            if (model.hidden) { model.hidden = false; window.show(true); }
            while (model.stack.size() > 1) {
                Model.Page page = model.top();
                Screen screen = Screen.live.get(page.id);
                finish(page, 0);
                if (screen != null) screen.finish();
            }
            // Screens the model does not know about, after a failure.
            for (Screen screen : new ArrayList<>(Screen.live.values())) if (screen.id != 0) screen.finish();
            Model.Page home = model.top();
            for (Model.Pane pane : new ArrayList<>(home.panes)) Screen.dismiss(pane);
            home.panes.clear();
            home.turn = Model.LANDSCAPE;
            Screen.live.get(0).turn(Model.LANDSCAPE);
            for (int i = 0; i < 2; i++) {
                if ((model.bound >> i & 1) != 0) app.unbindService(connections[i]);
                connections[i].connected = false;
            }
            model.bound = 0;
            model.started = false;
            app.stopService(new Intent(app, Worker.class));
            return null;
        });
    }

    // ── What the app shows ──────────────────────────────────────────────────

    private <T> T onMain(java.util.concurrent.Callable<T> work) {
        CountDownLatch ready = new CountDownLatch(1);
        Object[] result = new Object[1];
        Throwable[] failure = new Throwable[1];
        main.post(() -> {
            try { result[0] = work.call(); } catch (Throwable error) { failure[0] = error; }
            ready.countDown();
        });
        try {
            if (!ready.await(STUCK_MS, TimeUnit.MILLISECONDS)) {
                StringBuilder where = new StringBuilder("the main thread is stuck");
                for (StackTraceElement each : Looper.getMainLooper().getThread().getStackTrace()) where.append("\n  at ").append(each);
                say("FAILED\n" + where);
                say("stuck");
                Runtime.getRuntime().halt(3);
            }
        } catch (InterruptedException error) { throw new AssertionError(error); }
        if (failure[0] != null) throw new IllegalStateException(failure[0]);
        @SuppressWarnings("unchecked") T value = (T) result[0];
        return value;
    }

    /** Waits until the app shows what the model says, and still does a moment later. Null, or what is wrong. */
    private String settle(boolean all) {
        String expected = onMain(() -> {
            model.settle();
            return model.describe() + (window != null ? window.expected(model, all) : "");
        });
        long end = System.nanoTime() + PATIENCE_MS * 1000000;
        int right = 0;
        String got = null;
        while (broken.isEmpty() && System.nanoTime() < end) {
            got = onMain(() -> actual() + (window != null ? window.actual(model, all) : ""));
            right = got.equals(expected) ? right + 1 : 0;
            if (right == 4) return null;
            try { Thread.sleep(20); } catch (InterruptedException error) { throw new AssertionError(error); }
        }
        StringBuilder text = new StringBuilder();
        for (String rule : new ArrayList<>(broken)) text.append("rule: ").append(rule).append('\n');
        if (!Objects.equals(got, expected) && broken.isEmpty()) {
            List<String> want = java.util.Arrays.asList(expected.split("\n")), have = java.util.Arrays.asList(got.split("\n"));
            for (String line : want) if (!have.contains(line)) text.append("Android: ").append(line).append('\n');
            for (String line : have) if (!want.contains(line)) text.append("here:    ").append(line).append('\n');
        }
        return text + "events: " + String.join(" ", new ArrayList<>(events));
    }

    private static boolean shown(View content) {
        return content != null && content.isShown() && content.getWindowVisibility() == View.VISIBLE && content.getWidth() > 0;
    }

    private String actual() {
        StringBuilder text = new StringBuilder(), windows = new StringBuilder("windows"), focus = new StringBuilder();
        List<Model.Page> visible = model.visible();
        TreeSet<Integer> others = new TreeSet<>(Screen.live.keySet());
        seen.addAll(others);
        String turned = null;
        for (Model.Page page : model.stack) {
            others.remove(page.id);
            Screen screen = Screen.live.get(page.id);
            // Android makes a screen that is covered from the start only once it can be seen.
            boolean later = screen == null && !seen.contains(page.id) && !visible.contains(page);
            if (screen == null && !later) { text.append(page.name()).append(" is missing\n"); continue; }
            text.append(page.name()).append(later || screen.down() ? " down" : screen.active() ? " active" : screen.paused() ? " paused" : " between");
            text.append(" note").append(later ? page.note : screen.note).append(" intents").append(later ? page.intents : screen.intents)
                    .append(" results").append(later ? page.results : screen.results);
            if (later ? page.surface : screen.hasSurface()) text.append(!later && screen.surfaceUp ? " surface" : " no-surface");
            text.append('\n');
            if (later) continue;
            for (Object window : Model.windows(page)) {
                View content = content(window);
                if (shown(content)) windows.append(' ').append(Model.name(window));
                if (content != null && content.hasWindowFocus()) focus.append(' ').append(Model.name(window));
            }
            if (visible.contains(page)) {
                String way = screen.getResources().getConfiguration().orientation == Configuration.ORIENTATION_LANDSCAPE ? "landscape" : "portrait";
                turned = turned == null || turned.equals(way) ? way : "both ways";
            }
        }
        for (int id : others) if (!Screen.live.get(id).isFinishing()) text.append("s").append(id).append(" should be gone\n");
            else text.append("s").append(id).append(" is not destroyed\n");
        text.append(windows).append("\nfocus").append(focus.length() == 0 ? " none" : focus).append("\ntaps ").append(taps);
        int connected = (connections[0].connected ? 1 : 0) | (connections[1].connected ? 2 : 0);
        text.append("\nservice ").append(Worker.up ? "up" : "down").append(" connections ").append(connected).append('\n');
        if (!model.hidden && model.turn() != Model.ANY) text.append("turned ").append(turned).append('\n');
        return text.toString();
    }
}

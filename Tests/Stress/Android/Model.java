package org.bifrost.stress;

import java.util.ArrayList;
import java.util.List;
import java.util.TreeMap;

/**
 * What Android shows after each step, by its rules (android-15.0.0_r1, server/wm): the task's screens from bottom to top, their
 * windows, which one has the focus, and the results and Intents each has received. Stress compares it with the app itself.
 */
final class Model {
    static final int HOME = 0, OPAQUE = 1, HANDLES = 2, CLEAR = 3, FLOATING = 4;  // Screen's classes
    static final int DIALOG = 0, CANCELED_OUTSIDE = 1, PASSIVE = 2, POPUP = 3, MENU = 4;  // windows a screen opens
    static final int ANY = 0, LANDSCAPE = 1, PORTRAIT = 2;

    static final class Pane {
        int id, kind, x, y;
        Pane over;  // the dialog a popup belongs to, or null for the screen
        android.view.View content;  // while the app has it open
        Object window;  // its Dialog or PopupWindow
        boolean popup() { return kind == POPUP || kind == MENU; }
        boolean focusable() { return kind != PASSIVE && kind != POPUP; }
        String name() { return "w" + id; }
    }

    static final class Page {
        int id, kind, turn, note, intents;
        Page caller;  // waits for this one's result
        boolean surface;
        final List<Pane> panes = new ArrayList<>();
        final List<Integer> due = new ArrayList<>(), results = new ArrayList<>();
        boolean covers() { return kind != CLEAR && kind != FLOATING; }
        String name() { return "s" + id; }
    }

    final List<Page> stack = new ArrayList<>();  // bottom to top
    final TreeMap<String, Integer> taps = new TreeMap<>();
    boolean hidden;  // the task is in the background
    boolean started;  // the service
    int bound;  // the service's connections, one bit each

    Page top() { return stack.get(stack.size() - 1); }

    List<Page> visible() {
        List<Page> shown = new ArrayList<>();
        for (int i = stack.size() - 1; i >= 0 && !hidden; i--) {
            shown.add(0, stack.get(i));
            if (stack.get(i).covers()) break;
        }
        return shown;
    }

    /** ActivityRecord.getOrientation: a screen that is see-through and asks for nothing leaves it to the one below. */
    int turn() {
        for (int i = stack.size() - 1; i >= 0; i--)
            if (stack.get(i).turn != ANY || stack.get(i).covers()) return stack.get(i).turn;
        return ANY;
    }

    /** A page's windows from bottom to top: popups lie directly above the window they belong to, dialogs above all that. */
    static List<Object> windows(Page page) {
        List<Object> order = new ArrayList<>();
        order.add(page);
        for (Pane pane : page.panes) if (pane.popup() && pane.over == null) order.add(pane);
        for (Pane pane : page.panes) {
            if (pane.popup()) continue;
            order.add(pane);
            for (Pane popup : page.panes) if (popup.over == pane) order.add(popup);
        }
        return order;
    }

    List<Object> windows() {
        List<Object> order = new ArrayList<>();
        for (Page page : visible()) order.addAll(windows(page));
        return order;
    }

    static String name(Object window) { return window instanceof Page ? ((Page) window).name() : ((Pane) window).name(); }
    static boolean focusable(Object window) { return window instanceof Page || ((Pane) window).focusable(); }

    Object focused() {
        List<Object> order = windows();
        for (int i = order.size() - 1; i >= 0; i--) if (focusable(order.get(i))) return order.get(i);
        return null;
    }

    Page topmost(int kind) {
        for (int i = stack.size() - 1; i >= 0; i--) if (stack.get(i).kind == kind) return stack.get(i);
        return null;
    }

    /** ActivityRecord.finishActivityResults: the caller gets the result once it is the active screen again. */
    void finish(Page page, int result) {
        stack.remove(page);
        if (page.caller != null && stack.contains(page.caller)) page.caller.due.add(result);
    }

    void close(Page page, Pane pane) {
        page.panes.removeIf(each -> each == pane || each.over == pane);
    }

    /** What follows from a step once nothing moves any more. */
    void settle() {
        if (hidden) return;
        top().results.addAll(top().due);
        top().due.clear();
    }

    void tapped(Object window) { taps.merge(name(window), 1, Integer::sum); }

    String describe() {
        StringBuilder text = new StringBuilder();
        List<Page> shown = visible();
        for (Page page : stack) {
            boolean active = !hidden && page == top(), up = shown.contains(page);
            text.append(page.name()).append(active ? " active" : up ? " paused" : " down");
            text.append(" note").append(page.note).append(" intents").append(page.intents).append(" results").append(page.results);
            if (page.surface) text.append(up ? " surface" : " no-surface");
            text.append('\n');
        }
        text.append("windows");
        for (Object window : windows()) text.append(' ').append(name(window));
        text.append("\nfocus ").append(focused() == null ? "none" : name(focused())).append("\ntaps ").append(taps);
        text.append("\nservice ").append(started || bound != 0 ? "up" : "down").append(" connections ").append(bound).append('\n');
        if (!hidden && turn() != ANY) text.append("turned ").append(turn() == LANDSCAPE ? "landscape" : "portrait").append('\n');
        return text.toString();
    }
}

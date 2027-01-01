package org.bifrost.stress;

import android.view.View;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.List;
import java.util.Map;

/** What only Asgard can be asked: the layers it gave the PC's window, and to hide or show the app as the desktop does. */
final class Window {
    private final Object windows, activities;

    private Window(Class<?> launcher) throws ReflectiveOperationException {
        windows = read(null, launcher, "windows");
        activities = read(null, launcher, "activities");
    }

    /** Null on a real device. */
    static Window find() {
        try { return new Window(ClassLoader.getSystemClassLoader().loadClass("ManagedLauncher")); }
        catch (ClassNotFoundException device) { return null; }
        catch (ReflectiveOperationException error) { throw new AssertionError(error); }
    }

    private static Object read(Object target, Class<?> type, String name) throws ReflectiveOperationException {
        Field field = type.getDeclaredField(name);
        field.setAccessible(true);
        return field.get(target);
    }
    private static Object read(Object target, String name) throws ReflectiveOperationException {
        return read(target, target.getClass(), name);
    }

    void show(boolean visible) {
        try {
            Method method = activities.getClass().getDeclaredMethod("windowVisible", boolean.class, long.class);
            method.setAccessible(true);
            method.invoke(activities, visible, 0L);
        } catch (ReflectiveOperationException error) { throw new AssertionError(error); }
    }

    /** The layers from bottom to top, a screen's surface below its window, and when everything is closed how many windows are left. */
    String expected(Model model, boolean all) {
        StringBuilder text = new StringBuilder("layers");
        for (Object window : model.windows()) {
            if (window instanceof Model.Page && ((Model.Page) window).surface) text.append(' ').append(Model.name(window)).append(".surface");
            text.append(' ').append(Model.name(window));
        }
        return text + (all ? "\nopen 1\n" : "\n");
    }

    String actual(Model model, boolean all) {
        try {
            List<?> open = (List<?>) read(windows, "popups");
            Map<?, ?> surfaces = (Map<?, ?>) read(read(windows, "surfaces"), "entries");
            StringBuilder text = new StringBuilder("layers");
            for (Object layer : (List<?>) read(windows, "stacked")) text.append(name(model, (Long) layer, open, surfaces));
            return text + (all ? "\nopen " + open.size() + "\n" : "\n");
        } catch (ReflectiveOperationException error) { throw new AssertionError(error); }
    }

    private String name(Model model, long layer, List<?> open, Map<?, ?> surfaces) throws ReflectiveOperationException {
        for (Map.Entry<?, ?> surface : surfaces.entrySet())
            if ((Long) read(surface.getValue(), "window") == layer) return " " + owner(model, (View) surface.getKey()) + ".surface";
        for (Object popup : open) {
            Object own = read(popup, "layer");
            boolean picture = layer == (1L << 63 | (Integer) read(popup, "id"));
            if (!picture && (own == null || (Long) read(own, "window") != layer)) continue;
            Method root = windows.getClass().getDeclaredMethod("root", popup.getClass());
            root.setAccessible(true);
            View view = (View) root.invoke(null, popup);
            return " " + (view == null ? "a-closed-window" : owner(model, view));
        }
        return "";  // the shade behind a dialog
    }

    private static String owner(Model model, View view) {
        View root = view.getRootView();
        for (Model.Page page : model.stack) {
            Screen screen = Screen.live.get(page.id);
            if (screen != null && screen.content.getRootView() == root) return page.name();
            for (Model.Pane pane : page.panes) if (pane.content != null && pane.content.getRootView() == root) return pane.name();
        }
        return "a-closed-window";
    }
}
